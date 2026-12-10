/// BodyChecker.swift - Pass 3: 检查函数体和表达式
///
/// BodyChecker 是编译器的第三个 Pass，负责：
/// - 检查函数体和表达式
/// - 进行类型推导
/// - 生成类型化的 AST
/// - 收集泛型实例化请求
///
/// ## 设计参考
/// - Rust 编译器 (rustc): 类型检查阶段
/// - 原 TypeCheckerPasses.swift 中的 checkGlobalDeclaration 方法
///
/// ## 依赖关系
/// - 输入：TypeResolverOutput（包含 NameCollectorOutput）
/// - 输出：BodyCheckerOutput（包含 TypedAST、InstantiationRequests 和 TypeResolverOutput）
///
/// **Validates: Requirements 2.1, 2.2**

import Foundation

// MARK: - BodyChecker

/// BodyChecker - Pass 3: 检查函数体和表达式
///
/// 负责：
/// - 检查函数体和表达式
/// - 进行类型推导
/// - 生成类型化的 AST
/// - 收集泛型实例化请求
///
/// ## 注意
/// 当前实现作为 TypeChecker 的包装器，委托实际的类型检查工作给 TypeChecker。
public class BodyChecker: CompilerPass {
    public typealias Input = BodyCheckerInput
    public typealias Output = BodyCheckerOutput
    
    public var name: String { "BodyChecker" }
    
    // MARK: - 私有属性
    
    /// 标准库全局节点数量
    private var coreGlobalCount: Int = 0

    /// 关联的 TypeChecker（用于复用现有语义检查逻辑）
    private let checker: TypeChecker
    
    /// 收集到的类型化声明
    private var typedDeclarations: [TypedGlobalNode] = []
    
    /// 泛型实例化请求
    private var instantiationRequests: Set<InstantiationRequest> = []
    
    // MARK: - 初始化
    
    /// 创建一个新的 BodyChecker
    ///
    /// - Parameter coreGlobalCount: 标准库全局节点数量（用于判断是否是标准库定义）
    public init(checker: TypeChecker, coreGlobalCount: Int = 0) {
        self.checker = checker
        self.coreGlobalCount = coreGlobalCount
    }
    
    // MARK: - CompilerPass 实现
    
    /// 执行 Pass 3
    ///
    /// 当前实现委托给 TypeChecker 的 checkGlobalDeclaration 方法。
    ///
    /// - Parameter input: BodyChecker 的输入
    /// - Returns: BodyChecker 的输出
    /// - Throws: 如果遇到语义错误
    public func run(input: Input) throws -> Output {
        let typeResolverOutput = input.typeResolverOutput
        let nameCollectorOutput = typeResolverOutput.nameCollectorOutput
        let moduleResolverOutput = nameCollectorOutput.moduleResolverOutput
        let astNodes = moduleResolverOutput.astNodes

        checker.defIdMap = nameCollectorOutput.defIdMap
        
        // 重置状态
        typedDeclarations = []
        instantiationRequests = []
        
        // 过滤出非 using 声明的节点（保留源信息索引对齐）
        var declarations: [(decl: GlobalNode, sourceInfo: GlobalNodeSourceInfo?, originalIndex: Int)] = []
        for (index, node) in astNodes.enumerated() {
            if case .usingDeclaration = node { continue }
            declarations.append((decl: node, sourceInfo: checker.nodeSourceInfoMap[index], originalIndex: index))
        }
        
        // Register every top-level `let` before any check runs, so a reference
        // can force the check of the global it names -- declared before or
        // after. The compile-time mirror of the runtime accessor guarantee:
        // an initializer that reads a not-yet-checked global settles its type
        // on the spot, and a cycle between two inferred initializers is a
        // compile-time error.
        for entry in declarations {
            let decl = entry.decl
            let isStdLib = entry.originalIndex < coreGlobalCount
            let sourceInfo = entry.sourceInfo
            checker.isCurrentDeclStdLib = isStdLib
            checker.currentFileName = sourceInfo?.sourceFile ?? (isStdLib ? checker.coreFileName : checker.userFileName)
            checker.currentSourceFile = sourceInfo?.sourceFile ?? checker.currentFileName
            checker.currentModulePath = sourceInfo?.modulePath ?? []
            checker.currentPackageID = sourceInfo?.packageID ?? ""
            checker.currentTestMode = sourceInfo?.testMode ?? false
            checker.currentSpan = decl.span
            try checker.registerPendingGlobalInit(decl, isStdLib: isStdLib)
        }

        // `#let` payloads are declaration facts, not runtime globals. Set all
        // of them before any ordinary initializer or body can observe one.
        for entry in declarations {
            if case .compileTimeLetDeclaration = entry.decl {
                try checkDeclarationEntry(entry)
            }
        }
        checker.checkDeferredDefaultLiterals()

        // Pass 3 is two phases, and the split is semantic -- it is the rule
        // the bootstrap gives a reader: a global initializer may name any
        // global (a forward reference initializes on first access at run
        // time, and forces the check here), while a function body is checked
        // after every declaration exists. One interleaved pass got that
        // backwards: a body was checked at its node position and could not see
        // a later-sorted module's global at all.
        //
        // Phase 3a: everything whose checking IS definition -- global values
        // (initializer included), types, foreign entries -- in node order, so
        // initializer side effects and diagnostics keep their order.
        for (_, entry) in declarations.enumerated()
          where !isBodyBearingDeclaration(entry.decl)
            && !isCompileTimeLetDeclaration(entry.decl) {
            try checkDeclarationEntry(entry)
        }

        // Phase 3b: function and method bodies, in node order, after every
        // declaration exists.
        for (_, entry) in declarations.enumerated() where isBodyBearingDeclaration(entry.decl) {
            try checkDeclarationEntry(entry)
        }
        
        let typedProgram = TypedProgram.program(globalNodes: typedDeclarations)
        instantiationRequests = checker.instantiationRequests

        return BodyCheckerOutput(
            typedAST: typedProgram,
            instantiationRequests: instantiationRequests,
            typeResolverOutput: typeResolverOutput
        )
    }

