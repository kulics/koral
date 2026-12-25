import Foundation

/// DefId.swift - 定义标识符系统
///
/// DefId（Definition Identifier）是唯一标识每个全局定义的核心数据结构，
/// 参考 Rust 编译器的设计。用于解决符号名和模块路径混合导致的问题。

// MARK: - DefKind 枚举

/// 类型定义的具体类型
public enum TypeDefKind: Hashable, Equatable {
    /// 结构体类型
    case structure
    /// 枚举类型
    case `enum`
    /// Trait 类型
    case trait
    /// 不透明类型（foreign type）
    case opaque
}

/// 泛型模板的具体类型
public enum GenericTemplateKind: Hashable, Equatable {
    /// 泛型结构体模板
    case structure
    /// 泛型枚举类型模板
    case `enum`
    /// 泛型函数模板
    case function
}

/// 定义类型 - 描述定义的种类
public enum DefKind: Hashable, Equatable {
    /// 类型定义（struct、enum、trait）
    case type(TypeDefKind)
    /// 函数定义
    case function
    /// 变量定义
    case variable
    /// 模块定义
    case module
    /// 泛型模板定义
    case genericTemplate(GenericTemplateKind)
}

// MARK: - DefId 结构体

/// 定义标识符 - 唯一标识每个全局定义
///
/// DefId 是编译器中用于唯一标识类型、函数、变量等定义的核心数据结构。
/// 它是一个纯索引（UInt64），所有元数据由 DefIdMap 统一管理。
public struct DefId: Hashable, Equatable, Sendable {
    /// 唯一数字 ID（用于快速比较）
    ///
    /// 由 DefIdMap 分配的全局唯一数字标识符，用于高效的相等性比较和哈希。
    public let id: UInt64
    
    /// 创建一个新的 DefId
    ///
    /// - Parameter id: 唯一数字 ID
    /// Sentinel for types whose declaration identity is not yet resolved.
    public static let invalid = DefId(id: 0)

    /// Whether this identifies a real declaration.
    public var isValid: Bool { id != 0 }

    public init(id: UInt64) {
        self.id = id
    }
    
    // MARK: - Hashable & Equatable
    
    /// 基于唯一 ID 进行哈希
    public func hash(into hasher: inout Hasher) {
        hasher.combine(id)
    }
    
    /// 基于唯一 ID 进行相等性比较
    ///
    /// 由于 ID 是全局唯一的，我们可以只比较 ID 来提高性能。
    public static func == (lhs: DefId, rhs: DefId) -> Bool {
        return lhs.id == rhs.id
    }
    
    // MARK: - Metadata Queries
    
    /// 通过 DefIdMap 查询模块路径
    public func modulePath(in map: DefIdMap) -> [String]? {
        return map.getModulePath(self)
    }
    
    /// 通过 DefIdMap 查询名称
    public func name(in map: DefIdMap) -> String? {
        return map.getName(self)
    }
    
    /// 通过 DefIdMap 查询源文件
    public func sourceFile(in map: DefIdMap) -> String? {
        return map.getSourceFile(self)
    }
    
    /// 通过 DefIdMap 查询定义类型
    public func kind(in map: DefIdMap) -> DefKind? {
        return map.getKind(self)
    }
    
    /// 通过 DefIdMap 查询访问修饰符
    public func access(in map: DefIdMap) -> AccessModifier? {
        return map.getAccess(self)
    }

    public func packageID(in map: DefIdMap) -> String? {
        return map.getPackageID(self)
    }
    
    /// 通过 DefIdMap 查询诊断信息
    public func span(in map: DefIdMap) -> SourceSpan? {
        return map.getSpan(self)
    }
}

// MARK: - CustomStringConvertible

extension DefId: CustomStringConvertible {
    public var description: String {
        return "DefId(id: \(id))"
    }
}

extension DefKind: CustomStringConvertible {
    public var description: String {
        switch self {
        case .type(let typeKind):
            return "type(\(typeKind))"
        case .function:
            return "function"
        case .variable:
            return "variable"
        case .module:
            return "module"
        case .genericTemplate(let templateKind):
            return "genericTemplate(\(templateKind))"
        }
    }
}

extension TypeDefKind: CustomStringConvertible {
    public var description: String {
        switch self {
        case .structure:
            return "structure"
        case .`enum`:
            return "enum"
        case .trait:
            return "trait"
        case .opaque:
            return "opaque"
        }
    }
}

extension GenericTemplateKind: CustomStringConvertible {
    public var description: String {
        switch self {
        case .structure:
            return "structure"
        case .`enum`:
            return "enum"
        case .function:
            return "function"
        }
    }
}


// MARK: - DefIdMap 管理类

/// DefId 映射表 - 管理所有定义的标识符
///
/// DefIdMap 是 DefId 系统的核心管理类，负责：
/// - 分配唯一的 DefId
/// - 通过名称查找 DefId
/// - 通过数字 ID 反向查找 DefId
///
/// ## 线程安全
/// 当前实现不是线程安全的。如果需要在多线程环境中使用，
/// 调用者需要自行处理同步。
///
/// ## 示例
/// ```swift
/// let defIdMap = DefIdMap()
///
/// // 分配新的 DefId
/// let parserDefId = defIdMap.allocate(
///     modulePath: ["expr_eval", "frontend"],
///     name: "Parser",
///     kind: .type(.structure),
///     sourceFile: "parser.koral"
/// )
///
/// // 查找 DefId
/// if let found = defIdMap.lookup(
///     modulePath: ["expr_eval", "frontend"],
///     name: "Parser"
/// ) {
///     print("Found: \(found)")
/// }
/// ```
public class DefIdMap {
    public struct SymbolInfo {
        public let type: Type
        public let kind: SymbolKind
        public let isMutable: Bool

        public init(
            type: Type,
            kind: SymbolKind,
            isMutable: Bool
        ) {
            self.type = type
            self.kind = kind
            self.isMutable = isMutable
        }
    }

    public struct ImportRecord {
        public let originalDefId: DefId
        public let importKind: ImportKind
        public let fromModule: [String]

        public init(
            originalDefId: DefId,
            importKind: ImportKind,
            fromModule: [String]
        ) {
            self.originalDefId = originalDefId
            self.importKind = importKind
            self.fromModule = fromModule
        }
    }

    public struct GenericStructTemplateInfo {
        public let typeParameters: [TypeParameterDecl]
        public let parameters: [(name: String, type: TypeNode, mutable: Bool, access: AccessModifier, named: Bool, defaultValue: ExpressionNode?)]
        public let isMutable: Bool

        public init(
            typeParameters: [TypeParameterDecl],
            parameters: [(name: String, type: TypeNode, mutable: Bool, access: AccessModifier, named: Bool, defaultValue: ExpressionNode?)],
            isMutable: Bool = false
        ) {
            self.typeParameters = typeParameters
            self.parameters = parameters
            self.isMutable = isMutable
        }
    }

    public struct GenericEnumTemplateInfo {
        public let typeParameters: [TypeParameterDecl]
        public let cases: [EnumCaseDeclaration]
        public let isNonExhaustive: Bool

