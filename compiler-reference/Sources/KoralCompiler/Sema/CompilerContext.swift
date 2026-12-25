import Foundation

/// CompilerContext - Unified query/update context for DefId and type info.
///
/// Provides immutable query APIs and explicit update APIs to avoid reliance
/// on global mutable state and to support parallel compilation.
public final class CompilerContext: @unchecked Sendable {
    public private(set) var defIdMap: DefIdMap
    private var testRootDefIds: Set<DefId> = []

    public init(defIdMap: DefIdMap = DefIdMap()) {
        self.defIdMap = defIdMap
    }

    public func markTestRoot(_ defId: DefId) {
        testRootDefIds.insert(defId)
    }

    public func isTestRoot(_ defId: DefId) -> Bool {
        testRootDefIds.contains(defId)
    }

    // MARK: - DefIdMap Queries

    public func getName(_ defId: DefId) -> String? {
        defIdMap.getName(defId)
    }

    public func getModulePath(_ defId: DefId) -> [String]? {
        defIdMap.getModulePath(defId)
    }

    public func getSourceFile(_ defId: DefId) -> String? {
        defIdMap.getSourceFile(defId)
    }

    public func getKind(_ defId: DefId) -> DefKind? {
        defIdMap.getKind(defId)
    }

    public func getAccess(_ defId: DefId) -> AccessModifier? {
        defIdMap.getAccess(defId)
    }

    public func getPackageID(_ defId: DefId) -> String? {
        defIdMap.getPackageID(defId)
    }

    public func getSpan(_ defId: DefId) -> SourceSpan? {
        defIdMap.getSpan(defId)
    }

    public func getQualifiedName(_ defId: DefId) -> String? {
        defIdMap.getQualifiedName(defId)
    }

    public func getCIdentifier(_ defId: DefId) -> String? {
        defIdMap.getCIdentifier(defId)
    }

    public func getSymbolType(_ defId: DefId) -> Type? {
        defIdMap.getSymbolType(defId)
    }

    public func getSymbolKind(_ defId: DefId) -> SymbolKind? {
        defIdMap.getSymbolKind(defId)
    }

    public func isSymbolMutable(_ defId: DefId) -> Bool {
        defIdMap.isSymbolMutable(defId) ?? false
    }

    public func setCompileTimeLiteral(_ defId: DefId, _ literal: CompileTimeLiteral) {
        defIdMap.setCompileTimeLiteral(defId, literal)
    }

    public func getCompileTimeLiteral(_ defId: DefId) -> CompileTimeLiteral? {
        defIdMap.getCompileTimeLiteral(defId)
    }

    // MARK: - Unsafe Markers (docs/design/unsafe-design.md §B)

    /// `unsafe` 标记登记：声明处登记，调用 / 访问点按 DefId 判。缺席 = 无标记。
    /// Storage lives on the DefIdMap so the collection pass's recordings reach
    /// every later consumer of the same map.
    public func recordUnsafeDef(_ defId: DefId) {
        defIdMap.recordUnsafeDef(defId)
    }

    /// intrinsic 名字的 `unsafe` 标记登记（派发按名）。
    public func recordUnsafeIntrinsicName(_ name: String) {
        defIdMap.recordUnsafeIntrinsicName(name)
    }

    public func isUnsafeIntrinsicName(_ name: String) -> Bool {
        defIdMap.isUnsafeIntrinsicName(name)
    }

    /// 这个声明身份带 `unsafe` 标记吗？缺席 = 无标记。物化别名沿
    /// import-record 原始 DefId 链回溯到源声明再判。
    public func defIsUnsafe(_ defId: DefId) -> Bool {
        defIdMap.defIsUnsafe(defId)
    }

    public func lookupDefId(
        modulePath: [String],
        name: String,
        sourceFile: String?
    ) -> DefId? {
        defIdMap.lookup(modulePath: modulePath, name: name, sourceFile: sourceFile)
    }

    public func lookupSymbol(
        name: String,
        sourceFile: String?,
        scope: UnifiedScope
    ) -> DefId? {
        scope.lookup(name, sourceFile: sourceFile)
    }

    public func allocateDefId(
        modulePath: [String],
        name: String,
        kind: DefKind,
        sourceFile: String,
        access: AccessModifier = .internal,
        packageID: String = "",
        span: SourceSpan = .unknown,
        isMethod: Bool = false
    ) -> DefId {
        defIdMap.allocate(
            modulePath: modulePath,
            name: name,
            kind: kind,
            sourceFile: sourceFile,
            access: access,
            packageID: packageID,
            span: span,
            isMethod: isMethod
        )
    }

