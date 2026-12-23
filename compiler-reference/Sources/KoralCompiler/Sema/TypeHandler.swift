import Foundation

private func cTypeIdentifierOrFallback(_ type: Type, fallback: String) -> String {
    return TypeHandlerRegistry.shared.cTypeIdentifier(for: type) ?? fallback
}

private func cIdentifierOrFallback(defId: DefId, fallback: String) -> String {
    return TypeHandlerRegistry.shared.currentContext?.getCIdentifier(defId) ?? fallback
}

private func usesTraitObjectRefStorage(_ type: Type, context: CompilerContext?) -> Bool {
    switch type {
    case .traitObject:
        return true
    case .reference(let inner),
         .mutableReference(let inner),
         .weakReference(let inner),
         .mutableWeakReference(let inner):
        return usesTraitObjectRefStorage(inner, context: context)
    case .opaque(let defId):
        if let mapped = context?.defIdMap.lookupType(defId: defId) {
            return usesTraitObjectRefStorage(mapped, context: context)
        }
        if case .type(.trait) = context?.getKind(defId) {
            return true
        }
        return false
    default:
        return false
    }
}

// MARK: - TypeHandler Protocol

/// 类型处理器协议 - 确保所有类型都有完整的处理逻辑
/// 
/// 这个协议定义了处理不同类型所需的所有方法，包括：
/// - 成员解析
/// - 可见性检查
/// - C 代码生成
/// - 拷贝和析构代码生成
///
/// 通过使用协议，我们可以确保每种类型都有完整的处理逻辑，
/// 避免遗漏特定类型的处理。
public protocol TypeHandler {
    /// 处理器支持的类型种类
    var supportedKinds: Set<TypeHandlerKind> { get }
    
    /// 检查此处理器是否可以处理给定类型
    func canHandle(_ type: Type) -> Bool
    
    /// 获取类型的成员列表
    /// - Parameter type: 要查询的类型
    /// - Returns: 成员列表，每个成员包含名称、类型和是否可变
    func getMembers(_ type: Type) -> [(name: String, type: Type, mutable: Bool, access: AccessModifier)]
    
    /// 获取类型的方法列表
    /// - Parameter type: 要查询的类型
    /// - Returns: 方法名称列表
    func getMethods(_ type: Type) -> [String]
    
    /// 检查类型是否需要拷贝函数
    /// - Parameter type: 要检查的类型
    /// - Returns: 是否需要拷贝函数
    func needsCopyFunction(_ type: Type) -> Bool
    
    /// 检查类型是否需要析构函数
    /// - Parameter type: 要检查的类型
    /// - Returns: 是否需要析构函数
    func needsDropFunction(_ type: Type) -> Bool
    
    /// 生成 C 类型名称
    /// - Parameter type: 要生成的类型
    /// - Returns: C 类型名称字符串
    func generateCTypeName(_ type: Type) -> String
    
    /// 生成拷贝代码
    /// - Parameters:
    ///   - type: 要拷贝的类型
    ///   - source: 源变量名
    ///   - dest: 目标变量名
    /// - Returns: 拷贝代码字符串
    func generateCopyCode(_ type: Type, source: String, dest: String) -> String
    
    /// 生成析构代码
    /// - Parameters:
    ///   - type: 要析构的类型
    ///   - value: 变量名
    /// - Returns: 析构代码字符串
    func generateDropCode(_ type: Type, value: String) -> String
    
    /// 获取类型的限定名（用于 C 代码生成）
    /// - Parameter type: 要查询的类型
    /// - Returns: 限定名字符串
    func getQualifiedName(_ type: Type) -> String
    
    /// 检查类型是否包含泛型参数
    /// - Parameter type: 要检查的类型
    /// - Returns: 是否包含泛型参数
    func containsGenericParameter(_ type: Type) -> Bool
}

// MARK: - TypeHandlerKind

/// 类型处理器支持的类型种类
public enum TypeHandlerKind: Hashable {
    case primitive      // 原始类型（Int, Bool, etc.）
    case structure      // 结构体类型
    case `enum`          // 枚举类型
    case function       // 函数类型
    case reference      // 引用类型
    case pointer        // 指针类型
    case weakReference  // 弱引用类型
    case genericParameter  // 泛型参数
    case genericStruct  // 泛型结构体
    case genericEnum   // 泛型枚举
    case module         // 模块类型
    case typeVariable   // 类型变量
    case opaque         // 不透明类型
    case fixedArray     // 定长数组（单字段包装 struct）
}

// MARK: - Default Implementation

extension TypeHandler {
    /// 默认实现：检查类型是否可以处理
    public func canHandle(_ type: Type) -> Bool {
        let kind = TypeHandlerKind.from(type)
        return supportedKinds.contains(kind)
    }
    
    /// 默认实现：大多数类型没有成员
    public func getMembers(_ type: Type) -> [(name: String, type: Type, mutable: Bool, access: AccessModifier)] {
        return []
    }
    
    /// 默认实现：大多数类型没有方法
    public func getMethods(_ type: Type) -> [String] {
        return []
    }
    
    /// 默认实现：原始类型不需要拷贝函数
    public func needsCopyFunction(_ type: Type) -> Bool {
        return false
    }
    
    /// 默认实现：原始类型不需要析构函数
    public func needsDropFunction(_ type: Type) -> Bool {
        return false
    }
    
    /// 默认实现：检查是否包含泛型参数
    public func containsGenericParameter(_ type: Type) -> Bool {
        guard let context = TypeHandlerRegistry.shared.currentContext else {
            return false
        }
        return context.containsGenericParameter(type)
    }
}

// MARK: - TypeHandlerKind Extension

extension TypeHandlerKind {
    /// 从 Type 获取对应的 TypeHandlerKind
    public static func from(_ type: Type) -> TypeHandlerKind {
        switch type {
        case .int, .int8, .int16, .int32, .int64,
             .uint, .uint8, .uint16, .uint32, .uint64,
             .wrappingInt, .wrappingInt8, .wrappingInt16, .wrappingInt32, .wrappingInt64,
             .wrappingUInt, .wrappingUInt8, .wrappingUInt16, .wrappingUInt32, .wrappingUInt64,
             .float32, .float64, .bool, .void, .never:
            return .primitive
        case .structure:
            return .structure
        case .`enum`:
            return .`enum`
        case .function:
            return .function
        case .reference:
            return .reference
        case .mutableReference:
            return .reference
        case .borrowedReference:
            return .reference
        case .mutableBorrowedReference:
            return .reference
        case .pointer:
            return .pointer
        case .mutablePointer:
            return .pointer
        case .weakReference:
            return .weakReference
        case .mutableWeakReference:
            return .weakReference
        case .genericParameter:
            return .genericParameter
        case .genericStruct:
            return .genericStruct
        case .genericEnum:
            return .genericEnum
        case .module:
            return .module
        case .typeVariable:
            return .typeVariable
        case .opaque:
            return .opaque
        case .traitObject:
            return .reference  // trait object 在 C 层面是 struct Ref，与 reference 相同
        case .fixedArray:
            return .fixedArray
        case .foreignFunction:
            return .function
        case .error:
            return .primitive
        }
    }
}