    /// Whether the declaration's checking infers FUNCTION BODIES (its own or
    /// its methods'). Bodies are phase 3b; everything else -- where checking
    /// is the definition itself -- is phase 3a.
    private func isBodyBearingDeclaration(_ decl: GlobalNode) -> Bool {
        switch decl {
        case .globalFunctionDeclaration, .givenDeclaration, .givenTraitDeclaration:
            return true
        default:
            return false
        }
    }

    private func isCompileTimeLetDeclaration(_ decl: GlobalNode) -> Bool {
        if case .compileTimeLetDeclaration = decl {
            return true
        }
        return false
    }

    private func checkDeclarationEntry(
        _ entry: (decl: GlobalNode, sourceInfo: GlobalNodeSourceInfo?, originalIndex: Int)
    ) throws {
        let decl = entry.decl
        let isStdLib = entry.originalIndex < coreGlobalCount
        checker.isCurrentDeclStdLib = isStdLib
        let sourceInfo = entry.sourceInfo
        checker.currentFileName = sourceInfo?.sourceFile ?? (isStdLib ? checker.coreFileName : checker.userFileName)
        checker.currentSourceFile = sourceInfo?.sourceFile ?? checker.currentFileName
        checker.currentModulePath = sourceInfo?.modulePath ?? []
        checker.currentPackageID = sourceInfo?.packageID ?? ""
        checker.currentTestMode = sourceInfo?.testMode ?? false
        checker.currentSpan = decl.span

        // Each declaration reports its own violations. The constraint
        // caches otherwise carry one declaration's recorded failure as a
        // pass, and the next declaration's identical mistake goes unseen.
        checker.resetDeclarationBoundaryCaches()

        do {
            let result = try checker.checkGlobalDeclaration(decl)

            if let typedDecl = result {
                typedDeclarations.append(typedDecl)
            }
        } catch let error as SemanticError {
            try? checker.handleError(error)
        } catch {
            throw error
        }
    }
    
    // MARK: - 公共访问器
    
    /// 获取收集到的类型化声明
    public var declarations: [TypedGlobalNode] {
        return typedDeclarations
    }
    
    /// 获取泛型实例化请求
    public var requests: Set<InstantiationRequest> {
        return instantiationRequests
    }
}