    public func createSymbol(
        name: String,
        modulePath: [String],
        sourceFile: String,
        type: Type,
        kind: SymbolKind,
        access: AccessModifier = .internal,
        span: SourceSpan = .unknown,
        packageID: String = "",
        isMutable: Bool = false,
        preferredDefId: DefId? = nil,
        isMethod: Bool = false
    ) -> Symbol {
        let defKind: DefKind
        switch kind {
        case .function:
            defKind = .function
        case .variable:
            defKind = .variable
        case .type:
            if case .opaque = type {
                defKind = .type(.opaque)
            } else {
                defKind = .type(.structure)
            }
        case .module:
            defKind = .module
        }

        let defId: DefId
        if let preferredDefId, preferredDefId.isValid {
            defId = preferredDefId
        } else if access == .private {
            defId = defIdMap.lookupExact(
                modulePath: modulePath,
                name: name,
                sourceFile: sourceFile,
                isMethod: isMethod
            ) ?? defIdMap.allocate(
                modulePath: modulePath,
                name: name,
                kind: defKind,
                sourceFile: sourceFile,
                access: access,
                packageID: packageID,
                span: span,
                isMethod: isMethod
            )
        } else {
            defId = defIdMap.lookup(
                modulePath: modulePath,
                name: name,
                sourceFile: nil,
                isMethod: isMethod
            ) ?? defIdMap.allocate(
                modulePath: modulePath,
                name: name,
                kind: defKind,
                sourceFile: sourceFile,
                access: access,
                packageID: packageID,
                span: span,
                isMethod: isMethod
            )
        }

        defIdMap.addSymbolInfo(
            defId: defId,
            type: type,
            kind: kind,
            isMutable: isMutable
        )

        return Symbol(defId: defId, type: type, kind: kind)
    }

    // MARK: - Typed Definition Queries

    public func getStructMembers(_ defId: DefId) -> [(name: String, type: Type, mutable: Bool, access: AccessModifier, named: Bool, defaultValue: ExpressionNode?)]? {
        defIdMap.getStructMembers(defId)
    }

    public func getEnumCases(_ defId: DefId) -> [EnumCase]? {
        defIdMap.getEnumCases(defId)
    }

    public func getEnumNonExhaustive(_ defId: DefId) -> Bool {
        defIdMap.getEnumNonExhaustive(defId)
    }

    public func getForeignStructFields(_ defId: DefId) -> [(name: String, type: Type)]? {
        defIdMap.getForeignStructFields(defId)
    }

    public func isForeignStruct(_ defId: DefId) -> Bool {
        defIdMap.isForeignStruct(defId)
    }


    public func setCname(_ defId: DefId, _ cname: String) {
        defIdMap.setCname(defId, cname)
    }

    public func getCname(_ defId: DefId) -> String? {
        defIdMap.getCname(defId)
    }

    /// Set the C name from a written C-name slot — the declaration's name in
    /// the C world was spelled by the user, not derived from the Koral name.
    public func setDeclaredCname(_ defId: DefId, _ cname: String) {
        defIdMap.setDeclaredCname(defId, cname)
    }

    public func hasDeclaredCname(_ defId: DefId) -> Bool {
        defIdMap.hasDeclaredCname(defId)
    }

    public func isGenericInstantiation(_ defId: DefId) -> Bool? {
        defIdMap.isGenericInstantiation(defId)
    }

    public func isTypeMutable(_ defId: DefId) -> Bool {
        defIdMap.isStructMutable(defId)
    }

    public func setTypeSendability(_ defId: DefId, _ sendability: TypeSendability) {
        defIdMap.setTypeSendability(defId, sendability)
    }

    public func typeSendability(_ defId: DefId) -> TypeSendability {
        defIdMap.typeSendability(defId)
    }

    public func isSendableType(_ t: Type) -> Bool {
        defIdMap.isSendableType(t)
    }

    /// `trait sendable` (concurrency-design.md): the trait's objects are always
    /// sendable and every impl type must itself be sendable (safe / unsafe
    /// forms both count).
    public func isSendableTrait(_ traitDefId: DefId) -> Bool {
        defIdMap.typeSendability(traitDefId) != .unmarked
    }

    /// safe `sendable mutable` nominal types carry a built-in object lock
    /// (concurrency-design.md). The address-of ban, the MIR Lock/Unlock
    /// emission, and the codegen layout must all answer from this one rule.
    public func isLockedType(_ t: Type) -> Bool {
        defIdMap.isLockedType(t)
    }

    /// Scalar-slot verdict (concurrency-design.md §对象锁语义): `mutable`
    /// scalar slots take atomic load/store, everything else the short lock.
    public func isAtomicScalarType(_ t: Type) -> Bool {
        defIdMap.isAtomicScalarType(t)
    }

    public func isLockedDef(_ defId: DefId) -> Bool {
        defIdMap.isLockedDef(defId)
    }

    public func setForeignGlobal(_ defId: DefId) {
        defIdMap.setForeignGlobal(defId)
    }

    public func isForeignGlobal(_ defId: DefId) -> Bool {
        defIdMap.isForeignGlobal(defId)
    }

    public func allSendableTypes(_ types: [Type]) -> Bool {
        for t in types {
            if !defIdMap.isSendableType(t) {
                return false
            }
        }
        return true
    }

    public func isGenericStructTemplateMutable(_ defId: DefId) -> Bool {
        defIdMap.getGenericStructTemplateInfo(defId)?.isMutable ?? false
    }

    public func setExplicitDrop(_ defId: DefId) {
        defIdMap.setExplicitDrop(defId)
    }

    public func hasExplicitDrop(_ defId: DefId) -> Bool {
        if defIdMap.hasExplicitDrop(defId) {
            return true
        }
        // The instance's own link to its template. `getTemplateName` is
        // display/mangling only; deriving the DECLARATION from it is how two
        // same-named templates from different modules got conflated.
        let templateDefId = templateDeclaration(of: defId)
        return templateDefId != defId && defIdMap.hasExplicitDrop(templateDefId)
    }