// MARK: - OpaqueHandler

/// 不透明类型处理器
///
/// 处理 foreign type 的类型映射（在 C 中为不透明结构体类型）。
public class OpaqueHandler: TypeHandler {
    public var supportedKinds: Set<TypeHandlerKind> {
        return [.opaque]
    }
    
    public init() {}
    
    public func canHandle(_ type: Type) -> Bool {
        if case .opaque = type {
            return true
        }
        return false
    }
    
    public func generateCTypeName(_ type: Type) -> String {
        guard case .opaque(let defId) = type else {
            return "void*"
        }
        guard let context = TypeHandlerRegistry.shared.currentContext else { return "void*" }
        // A written C name is the type's spelling in the C world; spelled
        // nowhere, the Koral name is it -- verbatim, never rewritten.
        return context.getCname(defId) ?? context.getName(defId) ?? "void*"
    }

    public func generateCopyCode(_ type: Type, source: String, dest: String) -> String {
        return "\(dest) = \(source);"
    }

    public func generateDropCode(_ type: Type, value: String) -> String {
        return ""
    }
    
    public func getQualifiedName(_ type: Type) -> String {
        guard case .opaque(let defId) = type else { return "" }
        return TypeHandlerRegistry.shared.currentContext?.getQualifiedName(defId) ?? ""
    }
}


// MARK: - StructHandler

/// 结构体类型处理器
/// 
/// 处理 struct 类型的所有操作，包括：
/// - 成员解析
/// - 可见性检查
/// - C 代码生成（类型声明、拷贝、析构）
public class StructHandler: TypeHandler {
    public var supportedKinds: Set<TypeHandlerKind> {
        return [.structure]
    }
    
    public init() {}
    
    public func canHandle(_ type: Type) -> Bool {
        if case .structure = type {
            return true
        }
        return false
    }
    
    public func getMembers(_ type: Type) -> [(name: String, type: Type, mutable: Bool, access: AccessModifier)] {
        guard case .structure(let defId) = type else {
            return []
        }
        return (TypeHandlerRegistry.shared.currentContext?.getStructMembers(defId) ?? []).map {
            (name: $0.name, type: $0.type, mutable: $0.mutable, access: $0.access)
        }
    }
    
    public func getMethods(_ type: Type) -> [String] {
        // 方法信息尚未注册到此处，返回空
        // 实际的方法查找应该通过 TypeChecker 进行
        return []
    }
    
    public func needsCopyFunction(_ type: Type) -> Bool {
        guard case .structure = type else {
            return false
        }
        // 结构体总是需要拷贝函数
        // 即使所有成员都是原始类型，我们也生成拷贝函数以保持一致性
        return true
    }
    
    public func needsDropFunction(_ type: Type) -> Bool {
        guard case .structure = type else {
            return false
        }
        // 结构体总是需要析构函数
        return true
    }
    
    public func generateCTypeName(_ type: Type) -> String {
        guard case .structure(let defId) = type else {
            return "void"
        }
        let qualifiedName = cTypeIdentifierOrFallback(type, fallback: "T_\(defId.id)")
        return "struct \(qualifiedName)"
    }
    
    public func generateCopyCode(_ type: Type, source: String, dest: String) -> String {
        guard case .structure(let defId) = type else {
            return ""
        }
        let qualifiedName = cTypeIdentifierOrFallback(type, fallback: "T_\(defId.id)")
        let baseName = qualifiedName.hasPrefix("struct ") ? String(qualifiedName.dropFirst("struct ".count)) : qualifiedName
        return "\(dest) = __koral_\(baseName)_copy(&\(source));"
    }
    
    public func generateDropCode(_ type: Type, value: String) -> String {
        guard case .structure(let defId) = type else {
            return ""
        }
        let qualifiedName = cTypeIdentifierOrFallback(type, fallback: "T_\(defId.id)")
        let baseName = qualifiedName.hasPrefix("struct ") ? String(qualifiedName.dropFirst("struct ".count)) : qualifiedName
        return "__koral_\(baseName)_drop(&(\(value)));"
    }
    
    public func getQualifiedName(_ type: Type) -> String {
        guard case .structure(let defId) = type else {
            return ""
        }
        return cTypeIdentifierOrFallback(type, fallback: "T_\(defId.id)")
    }
    
    public func containsGenericParameter(_ type: Type) -> Bool {
        guard case .structure(let defId) = type else {
            return false
        }
        guard let context = TypeHandlerRegistry.shared.currentContext else {
            return false
        }
        return (context.getStructMembers(defId) ?? []).contains { context.containsGenericParameter($0.type) }
    }
    
    // MARK: - Struct-Specific Methods
    
    /// 获取结构体的访问修饰符
    public func getAccessModifier(_ type: Type) -> AccessModifier? {
        guard case .structure(let defId) = type else {
            return nil
        }
        return TypeHandlerRegistry.shared.currentContext?.getAccess(defId)
    }
    
    /// 获取结构体的模块路径
    public func getModulePath(_ type: Type) -> [String]? {
        guard case .structure(let defId) = type else {
            return nil
        }
        return TypeHandlerRegistry.shared.currentContext?.getModulePath(defId)
    }
    
    /// 获取结构体的源文件
    public func getSourceFile(_ type: Type) -> String? {
        guard case .structure(let defId) = type else {
            return nil
        }
        return TypeHandlerRegistry.shared.currentContext?.getSourceFile(defId)
    }
    
    /// 检查结构体是否是泛型实例化
    public func isGenericInstantiation(_ type: Type) -> Bool {
        guard case .structure(let defId) = type else {
            return false
        }
        return TypeHandlerRegistry.shared.currentContext?.isGenericInstantiation(defId) ?? false
    }
    
    /// 获取泛型类型参数
    public func getTypeArguments(_ type: Type) -> [Type]? {
        guard case .structure(let defId) = type else {
            return nil
        }
        return TypeHandlerRegistry.shared.currentContext?.getTypeArguments(defId)
    }
}


// MARK: - EnumHandler