        public init(
            typeParameters: [TypeParameterDecl],
            cases: [EnumCaseDeclaration],
            isNonExhaustive: Bool = false
        ) {
            self.typeParameters = typeParameters
            self.cases = cases
            self.isNonExhaustive = isNonExhaustive
        }
    }

    /// A generic type alias template: `type OrdList[T: Ord] = List[T]`. The
    /// target stays a raw TypeNode and resolves per instantiation with the
    /// parameter bindings, the same laziness as generic struct fields.
    public struct GenericAliasTemplateInfo {
        public let name: String
        public let typeParameters: [TypeParameterDecl]
        public let targetType: TypeNode

        public init(
            name: String,
            typeParameters: [TypeParameterDecl],
            targetType: TypeNode
        ) {
            self.name = name
            self.typeParameters = typeParameters
            self.targetType = targetType
        }
    }

    public struct GenericFunctionTemplateInfo {
        public let typeParameters: [TypeParameterDecl]
        public let parameters: [(name: String, mutable: Bool, type: TypeNode, named: Bool, defaultValue: ExpressionNode?)]
        public let returnType: TypeNode
        public let body: ExpressionNode
        public var checkedBody: TypedExpressionNode?
        public var checkedParameters: [Symbol]?
        public var checkedReturnType: Type?

        public init(
            typeParameters: [TypeParameterDecl],
            parameters: [(name: String, mutable: Bool, type: TypeNode, named: Bool, defaultValue: ExpressionNode?)],
            returnType: TypeNode,
            body: ExpressionNode,
            checkedBody: TypedExpressionNode? = nil,
            checkedParameters: [Symbol]? = nil,
            checkedReturnType: Type? = nil
        ) {
            self.typeParameters = typeParameters
            self.parameters = parameters
            self.returnType = returnType
            self.body = body
            self.checkedBody = checkedBody
            self.checkedParameters = checkedParameters
            self.checkedReturnType = checkedReturnType
        }
    }
    public struct Metadata: Equatable, Hashable {
        public let modulePath: [String]
        public let name: String
        public let kind: DefKind
        public let sourceFile: String
        public let access: AccessModifier
        public let packageID: String
        public let span: SourceSpan
        
        public init(
            modulePath: [String],
            name: String,
            kind: DefKind,
            sourceFile: String,
            access: AccessModifier,
            packageID: String = "",
            span: SourceSpan
        ) {
            self.modulePath = modulePath
            self.name = name
            self.kind = kind
            self.sourceFile = sourceFile
            self.access = access
            self.packageID = packageID
            self.span = span
        }
    }

    public struct StructTypeInfo {
        public let members: [(name: String, type: Type, mutable: Bool, access: AccessModifier, named: Bool, defaultValue: ExpressionNode?)]
        public let isGenericInstantiation: Bool
        public let typeArguments: [Type]?
        public let templateName: String?  // 泛型模板名称
        /// Identity of the generic template this instance was built from.
        /// `templateName` is display-only; anything asking "is this std's
        /// `List`?" must compare this.
        public let templateDefId: DefId?
        public let isMutable: Bool

        public init(
            members: [(name: String, type: Type, mutable: Bool, access: AccessModifier, named: Bool, defaultValue: ExpressionNode?)],
            isGenericInstantiation: Bool,
            typeArguments: [Type]?,
            templateName: String? = nil,
            templateDefId: DefId? = nil,
            isMutable: Bool = false
        ) {
            self.members = members
            self.isGenericInstantiation = isGenericInstantiation
            self.typeArguments = typeArguments
            self.templateName = templateName
            self.templateDefId = templateDefId
            self.isMutable = isMutable
        }
    }

    public struct EnumTypeInfo {
        public let cases: [EnumCase]
        public let isNonExhaustive: Bool
        public let isGenericInstantiation: Bool
        public let typeArguments: [Type]?
        public let templateName: String?  // 泛型模板名称
        /// Identity of the generic template this instance was built from.
        public let templateDefId: DefId?

        public init(
            cases: [EnumCase],
            isNonExhaustive: Bool = false,
            isGenericInstantiation: Bool,
            typeArguments: [Type]?,
            templateName: String? = nil,
            templateDefId: DefId? = nil
        ) {
            self.cases = cases
            self.isNonExhaustive = isNonExhaustive
            self.isGenericInstantiation = isGenericInstantiation
            self.typeArguments = typeArguments
            self.templateName = templateName
            self.templateDefId = templateDefId
        }
    }
    
    // MARK: - 私有属性
    
    /// 下一个可用的 ID
    // Starts at 1: `DefId.invalid` is `DefId(id: 0)`, so id 0 must never be
    // handed out. A DefIdMap that starts at 0 makes its FIRST allocation
    // unusable -- which is how a trait declared before anything else came back
    // with `defId == .invalid` and no conformance could key on it. koralc's
    // `DefIdMap` starts at 1 for the same reason.
    private var nextId: UInt64 = 1
    
    /// 名称到 DefId 的映射（用于查找）
    ///
    /// 键的格式为 "modulePath.name" 或 "modulePath.name@sourceFile"
    private var nameToDefId: [String: DefId] = [:]
    
    /// ID 到元数据的映射（用于反向查找）
    private var idToMetadata: [UInt64: Metadata] = [:]

    /// DefId 到类型的映射（用于占位类型或快速查找）
    private var typeMap: [UInt64: Type] = [:]

    /// DefId 到函数签名的映射
    private var signatureMap: [UInt64: FunctionSignature] = [:]

    /// DefId 到结构体信息的映射
    private var structInfoMap: [UInt64: StructTypeInfo] = [:]

    /// DefId 到枚举类型信息的映射
    private var enumInfoMap: [UInt64: EnumTypeInfo] = [:]

    /// DefId 到 FFI 结构体字段的映射
    private var foreignStructFields: [UInt64: [(name: String, type: Type)]] = [:]

    /// DefId 到 C 名称的映射（用于 foreign type 的 cname）
    private var cnameMap: [UInt64: String] = [:]

    /// 用户显式写过 C 名槽位的声明（`let foreign "c_name" …` / `type foreign
    /// "c_name" …`）。与 cnameMap 分开：mono 会把派生名也灌进 cnameMap，
    /// 「名字是什么」和「名字是不是用户拼的」是两件事——导出头只对后者让出声明权。
    private var declaredCnameIds: Set<UInt64> = []

    /// DefId 到符号信息的映射
    private var symbolInfoMap: [UInt64: SymbolInfo] = [:]

    /// 导入记录映射（导入后的 DefId -> ImportRecord）
    private var importRecords: [UInt64: ImportRecord] = [:]

    /// Module path (dotted) -> derived symbol key (§5.3.1). C symbol prefixes
    /// come from (package source, entry position); a module PATH carries the
    /// consumer's spelling and changes when a dependency key is renamed, so it
    /// is name/display material only.
    ///
    /// SHARED AMBIENT, like `sharedImportGraph`: `DefIdMap` instances are
    /// minted and replaced per pass (the NameCollector makes a fresh one), so
    /// a per-instance table would not survive to the derivations. Installed
    /// once by the Driver before any pass runs.
    public nonisolated(unsafe) static var sharedModuleSymbolKeys: [String: String] = [:]
    public nonisolated(unsafe) static var sharedModuleSymbolKeysBySourceFile: [String: String] = [:]