    public enum NominalLayoutKind {
        case value
        case managed
    }

    public func nominalLayoutKind(for type: Type) -> NominalLayoutKind {
        return requiresManagedNominalLayout(for: type) ? .managed : .value
    }

    private func requiresManagedNominalLayout(for type: Type) -> Bool {
        switch type {
        case .int, .int8, .int16, .int32, .int64,
             .uint, .uint8, .uint16, .uint32, .uint64,
             .wrappingInt, .wrappingInt8, .wrappingInt16, .wrappingInt32, .wrappingInt64,
             .wrappingUInt, .wrappingUInt8, .wrappingUInt16, .wrappingUInt32, .wrappingUInt64,
             .float32, .float64, .bool, .void, .never,
             .function, .reference, .mutableReference, .borrowedReference,
             .mutableBorrowedReference, .pointer, .mutablePointer,
             .weakReference, .mutableWeakReference, .genericParameter,
             .module, .typeVariable, .traitObject, .fixedArray, .foreignFunction:
            return false

        case .structure(let defId), .`enum`(let defId), .opaque(let defId):
            return requiresManagedNominalLayout(for: defId)

        case .genericStruct(let tplDefId, let args):
            // The type carries the template's DECLARATION; the spelling is not read.
            if tplDefId.isValid,
               (isGenericStructTemplateMutable(tplDefId) || defIdMap.hasExplicitDrop(tplDefId)) {
                return true
            }
            let layoutName = SemaUtils.makeLayoutName(baseName: Type.spelling(tplDefId), args: args, context: self, templateDefId: tplDefId)
            if let defId = defIdMap.lookup(modulePath: [], name: layoutName) {
                return requiresManagedNominalLayout(for: defId)
            }
            return false

        case .genericEnum(let tplDefId, let args):
            if tplDefId.isValid, defIdMap.hasExplicitDrop(tplDefId) {
                return true
            }
            let layoutName = SemaUtils.makeLayoutName(baseName: Type.spelling(tplDefId), args: args, context: self, templateDefId: tplDefId)
            if let defId = defIdMap.lookup(modulePath: [], name: layoutName) {
                return requiresManagedNominalLayout(for: defId)
            }
            return false
        case .error:
            return false
        }
    }

    private func requiresManagedNominalLayout(for defId: DefId) -> Bool {
        if isTypeMutable(defId) || hasExplicitDrop(defId) {
            return true
        }

        var path: Set<DefId> = [defId]
        return containsNominalValueCycle(current: defId, target: defId, path: &path)
    }

    private func containsNominalValueCycle(current: DefId, target: DefId, path: inout Set<DefId>) -> Bool {
        for dependency in directNominalValueDependencies(of: current) {
            if dependency == target {
                return true
            }
            if path.contains(dependency) {
                continue
            }
            path.insert(dependency)
            if containsNominalValueCycle(current: dependency, target: target, path: &path) {
                return true
            }
            path.remove(dependency)
        }
        return false
    }

    private func directNominalValueDependencies(of defId: DefId) -> [DefId] {
        if isTypeMutable(defId) || hasExplicitDrop(defId) {
            return []
        }

        if let members = getStructMembers(defId) {
            var result: [DefId] = []
            for member in members {
                result.append(contentsOf: directNominalValueDependencies(in: member.type))
            }
            return result
        }

        if let cases = getEnumCases(defId) {
            var result: [DefId] = []
            for enumCase in cases {
                for param in enumCase.parameters {
                    result.append(contentsOf: directNominalValueDependencies(in: param.type))
                }
            }
            return result
        }

        return []
    }

    private func directNominalValueDependencies(in type: Type) -> [DefId] {
        switch type {
        case .int, .int8, .int16, .int32, .int64,
             .uint, .uint8, .uint16, .uint32, .uint64,
             .wrappingInt, .wrappingInt8, .wrappingInt16, .wrappingInt32, .wrappingInt64,
             .wrappingUInt, .wrappingUInt8, .wrappingUInt16, .wrappingUInt32, .wrappingUInt64,
             .float32, .float64, .bool, .void, .never,
             .function, .reference, .mutableReference, .borrowedReference,
             .mutableBorrowedReference, .pointer, .mutablePointer,
             .weakReference, .mutableWeakReference, .genericParameter,
             .module, .typeVariable, .traitObject:
            return []
        case .structure(let defId), .`enum`(let defId), .opaque(let defId):
            return (isTypeMutable(defId) || hasExplicitDrop(defId)) ? [] : [defId]
        case .fixedArray(_, let element):
            // An array member needs its element's full layout, the way a
            // struct member does (a `*T` field needs only a forward decl).
            return directNominalValueDependencies(in: element)
        case .genericStruct(let tplDefId, let args):
            // The type carries the template's DECLARATION; the spelling is not read.
            if tplDefId.isValid,
               (isGenericStructTemplateMutable(tplDefId) || defIdMap.hasExplicitDrop(tplDefId)) {
                return []
            }
            let layoutName = SemaUtils.makeLayoutName(baseName: Type.spelling(tplDefId), args: args, context: self, templateDefId: tplDefId)
            if let defId = defIdMap.lookup(modulePath: [], name: layoutName) {
                return (isTypeMutable(defId) || hasExplicitDrop(defId)) ? [] : [defId]
            }
            return []
        case .genericEnum(let tplDefId, let args):
            if tplDefId.isValid, defIdMap.hasExplicitDrop(tplDefId) {
                return []
            }
            let layoutName = SemaUtils.makeLayoutName(baseName: Type.spelling(tplDefId), args: args, context: self, templateDefId: tplDefId)
            if let defId = defIdMap.lookup(modulePath: [], name: layoutName) {
                return (isTypeMutable(defId) || hasExplicitDrop(defId)) ? [] : [defId]
            }
            return []
        case .error:
            return []
        case .foreignFunction(_, let returns):
            return directNominalValueDependencies(in: returns)
        }
    }