/// 枚举类型处理器
/// 
/// 处理 enum 类型的所有操作，包括：
/// - Case 解析
/// - 可见性检查
/// - C 代码生成（类型声明、拷贝、析构）
/// 
/// 注意：Enum 类型的拷贝逻辑需要特别处理，因为需要根据 tag 来决定
/// 拷贝哪个 case 的数据。
public class EnumHandler: TypeHandler {
    public var supportedKinds: Set<TypeHandlerKind> {
        return [.`enum`]
    }
    
    public init() {}
    
    public func canHandle(_ type: Type) -> Bool {
        if case .`enum` = type {
            return true
        }
        return false
    }
    
    public func getMembers(_ type: Type) -> [(name: String, type: Type, mutable: Bool, access: AccessModifier)] {
        // Enum 没有传统意义上的成员，它有 cases
        // 返回空数组，使用 getCases 方法获取 cases
        return []
    }
    
    public func getMethods(_ type: Type) -> [String] {
        return []
    }
    
    public func needsCopyFunction(_ type: Type) -> Bool {
        guard case .`enum` = type else {
            return false
        }
        // Enum 总是需要拷贝函数
        return true
    }
    
    public func needsDropFunction(_ type: Type) -> Bool {
        guard case .`enum` = type else {
            return false
        }
        // Enum 总是需要析构函数
        return true
    }
    
    public func generateCTypeName(_ type: Type) -> String {
        guard case .`enum`(let defId) = type else {
            return "void"
        }
        let qualifiedName = cIdentifierOrFallback(defId: defId, fallback: "U_\(defId.id)")
        return "struct \(qualifiedName)"
    }
    
    public func generateCopyCode(_ type: Type, source: String, dest: String) -> String {
        guard case .`enum`(let defId) = type else {
            return ""
        }
        let qualifiedName = cIdentifierOrFallback(defId: defId, fallback: "U_\(defId.id)")
        let baseName = qualifiedName.hasPrefix("struct ") ? String(qualifiedName.dropFirst("struct ".count)) : qualifiedName
        return "\(dest) = __koral_\(baseName)_copy(&\(source));"
    }
    
    public func generateDropCode(_ type: Type, value: String) -> String {
        guard case .`enum`(let defId) = type else {
            return ""
        }
        let qualifiedName = cIdentifierOrFallback(defId: defId, fallback: "U_\(defId.id)")
        let baseName = qualifiedName.hasPrefix("struct ") ? String(qualifiedName.dropFirst("struct ".count)) : qualifiedName
        return "__koral_\(baseName)_drop(&(\(value)));"
    }
    
    public func getQualifiedName(_ type: Type) -> String {
        guard case .`enum`(let defId) = type else {
            return ""
        }
        return cIdentifierOrFallback(defId: defId, fallback: "U_\(defId.id)")
    }
    
    public func containsGenericParameter(_ type: Type) -> Bool {
        guard case .`enum`(let defId) = type else {
            return false
        }
        guard let context = TypeHandlerRegistry.shared.currentContext else {
            return false
        }
        return (context.getEnumCases(defId) ?? []).contains { c in
            c.parameters.contains { context.containsGenericParameter($0.type) }
        }
    }
    
    // MARK: - Enum-Specific Methods
    
    /// 获取 Enum 的所有 cases
    public func getCases(_ type: Type) -> [EnumCase]? {
        guard case .`enum`(let defId) = type else {
            return nil
        }
        return TypeHandlerRegistry.shared.currentContext?.getEnumCases(defId)
    }
    
    /// 获取指定 case 的信息
    public func getCase(_ type: Type, name: String) -> EnumCase? {
        guard case .`enum`(let defId) = type else {
            return nil
        }
        return TypeHandlerRegistry.shared.currentContext?.getEnumCases(defId)?.first { $0.name == name }
    }
    
    /// 获取 case 的索引（用于 tag）
    public func getCaseIndex(_ type: Type, name: String) -> Int? {
        guard case .`enum`(let defId) = type else {
            return nil
        }
        return TypeHandlerRegistry.shared.currentContext?.getEnumCases(defId)?.firstIndex { $0.name == name }
    }
    
    /// 获取 Enum 的访问修饰符
    public func getAccessModifier(_ type: Type) -> AccessModifier? {
        guard case .`enum`(let defId) = type else {
            return nil
        }
        return TypeHandlerRegistry.shared.currentContext?.getAccess(defId)
    }
    
    /// 获取 Enum 的模块路径
    public func getModulePath(_ type: Type) -> [String]? {
        guard case .`enum`(let defId) = type else {
            return nil
        }
        return TypeHandlerRegistry.shared.currentContext?.getModulePath(defId)
    }
    
    /// 获取 Enum 的源文件
    public func getSourceFile(_ type: Type) -> String? {
        guard case .`enum`(let defId) = type else {
            return nil
        }
        return TypeHandlerRegistry.shared.currentContext?.getSourceFile(defId)
    }
    
    /// 检查 Enum 是否是泛型实例化
    public func isGenericInstantiation(_ type: Type) -> Bool {
        guard case .`enum`(let defId) = type else {
            return false
        }
        return TypeHandlerRegistry.shared.currentContext?.isGenericInstantiation(defId) ?? false
    }
    
    /// 获取泛型类型参数
    public func getTypeArguments(_ type: Type) -> [Type]? {
        guard case .`enum`(let defId) = type else {
            return nil
        }
        return TypeHandlerRegistry.shared.currentContext?.getTypeArguments(defId)
    }
    
    /// 生成 Enum 构造器代码
    /// 
    /// 这个方法生成创建 Enum 实例的代码，包括设置 tag 和初始化对应 case 的数据
    public func generateConstructorCode(
        _ type: Type,
        caseName: String,
        resultVar: String,
        argAssignments: [(fieldName: String, argCode: String)]
    ) -> String {
        guard case .`enum`(let defId) = type else {
            return ""
        }
        let typeName = cIdentifierOrFallback(defId: defId, fallback: "U_\(defId.id)")
        guard let tagIndex = getCaseIndex(type, name: caseName) else {
            return ""
        }
        
        var code = ""
        code += "struct \(typeName) \(resultVar);\n"
        code += "\(resultVar).tag = \(tagIndex);\n"
        
        let escapedCaseName = caseName.replacingOccurrences(of: "-", with: "_")
        for (fieldName, argCode) in argAssignments {
            code += "\(resultVar).data.\(escapedCaseName).\(fieldName) = \(argCode);\n"
        }
        
        return code
    }
}


// MARK: - GenericHandler