    /// 泛型模板映射（名称 -> DefId）
    private var genericStructTemplates: [String: DefId] = [:]
    private var genericEnumTemplates: [String: DefId] = [:]
    private var genericFunctionTemplates: [String: DefId] = [:]
    private var genericAliasTemplates: [String: DefId] = [:]


    /// 泛型模板详细信息
    private var genericStructTemplateInfo: [UInt64: GenericStructTemplateInfo] = [:]
    private var genericEnumTemplateInfo: [UInt64: GenericEnumTemplateInfo] = [:]
    private var genericFunctionTemplateInfo: [UInt64: GenericFunctionTemplateInfo] = [:]
    private var genericAliasTemplateInfo: [UInt64: GenericAliasTemplateInfo] = [:]

    /// 标记禁止 `.val` 解引用的类型

    /// 显式实现 Drop 的 nominal / template DefId
    private var explicitDropTypes: Set<UInt64> = []
    
    // MARK: - 初始化
    
    /// 创建一个新的空 DefIdMap
    public init() {}

    /// 清理类型相关信息（保留 DefId 元数据）
    public func clearTypeInfo() {
        typeMap.removeAll()
        signatureMap.removeAll()
        structInfoMap.removeAll()
        enumInfoMap.removeAll()
        foreignStructFields.removeAll()
        explicitDropTypes.removeAll()
    }
    
    // MARK: - 公共方法
    
    /// 分配新的 DefId
    ///
    /// 为给定的定义分配一个新的唯一 DefId。如果已经存在相同的定义，
    /// 将返回新分配的 DefId（覆盖旧的）。
    ///
    /// - Parameters:
    ///   - modulePath: 模块路径（如 ["expr_eval", "frontend"]）
    ///   - name: 定义名称
    ///   - kind: 定义类型
    ///   - sourceFile: 源文件路径
    /// - Returns: 新分配的 DefId
    ///
    /// ## 示例
    /// ```swift
    /// let defId = defIdMap.allocate(
    ///     modulePath: ["mymodule"],
    ///     name: "MyType",
    ///     kind: .type(.structure),
    ///     sourceFile: "mytype.koral"
    /// )
    /// ```
    public func allocate(
        modulePath: [String],
        name: String,
        kind: DefKind,
        sourceFile: String,
        access: AccessModifier = .internal,
        packageID: String = "",
        span: SourceSpan = .unknown,
        isMethod: Bool = false
    ) -> DefId {
        let isLocalSymbol = modulePath.isEmpty && sourceFile.isEmpty && kind == .variable

        func key(_ file: String?) -> String {
            isMethod
                ? makeMethodKey(modulePath: modulePath, name: name, sourceFile: file)
                : makeKey(modulePath: modulePath, name: name, sourceFile: file)
        }

        // Reuse existing DefId for non-local symbols when possible
        if access == .private {
            let keyWithFile = key(sourceFile)
            if let existing = nameToDefId[keyWithFile],
               let metadata = idToMetadata[existing.id],
               metadata.kind == kind {
                return existing
            }
        }

        let id = nextId
        nextId += 1
        let defId = DefId(id: id)
        let metadata = Metadata(
            modulePath: modulePath,
            name: name,
            kind: kind,
            sourceFile: sourceFile,
            access: access,
            packageID: packageID,
            span: span
        )

        if !isLocalSymbol {
            // Private symbols must stay file-scoped and should not shadow siblings in
            // the module-wide lookup table.
            let keyWithFile = key(sourceFile)
            nameToDefId[keyWithFile] = defId

            if access != .private {
                nameToDefId[key(nil)] = defId
            }
        }

        idToMetadata[id] = metadata

        return defId
    }

    /// 注册已有的 DefId
    ///
    /// 用于在不重新分配 ID 的情况下将已有 DefId 纳入冲突检测与查找。
    /// - Parameter defId: 已有的 DefId
    public func register(_ defId: DefId, metadata: Metadata) {
        // Private symbols must only be visible via their file-qualified key.
        let keyWithFile = makeKey(modulePath: metadata.modulePath, name: metadata.name, sourceFile: metadata.sourceFile)
        nameToDefId[keyWithFile] = defId

        if metadata.access != .private {
            let keyWithoutFile = makeKey(modulePath: metadata.modulePath, name: metadata.name, sourceFile: nil)
            nameToDefId[keyWithoutFile] = defId
        }

        idToMetadata[defId.id] = metadata

        if defId.id >= nextId {
            nextId = defId.id + 1
        }
    }
    
    /// 查找 DefId
    ///
    /// 根据模块路径和名称查找 DefId。如果提供了 sourceFile，
    /// 将使用更精确的键进行查找（用于 private 符号）。
    ///
    /// - Parameters:
    ///   - modulePath: 模块路径
    ///   - name: 定义名称
    ///   - sourceFile: 源文件路径（可选，用于 private 符号查找）
    /// - Returns: 找到的 DefId，如果不存在则返回 nil
    ///
    /// ## 查找策略
    /// 1. 如果提供了 sourceFile，首先尝试使用带文件路径的键查找
    /// 2. 如果未找到或未提供 sourceFile，使用不带文件路径的键查找
    ///
    /// ## 示例
    /// ```swift
    /// // 查找公共符号
    /// let publicDefId = defIdMap.lookup(
    ///     modulePath: ["mymodule"],
    ///     name: "PublicType"
    /// )
    ///
    /// // 查找私有符号
    /// let privateDefId = defIdMap.lookup(
    ///     modulePath: ["mymodule"],
    ///     name: "PrivateType",
    ///     sourceFile: "mytype.koral"
    /// )
    /// ```
    public func lookup(
        modulePath: [String],
        name: String,
        sourceFile: String? = nil,
        isMethod: Bool = false
    ) -> DefId? {
        func key(_ file: String?) -> String {
            isMethod
                ? makeMethodKey(modulePath: modulePath, name: name, sourceFile: file)
                : makeKey(modulePath: modulePath, name: name, sourceFile: file)
        }
        // 如果提供了 sourceFile，首先尝试带文件路径的键
        if let file = sourceFile {
            let keyWithFile = key(file)
            if let defId = nameToDefId[keyWithFile] {
                return defId
            }
        }

        // 尝试不带文件路径的键（用于公共符号）
        return nameToDefId[key(nil)]
    }

    public func lookupExact(
        modulePath: [String],
        name: String,
        sourceFile: String,
        isMethod: Bool = false
    ) -> DefId? {
        let keyWithFile = isMethod
            ? makeMethodKey(modulePath: modulePath, name: name, sourceFile: sourceFile)
            : makeKey(modulePath: modulePath, name: name, sourceFile: sourceFile)
        return nameToDefId[keyWithFile]
    }
    