    public func getTypeArguments(_ defId: DefId) -> [Type]? {
        defIdMap.getTypeArguments(defId)
    }

    public func getTemplateName(_ defId: DefId) -> String? {
        return defIdMap.getTemplateName(defId)
    }

    /// Identity of the generic template a monomorphized nominal came from.
    /// Prefer this over `getTemplateName` whenever the question is "is this
    /// the same declaration?" -- a name cannot answer that.
    public func getTemplateDefId(_ defId: DefId) -> DefId? {
        return defIdMap.getTemplateDefId(defId)
    }

    // MARK: - Unified Updates

    public func setDefIdMap(_ map: DefIdMap) {
        defIdMap = map
    }

    public func updateStructInfo(
        defId: DefId,
        members: [(name: String, type: Type, mutable: Bool, access: AccessModifier, named: Bool, defaultValue: ExpressionNode?)],
        isGenericInstantiation: Bool,
        typeArguments: [Type]?,
        templateName: String? = nil,
        templateDefId: DefId? = nil,
        isMutable: Bool = false
    ) {
        let resolvedTemplateName = templateName ?? defIdMap.getTemplateName(defId)
        // The template's DECLARATION, carried in from the call site. There is no
        // name fallback here: deriving it from `templateName` is how `mod_a`'s
        // `Box` instance came to be linked to `mod_b`'s template. rustc stores
        // the `AdtDef` on the instance; it never re-derives it from a path.
        let resolvedTemplateDefId = templateDefId ?? defIdMap.getTemplateDefId(defId)
        let inheritedTemplateMutability: Bool
        if let resolvedTemplateDefId {
            inheritedTemplateMutability = isGenericStructTemplateMutable(resolvedTemplateDefId)
        } else {
            inheritedTemplateMutability = false
        }
        let resolvedIsMutable = isMutable || defIdMap.isStructMutable(defId) || inheritedTemplateMutability
        defIdMap.addStructInfo(
            defId: defId,
            members: members,
            isGenericInstantiation: isGenericInstantiation,
            typeArguments: typeArguments,
            templateName: resolvedTemplateName,
            templateDefId: resolvedTemplateDefId,
            isMutable: resolvedIsMutable
        )
    }

    public func updateEnumInfo(
        defId: DefId,
        cases: [EnumCase],
        isNonExhaustive: Bool = false,
        isGenericInstantiation: Bool,
        typeArguments: [Type]?,
        templateName: String? = nil,
        templateDefId: DefId? = nil
    ) {
        let resolvedTemplateName = templateName ?? defIdMap.getTemplateName(defId)
        // See `updateStructInfo`: the declaration is carried in, never re-derived.
        let resolvedTemplateDefId = templateDefId ?? defIdMap.getTemplateDefId(defId)
        defIdMap.addEnumInfo(
            defId: defId,
            cases: cases,
            isNonExhaustive: isNonExhaustive,
            isGenericInstantiation: isGenericInstantiation,
            typeArguments: typeArguments,
            templateName: resolvedTemplateName,
            templateDefId: resolvedTemplateDefId
        )
    }

    public func updateForeignStructFields(defId: DefId, fields: [(name: String, type: Type)]) {
        defIdMap.setForeignStructFields(defId, fields)
    }

    // MARK: - Std nominal lang items

    /// Std nominal types the compiler gives built-in behaviour to: collection
    /// literals, subscripting, `..`, destructuring, string matching.
    ///
    /// Each is resolved ONCE from its spelling in module `Std`. Every later
    /// question compares the DECLARATION identity, so a user type with the same
    /// spelling is a different type and never inherits the built-in behaviour.
    /// This is the same lang-item pattern as `stdDropTraitDefId` /
    /// `stdOptionEnumDefId`.
    /// The template's DECLARATION for a nominal DefId: an instance points at its
    /// template, a template at itself.
    ///
    /// Never derived from a spelling -- rustc's `Ty::Adt` holds `&AdtDef`, and an
    /// instance's `AdtDef` is its ADT.
    public func templateDeclaration(of defId: DefId) -> DefId {
        if let template = defIdMap.getTemplateDefId(defId), template.isValid {
            return template
        }
        return defId
    }