/// 泛型类型处理器
/// 
/// 处理泛型类型（genericStruct、genericEnum、genericParameter）的所有操作。
/// 
/// 泛型类型在单态化之前是未实例化的模板，需要特殊处理：
/// - genericStruct/genericEnum: 带有类型参数的泛型类型引用
/// - genericParameter: 泛型参数（如 T, U）
public class GenericHandler: TypeHandler {
    public var supportedKinds: Set<TypeHandlerKind> {
        return [.genericStruct, .genericEnum, .genericParameter]
    }
    
    public init() {}
    
    public func canHandle(_ type: Type) -> Bool {
        switch type {
        case .genericStruct, .genericEnum, .genericParameter:
            return true
        default:
            return false
        }
    }
    
    public func getMembers(_ type: Type) -> [(name: String, type: Type, mutable: Bool, access: AccessModifier)] {
        // 泛型类型在实例化之前没有具体的成员
        return []
    }
    
    public func getMethods(_ type: Type) -> [String] {
        return []
    }
    
    public func needsCopyFunction(_ type: Type) -> Bool {
        // 泛型类型在实例化后才需要拷贝函数
        // 这里返回 true，因为实例化后的类型通常需要拷贝
        switch type {
        case .genericStruct, .genericEnum:
            return true
        case .genericParameter:
            // 泛型参数本身不需要拷贝函数，它会被替换为具体类型
            return false
        default:
            return false
        }
    }
    
    public func needsDropFunction(_ type: Type) -> Bool {
        switch type {
        case .genericStruct, .genericEnum:
            return true
        case .genericParameter:
            return false
        default:
            return false
        }
    }
    
    public func generateCTypeName(_ type: Type) -> String {
        switch type {
        case .genericStruct(let tplDefId, let args):
            if let context = TypeHandlerRegistry.shared.currentContext {
                return "struct " + SemaUtils.makeLayoutName(
                    baseName: Type.spelling(tplDefId), args: args, context: context, templateDefId: tplDefId)
            }
            let argsStr = args.map { $0.stableKey }.joined(separator: "_")
            let suffix = tplDefId.isValid ? "_d\(tplDefId.id)" : ""
            return "struct \(Type.spelling(tplDefId))_\(argsStr)\(suffix)"
        case .genericEnum(let tplDefId, let args):
            let argsStr: String
            if let context = TypeHandlerRegistry.shared.currentContext {
                return "struct " + SemaUtils.makeLayoutName(
                    baseName: Type.spelling(tplDefId), args: args, context: context, templateDefId: tplDefId)
            } else {
                let argsStr = args.map { $0.stableKey }.joined(separator: "_")
                let suffix = tplDefId.isValid ? "_d\(tplDefId.id)" : ""
                return "struct \(Type.spelling(tplDefId))_\(argsStr)\(suffix)"
            }
        case .genericParameter(let name):
            // 泛型参数不应该出现在代码生成阶段
            return "/* generic parameter \(name) */"
        default:
            return "void"
        }
    }
    
    public func generateCopyCode(_ type: Type, source: String, dest: String) -> String {
        switch type {
        case .genericStruct(let tplDefId, let args):
            let qualifiedName: String
            if let context = TypeHandlerRegistry.shared.currentContext {
                qualifiedName = SemaUtils.makeLayoutName(
                    baseName: Type.spelling(tplDefId), args: args, context: context, templateDefId: tplDefId)
            } else {
                let argsStr = args.map { $0.stableKey }.joined(separator: "_")
                let suffix = tplDefId.isValid ? "_d\(tplDefId.id)" : ""
                qualifiedName = "\(Type.spelling(tplDefId))_\(argsStr)\(suffix)"
            }
            return "\(dest) = __koral_\(qualifiedName)_copy(&\(source));"
        case .genericEnum(let tplDefId, let args):
            let qualifiedName: String
            if let context = TypeHandlerRegistry.shared.currentContext {
                qualifiedName = SemaUtils.makeLayoutName(
                    baseName: Type.spelling(tplDefId), args: args, context: context, templateDefId: tplDefId)
            } else {
                let argsStr = args.map { $0.stableKey }.joined(separator: "_")
                let suffix = tplDefId.isValid ? "_d\(tplDefId.id)" : ""
                qualifiedName = "\(Type.spelling(tplDefId))_\(argsStr)\(suffix)"
            }
            return "\(dest) = __koral_\(qualifiedName)_copy(&\(source));"
        case .genericParameter:
            // 泛型参数不应该出现在代码生成阶段
            return "/* cannot copy generic parameter */"
        default:
            return ""
        }
    }
    
    public func generateDropCode(_ type: Type, value: String) -> String {
        switch type {
        case .genericStruct(let tplDefId, let args):
            let qualifiedName: String
            if let context = TypeHandlerRegistry.shared.currentContext {
                qualifiedName = SemaUtils.makeLayoutName(
                    baseName: Type.spelling(tplDefId), args: args, context: context, templateDefId: tplDefId)
            } else {
                let argsStr = args.map { $0.stableKey }.joined(separator: "_")
                let suffix = tplDefId.isValid ? "_d\(tplDefId.id)" : ""
                qualifiedName = "\(Type.spelling(tplDefId))_\(argsStr)\(suffix)"
            }
            return "__koral_\(qualifiedName)_drop(&(\(value)));"
        case .genericEnum(let tplDefId, let args):
            let qualifiedName: String
            if let context = TypeHandlerRegistry.shared.currentContext {
                qualifiedName = SemaUtils.makeLayoutName(
                    baseName: Type.spelling(tplDefId), args: args, context: context, templateDefId: tplDefId)
            } else {
                let argsStr = args.map { $0.stableKey }.joined(separator: "_")
                let suffix = tplDefId.isValid ? "_d\(tplDefId.id)" : ""
                qualifiedName = "\(Type.spelling(tplDefId))_\(argsStr)\(suffix)"
            }
            return "__koral_\(qualifiedName)_drop(&(\(value)));"
        case .genericParameter:
            return "/* cannot drop generic parameter */"
        default:
            return ""
        }
    }
    
    public func getQualifiedName(_ type: Type) -> String {
        switch type {
        case .genericStruct(let tplDefId, let args):
            let argsStr: String
            if let context = TypeHandlerRegistry.shared.currentContext {
                argsStr = args.map { context.getLayoutKey($0) }.joined(separator: "_")
            } else {
                argsStr = args.map { $0.stableKey }.joined(separator: "_")
            }
            return "\(Type.spelling(tplDefId))_\(argsStr)"
        case .genericEnum(let tplDefId, let args):
            let argsStr: String
            if let context = TypeHandlerRegistry.shared.currentContext {
                argsStr = args.map { context.getLayoutKey($0) }.joined(separator: "_")
            } else {
                argsStr = args.map { $0.stableKey }.joined(separator: "_")
            }
            return "\(Type.spelling(tplDefId))_\(argsStr)"
        case .genericParameter(let name):
            return name
        default:
            return ""
        }
    }
    