    /// 通过 ID 查找 DefId
    ///
    /// 使用数字 ID 进行反向查找。这是最快的查找方式。
    ///
    /// - Parameter id: DefId 的唯一数字 ID
    /// - Returns: 找到的 DefId，如果不存在则返回 nil
    ///
    /// ## 示例
    /// ```swift
    /// if let defId = defIdMap.lookupById(42) {
    ///     print("Found: \(defId.qualifiedName)")
    /// }
    /// ```
    public func lookupById(_ id: UInt64) -> DefId? {
        guard idToMetadata[id] != nil else {
            return nil
        }
        return DefId(id: id)
    }
    
    /// 获取所有已分配的 DefId 数量
    public var count: Int {
        return idToMetadata.count
    }
    
    /// 获取所有已分配的 DefId
    ///
    /// 返回所有已分配的 DefId 的数组，按 ID 排序。
    public var allDefIds: [DefId] {
        return idToMetadata.keys.sorted().map { DefId(id: $0) }
    }
    
    /// 检测 C 标识符冲突
    ///
    
    /// 检查是否存在指定的定义
    ///
    /// - Parameters:
    ///   - modulePath: 模块路径
    ///   - name: 定义名称
    ///   - sourceFile: 源文件路径（可选）
    /// - Returns: 如果存在则返回 true
    public func contains(
        modulePath: [String],
        name: String,
        sourceFile: String? = nil
    ) -> Bool {
        return lookup(modulePath: modulePath, name: name, sourceFile: sourceFile) != nil
    }

    // MARK: - Metadata Queries
    
    public func metadata(for defId: DefId) -> Metadata? {
        return idToMetadata[defId.id]
    }
    
    public func getModulePath(_ defId: DefId) -> [String]? {
        return idToMetadata[defId.id]?.modulePath
    }
    
    public func getName(_ defId: DefId) -> String? {
        return idToMetadata[defId.id]?.name
    }
    
    public func getSourceFile(_ defId: DefId) -> String? {
        return idToMetadata[defId.id]?.sourceFile
    }
    
    public func getKind(_ defId: DefId) -> DefKind? {
        return idToMetadata[defId.id]?.kind
    }
    
    public func getAccess(_ defId: DefId) -> AccessModifier? {
        return idToMetadata[defId.id]?.access
    }

    /// Whether `defId` is hidden from the current file by its ACCESS LEVEL
    /// (§3.3 Access Modifiers): `private` belongs to its declaring file alone,
    /// `internal` its logical module, `protected` its package. A hidden name
    /// resolves as if undeclared -- the rule the file-keyed `privateNames`
    /// mechanism began, completed for every level so the compiler never
    /// answers about a symbol the reader cannot see.
    public func isDefHidden(_ defId: DefId) -> Bool {
        guard let access = getAccess(defId) else { return false }
        // A context-synthesized binding (`defineType("Self", ...)` and kin)
        // carries an empty source file: lexical context, not a declaration,
        // and no access level hides it.
        guard let declFile = getSourceFile(defId), !declFile.isEmpty else { return false }
        switch access {
        case .private:
            return declFile != (currentSourceFile ?? "")
        case .internal:
            return !defInOwnPackage(defId) || !defInOwnModule(defId)
        case .protected:
            return !defInOwnPackage(defId)
        case .public:
            return false
        }
    }

    private func defInOwnPackage(_ defId: DefId) -> Bool {
        guard let packageID = getPackageID(defId) else { return true }
        return packageID == currentPackageID
    }

    private func defInOwnModule(_ defId: DefId) -> Bool {
        guard let modulePath = getModulePath(defId) else { return true }
        return modulePath == currentModulePath
    }

    public func getPackageID(_ defId: DefId) -> String? {
        return idToMetadata[defId.id]?.packageID
    }
    
    public func getSpan(_ defId: DefId) -> SourceSpan? {
        return idToMetadata[defId.id]?.span
    }
    
    public func getQualifiedName(_ defId: DefId) -> String? {
        guard let metadata = idToMetadata[defId.id] else {
            return nil
        }
        var parts = metadata.modulePath
        parts.append(metadata.name)
        return parts.joined(separator: ".")
    }
    
    public func getCIdentifier(_ defId: DefId) -> String? {
        guard let metadata = idToMetadata[defId.id] else {
            return nil
        }
        let isPrivate = metadata.access == .private
        // An empty module path stays prefix-less -- wrapping it would mint
        // `_name` instead of `name`.
        let prefix: [String] = metadata.modulePath.isEmpty
            ? []
            : [moduleSymbolKey(for: metadata.modulePath)]
        return generateCIdentifier(
            modulePath: prefix,
            name: metadata.name,
            isPrivate: isPrivate,
            sourceFile: metadata.sourceFile
        )
    }

    // MARK: - Module symbol keys (§5.3.1)

    /// The C symbol prefix for symbols declared in `modulePath`: the derived
    /// identity key (§5.3.1) when the compile installed one, otherwise the
    /// module path itself (the bare-file shape).
    public func moduleSymbolKey(for modulePath: [String]) -> String {
        guard !modulePath.isEmpty else { return "" }
        if let key = DefIdMap.sharedModuleSymbolKeys[modulePath.joined(separator: ".")] {
            return key
        }
        return modulePath.joined(separator: "_")
    }

    public func moduleSymbolKey(forSourceFile sourceFile: String) -> String? {
        let normalized = sourceFile.replacingOccurrences(of: "\\", with: "/").lowercased()
        return DefIdMap.sharedModuleSymbolKeysBySourceFile[normalized]
    }

    // MARK: - Typed Definition Queries/Updates

    public func addType(defId: DefId, type: Type) {
        typeMap[defId.id] = type
    }

    public func addStructInfo(
        defId: DefId,
        members: [(name: String, type: Type, mutable: Bool, access: AccessModifier, named: Bool, defaultValue: ExpressionNode?)],
        isGenericInstantiation: Bool = false,
        typeArguments: [Type]? = nil,
        templateName: String? = nil,
        templateDefId: DefId? = nil,
        isMutable: Bool = false
    ) {
        structInfoMap[defId.id] = StructTypeInfo(
            members: members,
            isGenericInstantiation: isGenericInstantiation,
            typeArguments: typeArguments,
            templateName: templateName,
            templateDefId: templateDefId,
            isMutable: isMutable
        )
    }

    public func addEnumInfo(
        defId: DefId,
        cases: [EnumCase],
        isNonExhaustive: Bool = false,
        isGenericInstantiation: Bool = false,
        typeArguments: [Type]? = nil,
        templateName: String? = nil,
        templateDefId: DefId? = nil
    ) {
        enumInfoMap[defId.id] = EnumTypeInfo(
            cases: cases,
            isNonExhaustive: isNonExhaustive,
            isGenericInstantiation: isGenericInstantiation,
            typeArguments: typeArguments,
            templateName: templateName,
            templateDefId: templateDefId
        )
    }

    /// Identity of the generic template a monomorphized nominal came from.
    public func getTemplateDefId(_ defId: DefId) -> DefId? {
        return structInfoMap[defId.id]?.templateDefId ?? enumInfoMap[defId.id]?.templateDefId
    }

    public func addSignature(defId: DefId, signature: FunctionSignature) {
        signatureMap[defId.id] = signature
    }

    public func lookupType(defId: DefId) -> Type? {
        return typeMap[defId.id]
    }