    // Std's `String` / `Rune` are LANG ITEMS: reached by an explicit
    // (module, name) that is unique by construction, the way rustc resolves
    // `str` through `rustc_hir::LangItem::Str` rather than through a path.
    public var stdStringDefId: DefId? { defIdMap.lookup(modulePath: ["Std"], name: "String") }
    public var stdRuneDefId: DefId? { defIdMap.lookup(modulePath: ["Std"], name: "Rune") }
    /// std's `Drop` is a LANG ITEM the same way: reached by the unique
    /// `(module, name)` pair, so a user trait also spelled `Drop` cannot alias
    /// it. Every question of the form "is this the protocol the compiler
    /// implements drop glue for?" compares against this declaration, never
    /// against the spelling (rustc: `rustc_hir::LangItem::Drop`).
    public var stdDropTraitDefId: DefId? { defIdMap.lookup(modulePath: ["Std"], name: "Drop") }

    /// Any std trait, by the unique `(Std, name)` pair -- the same lang-item
    /// pattern as `stdDropTraitDefId`. The operator and comparison traits
    /// (`Eq`, `Ord`, `Add`, ...) are reached through this and never through a
    /// bare name lookup: a user trait also spelled `Eq` is a different trait
    /// and must not be mistaken for the one the compiler specialises on.
    public func stdTraitDefId(_ name: String) -> DefId? {
        defIdMap.lookup(modulePath: ["Std"], name: name)
    }
    public var stdPairTemplateDefId: DefId? {
        defIdMap.lookupGenericStructTemplateDefId(modulePath: ["Std"], name: "Pair")
    }
    public var stdListTemplateDefId: DefId? {
        defIdMap.lookupGenericStructTemplateDefId(modulePath: ["Std"], name: "List")
    }
    public var stdDequeTemplateDefId: DefId? {
        defIdMap.lookupGenericStructTemplateDefId(modulePath: ["Std"], name: "Deque")
    }
    public var stdDictTemplateDefId: DefId? {
        defIdMap.lookupGenericStructTemplateDefId(modulePath: ["Std"], name: "Dict")
    }
    public var stdSetTemplateDefId: DefId? {
        defIdMap.lookupGenericStructTemplateDefId(modulePath: ["Std"], name: "Set")
    }
    public var stdFrozenListTemplateDefId: DefId? {
        defIdMap.lookupGenericStructTemplateDefId(modulePath: ["Std"], name: "FrozenList")
    }
    public var stdFrozenDictTemplateDefId: DefId? {
        defIdMap.lookupGenericStructTemplateDefId(modulePath: ["Std"], name: "FrozenDict")
    }
    /// Slice windows (slice-design): std's `Slice` / `MutSlice` templates.
    public var stdSliceTemplateDefId: DefId? {
        defIdMap.lookupGenericStructTemplateDefId(modulePath: ["Std"], name: "Slice")
    }
    public var stdMutSliceTemplateDefId: DefId? {
        defIdMap.lookupGenericStructTemplateDefId(modulePath: ["Std"], name: "MutSlice")
    }
    /// `Range` is a generic ENUM in std, so it lives in the enum-template table.
    public var stdRangeTemplateDefId: DefId? {
        defIdMap.lookupGenericEnumTemplateDefId(modulePath: ["Std"], name: "Range")
    }
    public var stdWeakTemplateDefId: DefId? {
        defIdMap.lookupGenericStructTemplateDefId(modulePath: ["Std"], name: "Weak")
    }

    /// Whether `defId` names `stdDefId`, or is a monomorphized instantiation of
    /// it. Declaration identity only -- the spelling is never consulted.
    public func isStdNominal(_ defId: DefId, _ stdDefId: DefId?) -> Bool {
        guard let stdDefId else { return false }
        return defId == stdDefId || defIdMap.getTemplateDefId(defId) == stdDefId
    }

    /// Same, for a type that may be wrapped in references/pointers.
    public func isStdNominalType(_ type: Type, _ stdDefId: DefId?) -> Bool {
        switch unwrapAll(type) {
        case .structure(let defId):
            return isStdNominal(defId, stdDefId)
        case .`enum`(let defId):
            return isStdNominal(defId, stdDefId)
        case .genericStruct(let templateDefId, _):
            return isStdNominal(templateDefId, stdDefId)
        case .genericEnum(let templateDefId, _):
            return isStdNominal(templateDefId, stdDefId)
        default:
            return false
        }
    }

    private func unwrapAll(_ type: Type) -> Type {
        switch type {
        case .reference(let inner):
            return unwrapAll(inner)
        case .mutableReference(let inner):
            return unwrapAll(inner)
        case .borrowedReference(let inner):
            return unwrapAll(inner)
        case .mutableBorrowedReference(let inner):
            return unwrapAll(inner)
        case .weakReference(let inner):
            return unwrapAll(inner)
        case .mutableWeakReference(let inner):
            return unwrapAll(inner)
        case .pointer(let element):
            return unwrapAll(element)
        case .mutablePointer(let element):
            return unwrapAll(element)
        default:
            return type
        }
    }

    // MARK: - Type Queries

    public func getTypeName(_ type: Type) -> String {
        switch type {
        case .structure(let defId):
            return defIdMap.getName(defId) ?? "<unknown>"
        case .`enum`(let defId):
            return defIdMap.getName(defId) ?? "<unknown>"
        case .opaque(let defId):
            return defIdMap.getName(defId) ?? "<unknown>"
        default:
            return type.description
        }
    }