    public func containsGenericParameter(_ type: Type) -> Bool {
        switch type {
        case .genericParameter:
            return true
        case .genericStruct(_, let args), .genericEnum(_, let args):
            guard let context = TypeHandlerRegistry.shared.currentContext else {
                return false
            }
            return args.contains { context.containsGenericParameter($0) }
        default:
            return false
        }
    }
    
    // MARK: - Generic-Specific Methods
    
    /// 获取泛型模板名称
    public func getTemplateName(_ type: Type) -> String? {
        switch type {
        case .genericStruct(let tplDefId, _), .genericEnum(let tplDefId, _):
            return Type.spelling(tplDefId)
        case .genericParameter(let name):
            return name
        default:
            return nil
        }
    }
    
    /// 获取类型参数列表
    public func getTypeArguments(_ type: Type) -> [Type]? {
        switch type {
        case .genericStruct(_, let args), .genericEnum(_, let args):
            return args
        default:
            return nil
        }
    }
    
    /// 检查是否是泛型结构体
    public func isGenericStruct(_ type: Type) -> Bool {
        if case .genericStruct = type {
            return true
        }
        return false
    }
    
    /// 检查是否是泛型枚举
    public func isGenericEnum(_ type: Type) -> Bool {
        if case .genericEnum = type {
            return true
        }
        return false
    }
    
    /// 检查是否是泛型参数
    public func isGenericParameter(_ type: Type) -> Bool {
        if case .genericParameter = type {
            return true
        }
        return false
    }
    
    /// 获取泛型参数名称
    public func getGenericParameterName(_ type: Type) -> String? {
        if case .genericParameter(let name) = type {
            return name
        }
        return nil
    }
}


// MARK: - PrimitiveHandler

/// 原始类型处理器
/// 
/// 处理所有原始类型（Int, Bool, Float, Void, Never 等）
public class PrimitiveHandler: TypeHandler {
    public var supportedKinds: Set<TypeHandlerKind> {
        return [.primitive]
    }
    
    public init() {}
    
    public func canHandle(_ type: Type) -> Bool {
        switch type {
        case .int, .int8, .int16, .int32, .int64,
             .uint, .uint8, .uint16, .uint32, .uint64,
             .wrappingInt, .wrappingInt8, .wrappingInt16, .wrappingInt32, .wrappingInt64,
             .wrappingUInt, .wrappingUInt8, .wrappingUInt16, .wrappingUInt32, .wrappingUInt64,
             .float32, .float64, .bool, .void, .never:
            return true
        default:
            return false
        }
    }
    
    public func needsCopyFunction(_ type: Type) -> Bool {
        return false
    }
    
    public func needsDropFunction(_ type: Type) -> Bool {
        return false
    }
    
    public func generateCTypeName(_ type: Type) -> String {
        switch type {
        case .int: return "intptr_t"
        case .int8: return "int8_t"
        case .int16: return "int16_t"
        case .int32: return "int32_t"
        case .int64: return "int64_t"
        case .uint: return "uintptr_t"
        case .uint8: return "uint8_t"
        case .uint16: return "uint16_t"
        case .uint32: return "uint32_t"
        case .uint64: return "uint64_t"
        // The wrapping family shares its plain counterpart's ABI: wrapping is
        // a compile-time policy, not a runtime representation.
        case .wrappingInt: return "intptr_t"
        case .wrappingInt8: return "int8_t"
        case .wrappingInt16: return "int16_t"
        case .wrappingInt32: return "int32_t"
        case .wrappingInt64: return "int64_t"
        case .wrappingUInt: return "uintptr_t"
        case .wrappingUInt8: return "uint8_t"
        case .wrappingUInt16: return "uint16_t"
        case .wrappingUInt32: return "uint32_t"
        case .wrappingUInt64: return "uint64_t"
        case .float32: return "float"
        case .float64: return "double"
        case .bool: return "int"
        case .void: return "void"
        case .never: return "void"
        default: return "void"
        }
    }
    
    public func generateCopyCode(_ type: Type, source: String, dest: String) -> String {
        // 原始类型直接赋值
        return "\(dest) = \(source);"
    }
    
    public func generateDropCode(_ type: Type, value: String) -> String {
        // 原始类型不需要析构
        return ""
    }
    
    public func getQualifiedName(_ type: Type) -> String {
        return type.description
    }
    
    public func containsGenericParameter(_ type: Type) -> Bool {
        return false
    }
}

// MARK: - ReferenceHandler

/// 引用类型处理器
/// 
/// 处理引用类型（reference）的所有操作
public class ReferenceHandler: TypeHandler {
    public var supportedKinds: Set<TypeHandlerKind> {
        return [.reference]
    }
    
    public init() {}
    
    public func canHandle(_ type: Type) -> Bool {
        if case .reference = type {
            return true
        }
        if case .mutableReference = type {
            return true
        }
        if case .borrowedReference = type {
            return true
        }
        if case .mutableBorrowedReference = type {
            return true
        }
        // trait object 在 C 层面是 struct __koral_TraitRef，与 reference 同构（ptr + vtable），
        // 所有权语义一致（retain/release ptr）。不接住它就会掉进 PrimitiveHandler，
        // 拷贝不 retain、析构不 release —— 引用计数直接失衡。
        if case .traitObject = type {
            return true
        }
        return false
    }
    
    public func needsCopyFunction(_ type: Type) -> Bool {
        // 借用是非拥有的瘦指针，不参与引用计数。
        if isBorrowedReferenceType(type) { return false }
        // 引用类型需要增加引用计数
        return true
    }

    public func needsDropFunction(_ type: Type) -> Bool {
        if isBorrowedReferenceType(type) { return false }
        // 引用类型需要减少引用计数
        return true
    }

    /// 借用（`ref *T` / `ref mutable *T`）是**非拥有的瘦指针**：
    /// 只承载「目标值的地址」，不带 control 字、不 retain、不 release，
    /// 寿命由借用点的栈作用域保证（借用不可存储、不可返回、不可捕获）。
    public func isBorrowedReferenceType(_ type: Type) -> Bool {
        switch type {
        case .borrowedReference, .mutableBorrowedReference: return true
        default: return false
        }
    }