    public func getStructMembers(_ defId: DefId) -> [(name: String, type: Type, mutable: Bool, access: AccessModifier, named: Bool, defaultValue: ExpressionNode?)]? {
        return structInfoMap[defId.id]?.members
    }

    public func getEnumCases(_ defId: DefId) -> [EnumCase]? {
        return enumInfoMap[defId.id]?.cases
    }

    public func getEnumNonExhaustive(_ defId: DefId) -> Bool {
        return enumInfoMap[defId.id]?.isNonExhaustive ?? false
    }

    public func setForeignStructFields(_ defId: DefId, _ fields: [(name: String, type: Type)]) {
        foreignStructFields[defId.id] = fields
    }

    public func getForeignStructFields(_ defId: DefId) -> [(name: String, type: Type)]? {
        return foreignStructFields[defId.id]
    }

    public func isForeignStruct(_ defId: DefId) -> Bool {
        return foreignStructFields[defId.id] != nil
    }



    public func setExplicitDrop(_ defId: DefId) {
        explicitDropTypes.insert(defId.id)
    }

    public func hasExplicitDrop(_ defId: DefId) -> Bool {
        return explicitDropTypes.contains(defId.id)
    }

    public func setCname(_ defId: DefId, _ cname: String) {
        cnameMap[defId.id] = cname
    }

    public func getCname(_ defId: DefId) -> String? {
        return cnameMap[defId.id]
    }

    /// Record that `cname` was spelled in the source's C-name slot (not derived
    /// from the Koral name by the compiler).
    public func setDeclaredCname(_ defId: DefId, _ cname: String) {
        cnameMap[defId.id] = cname
        declaredCnameIds.insert(defId.id)
    }

    public func hasDeclaredCname(_ defId: DefId) -> Bool {
        return declaredCnameIds.contains(defId.id)
    }

    public func isGenericInstantiation(_ defId: DefId) -> Bool? {
        if let info = structInfoMap[defId.id] {
            return info.isGenericInstantiation
        }
        if let info = enumInfoMap[defId.id] {
            return info.isGenericInstantiation
        }
        return nil
    }

    /// `type mutable`, recorded as soon as the DECLARATION is collected.
    ///
    /// `structInfoMap` only learns mutability when the type is fully defined,
    /// which is after its own field types have been resolved -- so a
    /// self-referential `type mutable Node(next ?Node)` used to ask about a
    /// mutability that had not been written yet and get a false negative.
    private var declaredMutableTypeIds: Set<UInt64> = []

    public func markStructMutable(_ defId: DefId) {
        declaredMutableTypeIds.insert(defId.id)
    }

    public func isStructMutable(_ defId: DefId) -> Bool {
        return (structInfoMap[defId.id]?.isMutable ?? false) || declaredMutableTypeIds.contains(defId.id)
    }

    // MARK: - Nominal Sendability (concurrency-design.md)

    /// `sendable` / `unsafe sendable` declaration modifier (concurrency-design.md).
    /// Struct / enum / foreign nominal declarations all register. Like
    /// `declaredMutableTypeIds` it travels with the DECLARATION and survives
    /// `clearTypeInfo`.
    private var typeSendabilities: [UInt64: TypeSendability] = [:]

    public func setTypeSendability(_ defId: DefId, _ sendability: TypeSendability) {
        typeSendabilities[defId.id] = sendability
    }

    public func typeSendability(_ defId: DefId) -> TypeSendability {
        return typeSendabilities[defId.id] ?? .unmarked
    }

    /// Derivation rule (concurrency-design.md §派生规则): whether a type can be
    /// shared across threads.
    ///
    /// Nominal types answer from the registry, never by recursing into their
    /// own fields (the declaration check guarantees those separately); generic
    /// instantiations need their arguments to be sendable too (`unsafe` does not
    /// exempt that condition); a bare generic parameter counts as sendable --
    /// the argument condition closes at instantiation, so the declaration-time
    /// field check needs no "assume" mode.
    public func isSendableType(_ t: Type) -> Bool {
        switch t {
        case .int, .int8, .int16, .int32, .int64,
             .uint, .uint8, .uint16, .uint32, .uint64,
             .wrappingInt, .wrappingInt8, .wrappingInt16, .wrappingInt32, .wrappingInt64,
             .wrappingUInt, .wrappingUInt8, .wrappingUInt16, .wrappingUInt32, .wrappingUInt64,
             .float32, .float64, .bool, .void, .never,
             .genericParameter,
             // Unknown/TypeVar are error recovery and inference placeholders:
             // never cascade into a second complaint.
             .error, .typeVariable:
            return true
        case .structure(let defId), .`enum`(let defId), .opaque(let defId):
            return typeSendability(defId) != .unmarked
        case .genericStruct(let templateDefId, let args), .genericEnum(let templateDefId, let args):
            let declared = typeSendability(templateDefId) != .unmarked
            return declared && allSendable(args)
        case .fixedArray(_, let element):
            return isSendableType(element)
        case .weakReference(let inner), .mutableWeakReference(let inner):
            return isSendableType(inner)
        // A surface trait object carries the internal `reference(traitObject)`
        // wrap (`surface_named_type`); the sendable bit lives on the trait
        // object inside, and the derivation query reads through the wrap
        // (concurrency-design.md derivation rule 6).
        case .reference(let inner), .mutableReference(let inner),
             .borrowedReference(let inner), .mutableBorrowedReference(let inner):
            return sendableThroughReferenceWrap(inner)
        // Function/closure types answer from the modifier bit left at
        // formation (concurrency-design.md derivation rule 5). A trait
        // object's sendability comes from its trait's `trait sendable`
        // declaration -- fixed at the declaration, always true (rule 6); the
        // stored modifier bit serves diagnostics only and never enters the
        // derivation.
        case .function(_, _, let isSendable):
            return isSendable
        case .traitObject(let traitDefId, _, _):
            return typeSendability(traitDefId) != .unmarked
        default:
            return false
        }
    }

    private func allSendable(_ types: [Type]) -> Bool {
        for t in types {
            if !isSendableType(t) {
                return false
            }
        }
        return true
    }

    /// A trait object under reference-layer wraps answers from its trait
    /// declaration's sendability; any other wrapped shape stays conservatively
    /// non-sendable (`&T`'s concurrency ownership is not in the derivation
    /// rules' closed list).
    private func sendableThroughReferenceWrap(_ t: Type) -> Bool {
        switch t {
        case .traitObject(let traitDefId, _, _):
            return typeSendability(traitDefId) != .unmarked
        case .reference(let inner), .mutableReference(let inner),
             .borrowedReference(let inner), .mutableBorrowedReference(let inner):
            return sendableThroughReferenceWrap(inner)
        default:
            return false
        }
    }

    // MARK: - Foreign Globals (no compiler-managed per-variable lock)

    /// C-entity foreign variables declared with `let foreign`.
    /// Their storage belongs to C; the compiler gives them no per-variable
    /// lock (concurrency-design.md's global-slot lock covers Koral
    /// `let mutable` globals only).
    private var foreignGlobals: Set<UInt64> = []
    /// Closed literal payloads declared by `#let`. Absence means the symbol is
    /// an ordinary runtime let, not that its initializer has not been scanned.
    private var compileTimeLiterals: [UInt64: CompileTimeLiteral] = [:]