    public func getDebugName(_ type: Type) -> String {
        switch type {
        case .int: return "Int"
        case .int8: return "Int8"
        case .int16: return "Int16"
        case .int32: return "Int32"
        case .int64: return "Int64"
        case .uint: return "UInt"
        case .uint8: return "UInt8"
        case .uint16: return "UInt16"
        case .uint32: return "UInt32"
        case .uint64: return "UInt64"
        case .wrappingInt: return "WrappingInt"
        case .wrappingInt8: return "WrappingInt8"
        case .wrappingInt16: return "WrappingInt16"
        case .wrappingInt32: return "WrappingInt32"
        case .wrappingInt64: return "WrappingInt64"
        case .wrappingUInt: return "WrappingUInt"
        case .wrappingUInt8: return "WrappingUInt8"
        case .wrappingUInt16: return "WrappingUInt16"
        case .wrappingUInt32: return "WrappingUInt32"
        case .wrappingUInt64: return "WrappingUInt64"
        case .float32: return "Float32"
        case .float64: return "Float64"
        case .bool: return "Bool"
        case .void: return "Void"
        case .never: return "Never"
        case .function(let params, let returns, _):
            let paramStr = params.map { getDebugName($0.type) }.joined(separator: ", ")
            return "(\(paramStr)) -> \(getDebugName(returns))"
        case .fixedArray(let size, let element): return "[\(size)]\(getDebugName(element))"
        case .foreignFunction(let params, let returns):
            let ffParamStr = params.map { getDebugName($0.type) }.joined(separator: ", ")
            return "foreign (\(ffParamStr)) -> \(getDebugName(returns))"
        case .reference(let inner): return "*\(getDebugName(inner))"
        case .mutableReference(let inner): return "*mutable \(getDebugName(inner))"
        case .borrowedReference(let inner): return "ref *\(getDebugName(inner))"
        case .mutableBorrowedReference(let inner): return "ref mutable *\(getDebugName(inner))"
        case .pointer(let element): return "*\(getDebugName(element))"
        case .mutablePointer(let element): return "*mutable \(getDebugName(element))"
        case .weakReference(let inner), .mutableWeakReference(let inner):
            return "Weak[\(getDebugName(inner))]"
        case .structure(let defId):
            var name = defIdMap.getName(defId) ?? "<unknown>"
            if let typeArgs = defIdMap.getTypeArguments(defId), !typeArgs.isEmpty {
                let argsStr = typeArgs.map { getDebugName($0) }.joined(separator: ", ")
                name += "[\(argsStr)]"
            }
            return name
        case .`enum`(let defId):
            var name = defIdMap.getName(defId) ?? "<unknown>"
            if let typeArgs = defIdMap.getTypeArguments(defId), !typeArgs.isEmpty {
                let argsStr = typeArgs.map { getDebugName($0) }.joined(separator: ", ")
                name += "[\(argsStr)]"
            }
            return name
        case .opaque(let defId):
            return defIdMap.getName(defId) ?? "<unknown>"
        case .genericParameter(let name):
            return name
        case .genericStruct(let tplDefId, let args):
            let argsStr = args.map { getDebugName($0) }.joined(separator: ", ")
            return "\(Type.spelling(tplDefId))[\(argsStr)]"
        case .genericEnum(let tplDefId, let args):
            let argsStr = args.map { getDebugName($0) }.joined(separator: ", ")
            return "\(Type.spelling(tplDefId))[\(argsStr)]"
        case .module(let info):
            return "module \(info.modulePath.joined(separator: "."))"
        case .typeVariable(let tv):
            return "?\(tv.id)"
        case .traitObject(let tplDefId, let typeArgs, _):
            if typeArgs.isEmpty { return Type.spelling(tplDefId) }
            let argsStr = typeArgs.map { getDebugName($0) }.joined(separator: ", ")
            return "[\(argsStr)]\(Type.spelling(tplDefId))"
        case .error:
            return "?"
        }
    }

    // MARK: - Type Variable Queries