    public func generateCTypeName(_ type: Type) -> String {
        if isBorrowedReferenceType(type) {
            // 瘦借用：就是指向目标值的裸指针。
            let inner: Type
            switch type {
            case .borrowedReference(let resolvedInner), .mutableBorrowedReference(let resolvedInner):
                inner = resolvedInner
            default:
                return "void*"
            }
            let elementCType = TypeHandlerRegistry.shared.generateCTypeName(inner)
            return "\(elementCType)*"
        }
        let context = TypeHandlerRegistry.shared.currentContext
        if case .traitObject = type {
            return "struct __koral_TraitRef"
        }
        if case .reference(let inner) = type, usesTraitObjectRefStorage(inner, context: context) {
            return "struct __koral_TraitRef"
        }
        if case .mutableReference(let inner) = type, usesTraitObjectRefStorage(inner, context: context) {
            return "struct __koral_TraitRef"
        }
        return "struct __koral_Ref"
    }
    
    public func generateCopyCode(_ type: Type, source: String, dest: String) -> String {
        if isBorrowedReferenceType(type) {
            // 瘦借用：拷贝就是复制裸指针，不 retain。
            return "\(dest) = \(source);"
        }
        return """
        \(dest) = \(source);
        __koral_retain_value((\(dest)).ptr);
        """
    }

    public func generateDropCode(_ type: Type, value: String) -> String {
        if isBorrowedReferenceType(type) {
            // 瘦借用：不 release。
            return ""
        }
        // 头里不存析构函数，dtor 必须在释放调用点就绪。
        // 普通引用：dtor 是内层类型的原地 drop glue。
        // trait object：dtor 是动态的，从句柄自带的 vtable 取。
        if case .traitObject = type {
            return "__koral_release_value((\(value)).ptr, ((const struct __koral_VTableHeader*)(\(value)).vtable)->destroy);"
        }
        if case .reference(let inner) = type, usesTraitObjectRefStorage(inner, context: TypeHandlerRegistry.shared.currentContext) {
            return "__koral_release_value((\(value)).ptr, ((const struct __koral_VTableHeader*)(\(value)).vtable)->destroy);"
        }
        if case .mutableReference(let inner) = type, usesTraitObjectRefStorage(inner, context: TypeHandlerRegistry.shared.currentContext) {
            return "__koral_release_value((\(value)).ptr, ((const struct __koral_VTableHeader*)(\(value)).vtable)->destroy);"
        }
        let dtor: String
        switch type {
        case .reference(let inner), .mutableReference(let inner):
            dtor = TypeHandlerRegistry.shared.dropFunctionPointer(for: inner)
        default:
            dtor = "NULL"
        }
        return "__koral_release_value((\(value)).ptr, \(dtor));"
    }
    
    public func getQualifiedName(_ type: Type) -> String {
        switch type {
        case .reference(let inner):
            return "*\(inner.description)"
        case .mutableReference(let inner):
            return "*mutable \(inner.description)"
        case .borrowedReference(let inner):
            return "ref *\(inner.description)"
        case .mutableBorrowedReference(let inner):
            return "ref mutable *\(inner.description)"
        default:
            return ""
        }
    }
    
    public func containsGenericParameter(_ type: Type) -> Bool {
        let inner: Type
        switch type {
        case .reference(let resolvedInner), .mutableReference(let resolvedInner):
            inner = resolvedInner
        case .borrowedReference(let resolvedInner), .mutableBorrowedReference(let resolvedInner):
            inner = resolvedInner
        default:
            return false
        }
        guard let context = TypeHandlerRegistry.shared.currentContext else {
            return false
        }
        return context.containsGenericParameter(inner)
    }
    
    // MARK: - Reference-Specific Methods
    
    /// 获取引用的内部类型
    public func getInnerType(_ type: Type) -> Type? {
        switch type {
        case .reference(let inner), .mutableReference(let inner),
             .borrowedReference(let inner), .mutableBorrowedReference(let inner):
            return inner
        default:
            return nil
        }
    }
}

// MARK: - FunctionHandler

/// 函数类型处理器
/// 
/// 处理函数类型的所有操作
public class FunctionHandler: TypeHandler {
    public var supportedKinds: Set<TypeHandlerKind> {
        return [.function]
    }
    
    public init() {}
    
    public func canHandle(_ type: Type) -> Bool {
        if case .function = type {
            return true
        }
        return false
    }
    
    public func needsCopyFunction(_ type: Type) -> Bool {
        // 函数类型（闭包）可能需要拷贝环境
        return true
    }
    
    public func needsDropFunction(_ type: Type) -> Bool {
        // 函数类型（闭包）可能需要释放环境
        return true
    }
    
    public func generateCTypeName(_ type: Type) -> String {
        return "struct __koral_Closure"
    }
    
    public func generateCopyCode(_ type: Type, source: String, dest: String) -> String {
        // 闭包的拷贝需要特殊处理
        return "\(dest) = \(source);"
    }
    
    public func generateDropCode(_ type: Type, value: String) -> String {
        // 闭包的析构需要特殊处理
        return ""
    }
    
    public func getQualifiedName(_ type: Type) -> String {
        guard case .function(let params, let returns, _) = type else {
            return ""
        }
        let paramTypes = params.map { $0.type.description }.joined(separator: ", ")
        return "(\(paramTypes)) -> \(returns)"
    }
    
    public func containsGenericParameter(_ type: Type) -> Bool {
        guard case .function(let params, let returns, _) = type else {
            return false
        }
        guard let context = TypeHandlerRegistry.shared.currentContext else {
            return false
        }
        return context.containsGenericParameter(returns) || params.contains { context.containsGenericParameter($0.type) }
    }
    
    // MARK: - Function-Specific Methods
    
    /// 获取函数参数列表
    public func getParameters(_ type: Type) -> [Parameter]? {
        guard case .function(let params, _, _) = type else {
            return nil
        }
        return params
    }
    
    /// 获取函数返回类型
    public func getReturnType(_ type: Type) -> Type? {
        guard case .function(_, let returns, _) = type else {
            return nil
        }
        return returns
    }
}

// MARK: - WeakReferenceHandler

/// 弱引用类型处理器
///
/// 处理弱引用类型（weakReference）的所有操作
public class WeakReferenceHandler: TypeHandler {
    public var supportedKinds: Set<TypeHandlerKind> {
        return [.weakReference]
    }
    
    public init() {}
    
    public func canHandle(_ type: Type) -> Bool {
        if case .weakReference = type {
            return true
        }
        if case .mutableWeakReference = type {
            return true
        }
        return false
    }
    