    public func setCompileTimeLiteral(_ defId: DefId, _ literal: CompileTimeLiteral) {
        compileTimeLiterals[defId.id] = literal
    }

    public func getCompileTimeLiteral(_ defId: DefId) -> CompileTimeLiteral? {
        return compileTimeLiterals[defId.id]
    }

    public func setForeignGlobal(_ defId: DefId) {
        foreignGlobals.insert(defId.id)
    }

    public func isForeignGlobal(_ defId: DefId) -> Bool {
        return foreignGlobals.contains(defId.id)
    }

    // MARK: - Built-in Object Locks (concurrency-design.md)

    /// safe `sendable mutable` (`typeSendability == .sendable` AND `type mutable`)
    /// nominal types carry a built-in object lock: a hidden first `__lock`
    /// field in the payload, every field read/write a critical section on the
    /// object's lock. `unsafe sendable mutable` synchronizes itself and has no
    /// lock; mutable types without a cross-thread promise have no lock either.
    public func isLockedDef(_ defId: DefId) -> Bool {
        return isStructMutable(defId) && typeSendability(defId) == .sendable
    }

    /// Whether a type carries a built-in object lock. Generic shapes close
    /// under conditional sendability (all arguments sendable), matching
    /// `isSendableType`'s conditional rule; instantiated `structure`
    /// instances answer from the registry (monomorphization propagates
    /// mutability and conditional sendability to the instance def).
    public func isLockedType(_ t: Type) -> Bool {
        switch t {
        case .structure(let defId), .`enum`(let defId), .opaque(let defId):
            return isLockedDef(defId)
        case .genericStruct(let templateDefId, let args), .genericEnum(let templateDefId, let args):
            return isLockedDef(templateDefId) && allSendable(args)
        default:
            return false
        }
    }

    /// Scalar-slot verdict (concurrency-design.md §对象锁语义): single-word
    /// POD -- the integer families, floats, Bool, raw pointers. A `mutable`
    /// field or global slot of one of these takes atomic load/store
    /// (sequential consistency); everything else (references, multi-word
    /// values) takes the short lock. Enums are conservatively multi-word.
    public func isAtomicScalarType(_ t: Type) -> Bool {
        switch t {
        case .int, .int8, .int16, .int32, .int64,
             .uint, .uint8, .uint16, .uint32, .uint64,
             .wrappingInt, .wrappingInt8, .wrappingInt16, .wrappingInt32, .wrappingInt64,
             .wrappingUInt, .wrappingUInt8, .wrappingUInt16, .wrappingUInt32, .wrappingUInt64,
             .float32, .float64, .bool,
             .pointer, .mutablePointer:
            return true
        default:
            return false
        }
    }

    public func getTypeArguments(_ defId: DefId) -> [Type]? {
        if let info = structInfoMap[defId.id] {
            return info.typeArguments
        }
        if let info = enumInfoMap[defId.id] {
            return info.typeArguments
        }
        return nil
    }

    /// 获取泛型实例化的模板名称
    ///
    /// 对于泛型类型实例化（如 `List_I`），返回原始模板名称（如 `List`）。
    ///
    /// - Parameter defId: 要查询的 DefId
    /// - Returns: 模板名称，如果不是泛型实例化或未找到则返回 nil
    public func getTemplateName(_ defId: DefId) -> String? {
        if let info = structInfoMap[defId.id] {
            return info.templateName
        }
        if let info = enumInfoMap[defId.id] {
            return info.templateName
        }
        return nil
    }

    public func lookupSignature(defId: DefId) -> FunctionSignature? {
        return signatureMap[defId.id]
    }

    // MARK: - Symbol Info

    public func addSymbolInfo(
        defId: DefId,
        type: Type,
        kind: SymbolKind,
        isMutable: Bool
    ) {
        symbolInfoMap[defId.id] = SymbolInfo(
            type: type,
            kind: kind,
            isMutable: isMutable
        )
    }

    public func getSymbolType(_ defId: DefId) -> Type? {
        return symbolInfoMap[defId.id]?.type
    }

    public func getSymbolKind(_ defId: DefId) -> SymbolKind? {
        return symbolInfoMap[defId.id]?.kind
    }

    public func isSymbolMutable(_ defId: DefId) -> Bool? {
        return symbolInfoMap[defId.id]?.isMutable
    }

    // MARK: - Import Records

    public func recordImport(
        importedDefId: DefId,
        originalDefId: DefId,
        importKind: ImportKind,
        fromModule: [String]
    ) {
        importRecords[importedDefId.id] = ImportRecord(
            originalDefId: originalDefId,
            importKind: importKind,
            fromModule: fromModule
        )
    }

    public func getOriginalDefId(_ defId: DefId) -> DefId? {
        return importRecords[defId.id]?.originalDefId
    }

    // MARK: - Unsafe Markers (docs/design/unsafe-design.md §B)

    /// Declarations carrying the `unsafe` marker, keyed by DefId. Absent =
    /// unmarked (safe).
    private var unsafeDefIds: Set<UInt64> = []
    /// `unsafe`-marked intrinsic names (intrinsic dispatch is by name).
    private var unsafeIntrinsicNames: Set<String> = []

    public func recordUnsafeDef(_ defId: DefId) {
        unsafeDefIds.insert(defId.id)
    }

    public func recordUnsafeIntrinsicName(_ name: String) {
        unsafeIntrinsicNames.insert(name)
    }

    public func isUnsafeIntrinsicName(_ name: String) -> Bool {
        unsafeIntrinsicNames.contains(name)
    }

    /// Does this declaration identity carry the `unsafe` marker? Absent =
    /// unmarked. A materialized alias follows the import-record original-def
    /// chain back to the source declaration before answering.
    public func defIsUnsafe(_ defId: DefId) -> Bool {
        var seen: Set<UInt64> = []
        var current = defId
        while true {
            if unsafeDefIds.contains(current.id) {
                return true
            }
            if !seen.insert(current.id).inserted {
                return false
            }
            guard let original = getOriginalDefId(current), original != current else {
                return false
            }
            current = original
        }
    }

    public func isImported(_ defId: DefId) -> Bool {
        return importRecords[defId.id] != nil
    }

    // MARK: - Generic Template Info

    /// Module path of the declaration currently being processed. Used to give
    /// same-named generic templates from different modules distinct identity.
    public var currentModulePath: [String] = []

    /// Source file currently being processed. Import edges are scoped to the
    /// file their `using` appears in, so matching one needs the file too --
    /// the same rule `ImportGraph.getImportKind` applies.
    public var currentSourceFile: String? = nil

    /// Package of the declaration currently being checked. `isDefHidden`
    /// compares a declaration's package against this one: `protected` is
    /// package-visible, `internal` nothing wider.
    public var currentPackageID: String = ""