    public func freeTypeVariables(in type: Type) -> [TypeVariable] {
        switch type {
        case .int, .int8, .int16, .int32, .int64,
             .uint, .uint8, .uint16, .uint32, .uint64,
             .wrappingInt, .wrappingInt8, .wrappingInt16, .wrappingInt32, .wrappingInt64,
             .wrappingUInt, .wrappingUInt8, .wrappingUInt16, .wrappingUInt32, .wrappingUInt64,
             .float32, .float64, .bool, .void, .never:
            return []
        case .typeVariable(let tv):
            return [tv]
        case .function(let params, let returns, _):
            var result: [TypeVariable] = []
            for param in params {
                result.append(contentsOf: freeTypeVariables(in: param.type))
            }
            result.append(contentsOf: freeTypeVariables(in: returns))
            return result
        case .fixedArray(_, let element):
            return freeTypeVariables(in: element)
        case .foreignFunction(let params, let returns):
            var ffResult: [TypeVariable] = []
            for param in params {
                ffResult.append(contentsOf: freeTypeVariables(in: param.type))
            }
            ffResult.append(contentsOf: freeTypeVariables(in: returns))
            return ffResult
        case .structure(let defId):
            var result: [TypeVariable] = []
            for member in defIdMap.getStructMembers(defId) ?? [] {
                result.append(contentsOf: freeTypeVariables(in: member.type))
            }
            return result
        case .`enum`(let defId):
            var result: [TypeVariable] = []
            for c in defIdMap.getEnumCases(defId) ?? [] {
                for param in c.parameters {
                    result.append(contentsOf: freeTypeVariables(in: param.type))
                }
            }
            return result
        case .reference(let inner):
            return freeTypeVariables(in: inner)
        case .mutableReference(let inner):
            return freeTypeVariables(in: inner)
        case .borrowedReference(let inner):
            return freeTypeVariables(in: inner)
        case .mutableBorrowedReference(let inner):
            return freeTypeVariables(in: inner)
        case .pointer(let element):
            return freeTypeVariables(in: element)
        case .mutablePointer(let element):
            return freeTypeVariables(in: element)
        case .weakReference(let inner):
            return freeTypeVariables(in: inner)
        case .mutableWeakReference(let inner):
            return freeTypeVariables(in: inner)
        case .genericParameter:
            return []
        case .genericStruct(_, let args):
            return args.flatMap { freeTypeVariables(in: $0) }
        case .genericEnum(_, let args):
            return args.flatMap { freeTypeVariables(in: $0) }
        case .module:
            return []
        case .opaque:
            return []
        case .traitObject(_, let typeArgs, _):
            return typeArgs.flatMap { freeTypeVariables(in: $0) }
        case .error:
            return []
        }
    }

    public func containsTypeVariable(_ type: Type) -> Bool {
        return !freeTypeVariables(in: type).isEmpty
    }

    public func getLayoutKey(_ type: Type) -> String {
        switch type {
        case .int: return "I"
        case .int8: return "I8"
        case .int16: return "I16"
        case .int32: return "I32"
        case .int64: return "I64"
        case .uint: return "U"
        case .uint8: return "U8"
        case .uint16: return "U16"
        case .uint32: return "U32"
        case .uint64: return "U64"
        case .wrappingInt: return "WI"
        case .wrappingInt8: return "WI8"
        case .wrappingInt16: return "WI16"
        case .wrappingInt32: return "WI32"
        case .wrappingInt64: return "WI64"
        case .wrappingUInt: return "WU"
        case .wrappingUInt8: return "WU8"
        case .wrappingUInt16: return "WU16"
        case .wrappingUInt32: return "WU32"
        case .wrappingUInt64: return "WU64"
        case .float32: return "F32"
        case .float64: return "F64"
        case .bool: return "B"
        case .void: return "V"
        case .never: return "N"
        // A layout key names a monomorphized C entity, so it has to be injective
        // on the type: two types that get one key share one C symbol. That is why
        // a function type keeps its signature -- with the parameter COUNT, because
        // a bare `Fn_<params>_<ret>` join is ambiguous (`Func() R_I` and `Func(R)
        // I` both spell `Fn_R_I`) -- and why a borrowed reference is not folded
        // into an owning one. They are different types, and instances
        // parameterized by them are different instances.
        case .function(let parameters, let returns, _):
            var out = "Fn_\(parameters.count)"
            for p in parameters {
                out += "_" + getLayoutKey(p.type)
            }
            out += "_" + getLayoutKey(returns)
            return out
        case .fixedArray(let size, let element): return "A\(size)_\(getLayoutKey(element))"
        case .foreignFunction(let params, let returns):
            var ffOut = "FFn_\(params.count)"
            for p in params {
                ffOut += "_" + getLayoutKey(p.type)
            }
            ffOut += "_" + getLayoutKey(returns)
            return ffOut
        case .reference(let inner): return "R_\(getLayoutKey(inner))"
        case .mutableReference(let inner): return "MR_\(getLayoutKey(inner))"
        case .borrowedReference(let inner): return "BR_\(getLayoutKey(inner))"
        case .mutableBorrowedReference(let inner): return "MBR_\(getLayoutKey(inner))"
        case .pointer(let element): return "P_\(getLayoutKey(element))"
        case .mutablePointer(let element): return "MP_\(getLayoutKey(element))"
        case .weakReference(let inner): return "W_\(getLayoutKey(inner))"
        case .mutableWeakReference(let inner): return "MW_\(getLayoutKey(inner))"
        case .structure(let defId):
            return layoutKey(for: defId)
        case .`enum`(let defId):
            return layoutKey(for: defId)
        case .opaque(let defId):
            return layoutKey(for: defId)
        case .genericParameter(let name):
            return "Param_\(name)"
        case .genericStruct(let tplDefId, let args):
            return SemaUtils.makeLayoutName(
                baseName: Type.spelling(tplDefId), args: args, context: self, templateDefId: tplDefId)
        case .genericEnum(let tplDefId, let args):
            return SemaUtils.makeLayoutName(
                baseName: Type.spelling(tplDefId), args: args, context: self, templateDefId: tplDefId)
        case .module(let info):
            return "M_\(defIdMap.moduleSymbolKey(for: info.modulePath))"
        case .typeVariable(let tv):
            return "TV_\(tv.id)"
        case .traitObject(let traitDefId, let typeArgs, _):
            let suffix = traitDefId.isValid ? "_d\(traitDefId.id)" : ""
            if typeArgs.isEmpty { return "TO_\(Type.spelling(traitDefId))\(suffix)" }
            let argsKeys = typeArgs.map { getLayoutKey($0) }.joined(separator: "_")
            return "TO_\(Type.spelling(traitDefId))_\(argsKeys)\(suffix)"
        case .error:
            return "ERR"
        }
    }