    public func needsCopyFunction(_ type: Type) -> Bool {
        // 弱引用需要增加弱引用计数
        return true
    }
    
    public func needsDropFunction(_ type: Type) -> Bool {
        // 弱引用需要减少弱引用计数
        return true
    }
    
    public func generateCTypeName(_ type: Type) -> String {
        let context = TypeHandlerRegistry.shared.currentContext
        if case .weakReference(let inner) = type, usesTraitObjectRefStorage(inner, context: context) {
            return "struct __koral_TraitWeakRef"
        }
        if case .mutableWeakReference(let inner) = type, usesTraitObjectRefStorage(inner, context: context) {
            return "struct __koral_TraitWeakRef"
        }
        return "struct __koral_WeakRef"
    }
    
    public func generateCopyCode(_ type: Type, source: String, dest: String) -> String {
        return """
        \(dest) = \(source);
        __koral_weak_retain((\(dest)).control);
        """
    }
    
    public func generateDropCode(_ type: Type, value: String) -> String {
        return "__koral_weak_release((\(value)).control);"
    }
    
    public func getQualifiedName(_ type: Type) -> String {
        switch type {
        case .weakReference(let inner):
            return "weakref \(inner.description)"
        case .mutableWeakReference(let inner):
            return "weakref mutable \(inner.description)"
        default:
            return ""
        }
    }
    
    public func containsGenericParameter(_ type: Type) -> Bool {
        let inner: Type
        switch type {
        case .weakReference(let resolvedInner), .mutableWeakReference(let resolvedInner):
            inner = resolvedInner
        default:
            return false
        }
        guard let context = TypeHandlerRegistry.shared.currentContext else {
            return false
        }
        return context.containsGenericParameter(inner)
    }
    
    // MARK: - WeakReference-Specific Methods
    
    /// 获取弱引用的内部类型
    public func getInnerType(_ type: Type) -> Type? {
        switch type {
        case .weakReference(let inner), .mutableWeakReference(let inner):
            return inner
        default:
            return nil
        }
    }
}

// MARK: - PointerHandler

/// 指针类型处理器
public class PointerHandler: TypeHandler {
    public var supportedKinds: Set<TypeHandlerKind> {
        return [.pointer]
    }
    
    public init() {}
    
    public func canHandle(_ type: Type) -> Bool {
        if case .pointer = type {
            return true
        }
        if case .mutablePointer = type {
            return true
        }
        return false
    }
    
    public func needsCopyFunction(_ type: Type) -> Bool {
        return false
    }
    
    public func needsDropFunction(_ type: Type) -> Bool {
        return false
    }
    
    public func generateCTypeName(_ type: Type) -> String {
        let element: Type
        switch type {
        case .pointer(let resolvedElement), .mutablePointer(let resolvedElement):
            element = resolvedElement
        default:
            return "void*"
        }
        // 递归获取元素类型的 C 类型名
        let elementCType = TypeHandlerRegistry.shared.generateCTypeName(element)
        return "\(elementCType)*"
    }
    
    public func generateCopyCode(_ type: Type, source: String, dest: String) -> String {
        return "\(dest) = \(source);"
    }
    
    public func generateDropCode(_ type: Type, value: String) -> String {
        return ""
    }
    
    public func getQualifiedName(_ type: Type) -> String {
        switch type {
        case .pointer(let element):
            return "ptr \(element.description)"
        case .mutablePointer(let element):
            return "ptr mutable \(element.description)"
        default:
            return ""
        }
    }
    
    public func containsGenericParameter(_ type: Type) -> Bool {
        let element: Type
        switch type {
        case .pointer(let resolvedElement), .mutablePointer(let resolvedElement):
            element = resolvedElement
        default:
            return false
        }
        guard let context = TypeHandlerRegistry.shared.currentContext else {
            return false
        }
        return context.containsGenericParameter(element)
    }
    
    // MARK: - Pointer-Specific Methods
    
    /// 获取指针的元素类型
    public func getElementType(_ type: Type) -> Type? {
        switch type {
        case .pointer(let element), .mutablePointer(let element):
            return element
        default:
            return nil
        }
    }
}

// MARK: - TypeHandlerRegistry

/// 类型处理器注册表
/// 
/// 管理所有类型处理器，提供统一的类型处理接口。
/// 使用单例模式确保全局只有一个注册表实例。
public final class TypeHandlerRegistry: @unchecked Sendable {
    /// 共享实例
    public static let shared = TypeHandlerRegistry()
    
    /// 已注册的处理器列表
    private var handlers: [TypeHandler] = []

    /// 当前编译上下文（用于类型元数据查询）
    private var context: CompilerContext?

    /// 可选的 C 类型名解析器（用于 CodeGen 注入冲突安全命名）
    private var cTypeNameResolver: ((Type) -> String?)?

    /// 定长数组的包装 struct typedef：形状 → 名字。名字由注册表统一发
    /// （指针命名等递归路径都经过这里），typedef 文本由 CodeGen splice。
    /// 顺序即注册顺序：内层形状先注册，生成的 typedef 天然有序。
    private var fixedArrayTypedefs: [(name: String, size: Int64, element: Type)] = []
    private var fixedArrayNameByKey: [String: String] = [:]

    /// 定长数组形状的 typedef 名（首次出现时登记形状）。
    public func fixedArrayTypeName(size: Int64, element: Type) -> String {
        let key = "[\(size)]" + generateCTypeName(element)
        if let existing = fixedArrayNameByKey[key] {
            return existing
        }
        let name = "__koral_arr_\(moduleIdentityHash("array-typedef\u{0}\(key)"))"
        fixedArrayNameByKey[key] = name
        fixedArrayTypedefs.append((name: name, size: size, element: element))
        return name
    }

    /// 所有已命名的定长数组形状（CodeGen 生成 typedef 用）。
    public var usedFixedArrayTypedefs: [(name: String, size: Int64, element: Type)] {
        return fixedArrayTypedefs
    }

    /// foreign 函数指针的 typedef：形状 → 名字。C 侧是
    /// `typedef R (*name)(params);`。
    private var foreignFunctionTypedefs: [(name: String, params: [Parameter], returns: Type)] = []
    private var foreignFunctionNameByKey: [String: String] = [:]

    public func foreignFunctionTypeName(params: [Parameter], returns: Type) -> String {
        let key = "Fn(" + params.map { generateCTypeName($0.type) }.joined(separator: ",") + ")->" + generateCTypeName(returns)
        if let existing = foreignFunctionNameByKey[key] {
            return existing
        }
        let name = "__koral_fnptr_\(moduleIdentityHash("function-pointer-typedef\u{0}\(key)"))"
        foreignFunctionNameByKey[key] = name
        foreignFunctionTypedefs.append((name: name, params: params, returns: returns))
        return name
    }