    /// The import graph of the whole compilation.
    ///
    /// SHARED ambient, installed once by the driver when the merged graph is
    /// ready -- the same class of ambient as
    /// `SemanticErrorContext.currentCompilerContext`. It cannot hang off a
    /// single `DefIdMap` instance: several passes build their own
    /// `CompilerContext` (and so their own `DefIdMap`) and all of them have to
    /// answer "which `Box`?" with the same answer.
    ///
    /// Used for exactly that question. When the module being checked does not
    /// declare a name, the name means whatever that module IMPORTS -- not
    /// whichever module happened to register it last.
    ///
    /// (rustc_resolve builds one resolution per module from its imports; there
    /// is no global name table to fall back on.)
    public nonisolated(unsafe) static var sharedImportGraph: ImportGraph? = nil

    /// Per-instance override; falls back to `sharedImportGraph`.
    public var currentImportGraph: ImportGraph? {
        get { Self.sharedImportGraph }
        set { Self.sharedImportGraph = newValue }
    }

    /// The declaration `spelling` denotes in the module currently being checked,
    /// through its IMPORTS. `table` is the spelling-keyed index for one kind of
    /// template.
    ///
    /// Order matters and is the whole fix:
    ///   1. the module's own declaration (its qualified key),
    ///   2. a symbol import (`using m { Box }`, or `using m { Box as B }` -- in
    ///      which case `spelling` is the alias and the edge names the original),
    ///   3. a batch/module import (`using "m";`) bringing the
    ///      same spelling in from the imported module.
    ///
    /// The unqualified global index is NOT consulted here. It is last-wins
    /// across modules, so it cannot answer "which `Box`?" -- see
    /// `unimportedTemplateDefId`, which reads it only to name the module in the
    /// "Import it explicitly" diagnostic.
    private func importedTemplateDefId(_ spelling: String, table: [String: DefId]) -> DefId? {
        if let graph = currentImportGraph {
            // 2. The spelling is an import binding: `symbol` is how THIS module
            //    spells it, `originalSymbol` is what the target module calls it.
            if let (target, original) = graph.resolveAliasedSymbol(
                alias: spelling,
                inModule: currentModulePath,
                inSourceFile: currentSourceFile
            ), let defId = table[makeKey(modulePath: target, name: original, sourceFile: nil)] {
                return defId
            }
            // 3. A batch/module import does not create a symbol edge, so the
            //    spelling is the same in the imported module.
            for edge in graph.moduleImportCandidates(
                inModule: currentModulePath,
                inSourceFile: currentSourceFile
            ) {
                if let defId = table[makeKey(modulePath: edge.target, name: spelling, sourceFile: nil)] {
                    return defId
                }
            }
        }
        return nil
    }

    /// The declaration a spelling denotes when the module being checked imports
    /// nothing of that name.
    ///
    /// Only the "is declared somewhere, but not here" answer is wanted, purely so
    /// the caller can produce `... is defined in module 'M'. Import it explicitly`.
    /// This is NOT how a name is resolved to a declaration -- that is
    /// `importedTemplateDefId` above -- and it must never win over it.
    private func unimportedTemplateDefId(_ spelling: String, table: [String: DefId]) -> DefId? {
        // The unqualified key first (a real empty-path symbol of this
        // spelling), then the name index (`bareKey`). The two are separate key
        // spaces -- see `bareKey`.
        return table[spelling] ?? table[DefIdMap.bareKey(spelling)]
    }

    /// The key of the unqualified, last-wins NAME INDEX -- the entry kept only
    /// so "X is defined in module 'M'. Import it explicitly" can name a module
    /// for a spelling this module neither declares nor imports.
    ///
    /// It is NOT a resolution: it answers "whichever module registered the name
    /// last". It lives in its own key space (the `\u{1}` prefix cannot occur in
    /// a source identifier, the same trick `makeMethodKey` uses) because
    /// `makeKey(modulePath: [], name:)` is just `name` -- without the tag a
    /// name-index entry and a legitimate empty-module-path symbol of the same
    /// name share one slot and clobber each other.
    static func bareKey(_ name: String) -> String {
        "\u{1}bare." + name
    }

    public func registerGenericStructTemplate(name: String, defId: DefId, info: GenericStructTemplateInfo) {
        genericStructTemplates[makeKey(modulePath: currentModulePath, name: name, sourceFile: nil)] = defId
        if !currentModulePath.isEmpty {
            genericStructTemplates[DefIdMap.bareKey(name)] = defId
        }
        genericStructTemplateInfo[defId.id] = info
    }

    public func registerGenericEnumTemplate(name: String, defId: DefId, info: GenericEnumTemplateInfo) {
        genericEnumTemplates[makeKey(modulePath: currentModulePath, name: name, sourceFile: nil)] = defId
        if !currentModulePath.isEmpty {
            genericEnumTemplates[DefIdMap.bareKey(name)] = defId
        }
        genericEnumTemplateInfo[defId.id] = info
    }

    public func registerGenericAliasTemplate(name: String, defId: DefId, info: GenericAliasTemplateInfo) {
        genericAliasTemplates[makeKey(modulePath: currentModulePath, name: name, sourceFile: nil)] = defId
        if !currentModulePath.isEmpty {
            genericAliasTemplates[DefIdMap.bareKey(name)] = defId
        }
        genericAliasTemplateInfo[defId.id] = info
    }

    /// The generic type alias template a spelling resolves to in the module
    /// being checked, when it names one at all.
    public func lookupGenericAliasTemplateInfo(_ name: String) -> GenericAliasTemplateInfo? {
        let candidates = [
            makeKey(modulePath: currentModulePath, name: name, sourceFile: nil),
            name,
            DefIdMap.bareKey(name),
        ]
        for (index, key) in candidates.enumerated() {
            if let defId = genericAliasTemplates[key], let info = genericAliasTemplateInfo[defId.id] {
                // A hidden template is undeclared here (§3.3) outside its own
                // module's qualified key.
                if index == 0 || !isDefHidden(defId) {
                    return info
                }
            }
        }
        return nil
    }

    /// The generic type alias template with this DECLARATION.
    public func genericAliasTemplateInfo(for defId: DefId) -> GenericAliasTemplateInfo? {
        genericAliasTemplateInfo[defId.id]
    }

    public func registerGenericFunctionTemplate(name: String, defId: DefId, info: GenericFunctionTemplateInfo) {
        let indexKey = makeKey(modulePath: currentModulePath, name: name, sourceFile: nil)
        let existingDefId = genericFunctionTemplates[indexKey]
            ?? genericFunctionTemplates[name]
            ?? genericFunctionTemplates[DefIdMap.bareKey(name)]
        if let existingDefId, existingDefId != defId {
            let existingInfo = genericFunctionTemplateInfo[existingDefId.id]
            // Keep mapping to the already checked template when the new one is only a placeholder.
            if existingInfo?.checkedBody != nil, info.checkedBody == nil {
                genericFunctionTemplateInfo[defId.id] = info
                return
            }
        }
        genericFunctionTemplates[indexKey] = defId
        if !currentModulePath.isEmpty {
            genericFunctionTemplates[DefIdMap.bareKey(name)] = defId
        }
        genericFunctionTemplateInfo[defId.id] = info
    }