    private func layoutKey(for defId: DefId) -> String {
        guard let metadata = defIdMap.metadata(for: defId) else {
            return "T_\(defId.id)"
        }
        var parts: [String] = []
        if !metadata.modulePath.isEmpty {
            parts.append(defIdMap.moduleSymbolKey(for: metadata.modulePath))
        }
        if metadata.access == .private {
            var hash: UInt32 = 0
            for char in metadata.sourceFile.utf8 {
                hash = hash &* 31 &+ UInt32(char)
            }
            parts.append("f\(hash % 10000)")
        }
        parts.append(metadata.name)
        if let typeArgs = defIdMap.getTypeArguments(defId), !typeArgs.isEmpty {
            // For generic instantiations, the layout name already includes type
            // args -- it is a `make_layout_name` product -- so appending them
            // again counts one set of arguments twice and the same type ends up
            // with two spellings depending on how it was reached.
            if (defIdMap.isGenericInstantiation(defId) ?? false) == false {
                let argsStr = typeArgs.map { getLayoutKey($0) }.joined(separator: "_")
                parts.append(argsStr)
            }
        }
        return parts.joined(separator: "_")
    }

    public func containsGenericParameter(_ type: Type) -> Bool {
        var visited: Set<DefId> = []
        return containsGenericParameterInternal(type, visited: &visited)
    }

    /// Declared type-parameter names for a method's DefId, in declaration
    /// order. A `methodReference` carries the ARGUMENTS but not the names they
    /// bind, and substituting the method's own parameters out of a function
    /// type needs both.
    public var methodTypeParameterNames: [DefId: [String]] = [:]

    private func containsGenericParameterInternal(_ type: Type, visited: inout Set<DefId>) -> Bool {
        switch type {
        case .int, .int8, .int16, .int32, .int64,
             .uint, .uint8, .uint16, .uint32, .uint64,
             .wrappingInt, .wrappingInt8, .wrappingInt16, .wrappingInt32, .wrappingInt64,
             .wrappingUInt, .wrappingUInt8, .wrappingUInt16, .wrappingUInt32, .wrappingUInt64,
             .float32, .float64, .bool, .void, .never:
            return false
        case .function(let params, let returns, _):
            return containsGenericParameterInternal(returns, visited: &visited)
                || params.contains { containsGenericParameterInternal($0.type, visited: &visited) }
        case .fixedArray(_, let element):
            return containsGenericParameterInternal(element, visited: &visited)
        case .foreignFunction(let params, let returns):
            return containsGenericParameterInternal(returns, visited: &visited)
                || params.contains { containsGenericParameterInternal($0.type, visited: &visited) }
        case .structure(let defId):
            if let typeArgs = defIdMap.getTypeArguments(defId), !typeArgs.isEmpty {
                return typeArgs.contains { containsGenericParameterInternal($0, visited: &visited) }
            }
            if visited.contains(defId) { return false }
            visited.insert(defId)
            return (defIdMap.getStructMembers(defId) ?? []).contains {
                containsGenericParameterInternal($0.type, visited: &visited)
            }
        case .`enum`(let defId):
            if let typeArgs = defIdMap.getTypeArguments(defId), !typeArgs.isEmpty {
                return typeArgs.contains { containsGenericParameterInternal($0, visited: &visited) }
            }
            if visited.contains(defId) { return false }
            visited.insert(defId)
            return (defIdMap.getEnumCases(defId) ?? []).contains { c in
                c.parameters.contains { containsGenericParameterInternal($0.type, visited: &visited) }
            }
        case .opaque:
            return false
        case .reference(let inner):
            return containsGenericParameterInternal(inner, visited: &visited)
        case .mutableReference(let inner):
            return containsGenericParameterInternal(inner, visited: &visited)
        case .borrowedReference(let inner):
            return containsGenericParameterInternal(inner, visited: &visited)
        case .mutableBorrowedReference(let inner):
            return containsGenericParameterInternal(inner, visited: &visited)
        case .pointer(let element):
            return containsGenericParameterInternal(element, visited: &visited)
        case .mutablePointer(let element):
            return containsGenericParameterInternal(element, visited: &visited)
        case .weakReference(let inner):
            return containsGenericParameterInternal(inner, visited: &visited)
        case .mutableWeakReference(let inner):
            return containsGenericParameterInternal(inner, visited: &visited)
        case .genericParameter:
            return true
        case .genericStruct(_, let args):
            return args.contains { containsGenericParameterInternal($0, visited: &visited) }
        case .genericEnum(_, let args):
            return args.contains { containsGenericParameterInternal($0, visited: &visited) }
        case .module:
            return false
        case .typeVariable:
            return true
        case .traitObject(_, let typeArgs, _):
            return typeArgs.contains { containsGenericParameterInternal($0, visited: &visited) }
        case .error:
            return false
        }
    }
}