    public var usedForeignFunctionTypedefs: [(name: String, params: [Parameter], returns: Type)] {
        return foreignFunctionTypedefs
    }

    /// 可选的 drop glue 函数指针解析器（CodeGen 注入）。
    /// 头里不存析构函数之后，`__koral_release_value` 的 dtor 参数要按内层类型
    /// 单态化出函数名 —— 只有 CodeGen 有完整的 DefId → C 名映射，所以从那边注入。
    private var dropFunctionPointerResolver: ((Type) -> String)?
    
    /// 默认处理器（用于未知类型）
    private let defaultHandler: TypeHandler
    
    private init() {
        // 创建默认处理器
        defaultHandler = PrimitiveHandler()
        
        // 注册所有内置处理器
        registerBuiltinHandlers()
    }
    
    /// 注册内置处理器
    private func registerBuiltinHandlers() {
        handlers.append(PrimitiveHandler())
        handlers.append(StructHandler())
        handlers.append(EnumHandler())
        handlers.append(GenericHandler())
        handlers.append(ReferenceHandler())
        handlers.append(WeakReferenceHandler())
        handlers.append(FunctionHandler())
        handlers.append(PointerHandler())
        handlers.append(OpaqueHandler())
    }
    
    /// 注册自定义处理器
    public func register(_ handler: TypeHandler) {
        handlers.insert(handler, at: 0)  // 自定义处理器优先
    }

    /// 设置 C 类型名解析器
    ///
    /// 用于 CodeGen 注入冲突安全的 struct/enum 命名规则。
    public func setCTypeNameResolver(_ resolver: ((Type) -> String?)?) {
        cTypeNameResolver = resolver
    }

    /// 设置 drop glue 函数指针解析器
    public func setDropFunctionPointerResolver(_ resolver: ((Type) -> String)?) {
        dropFunctionPointerResolver = resolver
    }

    /// 「原地销毁一个 `type` 类型 C 值」的 `__koral_Dtor` 表达式。
    /// 没有 drop glue 的类型返回 `NULL`。
    public func dropFunctionPointer(for type: Type) -> String {
        if let resolver = dropFunctionPointerResolver {
            return resolver(type)
        }
        return "NULL"
    }

    /// 设置当前编译上下文
    public func setContext(_ context: CompilerContext?) {
        self.context = context
    }

    /// 获取当前编译上下文
    public var currentContext: CompilerContext? {
        return context
    }

    /// 获取用于函数命名的 C 类型标识符（不包含 `struct ` 前缀）
    public func cTypeIdentifier(for type: Type) -> String? {
        guard let override = cTypeNameResolver?(type) else { return nil }
        if override.hasPrefix("struct ") {
            return String(override.dropFirst("struct ".count))
        }
        return override
    }
    
    /// 获取类型对应的处理器
    public func handler(for type: Type) -> TypeHandler {
        for handler in handlers {
            if handler.canHandle(type) {
                return handler
            }
        }
        return defaultHandler
    }
    
    /// 获取指定种类的处理器
    public func handler(for kind: TypeHandlerKind) -> TypeHandler? {
        for handler in handlers {
            if handler.supportedKinds.contains(kind) {
                return handler
            }
        }
        return nil
    }
    
    // MARK: - Convenience Methods
    
    /// 生成类型的 C 类型名
    public func generateCTypeName(_ type: Type) -> String {
        if let override = cTypeNameResolver?(type) {
            return override
        }
        if case .fixedArray(let size, let element) = type {
            return fixedArrayTypeName(size: size, element: element)
        }
        if case .foreignFunction(let params, let returns) = type {
            return foreignFunctionTypeName(params: params, returns: returns)
        }
        return handler(for: type).generateCTypeName(type)
    }

    /// 生成已解析类型的 C 类型名（用于 CodeGen）
    public func generateConcreteCTypeName(_ type: Type) -> String {
        switch type {
        case .genericParameter(let name):
            fatalError("Generic parameter \(name) should be resolved before CodeGen")
        case .module:
            fatalError("Module type should not appear in CodeGen")
        case .typeVariable(let tv):
            fatalError("Type variable \(tv) should be resolved before CodeGen")
        case .traitObject:
            fatalError("traitObject should always be wrapped in reference")
        default:
            return generateCTypeName(type)
        }
    }
    
    /// 生成拷贝代码
    public func generateCopyCode(_ type: Type, source: String, dest: String) -> String {
        if case .fixedArray = type {
            // The wrapper struct assigns like any C aggregate.
            return "\(dest) = \(source);\n"
        }
        return handler(for: type).generateCopyCode(type, source: source, dest: dest)
    }

    /// 生成析构代码
    public func generateDropCode(_ type: Type, value: String) -> String {
        if case .fixedArray = type {
            return ""
        }
        return handler(for: type).generateDropCode(type, value: value)
    }
    
    /// 检查类型是否需要拷贝函数
    public func needsCopyFunction(_ type: Type) -> Bool {
        return handler(for: type).needsCopyFunction(type)
    }
    
    /// 检查类型是否需要析构函数
    public func needsDropFunction(_ type: Type) -> Bool {
        return handler(for: type).needsDropFunction(type)
    }
    
    /// 获取类型的限定名
    public func getQualifiedName(_ type: Type) -> String {
        return handler(for: type).getQualifiedName(type)
    }
    
    /// 获取类型的成员
    public func getMembers(_ type: Type) -> [(name: String, type: Type, mutable: Bool, access: AccessModifier)] {
        return handler(for: type).getMembers(type)
    }
    
    /// 检查类型是否包含泛型参数
    public func containsGenericParameter(_ type: Type) -> Bool {
        return handler(for: type).containsGenericParameter(type)
    }
}

// MARK: - Type Extension for Handler Access

extension Type {
    /// 获取此类型的处理器
    public var handler: TypeHandler {
        return TypeHandlerRegistry.shared.handler(for: self)
    }
    
    /// 获取此类型的 C 类型名
    public var cTypeName: String {
        return TypeHandlerRegistry.shared.generateCTypeName(self)
    }
    
    /// 检查此类型是否需要拷贝函数
    public var needsCopy: Bool {
        return TypeHandlerRegistry.shared.needsCopyFunction(self)
    }
    
    /// 检查此类型是否需要析构函数
    public var needsDrop: Bool {
        return TypeHandlerRegistry.shared.needsDropFunction(self)
    }
}