    /// Whether THIS module already declares a generic template with `name`.
    /// Same-named templates in other modules are distinct declarations.
    public func hasGenericStructTemplate(name: String, modulePath: [String]) -> Bool {
        genericStructTemplates[makeKey(modulePath: modulePath, name: name, sourceFile: nil)] != nil
    }

    /// Whether THIS module already declares a generic enum template with `name`.
    public func hasGenericEnumTemplate(name: String, modulePath: [String]) -> Bool {
        genericEnumTemplates[makeKey(modulePath: modulePath, name: name, sourceFile: nil)] != nil
    }

    public func lookupGenericStructTemplateDefId(_ name: String) -> DefId? {
        // 1. declared in the module being checked
        let qualified = makeKey(modulePath: currentModulePath, name: name, sourceFile: nil)
        if let defId = genericStructTemplates[qualified] { return defId }
        // 2./3. whatever this module imports under this spelling
        if let defId = importedTemplateDefId(name, table: genericStructTemplates),
           !isDefHidden(defId) { return defId }
        // 4. declared somewhere but not imported here -- only so the caller can
        //    name the module in "Import it explicitly". A hidden declaration is
        //    undeclared here (§3.3) and must not surface in that hint either.
        if let defId = unimportedTemplateDefId(name, table: genericStructTemplates),
           !isDefHidden(defId) { return defId }
        return nil
    }

    public func lookupGenericEnumTemplateDefId(_ name: String) -> DefId? {
        let qualified = makeKey(modulePath: currentModulePath, name: name, sourceFile: nil)
        if let defId = genericEnumTemplates[qualified] { return defId }
        if let defId = importedTemplateDefId(name, table: genericEnumTemplates),
           !isDefHidden(defId) { return defId }
        if let defId = unimportedTemplateDefId(name, table: genericEnumTemplates),
           !isDefHidden(defId) { return defId }
        return nil
    }

    /// The generic enum template named `name` declared in a SPECIFIC module.
    /// Used to reach a std lang item without letting a same-named user template
    /// shadow it.
    public func lookupGenericEnumTemplateDefId(modulePath: [String], name: String) -> DefId? {
        return genericEnumTemplates[makeKey(modulePath: modulePath, name: name, sourceFile: nil)]
    }

    /// The generic struct template named `name` declared in a SPECIFIC module.
    /// Same purpose as the enum variant: reach a std lang item by declaration
    /// without letting a same-named user template shadow it.
    public func lookupGenericStructTemplateDefId(modulePath: [String], name: String) -> DefId? {
        return genericStructTemplates[makeKey(modulePath: modulePath, name: name, sourceFile: nil)]
    }
    /// The generic struct template named `name` in THIS module, with NO bare-name
    /// fallback.
    ///
    /// The bare-name fallback is fine for RESOLUTION (a spelling that names
    /// something in the current module should find it) but not for IDENTITY: two
    /// modules' `Box` would land on whichever registered last, and their
    /// `given[T Any] Box[T]` extensions would share one owner.
    public func lookupGenericStructTemplateDefIdStrict(modulePath: [String], name: String) -> DefId? {
        if modulePath.isEmpty {
            // The unqualified key first (a real empty-path symbol), then the
            // name index (`bareKey`) -- before the split these were one slot.
            return genericStructTemplates[name] ?? genericStructTemplates[DefIdMap.bareKey(name)]
        }
        return genericStructTemplates[makeKey(modulePath: modulePath, name: name, sourceFile: nil)]
    }

    /// Same, for generic enum templates.
    public func lookupGenericEnumTemplateDefIdStrict(modulePath: [String], name: String) -> DefId? {
        if modulePath.isEmpty {
            return genericEnumTemplates[name] ?? genericEnumTemplates[DefIdMap.bareKey(name)]
        }
        return genericEnumTemplates[makeKey(modulePath: modulePath, name: name, sourceFile: nil)]
    }


    public func lookupGenericFunctionTemplateDefId(_ name: String) -> DefId? {
        // A hidden template is undeclared here (§3.3): neither key space may
        // answer with one.
        if let defId = genericFunctionTemplates[name], !isDefHidden(defId) { return defId }
        if let defId = genericFunctionTemplates[DefIdMap.bareKey(name)], !isDefHidden(defId) {
            return defId
        }
        return nil
    }

    public func getGenericStructTemplateInfo(_ defId: DefId) -> GenericStructTemplateInfo? {
        return genericStructTemplateInfo[defId.id]
    }

    public func getGenericEnumTemplateInfo(_ defId: DefId) -> GenericEnumTemplateInfo? {
        return genericEnumTemplateInfo[defId.id]
    }

    public func getGenericFunctionTemplateInfo(_ defId: DefId) -> GenericFunctionTemplateInfo? {
        return genericFunctionTemplateInfo[defId.id]
    }

    public func genericStructTemplatesSnapshot() -> [String: DefId] {
        return genericStructTemplates
    }

    public func genericEnumTemplatesSnapshot() -> [String: DefId] {
        return genericEnumTemplates
    }

    public func genericFunctionTemplatesSnapshot() -> [String: DefId] {
        return genericFunctionTemplates
    }
    
    // MARK: - 私有方法
    
    /// 生成查找键
    ///
    /// 将模块路径、名称和可选的源文件路径组合成一个唯一的字符串键。
    ///
    /// - Parameters:
    ///   - modulePath: 模块路径
    ///   - name: 定义名称
    ///   - sourceFile: 源文件路径（可选）
    /// - Returns: 生成的键字符串
    ///
    /// ## 键格式
    /// - 不带 sourceFile: "module1.module2.name"
    /// - 带 sourceFile: "module1.module2.name@filename.koral"
    /// The key a module-scoped symbol is stored under. Scope lookup uses it to
    /// prefer the binding declared in the module being checked over a same-named
    /// one from another module.
    public func symbolKey(modulePath: [String], name: String) -> String {
        makeKey(modulePath: modulePath, name: name, sourceFile: nil)
    }

    private func makeKey(modulePath: [String], name: String, sourceFile: String?) -> String {
        var parts = modulePath
        parts.append(name)
        if let file = sourceFile {
            parts.append("@\(file)")
        }
        return parts.joined(separator: ".")
    }

    /// Methods live in their own key space. A method is identified by
    /// (owner, name), not by (module, name): the method tables expect
    /// same-named methods on different owners to share one DefId, but a free
    /// function of that name is a different entity and must not share it.
    private func makeMethodKey(modulePath: [String], name: String, sourceFile: String?) -> String {
        var parts = ["\u{1}method"]
        parts.append(contentsOf: modulePath)
        parts.append(name)
        if let file = sourceFile {
            parts.append("@\(file)")
        }
        return parts.joined(separator: ".")
    }
}

// MARK: - CustomStringConvertible

extension DefIdMap: CustomStringConvertible {
    public var description: String {
        let defIds = allDefIds.map {
            let name = getQualifiedName($0) ?? "<unknown>"
            let kind = getKind($0)?.description ?? "unknown"
            return "  DefId(\(name), kind: \(kind), id: \($0.id))"
        }.joined(separator: "\n")
        return "DefIdMap(\(count) definitions):\n\(defIds)"
    }
}

