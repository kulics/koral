import Foundation

/// 全局节点的源信息
public struct GlobalNodeSourceInfo {
  /// 源文件路径（绝对路径）
  public let sourceFile: String
  /// 模块路径
  public let modulePath: [String]
  /// Package identity used by package-scoped access (`protected`).
  public let packageID: String
  /// 全局节点
  public let node: GlobalNode
  /// Whether this source belongs to the root target's test compilation.
  public let testMode: Bool
  
  public init(
    sourceFile: String,
    modulePath: [String],
    packageID: String = "",
    node: GlobalNode,
    testMode: Bool = false
  ) {
    self.sourceFile = sourceFile
    self.modulePath = modulePath
    self.packageID = packageID
    self.node = node
    self.testMode = testMode
  }
}

enum ExpressionUsage: Equatable {
  case value
  case statement
}

/// unsafe 操作诊断文案（docs/design/unsafe-design.md §F 逐字正本）。
/// 名字插值的三条在调用点合成。
enum UnsafeMessages {
  static let deref = "Cannot dereference a raw pointer outside an 'unsafe' block: raw pointer reads and writes are unchecked memory access."
  static let pointerSubscript = "Cannot use unchecked subscript on a raw pointer outside an 'unsafe' block: pointer indexing does not check bounds."
  static let member = "Cannot access a member through a raw pointer outside an 'unsafe' block: the access dereferences the pointer without checks."
  static let arithmetic = "Cannot perform pointer arithmetic outside an 'unsafe' block: an out-of-range pointer is invalid even before it is dereferenced."
  static let functionPointer = "Cannot call a C function pointer outside an 'unsafe' block: the pointer's target contract is unknown."

  static func unsafeCall(_ name: String) -> String {
    "Cannot call unsafe function '\(name)' outside an 'unsafe' block: the declaration is marked 'unsafe'."
  }
  static func unsafeGlobal(_ name: String) -> String {
    "Cannot access unsafe global '\(name)' outside an 'unsafe' block: the declaration is marked 'unsafe'."
  }
  static func unsafeRequirement(_ name: String) -> String {
    "Cannot implement unsafe requirement '\(name)' with a safe method: the implementation must also be marked 'unsafe'."
  }
  static func safeRequirement(_ name: String) -> String {
    "Cannot implement safe requirement '\(name)' with an unsafe method: the requirement is not marked 'unsafe'."
  }
  static func functionAsValue(_ name: String) -> String {
    "Unsafe function '\(name)' cannot be used as a value: call it directly or wrap it in a safe function."
  }
}

/// Compile-time mirror of the runtime global-accessor state machine: a global
/// initializer is checked on demand and `Checking` re-entrance is an inference
/// cycle -- only a type annotation can break one.
enum GlobalInitState {
  case unchecked
  case checking
  case done
}

/// A pending global-initializer check: the declaration to run, the ambient
/// context to run it under, and what came out of it once it has run.
/// `annotatedType` is the declared type resolved once up front -- a reference
/// may use it before the initializer is checked, and it never forces.
final class PendingGlobalInit {
  let decl: GlobalNode
  let defId: DefId
  let name: String
  let isMutable: Bool
  /// The declared type, resolved exactly once at registration. `nil` for an
  /// inferred global -- the only kind whose check a reference can force.
  let annotatedType: Type?
  /// Ambient context of the declaration, so a forced check reports as if it
  /// were running at its own position in the pass-3 loop.
  let sourceFile: String
  let modulePath: [String]
  let packageID: String
  let isStdLib: Bool

  var state: GlobalInitState = .unchecked
  /// The settled symbol (its type refreshed) once the check has run. Its
  /// absence is what makes a reference force the check.
  var settledSymbol: Symbol?
  /// The typed node the check produced, reused by the in-order pass so the
  /// declaration is checked exactly once.
  var cachedTypedNode: TypedGlobalNode?

  init(
    decl: GlobalNode,
    defId: DefId,
    name: String,
    isMutable: Bool,
    annotatedType: Type?,
    sourceFile: String,
    modulePath: [String],
    packageID: String,
    isStdLib: Bool
  ) {
    self.decl = decl
    self.defId = defId
    self.name = name
    self.isMutable = isMutable
    self.annotatedType = annotatedType
    self.sourceFile = sourceFile
    self.modulePath = modulePath
    self.packageID = packageID
    self.isStdLib = isStdLib
  }

  var variableKind: SymbolKind {
    .variable(isMutable ? .MutableValue : .Value)
  }
}

/// Why a `given` does not apply to a receiver it structurally matches.
enum NominalConformanceFailure {
  /// The template matched, but an owner type-param constraint is unmet
  /// (`given[T: sendable] Box[T]` vs `Box[Unmarked]`).
  case missingConstraint(boundType: Type, constraint: Bound, paramName: String)
  /// No conformance exists at all.
  case missingConformance
}

struct ConformanceKey: Hashable {
  let selfType: ConformanceTypeKey
  /// Identity of the conformed trait's declaration. `traitName` is display-only.
  let traitDefId: DefId
  let traitName: String
  let traitTypeArgs: [ConformanceTypeKey]

  /// Identity is (target type, trait DECLARATION, trait arguments) and nothing
  /// else. `traitName` must stay out of equality and hashing: it is a display
  /// handle, and folding it in split one conformance into two slots whenever
  /// the two sides spelled the trait differently (the `given`'s spelling vs. a
  /// bound's, an alias vs. the original). Mirrors bootstrap's
  /// `ExplicitTraitConformanceKey`, whose equals/hash are identity-only.
  static func == (lhs: ConformanceKey, rhs: ConformanceKey) -> Bool {
    return lhs.selfType == rhs.selfType
      && lhs.traitDefId == rhs.traitDefId
      && lhs.traitTypeArgs == rhs.traitTypeArgs
  }

  func hash(into hasher: inout Hasher) {
    hasher.combine(selfType)
    hasher.combine(traitDefId)
    hasher.combine(traitTypeArgs)
  }
}

/// A trait reference normalised to (declaration identity, type arguments).
///
/// `traitDefId` is the DECLARATION identity and is what `==` compares.
/// `traitName` exists only so diagnostics can print it. Two spellings that
/// resolve to the same declaration are therefore the same reference, and two
/// same-named traits from different modules are different references.
///
/// A spelling that does not resolve carries `.invalid`; such a reference is
/// always on its way to a diagnostic, and comparing identity only is what
/// bootstrap does too.
public struct CanonicalTraitRef: Equatable, CustomStringConvertible {
  public let traitName: String
  public let traitDefId: DefId
  public let traitTypeArgs: [Type]

  public init(traitName: String, traitDefId: DefId = .invalid, traitTypeArgs: [Type] = []) {
    self.traitName = traitName
    self.traitDefId = traitDefId
    self.traitTypeArgs = traitTypeArgs
  }

  public static func == (lhs: CanonicalTraitRef, rhs: CanonicalTraitRef) -> Bool {
    return lhs.traitDefId == rhs.traitDefId && lhs.traitTypeArgs == rhs.traitTypeArgs
  }

  public var description: String {
    guard !traitTypeArgs.isEmpty else {
      return traitName
    }
    let args = traitTypeArgs.map(\.description).joined(separator: ", ")
    return "[\(args)]\(traitName)"
  }

  /// A cache/visit key within one compilation.
  ///
  /// Keyed on the trait's DECLARATION identity and its type arguments and
  /// nothing else. The spelling is deliberately absent: `traitName` is for
  /// diagnostics and C-mangling only, and folding it in would split one
  /// declaration into several keys whenever two call sites spell it differently
  /// (a source spelling vs. `def_id_spelling`, an import alias, a qualified
  /// path) -- so a witness recorded under one spelling would not be found under
  /// another. Both sides of a lookup build the key from the same identity.
  ///
  /// Matches bootstrap's `CanonicalTraitRef.cache_key`. (rustc: `Res::Def(..,
  /// DefId)`; `traitName` is the equivalent of a `Symbol` kept for printing.)
  public var cacheKey: String {
    if traitTypeArgs.isEmpty {
      return "\(traitDefId.id)"
    }
    let args = traitTypeArgs.map(\.stableKey).joined(separator: ",")
    return "\(traitDefId.id)#[\(args)]"
  }
}

indirect enum ConformanceTypeKey: Hashable {
  case int
  case int8
  case int16
  case int32
  case int64
  case uint
  case uint8
  case uint16
  case uint32
  case uint64
  case wrappingInt
  case wrappingInt8
  case wrappingInt16
  case wrappingInt32
  case wrappingInt64
  case wrappingUInt
  case wrappingUInt8
  case wrappingUInt16
  case wrappingUInt32
  case wrappingUInt64
  case float32
  case float64
  case bool
  case void
  case never
  case structure(defId: DefId)
  case `enum`(defId: DefId)
  case opaque(defId: DefId)
  case genericStruct(templateDefId: DefId, args: [ConformanceTypeKey])
  case genericEnum(templateDefId: DefId, args: [ConformanceTypeKey])
  case pointer(element: ConformanceTypeKey)
  case mutablePointer(element: ConformanceTypeKey)
  case reference(inner: ConformanceTypeKey)
  case mutableReference(inner: ConformanceTypeKey)
  case weakReference(inner: ConformanceTypeKey)
  case mutableWeakReference(inner: ConformanceTypeKey)
  case traitObject(traitDefId: DefId, typeArgs: [ConformanceTypeKey])
  case anyGeneric
  case fallback(description: String)
}

private enum ConformanceKeyMode {
  case exact
  case wildcardReceiver
  case wildcardTraitArg
}

struct TraitToolBlock {
  let traitName: String
  let traitTypeParams: [TypeParameterDecl]
  let methods: [MethodDeclaration]
}

public class TypeChecker {
  struct TestDeclarationRecord {
    let node: GlobalNode
    let name: String
    let parameters: [(name: String, mutable: Bool, type: TypeNode, named: Bool, defaultValue: ExpressionNode?)]
    let returnType: TypeNode
    let sourceInfo: GlobalNodeSourceInfo?
    let span: SourceSpan
    let nameSpan: SourceSpan
  }
  /// The reserved name the flow payload symbol is bound under inside an
  /// `and then .member()` chain. `flowReceiver` resolves to it, so no
  /// user-visible identifier is involved -- a chain's arguments can still name
  /// anything else.
  static let flowPayloadName = "__flow_payload"
  var currentTestMode = false
  // Store type information for variables and functions
  // Note: internal access for extension methods in TypeCheckerTypeResolution.swift
  var currentScope: UnifiedScope = UnifiedScope()
  /// Exact binder names in active `locked <object> as name in body` scopes.
  /// Aliases are deliberately not added.
  var lockedBinderNames: Set<String> = []
  var currentFunctionSelfType: Type?
  let ast: ASTNode
  // Owner IDENTITY -> MethodName -> MethodSymbol. A method belongs to a type,
  // not to a type NAME: two modules may each declare `Plain`, and
  // `given Plain { tag }` in each is a different method on a different type.
  var extensionMethods: [MethodOwner: [String: Symbol]] = [:]
  /// One method declared for a SPECIFIC instantiation of a generic owner
  /// (`given List[Int] { ... }`): it answers for exactly `selfArgs` and for no
  /// other instantiation -- the `GenericArgs` half of rustc's `Instance { def,
  /// args }` on the declaration side. Mirrors koralc's
  /// `MethodTable.instance_methods`.
  struct InstanceMethodSlot {
    var selfArgs: [Type]
    var symbol: Symbol
    var sourceDefId: DefId
    var inherent: Bool
    var providingTraits: [DefId]
  }
  var instanceExtensionMethods: [MethodOwner: [String: [InstanceMethodSlot]]] = [:]
  // ── Declaration namespace (docs/design/method-namespace.md) ─────────────────
  /// Where a method declaration applies: every instantiation of its owner, or
  /// exactly one. Disjoint instances may declare the same names; `family` meets
  /// every instance.
  enum MethodScope {
    case family
    case instance(args: [Type])
  }
  /// Who provides a method declaration. A method a trait delivers without
  /// declaring it (a tool copy, a conformance helper) is `.tool` and never owns
  /// its name.
  enum MethodDeclKind {
    case inherent
    case requirement(trait: DefId)
    case tool(trait: DefId)
  }
  /// A method declaration's semantic identity in the namespace.
  struct MethodDeclRecord {
    var owner: MethodOwner
    var name: String
    var scope: MethodScope
    var kind: MethodDeclKind
    var sourceDefId: DefId
  }
  /// The verdict `declareMethod` answers. `nil` = legal, proceed.
  enum DeclConflict {
    case duplicate
    case ambiguous
    case toolDefers
  }
  /// The name-bearing shape of a default literal (批 C item 9): the identity a
  /// fill verifies before reusing the declaration-time-checked typed form.
  /// Two same-span defaults in different files either match this shape (and
  /// mean the same thing) or the match fails and the fill takes the normal
  /// path -- never a silent mis-fill.
  enum DefaultLiteralShape: Equatable {
    case enumConstruction(typeName: String?, caseName: String)
    case staticCall(typeName: String, methodName: String, valueKey: String)
    case compileTimeLiteral(name: String)
  }
  struct DeferredDefaultLiteralCheck {
    let key: String
    let expression: ExpressionNode
    let parameterType: Type
    let contextName: String
    let scope: UnifiedScope
    let sourceFile: String
    let currentFileName: String
    let modulePath: [String]
    let packageID: String
    let isStdLib: Bool
  }
  /// (owner, name) -> every declaration's scope x kind. The conflict algebra
  /// runs against these records; the maps above are derived indexes for lookup
  /// and the method face.
  var declaredMethodRecords: [MethodOwner: [String: [MethodDeclRecord]]] = [:]
  // Owner IDENTITY -> MethodName -> [MethodDefId]: tracks which method
  // declarations provide an extension slot so repeated trait paths can reuse the
  // same source without being treated as ambiguous.
  var extensionMethodTraitSources: [MethodOwner: [String: [DefId]]] = [:]
  // METHOD FACE (§3.4). Inherent (`given X { m }`) is always callable; a method
  // provided by a conformance / trait-tool (`given X as T { m }`, `given T { … }`)
  // is callable only when `T` is in scope at the call site -- Rust's "items from
  // traits can only be used if the trait is in scope". A slot in neither map is
  // unstamped and stays open: refusing it would make the face depend on whether
  // the checker happened to record provenance.
  var inherentMethodNames: [MethodOwner: Set<String>] = [:]
  var methodProviderTraits: [MethodOwner: [String: [DefId]]] = [:]
  // DefId.id set for methods declared with receiver syntax: first parameter must be `self`.
  var receiverStyleMethodDefIds: Set<UInt64> = []
  var receiverMethodDispatchByDefId: [DefId: ReceiverMethodDispatchInfo] = [:]
  /// An explicitly written access modifier on a method DEFINITION (a given
  /// member). The impl's DefId is the trait requirement's by design (both come
  /// from `methodSymbolDefId(traitName, methodName)`), so the defId metadata
  /// carries the REQUIREMENT's access and cannot represent the impl's own
  /// spelling -- this table can. `makeMethodSymbol` records definitions only;
  /// requirement symbols never pass through it.
  var writtenMethodAccessByDefId: [DefId: AccessModifier] = [:]
  var methodTraitConformanceByDefId: [DefId: TypedTraitConformance] = [:]
  // A method's OWN type parameters (`get[T mutable]` inside a `given`) keyed by
  // the method symbol's declaration identity. The call site holds a `Symbol`;
  // this is the only way back to the bound list it must enforce -- the symbol's
  // type carries the parameter NAMES (as `.genericParameter`) but not their
  // constraints. Registered wherever a method declaration is assigned its
  // DefId; empty lists are never stored.
  var methodTypeParamsByDefId: [DefId: [TypeParameterDecl]] = [:]

  var traits: [String: TraitDeclInfo] = [:]
  var qualifiedTraits: [String: TraitDeclInfo] = [:]
  /// Traits indexed by DECLARATION. `traits` is keyed by spelling and is
  /// last-wins when two modules declare the same name, so it can answer name
  /// resolution only; every test of the form "which trait is this?" must come
  /// from here. rustc: `Res::Def(DefKind::Trait, DefId)` leaves rustc_resolve
  /// and nothing downstream re-reads the name.
  var traitDeclsByDefId: [DefId: TraitDeclInfo] = [:]
  // Trait tool methods declared via `given Trait { ... }`.
  var traitToolBlocks: [String: [TraitToolBlock]] = [:]
  // The same blocks indexed by the trait DECLARATION: the spelling bucket
  // cannot answer "which trait?" for a same-named or aliased trait.
  var traitToolBlocksByDefId: [DefId: [TraitToolBlock]] = [:]
  // Explicit nominal conformances.
  var explicitConformances: Set<ConformanceKey> = []
  var declaredConformances: Set<ConformanceKey> = []

  /// A conformance as WRITTEN, kept in `Type` form next to the normalised key.
  ///
  /// `ConformanceKey` throws away everything but identity, so it can answer
  /// "does this conform?" but not "with which type arguments?". Method lookup
  /// needs the second question: a trait parameter that appears only in another
  /// parameter's bound (`Iterable[T, R Iterator[T]]`'s `T`) is invisible in the
  /// trait's method signatures, so signature inference cannot find it. The
  /// conformance was written down with both arguments, and this is where they
  /// survive.
  struct RecordedConformance {
    let selfType: Type
    let typeParamNames: [String]
    /// The owner type params' bounds, keyed by param name: matching must bind
    /// the arguments and prove every constraint against the binding (shape
    /// bounds included).
    let ownerConstraints: [String: [Bound]]
    let traitDefId: DefId
    let traitTypeArgs: [Type]
  }
  var recordedConformances: [RecordedConformance] = []
  var conformanceDeclOrigins: [ConformanceKey: SourceSpan] = [:]
  var conformanceWitnesses: [String: ConformanceWitness] = [:]
  
  // Cache for object safety check results to avoid redundant computation
  var objectSafetyCache: [String: (Bool, [String])] = [:]
  
  // Cache for flattened trait methods to avoid redundant traversal of trait hierarchies
  var flattenedTraitMethodsCache: [String: [String: TraitMethodSignature]] = [:]
  
  // Cache for trait conformance checks: (typeDescription, traitName) -> passed
  // Avoids redundant method lookups for the same type/trait pair
  var traitConformanceCache: [String: Bool] = [:]
  
  // Cache for validated generic constraint checks: "Template<Arg1,Arg2>" -> passed
  var genericConstraintCache: Set<String> = []

  // Cache for blanket given constraints on type modifiers.
  // Key format: "Ref:<Eq's DefId>" → [Bound]
  // Meaning: to satisfy trait "Eq" via "T ref", the inner type T must satisfy
  // the listed bounds. The bounds keep their KIND (Bound.swift): `mutable` and
  // `foreign` are shapes on the inner type, not traits it could implement.
  // Populated in Pass 2 when a generic given with a type modifier is registered.
  var blanketGivenConstraints: [String: [Bound]] = [:]

  // When true, generic constraints on type nodes are not enforced during signature collection.
  // This avoids order-dependent false negatives across modules/submodules.
  var deferGenericConstraintValidation: Bool = false

  // When true, a type name that arrives through a template's own signature is
  // not required to be imported here. `make_channel` returns
  // `Pair[SendChannel[T], RecvChannel[T]]`; calling it must not demand that the
  // caller import `SendChannel` and `RecvChannel`, since the caller never wrote
  // those names. Names the caller DID write are resolved outside this flag.
  var skipImportVisibility: Bool = false

  // Generic parameter name -> list of bounds currently in scope
  // Stores the full `Bound` (not just a name) to preserve type arguments for
  // generic traits and to keep `mutable` as an explicit shape kind.
  var genericTraitBounds: [String: [Bound]] = [:]

  // Generic Template Extensions: TemplateName -> [GenericExtensionMethodTemplate]
  var genericExtensionMethods: [MethodOwner: [GenericExtensionMethodTemplate]] = [:]
  var genericIntrinsicExtensionMethods:
    [MethodOwner: [(typeParams: [TypeParameterDecl], method: IntrinsicMethodDeclaration)]] =
      [:]

  // Instantiation requests collected during type checking (for deferred monomorphization)
  var instantiationRequests: Set<InstantiationRequest> = []

  // Named parameter info for functions: DefId -> [(name, named)] for each parameter
  // Used to validate named argument labels at call sites
  var functionNamedParams: [DefId: [(name: String, named: Bool, defaultValue: ExpressionNode?)]] = [:]

  // Declaration-time-checked default literals (批 C item 9): default span ->
  // (name-bearing shape, typed form). Recorded when a parameter's default is
  // validated against its declared type IN THE DECLARATION's scope, so a wrong
  // default errors at the definition with zero callers. A fill reuses the
  // recorded form -- names resolved once at the definition, never in the
  // caller's scope where a type parameter may shadow the enum the default
  // names.
  var typedDefaultLiterals: [SourceSpan: (shape: DefaultLiteralShape, typed: TypedExpressionNode)] = [:]
  var deferredDefaultLiteralChecks: [DeferredDefaultLiteralCheck] = []
  var pendingDefaultLiteralCheckKeys: Set<String> = []
  var settledDefaultLiteralCheckKeys: Set<String> = []
  var checkingDeferredDefaultLiterals = false

  // Parameter labels for methods keyed by owner type name and method name.
  // Method symbols share a `DefId` with same-named methods on other types, so
  // `functionNamedParams` alone cannot identify a method's labels reliably.
  var methodParamLabels: [String: [String: [(name: String, named: Bool, defaultValue: ExpressionNode?)]]] = [:]
  
  // Parsed default values for named parameters (from parser)
  // Key format: "ParentName.paramName" (e.g., "Window.width", "connect.port")

  // "TraitName#methodName#paramName" keys whose default came from a trait signature
  var traitDeclaredParameterDefaults: Set<String> = []
  // "methodName#paramName" keys whose default came from a `given` method impl
  var implDeclaredParameterDefaults: Set<String> = []
  
  // Stack of generic types currently being resolved (for recursion detection)
  var resolvingGenericTypes: Set<String> = []
  
  // Set of type aliases currently being resolved (for circular alias detection)
  var resolvingTypeAliases: Set<String> = []
  // Generic aliases currently mid-expansion. Re-entering one is a circular
  // alias (`type A[T] = B[T]; type B[U] = A[U]`); a direct self-reference is
  // caught earlier, at the declaration's spelling check.
  var expandingGenericAliases: Set<String> = []
  
  // Sets to track intrinsic generic types and functions for special handling during monomorphization
  var intrinsicGenericTypes: Set<String> = []
  var intrinsicGenericFunctions: Set<String> = []
  
  // Set to track types defined in the standard library (for given declaration module rules)
  var stdLibTypes: Set<String> = []

  // Cache normalized source lines for diagnostic span heuristics.
  // Key: absolute source file path.
  var sourceLinesCache: [String: [String]] = [:]

  // When true, attempt one-time call-site recovery for the next inferred call.
  // This is enabled only in high-risk contexts (e.g. block final expressions)
  // to avoid paying scanning cost on all calls.
  var shouldRecoverCallSiteOnce: Bool = false

  var currentSpan: SourceSpan = .unknown {
    didSet {
      SemanticErrorContext.updateSpan(currentSpan)
    }
  }
  
  // Computed property for accessing line number from currentSpan
  // Note: internal access for extension methods
  var currentLine: Int {
    get { currentSpan.start.line }
    set { currentSpan = SourceSpan(location: SourceLocation(line: newValue, column: 1)) }
  }
  
  var currentFileName: String {
    didSet {
      SemanticErrorContext.currentFileName = currentFileName
    }
  }

  // File mapping for diagnostics (since stdlib globals are prepended)
  let coreGlobalCount: Int
  let coreFileName: String
  let userFileName: String
  var currentFunctionReturnType: Type?
  var inferredFunctionReturnType: Type?
  var isInferringFunctionReturnType: Bool = false
  /// Is there a loop in the current function scope? `break` / `continue` bind to
  /// it; a function or lambda boundary resets it so neither statement can reach
  /// outward past a closure.
  var inLoop: Bool = false
  var insideDefer: Bool = false
  var currentBlockExpressionDepth: Int = 0
  /// unsafe 上下文深度（docs/design/unsafe-design.md §A）：`unsafe { … }` 的
  /// 词法范围内 > 0，不安全操作只在其中合法。函数边界由逐体检查自然复位。
  var unsafeContextDepth: Int = 0
  /// > 0 while a call's CALLEE is being resolved. A `let unsafe` function name
  /// in this position is a direct call (the B1 gate); anywhere else it is a
  /// value use (the R6 ban). Call paths set it around callee resolution only.
  var callCalleeResolutionDepth: Int = 0

  var synthesizedTempIndex: Int = 0
  
  // MARK: - Diagnostic Collection
  
  /// 诊断收集器 - 收集所有诊断信息而不是在第一个错误时停止
  /// **Validates: Requirements 9.1, 9.2, 9.4**
  var diagnosticCollector = DiagnosticCollector()
  
  /// 是否启用错误收集模式（而不是立即抛出）
  /// 当为 true 时，错误会被收集到 diagnosticCollector 中
  /// 当为 false 时，保持原有的抛出行为
  var collectErrors: Bool = false

  /// How deep inside a speculative query we are. A query resolves a name only
  /// to decide something -- "is this callee an enum constructor?" -- and every
  /// name it fails to find is still resolved by a fallback outside the query.
  /// Nothing inside one may report: the failure is the query's answer, not a
  /// problem with the program. (rustc's `probe`, Swift's `withoutDiagnostics`.)
  var speculativeQueryDepth: Int = 0

  /// Names an import has already bound in a file, for the §3.3 collision
  /// check. Keyed `"\(name)@\(file)"` to the declaration the name came to
  /// denote. Pass state on the checker because `TypeCheckerPasses` is an
  /// extension and cannot hold stored properties.
  var importedNameBindings: [String: DefId?] = [:]
  var preludeDeclarationCache: [String: DefId] = [:]
  var preludeDeclarationMisses: Set<String> = []

  // MARK: - Pending Global Initializers

  /// Top-level `let` declarations registered before any body is checked, keyed
  /// by the collection-time DefId. A reference to an unsettled global forces
  /// its check now -- the compile-time mirror of the runtime accessor
  /// guarantee -- so a global is checked exactly once, in order or on demand.
  var pendingGlobalInits: [UInt64: PendingGlobalInit] = [:]

  /// The globals whose initializers are being checked right now, outermost
  /// first. A reference that re-enters one of them is an inference cycle; the
  /// stack is the cycle path the diagnostic prints.
  var globalInitForceStack: [PendingGlobalInit] = []

  /// Name slots a registration pass has already claimed, keyed like the scope
  /// binding (`name@file` for private, module-qualified otherwise). Two
  /// top-level `let`s of one name are one mistake, reported once at the second.
  var globalInitNameClaims: Set<String> = []

  /// std's root module, resolved once. `nil` under `--no-std`, where there is
  /// no prelude to collide with. Used by the §3.3 import-collision check.
  var stdRootModulePath: [String]? = nil


  func beginSpeculativeQuery() {
    speculativeQueryDepth += 1
  }

  func endSpeculativeQuery() {
    speculativeQueryDepth -= 1
  }

  /// Drop the constraint caches that carry a FAILED check as a passed one.
  ///
  /// `enforceTraitConformance` records a missing conformance and then caches
  /// the pair as satisfied, so the same violation at a later use site is never
  /// raised again. Inside one declaration that is the intended de-duplication;
  /// across declarations it hides one independent mistake behind another, and
  /// the two compilers stop agreeing on how many problems the file has. Every
  /// declaration boundary resets them, so each declaration reports its own
  /// violations while repeats inside one declaration still collapse.
  func resetDeclarationBoundaryCaches() {
    traitConformanceCache.removeAll()
    genericConstraintCache.removeAll()
  }
  
  /// 记录错误到诊断收集器
  /// - Parameters:
  ///   - message: 错误消息
  ///   - span: 源代码位置
  ///   - isPrimary: 是否是主要错误
  func recordError(_ message: String, at span: SourceSpan, isPrimary: Bool = true) {
    diagnosticCollector.error(
      message,
      at: span,
      fileName: currentFileName,
      isPrimary: isPrimary
    )
  }
  
  /// 记录错误到诊断收集器（使用当前位置）
  func recordError(_ message: String, isPrimary: Bool = true) {
    recordError(message, at: currentSpan, isPrimary: isPrimary)
  }
  
  /// 记录 SemanticError 到诊断收集器
  func recordSemanticError(_ error: SemanticError, isPrimary: Bool = true) {
    diagnosticCollector.addSemanticError(error, isPrimary: isPrimary)
  }
  
  /// 记录警告到诊断收集器
  func recordWarning(_ message: String, at span: SourceSpan) {
    diagnosticCollector.warning(
      message,
      at: span,
      fileName: currentFileName
    )
  }
  
  /// 记录警告到诊断收集器（使用当前位置）
  func recordWarning(_ message: String) {
    recordWarning(message, at: currentSpan)
  }
  
  /// 记录次要错误（由其他错误引起的）
  /// - Parameters:
  ///   - message: 错误消息
  ///   - span: 源代码位置
  ///   - causedBy: 引起此错误的主要错误描述
  func recordSecondaryError(_ message: String, at span: SourceSpan, causedBy: String? = nil) {
    diagnosticCollector.secondaryError(
      message,
      at: span,
      fileName: currentFileName,
      causedBy: causedBy
    )
  }
  
  /// 记录次要错误（使用当前位置）
  func recordSecondaryError(_ message: String, causedBy: String? = nil) {
    recordSecondaryError(message, at: currentSpan, causedBy: causedBy)
  }
  
  /// 处理错误：根据 collectErrors 设置决定是收集还是抛出
  /// - Parameters:
  ///   - error: 要处理的错误
  ///   - isPrimary: 是否是主要错误
  /// - Throws: 如果 collectErrors 为 false，则抛出错误
  func handleError(_ error: SemanticError, isPrimary: Bool = true) throws {
    if speculativeQueryDepth > 0 {
      // The query is asking, not asserting. Either its caller has a fallback
      // that makes this name fine, or it re-resolves outside the query and
      // reports from there.
      throw error
    }
    if collectErrors {
      recordSemanticError(error, isPrimary: isPrimary)
    } else {
      throw error
    }
  }
  
  /// 处理错误：根据 collectErrors 设置决定是收集还是抛出
  /// - Parameters:
  ///   - message: 错误消息
  ///   - span: 源代码位置
  ///   - isPrimary: 是否是主要错误
  /// - Throws: 如果 collectErrors 为 false，则抛出错误
  func handleError(_ message: String, at span: SourceSpan, isPrimary: Bool = true) throws {
    if speculativeQueryDepth > 0 {
      throw SemanticError(.generic(message), span: span)
    }
    if collectErrors {
      recordError(message, at: span, isPrimary: isPrimary)
    } else {
      throw SemanticError(.generic(message), span: span)
    }
  }
  
  /// A stand-in for an expression that failed to check. Its type is `.error`,
  /// which unifies with nothing, so nothing built out of it goes on to complain
  /// about the consequence of the failure rather than the failure itself.
  func failedExpression() -> TypedExpressionNode {
    .blockExpression(statements: [], tailExpression: nil, type: .error)
  }

  // MARK: - Unsafe context (docs/design/unsafe-design.md)

  /// unsafe 上下文里吗？`unsafe { … }` 的词法范围（§A/R1）。
  func inUnsafeContext() -> Bool {
    unsafeContextDepth > 0
  }

  /// unsafe 操作准入（§D）：不在 unsafe 上下文即报。
  func requireUnsafeOperation(at span: SourceSpan, _ message: String) throws {
    if inUnsafeContext() {
      return
    }
    try handleError(SemanticError(.generic(message), span: span))
  }

  func requireUnsafeOperation(_ expr: ExpressionNode, _ message: String) throws {
    try requireUnsafeOperation(at: expr.span, message)
  }

  /// 契约调用准入（§B/D）：目标声明带 `unsafe` 标记时要求 unsafe 上下文。
  /// 缺席登记 = 无标记 = 安全。
  func requireUnsafeForCall(_ defId: DefId, name: String, span: SourceSpan) throws {
    guard context.defIsUnsafe(defId) else {
      return
    }
    try requireUnsafeOperation(at: span, UnsafeMessages.unsafeCall(name))
  }

  /// 外部全局量访问准入（§B4）。
  func requireUnsafeForGlobal(_ defId: DefId, name: String, span: SourceSpan) throws {
    guard context.defIsUnsafe(defId) else {
      return
    }
    try requireUnsafeOperation(at: span, UnsafeMessages.unsafeGlobal(name))
  }

  /// 方法值禁令：实例方法名站在值位（非被调用）不是函数值——两侧同文案干净
  /// 拒绝（消掉种子 MIR fatal panic 与 koralc 的坏 C）；方法值×witness 的支持
  /// 另立项。调用位由 B1 把关，不在这里报。R6 的 `let unsafe` 函数作值是另一
  /// 族（自由函数 / 静态名，标识符与类型成员路径报）。
  func reportMethodAsValue(
    _ projected: TypedExpressionNode, name: String, preferMethods: Bool
  ) throws -> Bool {
    guard !preferMethods else {
      return false
    }
    switch projected {
    case .methodReference, .traitMethodPlaceholder:
      break
    default:
      return false
    }
    try handleError(SemanticError(.generic("Method '\(name)' cannot be used as a function value"), span: currentSpan))
    // The reference neutralises the projection after the ban (a failed
    // stand-in), so no follow-on mismatch rides on the banned value.
    return true
  }

  /// 裸指针触内存（解引用 / 投影 / 下标）要把关吗？（§C 表）
  /// 指向不透明类型时另有报错，不叠第二条。
  func rawPointerNeedsUnsafe(_ t: Type) -> Bool {
    switch t {
    case .pointer(let element), .mutablePointer(let element):
      if case .opaque = element {
        return false
      }
      return true
    default:
      return false
    }
  }

  // MARK: - Object-lock borrow ban (concurrency-design.md)

  /// Strip reference/pointer shells before probing the owner type (the same
  /// rule as the MIR side's `lockOwnerProbeType`).
  func lockProbeOwnerIsLocked(_ t: Type) -> Bool {
    var current = t
    while true {
      switch current {
      case .reference(let inner), .mutableReference(let inner), .borrowedReference(let inner),
           .mutableBorrowedReference(let inner), .weakReference(let inner),
           .mutableWeakReference(let inner), .pointer(let inner), .mutablePointer(let inner):
        current = inner
      default:
        return context.isLockedType(current)
      }
    }
  }

  func lockedSourceRootName(_ expr: ExpressionNode) -> String? {
    switch expr {
    case .identifier(let name, _):
      return name
    case .memberPath(let base, _, _):
      return lockedSourceRootName(base)
    case .addressOfExpression(let inner, _, _),
         .ptrExpression(let inner, _, _),
         .derefExpression(let inner, _),
         .unsafeDerefExpression(let inner, _):
      return lockedSourceRootName(inner)
    default:
      return nil
    }
  }

  func lockedTypedRootName(_ expr: TypedExpressionNode) -> String? {
    switch expr {
    case .variable(let symbol):
      return context.getName(symbol.defId)
    case .memberPath(let base, _):
      return lockedTypedRootName(base)
    case .referenceExpression(let inner, _),
         .ptrExpression(let inner, _),
         .derefExpression(let inner, _),
         .unsafeDerefExpression(let inner, _):
      return lockedTypedRootName(inner)
    default:
      return nil
    }
  }

  func lockedFieldIsMutable(_ ownerType: Type, fieldName: String) -> Bool {
    var owner = ownerType
    while true {
      switch owner {
      case .reference(let inner), .mutableReference(let inner),
           .borrowedReference(let inner), .mutableBorrowedReference(let inner),
           .weakReference(let inner), .mutableWeakReference(let inner),
           .pointer(let inner), .mutablePointer(let inner):
        owner = inner
      default:
        break
      }
      if case .structure(let defId) = owner {
        break
      }
      if case .genericStruct(let defId, _) = owner {
        break
      }
      break
    }
    switch owner {
    case .structure(let defId):
      return context.getStructMembers(defId)?.first(where: { $0.name == fieldName })?.mutable ?? false
    case .genericStruct(let templateDefId, _):
      return context.getStructMembers(templateDefId)?.first(where: { $0.name == fieldName })?.mutable ?? false
    default:
      return false
    }
  }

  func reportLockedMutableFieldAccess(
    ownerType: Type,
    fieldName: String,
    rootName: String?,
    span: SourceSpan
  ) throws {
    if !lockedFieldIsMutable(ownerType, fieldName: fieldName) {
      return
    }
    if !lockProbeOwnerIsLocked(ownerType) {
      return
    }
    if let rootName, lockedBinderNames.contains(rootName) {
      return
    }
    try handleError(SemanticError(
      .generic("Mutable field '\(fieldName)' of a 'sendable mutable' object can only be accessed by its 'locked ... as name in ...' binder"),
      span: span
    ))
  }

  /// `&x.f` would bypass the object lock (concurrency-design.md): taking the
  /// address of a field of a safe `sendable mutable` object is banned -- the
  /// pointer handed to FFI could be used for unsynchronized reads and writes.
  /// The check covers the whole owner chain of the addressed path (`&a.b.c`:
  /// a or a.b locked => banned); reference/pointer shells are stripped first
  /// (`&r.f`'s field owner is still the referenced object).
  func reportLockedFieldAddressOf(_ inner: TypedExpressionNode, span: SourceSpan) throws {
    guard case .memberPath(let base, let path) = inner, !path.isEmpty else {
      return
    }
    if lockProbeOwnerIsLocked(base.type) {
      try handleError(SemanticError(
        .generic("Cannot take the address of a field of a 'sendable mutable' object"),
        span: span
      ))
      return
    }
    var index = 0
    while index + 1 < path.count {
      if lockProbeOwnerIsLocked(path[index].type) {
        try handleError(SemanticError(
          .generic("Cannot take the address of a field of a 'sendable mutable' object"),
          span: span
        ))
        return
      }
      index += 1
    }
  }

  /// Implicit shape of the borrow ruling (value -> reference adaptation at
  /// argument positions, receiver positions, etc.): the implicit borrow of a
  /// locked field leaks the field's address to the borrower -- the same
  /// escape hatch `&x.f` opens -- and is banned with the same diagnostic.
  /// The explicit `&` form is checked in the ptr-expression case; this covers
  /// every borrow formed by type adaptation.
  func reportLockedFieldBorrowOf(
    _ expr: TypedExpressionNode,
    expectedType: Type,
    span: SourceSpan
  ) throws {
    let expectedIsRefLike: Bool
    switch expectedType {
    case .reference, .mutableReference, .borrowedReference, .mutableBorrowedReference:
      expectedIsRefLike = true
    default:
      expectedIsRefLike = false
    }
    guard expectedIsRefLike else {
      return
    }
    // An already address-shaped expression (a reference/pointer-typed field,
    // say) only passes through or is re-typed -- no new borrow of the field
    // slot forms; the pointer stored in the field points elsewhere, unrelated
    // to the locked object's payload.
    switch expr.type {
    case .reference, .mutableReference, .borrowedReference, .mutableBorrowedReference,
         .pointer, .mutablePointer:
      return
    default:
      break
    }
    guard case .memberPath(let base, let path) = expr else {
      return
    }
    var banned = !path.isEmpty && lockProbeOwnerIsLocked(base.type)
    var index = 0
    while !banned && index + 1 < path.count {
      banned = lockProbeOwnerIsLocked(path[index].type)
      index += 1
    }
    if banned {
      try handleError(SemanticError(
        .generic("Cannot take the address of a field of a 'sendable mutable' object"),
        span: span
      ))
    }
  }

  /// Where a typed expression was written. `expr.span` when it knows;
  /// otherwise the walk below finds the nearest subtree that does -- the same
  /// answer the type checker's own diagnostics blame (mirrors koralc's
  /// `typed_expr_span_at`).
  func typedExprSpan(of expr: TypedExpressionNode) -> SourceSpan {
    if expr.span.isKnown {
      return expr.span
    }
    switch expr {
    case .variable(let symbol):
      return context.getSpan(symbol.defId) ?? .unknown
    case .castExpression(let inner, _, _),
         .notExpression(let inner, _),
         .bitwiseNotExpression(let inner, _),
         .referenceExpression(let inner, _),
         .ptrExpression(let inner, _),
         .derefExpression(let inner, _),
         .unsafeDerefExpression(let inner, _):
      return typedExprSpan(of: inner)
    case .arithmeticExpression(let left, _, _, _, _),
         .wrappingArithmeticExpression(let left, _, _, _, _),
         .comparisonExpression(let left, _, _, _),
         .bitwiseExpression(let left, _, _, _, _),
         .andExpression(let left, _, _),
         .orExpression(let left, _, _):
      return typedExprSpan(of: left)
    case .isExpression(let subject, _, _),
         .isNotExpression(let subject, _, _):
      let subjectSpan = typedExprSpan(of: subject)
      return subjectSpan.isKnown ? subjectSpan : .unknown
    case .call(let callee, _, _):
      return typedExprSpan(of: callee)
    case .memberPath(let source, _):
      return typedExprSpan(of: source)
    case .methodReference(let base, let method, _, _, _):
      let baseSpan = typedExprSpan(of: base)
      return baseSpan.isKnown ? baseSpan : (context.getSpan(method.defId) ?? .unknown)
    case .ifExpression(let condition, _, _, _),
         .ifPatternExpression(let condition, _, _, _, _, _):
      return typedExprSpan(of: condition)
    case .whenExpression(let subject, _, _):
      return typedExprSpan(of: subject)
    case .lambdaExpression(_, _, let body, _):
      return typedExprSpan(of: body)
    case .blockExpression(let statements, let tailExpression, _):
      if statements.isEmpty {
        if let tail = tailExpression {
          return typedExprSpan(of: tail)
        }
        return .unknown
      }
      // Typed statements carry no spans in this compiler (the span was
      // dropped at construction); the block answers unknown.
      return .unknown
    case .typeConstruction(let identifier, _, let arguments, _):
      let typeSpan = context.getSpan(identifier.defId) ?? .unknown
      if typeSpan.isKnown {
        return typeSpan
      }
      if let first = arguments.first {
        return typedExprSpan(of: first)
      }
      return .unknown
    case .enumConstruction(_, _, let arguments):
      if let first = arguments.first {
        return typedExprSpan(of: first)
      }
      return .unknown
    case .traitMethodPlaceholder(_, _, let methodDefId, _, let base, _, _):
      let baseSpan = typedExprSpan(of: base)
      return baseSpan.isKnown ? baseSpan : (context.getSpan(methodDefId) ?? .unknown)
    case .traitObjectConversion(let inner, _, _, _, _, _):
      return typedExprSpan(of: inner)
    default:
      return .unknown
    }
  }

  /// 检查是否有收集到的错误
  var hasCollectedErrors: Bool {
    return diagnosticCollector.hasErrors()
  }
  
  /// 获取所有收集到的诊断信息
  func getCollectedDiagnostics() -> [Diagnostic] {
    return diagnosticCollector.getDiagnostics()
  }
  
  /// 清空收集到的诊断信息
  func clearDiagnostics() {
    diagnosticCollector.clear()
  }

  // MARK: - Receiver Method Metadata

  func isReceiverStyleMethodParameters(_ parameters: [(name: String, mutable: Bool, type: TypeNode, named: Bool, defaultValue: ExpressionNode?)]) -> Bool {
    guard let first = parameters.first else { return false }
    return first.name == "self"
  }

  func registerReceiverStyleMethod(
    _ symbol: Symbol,
    parameters: [(name: String, mutable: Bool, type: TypeNode, named: Bool, defaultValue: ExpressionNode?)],
    declaredName: String? = nil,
    owner: ReceiverMethodOwner? = nil,
    conformanceTraitName: String? = nil,
    conformanceTraitDefId: DefId? = nil,
    traitMethodDefId: DefId? = nil,
    traitMethodParameters: [(name: String, mutable: Bool, type: TypeNode, named: Bool, defaultValue: ExpressionNode?)]? = nil
  ) {
    let labelName = declaredName ?? context.getName(symbol.defId) ?? ""
    // A trait implementation may not declare its own defaults (the conformance
    // rules forbid it), so the defaults a call fills come from the TRAIT
    // method's signature -- which is a declaration node like any other. The
    // impl's parameters carry none; merge the trait's in by parameter name.
    var traitDefaults: [String: ExpressionNode] = [:]
    let traitParams: [(name: String, mutable: Bool, type: TypeNode, named: Bool, defaultValue: ExpressionNode?)]? = {
      if let traitMethodParameters { return traitMethodParameters }
      if let traitName = conformanceTraitName {
        return visibleTraitInfo(traitName)?.methods.first(where: { $0.name == labelName })?.parameters
      }
      return nil
    }()
    if let traitParams {
      for p in traitParams {
        if let d = p.defaultValue {
          traitDefaults[p.name] = d
        }
      }
    }
    func callParamMeta(from parameters: [(name: String, mutable: Bool, type: TypeNode, named: Bool, defaultValue: ExpressionNode?)])
      -> [(name: String, named: Bool, defaultValue: ExpressionNode?)] {
      return parameters.map { p in
        (name: p.name, named: p.named, defaultValue: p.defaultValue ?? traitDefaults[p.name])
      }
    }

    // Store named parameter info for call-site validation
    functionNamedParams[symbol.defId] = callParamMeta(from: parameters)

    // Method `DefId`s are shared with same-named methods on other types, so also
    // key the labels by owner identity + method name.
    // Keyed by the owner's IDENTITY (`methodLabelKey`). It used to use the
    // owner's spelling, which is not unique across modules.
    let labelOwner: String? = {
      switch owner {
      case .concreteType(let ownerType): return methodLabelKey(ownerType)
      case .extensionTemplate(let ownerDefId): return MethodOwner.decl(ownerDefId).display
      case nil: return nil
      }
    }()
    if let labelOwner {
      methodParamLabels[labelOwner, default: [:]][labelName] = callParamMeta(from: parameters)
    }
    
    if isReceiverStyleMethodParameters(parameters) {
      receiverStyleMethodDefIds.insert(symbol.defId.id)
      let resolvedName: String
      if let declaredName {
        resolvedName = declaredName
      } else {
        resolvedName = context.getName(symbol.defId) ?? ""
      }
      // For trait implementations, the impl method's DefId IS the trait method's
      // DefId (both come from `methodSymbolDefId(traitName, methodName)`). If
      // `traitMethodDefId` wasn't passed, default it to the symbol's own DefId
      // so the dual-key registration works.
      let resolvedTraitMethodDefId: DefId? = {
        if let traitMethodDefId { return traitMethodDefId }
        if conformanceTraitName != nil { return symbol.defId }
        return nil
      }()
      receiverMethodDispatchByDefId[symbol.defId] = ReceiverMethodDispatchInfo(
        methodDefId: symbol.defId,
        methodName: resolvedName,
        owner: owner,
        conformanceTraitName: conformanceTraitName,
        conformanceTraitDefId: conformanceTraitDefId,
        traitMethodDefId: resolvedTraitMethodDefId
      )
    } else {
      receiverStyleMethodDefIds.remove(symbol.defId.id)
      receiverMethodDispatchByDefId.removeValue(forKey: symbol.defId)
    }
  }

  /// Cache key for a method's parameter labels: the owner's IDENTITY.
  ///
  /// Method `DefId`s can be shared across same-named methods, so labels are
  /// keyed by owner + method name. The owner key must be an identity -- two
  /// same-named types from different modules would otherwise share labels.
  public func methodLabelKey(_ t: Type) -> String {
    return context.methodOwner(of: t).display
    }

  /// The declaration key of a method on `t` for DefId minting: the owner
  /// identity PLUS the owner's instantiation arguments, so two `given` blocks
  /// naming the same method on two INSTANTIATIONS of one generic type
  /// (`given List[Int] { m }` / `given List[Rune] { m }`) mint two DefIds --
  /// they are two declarations, unlike a generic given's shared template
  /// declaration identity (rustc's `Instance` forking). Mirrors koralc's
  /// `members_with_def_ids` key.
  public func methodInstanceOwnerKey(_ t: Type) -> String {
    let pair = context.methodOwnerAndArgs(of: t)
    guard !pair.args.isEmpty else { return methodLabelKey(t) }
    var hasher = Hasher()
    for arg in pair.args {
      hasher.combine(arg)
    }
    return "\(methodLabelKey(t))#args\(hasher.finalize())"
    }

  /// The registry key for a method: the same identity `registerReceiverStyleMethod`
  /// uses for its per-method label tables.
  func methodOwnerKey(_ owner: ReceiverMethodOwner?, traitName: String? = nil) -> String {
    switch owner {
    case .concreteType(let ownerType): return methodLabelKey(ownerType)
    case .extensionTemplate(let ownerDefId): return MethodOwner.decl(ownerDefId).display
    case nil: return traitName ?? ""
    }
  }

  func isReceiverStyleMethod(_ symbol: Symbol) -> Bool {
    receiverStyleMethodDefIds.contains(symbol.defId.id)
  }

  func isMutableNominalReceiverType(_ type: Type) -> Bool {
    switch type {
    case .structure(let defId):
      return context.isTypeMutable(defId)
    case .genericStruct(let tplDefId, _):
      // Identity only: the template's declaration says whether it is mutable.
      // Falling back to re-resolving the spelling would let a same-named type
      // from another module answer for this one.
      if currentScope.genericStructTemplate(defId: tplDefId)?.isMutable == true {
        return true
      }
      return context.isTypeMutable(tplDefId)
    default:
      return false
    }
  }

  func supportsIdentityComparison(_ type: Type) -> Bool {
    switch type {
    case .structure(let defId):
      return context.isTypeMutable(defId)
    case .genericStruct(let templateDefId, _):
      return currentScope.genericStructTemplate(defId: templateDefId)?.isMutable == true
        || context.isTypeMutable(templateDefId)
    case .traitObject:
      return true
    case .reference(let inner), .mutableReference(let inner):
      if case .traitObject = inner {
        return true
      }
      return false
    default:
      return false
    }
  }

  func adjustReceiverParameterType(
    paramName: String,
    resolvedType: Type,
    receiverMutable: Bool
  ) -> Type {
    _ = receiverMutable
    _ = paramName
    return resolvedType
  }

  func passKindForResolvedParameter(
    paramName: String,
    type: Type,
    receiverMutable: Bool
  ) -> PassKind {
    if paramName == "self" && receiverMutable {
      return .byMutRef
    }
    return passKindForParameterType(type)
  }

  func variableKindForResolvedParameter(
    paramName: String,
    mutable: Bool,
    type: Type,
    receiverMutable: Bool
  ) -> VariableKind {
    if paramName == "self" && receiverMutable {
      return .MutableValue
    }
    return variableKindForParameter(mutable: mutable, type: type)
  }

  func variableKindForParameter(mutable: Bool, type: Type) -> VariableKind {
    switch passKindForParameterType(type) {
    case .byMutRef:
      return .MutableReference
    case .byRef:
      return .Reference
    case .byVal:
      return mutable ? .MutableValue : .Value
    }
  }

  // MARK: - Conformance Key Canonicalization

  private func conformanceTypeKey(_ type: Type, mode: ConformanceKeyMode) -> ConformanceTypeKey {
    switch type {
    case .int:
      return .int
    case .int8:
      return .int8
    case .int16:
      return .int16
    case .int32:
      return .int32
    case .int64:
      return .int64
    case .uint:
      return .uint
    case .uint8:
      return .uint8
    case .uint16:
      return .uint16
    case .uint32:
      return .uint32
    case .uint64:
      return .uint64
    case .wrappingInt:
      return .wrappingInt
    case .wrappingInt8:
      return .wrappingInt8
    case .wrappingInt16:
      return .wrappingInt16
    case .wrappingInt32:
      return .wrappingInt32
    case .wrappingInt64:
      return .wrappingInt64
    case .wrappingUInt:
      return .wrappingUInt
    case .wrappingUInt8:
      return .wrappingUInt8
    case .wrappingUInt16:
      return .wrappingUInt16
    case .wrappingUInt32:
      return .wrappingUInt32
    case .wrappingUInt64:
      return .wrappingUInt64
    case .float32:
      return .float32
    case .float64:
      return .float64
    case .bool:
      return .bool
    case .void:
      return .void
    case .never:
      return .never
    case .structure(let defId):
      return .structure(defId: defId)
    case .`enum`(let defId):
      return .`enum`(defId: defId)
    case .opaque(let defId):
      return .opaque(defId: defId)
    case .genericParameter:
      return .anyGeneric
    case .genericStruct(let defId, let args):
      if mode == .wildcardReceiver {
        return .genericStruct(templateDefId: defId, args: Array(repeating: .anyGeneric, count: args.count))
      }
      if mode == .wildcardTraitArg {
        return .genericStruct(templateDefId: defId, args: args.map { conformanceTypeKey($0, mode: .wildcardTraitArg) })
      }
      return .genericStruct(templateDefId: defId, args: args.map { conformanceTypeKey($0, mode: .exact) })
    case .genericEnum(let defId, let args):
      if mode == .wildcardReceiver {
        return .genericEnum(templateDefId: defId, args: Array(repeating: .anyGeneric, count: args.count))
      }
      if mode == .wildcardTraitArg {
        return .genericEnum(templateDefId: defId, args: args.map { conformanceTypeKey($0, mode: .wildcardTraitArg) })
      }
      return .genericEnum(templateDefId: defId, args: args.map { conformanceTypeKey($0, mode: .exact) })
    case .pointer(let element):
      if mode == .wildcardReceiver {
        return .pointer(element: .anyGeneric)
      }
      if mode == .wildcardTraitArg {
        return .pointer(element: conformanceTypeKey(element, mode: .wildcardTraitArg))
      }
      return .pointer(element: conformanceTypeKey(element, mode: .exact))
    case .mutablePointer(let element):
      if mode == .wildcardReceiver {
        return .mutablePointer(element: .anyGeneric)
      }
      if mode == .wildcardTraitArg {
        return .mutablePointer(element: conformanceTypeKey(element, mode: .wildcardTraitArg))
      }
      return .mutablePointer(element: conformanceTypeKey(element, mode: .exact))
    case .reference(let inner):
      let nextMode: ConformanceKeyMode
      switch mode {
      case .wildcardReceiver:
        nextMode = .wildcardReceiver
      case .wildcardTraitArg:
        nextMode = .wildcardTraitArg
      case .exact:
        nextMode = .exact
      }
      return .reference(inner: conformanceTypeKey(inner, mode: nextMode))
    case .mutableReference(let inner):
      let nextMode: ConformanceKeyMode
      switch mode {
      case .wildcardReceiver:
        nextMode = .wildcardReceiver
      case .wildcardTraitArg:
        nextMode = .wildcardTraitArg
      case .exact:
        nextMode = .exact
      }
      return .mutableReference(inner: conformanceTypeKey(inner, mode: nextMode))
    case .borrowedReference(let inner):
      let nextMode: ConformanceKeyMode
      switch mode {
      case .wildcardReceiver:
        nextMode = .wildcardReceiver
      case .wildcardTraitArg:
        nextMode = .wildcardTraitArg
      case .exact:
        nextMode = .exact
      }
      return .reference(inner: conformanceTypeKey(inner, mode: nextMode))
    case .mutableBorrowedReference(let inner):
      let nextMode: ConformanceKeyMode
      switch mode {
      case .wildcardReceiver:
        nextMode = .wildcardReceiver
      case .wildcardTraitArg:
        nextMode = .wildcardTraitArg
      case .exact:
        nextMode = .exact
      }
      return .mutableReference(inner: conformanceTypeKey(inner, mode: nextMode))
    case .weakReference(let inner):
      let nextMode: ConformanceKeyMode
      switch mode {
      case .wildcardReceiver:
        nextMode = .wildcardReceiver
      case .wildcardTraitArg:
        nextMode = .wildcardTraitArg
      case .exact:
        nextMode = .exact
      }
      return .weakReference(inner: conformanceTypeKey(inner, mode: nextMode))
    case .mutableWeakReference(let inner):
      let nextMode: ConformanceKeyMode
      switch mode {
      case .wildcardReceiver:
        nextMode = .wildcardReceiver
      case .wildcardTraitArg:
        nextMode = .wildcardTraitArg
      case .exact:
        nextMode = .exact
      }
      return .mutableWeakReference(inner: conformanceTypeKey(inner, mode: nextMode))
    case .traitObject(let defId, let typeArgs, _):
      if mode == .wildcardTraitArg {
        return .traitObject(traitDefId: defId, typeArgs: typeArgs.map { conformanceTypeKey($0, mode: .wildcardTraitArg) })
      }
      return .traitObject(traitDefId: defId, typeArgs: typeArgs.map { conformanceTypeKey($0, mode: .exact) })
    default:
      return .fallback(description: type.description)
    }
  }

  func exactConformanceTypeKey(_ type: Type) -> ConformanceTypeKey {
    conformanceTypeKey(type, mode: .exact)
  }

  func wildcardConformanceReceiverKey(_ type: Type) -> ConformanceTypeKey {
    conformanceTypeKey(type, mode: .wildcardReceiver)
  }

  func wildcardConformanceTraitArgKey(_ type: Type) -> ConformanceTypeKey {
    conformanceTypeKey(type, mode: .wildcardTraitArg)
  }

  private func conformanceTypeKeyMatches(_ pattern: ConformanceTypeKey, _ actual: ConformanceTypeKey) -> Bool {
    if pattern == .anyGeneric {
      return true
    }

    switch (pattern, actual) {
    case (.int, .int),
         (.int8, .int8),
         (.int16, .int16),
         (.int32, .int32),
         (.int64, .int64),
         (.uint, .uint),
         (.uint8, .uint8),
         (.uint16, .uint16),
         (.uint32, .uint32),
         (.uint64, .uint64),
         (.wrappingInt, .wrappingInt),
         (.wrappingInt8, .wrappingInt8),
         (.wrappingInt16, .wrappingInt16),
         (.wrappingInt32, .wrappingInt32),
         (.wrappingInt64, .wrappingInt64),
         (.wrappingUInt, .wrappingUInt),
         (.wrappingUInt8, .wrappingUInt8),
         (.wrappingUInt16, .wrappingUInt16),
         (.wrappingUInt32, .wrappingUInt32),
         (.wrappingUInt64, .wrappingUInt64),
         (.float32, .float32),
         (.float64, .float64),
         (.bool, .bool),
         (.void, .void),
         (.never, .never):
      return true

    case (.structure(let lhs), .structure(let rhs)),
         (.`enum`(let lhs), .`enum`(let rhs)),
         (.opaque(let lhs), .opaque(let rhs)):
      return lhs == rhs

    // Identity: the template's DECLARATION, not its spelling.
    case (.genericStruct(let lDefId, let lArgs), .genericStruct(let rDefId, let rArgs)),
         (.genericEnum(let lDefId, let lArgs), .genericEnum(let rDefId, let rArgs)):
      guard lDefId == rDefId, lArgs.count == rArgs.count else {
        return false
      }
      return zip(lArgs, rArgs).allSatisfy { conformanceTypeKeyMatches($0, $1) }

    case (.pointer(let l), .pointer(let r)),
         (.pointer(let l), .mutablePointer(let r)),
         (.mutablePointer(let l), .mutablePointer(let r)),
         (.reference(let l), .reference(let r)),
         (.reference(let l), .mutableReference(let r)),
         (.mutableReference(let l), .mutableReference(let r)),
         (.weakReference(let l), .weakReference(let r)),
         (.weakReference(let l), .mutableWeakReference(let r)),
         (.mutableWeakReference(let l), .mutableWeakReference(let r)):
      return conformanceTypeKeyMatches(l, r)

    case (.traitObject(let traitDefId, let lArgs), .traitObject(let actualTraitDefId, let rArgs)):
      // Compare DECLARATIONS. The second arm used to discard its DefId with `_`
      // and then compare the first one to itself, which never rejected a
      // mismatch (rustc: `Ty::Adt` identity is its `&AdtDef`).
      guard traitDefId == actualTraitDefId, lArgs.count == rArgs.count else {
        return false
      }
      return zip(lArgs, rArgs).allSatisfy { conformanceTypeKeyMatches($0, $1) }

    case (.fallback(let lhs), .fallback(let rhs)):
      return lhs == rhs

    default:
      return false
    }
  }

  private func conformanceKeyMatches(_ pattern: ConformanceKey, _ actual: ConformanceKey) -> Bool {
    // Identity is the trait's declaration, not its spelling.
    guard pattern.traitDefId == actual.traitDefId else {
      return false
    }
    guard conformanceTypeKeyMatches(pattern.selfType, actual.selfType) else {
      return false
    }
    guard pattern.traitTypeArgs.count == actual.traitTypeArgs.count else {
      return false
    }
    return zip(pattern.traitTypeArgs, actual.traitTypeArgs).allSatisfy { conformanceTypeKeyMatches($0, $1) }
  }

  func traitConformanceCacheKey(selfType: Type, traitRef: CanonicalTraitRef) -> String {
    "\(selfType):\(traitRef.cacheKey)"
  }

  // MARK: - Std flow-typing lang items

  /// Std's `Option` and `Result`, resolved once from their spellings.
  ///
  /// `and then` / `or else` / `or return` are defined over exactly these two
  /// shapes -- that is a language rule. Everything that asks "is this std's
  /// Option?" must compare the DECLARATION identity afterwards, so a user type
  /// also named `Option` (which the test suite contains) is a different type and
  /// does not silently gain monadic treatment.
  var stdOptionEnumDefId: DefId? {
    defIdMap.lookupGenericEnumTemplateDefId(modulePath: ["Std"], name: "Option")
  }

  var stdResultEnumDefId: DefId? {
    defIdMap.lookupGenericEnumTemplateDefId(modulePath: ["Std"], name: "Result")
  }

  /// Std's `Error` trait -- what `Result`'s failure case carries. Resolved once
  /// by (module, name); a user trait named `Error` is a different trait.
  var stdErrorTraitDefId: DefId? {
    qualifiedTraits[qualifiedTraitKey("Error", modulePath: ["Std"])]?.defId
  }

  /// Std's `Option` payload type, if `type` is std's `Option`.
  func stdOptionInner(_ type: Type) -> Type? {
    guard case .genericEnum(let defId, let args) = type,
          defId == stdOptionEnumDefId, args.count == 1 else { return nil }
    return args[0]
  }

  /// Std's `Result` ok-type, if `type` is std's `Result`.
  func stdResultInner(_ type: Type) -> Type? {
    guard case .genericEnum(let defId, let args) = type,
          defId == stdResultEnumDefId, args.count == 1 else { return nil }
    return args[0]
  }

  /// The std `Drop` trait's declaration identity.
  ///
  /// A LANG ITEM: resolved from the unique `(module, name)` pair, never from the
  /// bare spelling. Every later recognition compares identities, so a
  /// user-declared trait also named `Drop` is a different trait and is never
  /// mistaken for the protocol the compiler implements drop glue for.
  /// (rustc: `rustc_hir::LangItem::Drop`.) This is the same slot CodeGen,
  /// MIRLowerer and the Monomorphizer read -- there is one resolver, not four.
  var stdDropTraitDefId: DefId? {
    context.stdDropTraitDefId
  }

  /// Whether `defId` is the std `Drop` trait.
  func isStdDropTrait(_ defId: DefId?) -> Bool {
    guard let defId, let std = stdDropTraitDefId else { return false }
    return defId == std
  }

  /// Resolve a bound's trait spelling to its declaration identity.
  ///
  /// Bounds leave the parser with `.invalid` identity, because the parser has
  /// no symbol table. This is the boundary where the spelling becomes a
  /// declaration; after it, comparisons use the identity. Mirrors bootstrap's
  /// `resolve_constraint_bound`.
  func resolveBound(_ bound: Bound) -> Bound {
    switch bound {
    case .trait(let defId, let name, let args):
      guard !defId.isValid else { return bound }
      let visibleDefId = visibleTraitInfo(name)?.defId
      let declarationMatches = traitDeclsByDefId.values.filter { $0.name == name }
      let resolvedDefId = visibleDefId
        ?? (declarationMatches.count == 1 ? declarationMatches[0].defId : nil)
        ?? .invalid
      return .trait(defId: resolvedDefId, name: name, args: args)
    case .mutable:
      return .mutable
    case .foreign:
      return .foreign
    case .sendable:
      return .sendable
    }
  }

  /// Stamp every trait bound of a generic declaration's type parameters with
  /// its declaration identity, IN the declaring module's context.
  ///
  /// Templates must carry their bounds' identities from the moment they are
  /// registered (bootstrap's `to_template_type_params` does exactly this): a
  /// bound left as a bare spelling would have to be re-resolved at every use
  /// site, and a CALLER that never imports the trait -- or imports it under an
  /// alias -- cannot resolve it there. Resolution happens ONCE, here; every
  /// later check compares declarations.
  func stampedTypeParameters(_ typeParameters: [TypeParameterDecl]) -> [TypeParameterDecl] {
    return typeParameters.map { param in
      (name: param.name, constraints: param.constraints.map { resolveBound($0) })
    }
  }

  /// Identity of a bound, for caching and set membership: the trait
  /// declaration's identity plus the written type arguments. The spelling is
  /// not part of it, so two spellings of one trait share a cache slot and two
  /// same-named traits from different modules do not.
  func boundIdentity(_ bound: Bound) -> String {
    switch resolveBound(bound) {
    case .trait(let defId, _, let args):
      let argsStr = args.map { $0.description }.joined(separator: ",")
      return "t\(defId.id)<\(argsStr)>"
    case .mutable:
      return "m"
    case .foreign:
      return "f"
    case .sendable:
      return "s"
    }
  }

  /// Whether `bound` requires exactly the trait whose declaration is
  /// `requiredDefId`. Shape bounds require no trait and never match one.
  func boundRequires(_ bound: Bound, _ requiredDefId: DefId) -> Bool {
    guard case .trait(let defId, _, _) = resolveBound(bound) else {
      return false
    }
    return defId == requiredDefId
  }

  /// Builds a conformance key. The trait spelling is resolved to the
  /// declaration's identity here, once -- the same boundary bootstrap uses in
  /// `trait_conformance_key`. Every later comparison is on the identity.
  func conformanceKey(
    selfType: Type,
    traitName: String,
    traitDefId: DefId = .invalid,
    traitTypeArgs: [Type] = []
  ) -> ConformanceKey {
    let resolved = traitDefId.isValid ? traitDefId : (visibleTraitInfo(traitName)?.defId ?? .invalid)
    return ConformanceKey(
      selfType: exactConformanceTypeKey(selfType),
      traitDefId: resolved,
      traitName: traitName,
      traitTypeArgs: traitTypeArgs.map { exactConformanceTypeKey($0) }
    )
  }

  func hasNominalConformance(selfType: Type, traitRef: CanonicalTraitRef) -> Bool {
    nominalConformanceFailure(selfType: selfType, traitRef: traitRef) == nil
  }

  /// Why a structurally matching `given` still does not apply to the receiver:
  /// an owner type-param constraint is unmet (`.missingConstraint`), or no
  /// conformance exists at all (`.missingConformance`). `nil` = it applies.
  /// The first structural match decides, mirroring the bootstrap's
  /// `compute_generic_trait_conformance_status`.
  func nominalConformanceFailure(selfType: Type, traitRef: CanonicalTraitRef) -> NominalConformanceFailure? {
    let actual = conformanceKey(
      selfType: selfType,
      traitName: traitRef.traitName,
      traitDefId: traitRef.traitDefId,
      traitTypeArgs: traitRef.traitTypeArgs
    )
    for pattern in explicitConformances where conformanceKeyMatches(pattern, actual) {
      return ownerConstraintStatus(matching: pattern, actualSelfType: selfType)
    }
    for pattern in declaredConformances where conformanceKeyMatches(pattern, actual) {
      return ownerConstraintStatus(matching: pattern, actualSelfType: selfType)
    }
    return .missingConformance
  }

  func hasNominalConformance(selfType: Type, traitName: String, traitTypeArgs: [Type]) -> Bool {
    hasNominalConformance(
      selfType: selfType,
      traitRef: canonicalTraitRef(traitName: traitName, traitTypeArgs: traitTypeArgs)
    )
  }

  /// The origin of an earlier `given` occupying the same (self type, trait
  /// DECLARATION) as `key`, whatever type arguments the trait carries.
  ///
  /// A type conforms to a trait once -- the trait rule a non-generic duplicate
  /// `given` already gets ("Conflicting conformance ... already declared at
  /// line N"). `given Vec: Add[Int]` and `given Vec: Add[Vec]` collide exactly
  /// like two `given Point: T` do -- and two INSTANCES of one base may not
  /// split a trait between them (`given Box[Int]: Name` and
  /// `given Box[String]: Name` overlap: a lookup answers for both). The
  /// EARLIEST prior declaration is the one named, so the report never depends
  /// on set iteration order.
  func conformanceOwnerClash(in set: Set<ConformanceKey>, matching key: ConformanceKey) -> SourceSpan? {
    var best: SourceSpan? = nil
    for prior in set
    where conformanceBasesClash(prior.selfType, key.selfType) && prior.traitDefId == key.traitDefId {
      guard let origin = conformanceDeclOrigins[prior] else { continue }
      if let current = best {
        if (origin.line, origin.column) < (current.line, current.column) {
          best = origin
        }
      } else {
        best = origin
      }
    }
    return best
  }
  
  /// The BASE identity of a conformance self type: the template/declaration
  /// DefId regardless of type arguments -- `Box[Int]` and `Box[String]` share
  /// one base, so two instantiated givens of one base collide.
  private func conformanceBaseDefId(_ t: ConformanceTypeKey) -> DefId? {
    switch t {
    case .structure(let defId), .enum(let defId), .opaque(let defId):
      return defId
    case .genericStruct(let templateDefId, _), .genericEnum(let templateDefId, _):
      return templateDefId
    default:
      return nil
    }
  }

  /// Two self types clash when their bases are the same declaration; shapes
  /// with no base fall back to full-type identity.
  private func conformanceBasesClash(_ a: ConformanceTypeKey, _ b: ConformanceTypeKey) -> Bool {
    switch (conformanceBaseDefId(a), conformanceBaseDefId(b)) {
    case (.some(let x), .some(let y)):
      return x == y
    default:
      return a == b
    }
  }

  // MARK: - Pass Architecture Support
  
  /// CompilerContext - 统一查询与更新上下文
  /// 包含 DefIdMap 与类型信息，避免依赖全局可变状态
  var context = CompilerContext()

  /// DefIdMap - 管理所有定义的标识符
  /// 用于为所有符号分配唯一的 DefId
  /// **Validates: Requirements 1.1, 8.1**
  var defIdMap: DefIdMap {
    get { context.defIdMap }
    set {
      context.setDefIdMap(newValue)
      currentScope.updateDefIdMap(newValue)
    }
  }

  
  /// NameCollector 的输出（Pass 1 结果）
  /// 包含 DefIdMap，用于后续 Pass 使用
  /// **Validates: Requirements 2.1, 2.2**
  var nameCollectorOutput: NameCollectorOutput?
  
  /// TypeResolver 的输出（Pass 2 结果）
  /// **Validates: Requirements 2.1, 2.2**
  var typeResolverOutput: TypeResolverOutput?
  
  /// BodyChecker 的输出（Pass 3 结果）
  /// 包含 TypedAST 和 InstantiationRequests，用于后续阶段使用
  /// **Validates: Requirements 2.1, 2.2**
  var bodyCheckerOutput: BodyCheckerOutput?
  
  // MARK: - Module System Support
  
  /// 全局节点的源信息映射（用于多文件项目）
  /// 键是节点在 declarations 数组中的索引
  var nodeSourceInfoMap: [Int: GlobalNodeSourceInfo] = [:]
  var sourceInfoByFile: [String: GlobalNodeSourceInfo] = [:]
  
  /// 当前正在处理的节点的源文件路径（绝对路径）
  var currentSourceFile: String = "" {
    didSet {
      // Import edges are scoped to the file their `using` appears in, so
      // matching one needs to know which file is being checked.
      defIdMap.currentSourceFile = currentSourceFile
    }
  }
  
  /// 当前正在处理的节点的模块路径
  var currentModulePath: [String] = [] {
    didSet {
      // Keep the template registry module-aware so same-named generic
      // declarations from different modules keep distinct identity.
      defIdMap.currentModulePath = currentModulePath
    }
  }

  /// 当前正在处理的节点所属 package。
  /// Written-argument order stack for the evaluation-order hoist
  /// (attachArgEvalPrelude/seatTypedCallResult, ConstructorArgumentPlanning):
  /// planCallArgumentExpressions pushes the plan's written order, and the
  /// typed call construction pops it. Nested calls settle LIFO.
  var argWrittenOrderStack: [[Int]] = []
  var currentPackageID: String = "" {
    didSet {
      // The access-level rule (`DefIdMap.isDefHidden`) compares declarations
      // against the checking context's package.
      defIdMap.currentPackageID = currentPackageID
    }
  }
  
  /// 模块导入图（用于可见性检查）
  var importGraph: ImportGraph? = nil {
    didSet {
      // Ambient next to `defIdMap.currentModulePath`, for the same reason: a
      // spelling resolves through THIS module's imports, not through a global
      // name table. `Type` identity still travels on the `DefId`.
      defIdMap.currentImportGraph = importGraph
    }
  }
  
  /// 模块公开符号映射：模块路径 -> 模块公开符号信息
  /// 用于显式 using module { symbol } 导入绑定
  var moduleSymbols: [String: ModuleSymbolInfo] = [:]
  
  /// 当前正在处理的声明是否来自标准库
  /// 基于声明索引判断：索引小于 coreGlobalCount 的声明来自标准库
  var isCurrentDeclStdLib: Bool = false
  
  // MARK: - FFI Type Compatibility

  func isFfiCompatibleType(_ type: Type) -> Bool {
    switch type {
    case .int, .int8, .int16, .int32, .int64,
         .uint, .uint8, .uint16, .uint32, .uint64,
         .wrappingInt, .wrappingInt8, .wrappingInt16, .wrappingInt32, .wrappingInt64,
         .wrappingUInt, .wrappingUInt8, .wrappingUInt16, .wrappingUInt32, .wrappingUInt64,
         .float32, .float64, .bool, .void, .never:
      return true
    case .pointer(let inner), .mutablePointer(let inner):
      // A raw pointer crosses only as far as what it POINTS AT does:
      // `*Bad` hands a Koral-managed pointee to C just as much as `Bad`
      // would. `*Void` is C's `void*` and stays legal.
      return inner == .void || satisfiesForeignConstraint(inner)
    case .weakReference, .mutableWeakReference:
      return false
    case .borrowedReference, .mutableBorrowedReference:
      return false
    case .opaque:
      return true
    case .structure:
      // std's `Rune` is a nominal like `String` and never crosses: its
      // representation is the compiler's business (guide §6).
      return false
    case .`enum`, .reference, .mutableReference, .function, .genericParameter:
      return false
    case .fixedArray:
      // A bare C array parameter decays to a pointer; passing one by value
      // would not match any real prototype. Write `*T` at the boundary.
      return false
    case .genericStruct, .genericEnum, .module, .typeVariable:
      return false
    case .traitObject:
      return false
    case .error:
      return false
    case .foreignFunction:
      // A bare C function pointer crosses; its components are gated at
      // type resolution.
      return true
    }
  }

  func ffiTypeError(_ type: Type) -> String {
    switch type {
    case .structure:
      return "Koral struct types cannot be used in foreign functions"
    case .`enum`:
      return "Koral enum types cannot be used in foreign functions"
    case .reference:
      return "Managed reference types (* / *mutable) cannot be used in foreign functions"
    case .borrowedReference, .mutableBorrowedReference:
      return "Borrowed `ref` / `ref mutable` types cannot be used in foreign functions"
    case .pointer(let inner), .mutablePointer(let inner):
      return "pointee type '\(inner)' does not satisfy the 'foreign' constraint"
    case .void:
      return "a parameter cannot be 'Void' (C has no void values)"
    case .never:
      return "a parameter cannot be 'Never'"
    case .function:
      return "Function types cannot be used in foreign functions"
    case .genericParameter, .genericStruct, .genericEnum:
      return "Generic parameters cannot be used in foreign functions"
    default:
      return "Type '\(type)' is not compatible with FFI"
    }
  }
  
  /// 检查符号是否可由当前位置直接引用
  /// 
  // MARK: - Visibility Checker
  
  /// 可见性检查器实例
  /// 用于检查符号和类型的模块可见性
  /// **Validates: Requirements 6.1, 6.2, 6.3, 6.5**
  lazy var visibilityChecker = VisibilityChecker(context: context)
  
  /// 检查符号是否可由当前位置直接引用
  /// 
  /// 允许直接访问的情况：
  /// 1. 符号与当前代码在同一模块（modulePath 相同）
  /// 2. 符号通过当前文件的 using 声明显式导入
  /// 3. 符号是局部变量/参数（modulePath 为空）
  /// 
  /// 不允许直接访问的情况：
  /// 1. 符号来自未在当前文件显式导入的子模块
  /// 2. 符号来自未在当前文件显式导入的兄弟模块
  /// 3. 符号来自未在当前文件显式导入的外部模块
  func canAccessSymbolDirectly(symbolModulePath: [String], currentModulePath: [String], symbolName: String? = nil) -> Bool {
    return visibilityChecker.canAccessDirectly(
      symbolModulePath: symbolModulePath,
      currentModulePath: currentModulePath,
      currentSourceFile: currentSourceFile,
      symbolName: symbolName,
      importGraph: importGraph,
      isGenericParameter: false
    )
  }
  
  /// 书面位置则（构造位）：构造的字段/载荷类型按**写构造的文件**验可达。
  /// 泛型体/工具体在实例化单位里重打型时，构造的语法位住在他自己的文件
  /// 里，那张导入表才是义务人——不问正在检查的实例化单位（那会把被调方
  /// 的内部名字变成调用方的导入义务）。直接构造不受影响：构造所在文件
  /// 就是正在检查的文件。上下文整组切换（文件+模块+包），同声明级
  /// 重入的 ambient 切换形（checkGlobalDeclaration 的 init-cycle 路径）。
  func withConstructionSourceFile<T>(_ span: SourceSpan, _ body: () throws -> T) throws -> T {
    guard let file = span.fileName, !file.isEmpty else {
      return try body()
    }
    let outerName = currentFileName
    let outerSourceFile = currentSourceFile
    let outerModulePath = currentModulePath
    let outerPackageID = currentPackageID
    let outerTestMode = currentTestMode
    currentFileName = file
    currentSourceFile = file
    if let info = nodeSourceInfoMap.values.first(where: { $0.sourceFile == file }) {
      currentModulePath = info.modulePath
      currentPackageID = info.packageID
      currentTestMode = info.testMode
    }
    defer {
      currentFileName = outerName
      currentSourceFile = outerSourceFile
      currentModulePath = outerModulePath
      currentPackageID = outerPackageID
      currentTestMode = outerTestMode
    }
    return try body()
  }

  /// 检查类型的模块可见性
  /// 如果类型来自其它模块，必须通过当前文件的 using 声明显式导入
  ///
  /// `span` is where the type is written. A message about the type belongs at
  /// the spelling, not at whatever declaration happens to carry it.
  func checkTypeVisibility(type: Type, typeName: String, span: SourceSpan = .unknown) throws {
    // A name coming through a template's signature is not the caller's to import.
    if skipImportVisibility {
      return
    }
    // 局部类型绑定（如泛型替换、Self 绑定）不需要检查模块可见性
    let isLocalBinding = currentScope.isLocalTypeBinding(typeName)
    
    // 泛型参数不需要检查模块可见性
    let isGenericParameter = currentScope.isGenericParameter(typeName)
    
    do {
      try visibilityChecker.checkTypeVisibility(
        type: type,
        typeName: typeName,
        currentModulePath: currentModulePath,
        currentSourceFile: currentSourceFile,
        importGraph: importGraph,
        isLocalBinding: isLocalBinding,
        isGenericParameter: isGenericParameter
      )
    } catch let error as VisibilityError {
      // 转换 VisibilityError 为 SemanticError. A name used more than once
      // without its module imported is a problem at every use.
      try handleError(SemanticError(.generic(error.description), span: span.isKnown ? span : currentSpan))
    }
  }

  public init(
    ast: ASTNode,
    coreGlobalCount: Int = 0,
    coreFileName: String = "std/std.koral",
    userFileName: String = "<input>",
    importGraph: ImportGraph? = nil
  ) {
    self.ast = ast
    self.coreGlobalCount = max(0, coreGlobalCount)
    self.coreFileName = coreFileName
    self.userFileName = userFileName
    self.currentFileName = userFileName
    self.importGraph = importGraph
    self.traitDeclaredParameterDefaults = Parser.allTraitDeclaredParameterDefaults
    self.implDeclaredParameterDefaults = Parser.allImplDeclaredParameterDefaults
    SemanticErrorContext.currentFileName = userFileName
    
    SemanticErrorContext.currentCompilerContext = context
    context.defIdMap.currentImportGraph = importGraph
    self.currentScope = UnifiedScope(defIdMap: context.defIdMap)
  }
  
  /// 使用源信息初始化 TypeChecker（用于多文件项目）
  /// - Parameters:
  ///   - ast: AST 节点
  ///   - nodeSourceInfoList: 全局节点的源信息列表
  ///   - coreGlobalCount: 标准库全局节点数量
  ///   - coreFileName: 标准库文件名
  ///   - userFileName: 用户文件名（用于单文件模式的回退）
  public init(
    ast: ASTNode,
    nodeSourceInfoList: [GlobalNodeSourceInfo],
    coreGlobalCount: Int = 0,
    coreFileName: String = "std/std.koral",
    userFileName: String = "<input>",
    importGraph: ImportGraph? = nil
  ) {
    self.ast = ast
    self.coreGlobalCount = max(0, coreGlobalCount)
    self.coreFileName = coreFileName
    self.userFileName = userFileName
    self.currentFileName = userFileName
    self.importGraph = importGraph
    self.traitDeclaredParameterDefaults = Parser.allTraitDeclaredParameterDefaults
    self.implDeclaredParameterDefaults = Parser.allImplDeclaredParameterDefaults
    SemanticErrorContext.currentFileName = userFileName
    
    SemanticErrorContext.currentCompilerContext = context
    context.defIdMap.currentImportGraph = importGraph
    self.currentScope = UnifiedScope(defIdMap: context.defIdMap)

    // 构建源信息映射
    for (index, info) in nodeSourceInfoList.enumerated() {
      self.nodeSourceInfoMap[index] = info
      self.sourceInfoByFile[normalizedSourceFile(info.sourceFile)] = info
    }
  }

  func normalizedSourceFile(_ path: String) -> String {
    path.replacingOccurrences(of: "\\", with: "/").lowercased()
  }

  func sourceInfo(for sourceFile: String) -> GlobalNodeSourceInfo? {
    let key = normalizedSourceFile(sourceFile)
    if let exact = sourceInfoByFile[key] {
      return exact
    }
    return nodeSourceInfoMap.values.first {
      isSameSourceFile($0.sourceFile, sourceFile)
    }
  }

  func builtinStringType() -> Type {
    if let stringType = currentScope.lookupType("String") {
      return stringType
    }
    // Fallback: std should normally define `type String(...)`.
    let defId = getOrAllocateTypeDefId(
      name: "String",
      kind: .structure,
      access: .internal,
      modulePath: [],
      sourceFile: ""
    )
    return .structure(defId: defId)
  }

  func builtinBytesType() -> Type {
    // `Bytes` is an alias of `Block[UInt8]` (slice-design). An alias lookup
    // hands back a placeholder rather than the instance (the method-lookup
    // key then misses), so build the `Block[UInt8]` instance directly.
    return (try? blockStorageInstance(elemType: .uint8)) ?? .void
  }

  /// `[]T` / `[]mutable T` (slice-design): the builtin spelling anchors std's
  /// `Slice` / `MutSlice` templates (`protected`, unnameable -- the spelling
  /// IS the visibility). Same anchoring shape as `builtinBytesType`; the
  /// instantiation runs the generic arm's arity/constraint checks but skips
  /// the visibility gate (syntax authorizes).
  func sliceWindowInstance(resolvedInner: Type, isMutable: Bool, span: SourceSpan) throws -> Type {
    let baseName = isMutable ? "MutSlice" : "Slice"
    guard let templateDefId = stdStructTemplateDefId(baseName),
          let info = defIdMap.getGenericStructTemplateInfo(templateDefId) else {
      throw SemanticError(.generic("Undefined type: \(baseName)"), span: span)
    }
    let template = GenericStructTemplate(
      defId: templateDefId, typeParameters: info.typeParameters,
      parameters: info.parameters, isMutable: info.isMutable)
    let resolvedArgs = [resolvedInner]
    guard template.typeParameters.count == resolvedArgs.count else {
      throw SemanticError.typeMismatch(
        expected: "\(template.typeParameters.count) generic arguments",
        got: "\(resolvedArgs.count)"
      )
    }
    if !deferGenericConstraintValidation {
      try enforceGenericConstraints(typeParameters: template.typeParameters, args: resolvedArgs)
    }
    if !resolvedArgs.contains(where: { context.containsGenericParameter($0) }) {
      recordInstantiation(InstantiationRequest(
        kind: .structType(template: template, args: resolvedArgs),
        sourceLine: currentLine,
        sourceFileName: currentFileName
      ))
    }
    return .genericStruct(templateDefId: template.defId, args: resolvedArgs)
  }

  /// Slice-window template identity (slice-design): is `defId` std's
  /// `Slice` / `MutSlice` template? Identity is the DefId; the name only
  /// anchors this lookup.
  func isSliceWindowTemplate(_ defId: DefId, isMutable: Bool) -> Bool {
    let baseName = isMutable ? "MutSlice" : "Slice"
    return stdStructTemplateDefId(baseName) == defId
  }

  /// std 根模块的泛型结构模板 DefId（slice-design 的 Block/Slice/MutSlice 与
  /// Bytes 别名目标）。裸名查找漏 protected 模板（会静默落到 `.invalid`），
  /// 故走模块限定查找——与 `stdListTemplateDefId` 同一机制。
  private func stdStructTemplateDefId(_ name: String) -> DefId? {
    defIdMap.lookupGenericStructTemplateDefId(modulePath: ["Std"], name: name)
  }

  /// `Block[T]` (slice-design unified storage block): std's `Block` template
  /// instance. Same anchoring shape as `sliceWindowInstance`.
  func blockStorageInstance(elemType: Type) throws -> Type {
    guard let templateDefId = stdStructTemplateDefId("Block"),
          let info = defIdMap.getGenericStructTemplateInfo(templateDefId) else {
      throw SemanticError(.generic("Undefined type: Block"), span: currentSpan)
    }
    let template = GenericStructTemplate(
      defId: templateDefId, typeParameters: info.typeParameters,
      parameters: info.parameters, isMutable: info.isMutable)
    let resolvedArgs = [elemType]
    guard template.typeParameters.count == resolvedArgs.count else {
      throw SemanticError.typeMismatch(
        expected: "\(template.typeParameters.count) generic arguments",
        got: "\(resolvedArgs.count)"
      )
    }
    if !deferGenericConstraintValidation {
      try enforceGenericConstraints(typeParameters: template.typeParameters, args: resolvedArgs)
    }
    if !resolvedArgs.contains(where: { context.containsGenericParameter($0) }) {
      recordInstantiation(InstantiationRequest(
        kind: .structType(template: template, args: resolvedArgs),
        sourceLine: currentLine,
        sourceFileName: currentFileName
      ))
    }
    return .genericStruct(templateDefId: template.defId, args: resolvedArgs)
  }

  /// Infer the type of a rune literal. Default is Rune; coercion to UInt8 happens in coerceLiteral.
  func inferRuneLiteral(value: String) throws -> TypedExpressionNode {
    guard let runeType = currentScope.lookupType("Rune") else {
      throw SemanticError(.generic("Rune type not found. Make sure the standard library is imported."), span: currentSpan)
    }
    guard case .structure(let defId) = runeType else {
      throw SemanticError(.generic("Rune is not a struct type"), span: currentSpan)
    }
    guard let cp = singleRuneCodePoint(from: value) else {
      let count = value.unicodeScalars.count
      if count == 0 {
        throw SemanticError(.generic("Rune literal cannot be empty"), span: currentSpan)
      }
      throw SemanticError(.generic("Rune literal must contain exactly one Unicode code point, but '\(value)' contains \(count)"), span: currentSpan)
    }
    let name = context.getName(defId) ?? "Rune"
    let runeSymbol = makeLocalSymbol(name: name, type: runeType, kind: .type)
    return .typeConstruction(
      identifier: runeSymbol,
      typeArgs: nil,
      arguments: [.integerLiteral(value: String(cp), type: .uint32)],
      type: runeType
    )
  }

  func isBuiltinEqualityComparable(_ type: Type) -> Bool {
    return SemaUtils.isBuiltinEqualityComparable(type)
  }

  func isBuiltinOrderingComparable(_ type: Type) -> Bool {
    return SemaUtils.isBuiltinOrderingComparable(type)
  }

  func isIntegerScalarType(_ type: Type) -> Bool {
    return type.isIntegerType
  }

  func isFloatScalarType(_ type: Type) -> Bool {
    switch type {
    case .float32, .float64:
      return true
    default:
      return false
    }
  }

  /// Legality for the `Type(expr)` cast path: identity and numeric
  /// conversion. Pointer reinterpretation and weak/trait construction are
  /// `expr as Type` now (see `isValidAsCast`); nominal values are built by the
  /// construction path.
  func isValidExplicitCast(from: Type, to: Type) -> Bool {
    if from == to { return true }

    // Numeric casts (ints <-> ints/uints/floats and floats <-> ints/uints/floats).
    if (isIntegerScalarType(from) || isFloatScalarType(from)) && (isIntegerScalarType(to) || isFloatScalarType(to)) {
      return true
    }

    return false
  }

  /// Legality for the `expr as Type` reinterpretation rows: any pointer
  /// flavor to any pointer flavor (element-type-agnostic), `Int`/`UInt` to
  /// pointers and back, and identity. Numeric conversion and nominal
  /// construction stay on `Type(expr)`.
  func isValidAsCast(from: Type, to: Type) -> Bool {
    if from == to { return true }

    switch (from, to) {
    // Pointer reinterpretation: any pointee, any flavor, in both directions.
    case (.pointer, .pointer), (.pointer, .mutablePointer),
         (.mutablePointer, .pointer), (.mutablePointer, .mutablePointer),
         // Address <-> integer, `Int`/`UInt` only.
         (.int, .pointer), (.uint, .pointer),
         (.int, .mutablePointer), (.uint, .mutablePointer),
         (.pointer, .int), (.pointer, .uint),
         (.mutablePointer, .int), (.mutablePointer, .uint):
      return true
    default:
      return false
    }
  }

  func nextSynthSymbol(prefix: String, type: Type) -> Symbol {
    synthesizedTempIndex += 1
    let name = "__koral_\(prefix)_\(synthesizedTempIndex)"
    return makeLocalSymbol(name: name, type: type, kind: .variable(.Value))
  }
  
  // MARK: - Global Symbol Creation
  
  /// 创建带有模块信息的全局符号
  /// - Parameters:
  ///   - name: 符号名称
  ///   - type: 符号类型
  ///   - kind: 符号种类
  ///   - access: 访问修饰符
  /// - Returns: 带有模块信息和 DefId 的 Symbol
  func makeGlobalSymbol(
    name: String,
    type: Type,
    kind: SymbolKind,
    access: AccessModifier,
    preferredDefId: DefId? = nil,
    isMethod: Bool = false
  ) -> Symbol {
    let isMutable: Bool
    switch kind {
    case .variable(let varKind):
      isMutable = varKind.isMutable
    case .function, .type, .module:
      isMutable = false
    }

    return context.createSymbol(
      name: name,
      modulePath: currentModulePath,
      sourceFile: currentSourceFile,
      type: type,
      kind: kind,
      access: access,
      span: currentSpan,
      packageID: currentPackageID,
      isMutable: isMutable,
      preferredDefId: preferredDefId,
      isMethod: isMethod
    )
  }

  /// Method identity is (owner, name) -- NOT (module, name). Two same-named
  /// methods on different owners are two methods and must not share a DefId:
  /// `functionNamedParams` and `methodTypeParamsByDefId` are keyed on it, so a
  /// shared one hands one method the other's parameter labels and type-parameter
  /// bounds. This table is the single allocator, so every pass that touches the
  /// same method lands on the same DefId.
  var methodDefIdsByOwner: [String: [String: DefId]] = [:]

  func methodSymbolDefId(ownerKey: String, name: String, access: AccessModifier) -> DefId {
    if let existing = methodDefIdsByOwner[ownerKey]?[name] {
      return existing
    }
    let defId = context.allocateDefId(
      modulePath: currentModulePath,
      name: name,
      kind: .function,
      sourceFile: currentSourceFile,
      access: access,
      packageID: currentPackageID,
      span: currentSpan,
      isMethod: true
    )
    methodDefIdsByOwner[ownerKey, default: [:]][name] = defId
    return defId
  }

  /// Build a method's symbol. `ownerKey` is `methodLabelKey` of the receiver
  /// type, or a trait identity for trait-side methods -- whatever the caller
  /// already uses to key `extensionMethods`.
  func makeMethodSymbol(
    name: String,
    type: Type,
    access: AccessModifier,
    ownerKey: String,
    preferredDefId: DefId? = nil,
    typeParameters: [TypeParameterDecl] = []
  ) -> Symbol {
    // A declaration that already carries a DefId wins: that is the method's
    // identity from the pass that registered it, and re-deriving one here is
    // how the two drifted apart in the first place.
    let defId: DefId
    if let preferredDefId, preferredDefId.isValid {
      defId = preferredDefId
      methodDefIdsByOwner[ownerKey, default: [:]][name] = defId
    } else {
      defId = methodSymbolDefId(ownerKey: ownerKey, name: name, access: access)
    }
    if !typeParameters.isEmpty {
      methodTypeParamsByDefId[defId] = stampedTypeParameters(typeParameters)
      context.methodTypeParameterNames[defId] = typeParameters.map { $0.name }
    }
    if case .internal = access {
      // implicit default: no explicit spelling to record
    } else {
      writtenMethodAccessByDefId[defId] = access
    }
    return context.createSymbol(
      name: name,
      modulePath: currentModulePath,
      sourceFile: currentSourceFile,
      type: type,
      kind: .function,
      access: access,
      span: currentSpan,
      packageID: currentPackageID,
      isMutable: false,
      preferredDefId: defId,
      isMethod: true
    )
  }

  /// The access to STAMP on a `given` member when it is registered (mirror of
  /// bootstrap's `conformance_member_registration_access`).
  ///
  /// A trait REQUIREMENT implementation is registered at the requirement's
  /// level -- the level of the trait that DECLARES it, because a requirement
  /// has no modifier slot of its own (接口件随容器). A tool/entity member of
  /// `given Trait { ... }` is part of the trait's interface the same way and
  /// takes the trait's level. A written modifier is checked at the declaration
  /// site to EQUAL that level (or be omitted), so the registration can take
  /// the level unconditionally. An inherent given member (no trait) keeps its
  /// own annotation, like any other method.
  func registeredGivenMemberAccess(
    traitDefId: DefId?,
    methodName: String,
    ownAccess: AccessModifier
  ) -> AccessModifier {
    guard let traitDefId else { return ownAccess }
    if let requirements = try? flattenedTraitMethods(forDefId: traitDefId),
      let requirement = requirements[methodName]
    {
      return requirement.access
    }
    if let traitInfo = traitDeclsByDefId[traitDefId] {
      return traitInfo.access
    }
    return ownAccess
  }

  /// The conformance/tool member visibility rule (traits-and-givens.md): a
  /// member that implements a trait requirement -- or joins the trait's
  /// interface from a tool block -- takes the requirement's level. Omitted
  /// inherits; a written modifier must EQUAL it, narrower or wider alike.
  /// Mirror of the bootstrap checks in `check_conformance_in_module` and
  /// `register_trait_tool_block`.
  func checkRequirementImplAccess(
    methodName: String,
    written: AccessModifier,
    expected: AccessModifier,
    span: SourceSpan
  ) throws {
    if case .internal = written { return }
    if written != expected {
      throw SemanticError(.generic(
        "Cannot implement requirement '\(methodName)' with a '\(written)' method: the requirement's access level is '\(expected)'."
      ), span: span)
    }
  }

  func registeredMethodDeclaration(
    _ method: MethodDeclaration,
    access: AccessModifier? = nil,
    ownerKey: String = ""
  ) -> MethodDeclaration {
    let resolvedAccess = access ?? method.access
    let defId = method.defId.isValid
      ? method.defId
      : methodSymbolDefId(ownerKey: ownerKey, name: method.name, access: resolvedAccess)
    methodDefIdsByOwner[ownerKey, default: [:]][method.name] = defId
    // A method's own type parameters are stamped like the template's: the
    // bound's spelling becomes a DECLARATION here, in the declaring module's
    // context, and every later check compares identities (bootstrap's
    // `to_template_type_params`).
    let stampedParams = stampedTypeParameters(method.typeParameters)
    if !stampedParams.isEmpty {
      methodTypeParamsByDefId[defId] = stampedParams
    }
    if method.isUnsafe {
      context.recordUnsafeDef(defId)
    }
    return MethodDeclaration(
      name: method.name,
      typeParameters: stampedParams,
      parameters: method.parameters,
      returnType: method.returnType,
      body: method.body,
      access: resolvedAccess,
      isUnsafe: method.isUnsafe,
      defId: defId
    )
  }

  /// 获取或分配类型定义的 DefId
  /// - Parameters:
  ///   - name: 类型名称
  ///   - kind: 类型种类（struct/enum/trait）
  ///   - access: 访问修饰符
  ///   - modulePath: 模块路径
  ///   - sourceFile: 源文件路径
  func getOrAllocateTypeDefId(
    name: String,
    kind: TypeDefKind,
    access: AccessModifier,
    modulePath: [String],
    sourceFile: String
  ) -> DefId {
    let lookupSourceFile = access == .private ? sourceFile : nil
    if let existing = defIdMap.lookup(
      modulePath: modulePath,
      name: name,
      sourceFile: lookupSourceFile
    ) {
      return existing
    }
    return defIdMap.allocate(
      modulePath: modulePath,
      name: name,
      kind: .type(kind),
      sourceFile: sourceFile,
      access: access,
      packageID: currentPackageID,
      span: .unknown
    )
  }
  
  /// 创建局部符号（局部变量、参数等）
  /// - Parameters:
  ///   - name: 符号名称
  ///   - type: 符号类型
  ///   - kind: 符号种类
  /// - Returns: 带有 DefId 的 Symbol（局部符号的 modulePath 为空）
  func makeLocalSymbol(
    name: String,
    type: Type,
    kind: SymbolKind
  ) -> Symbol {
    let isMutable: Bool
    switch kind {
    case .variable(let varKind):
      isMutable = varKind.isMutable
    case .function, .type, .module:
      isMutable = false
    }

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

    let defId = defIdMap.allocate(
      modulePath: [],
      name: name,
      kind: defKind,
      sourceFile: "",
      access: .internal,
      span: .unknown
    )
    defIdMap.addSymbolInfo(
      defId: defId,
      type: type,
      kind: kind,
      isMutable: isMutable
    )
    return Symbol(defId: defId, type: type, kind: kind)
  }

  func assertNotOpaqueType(_ type: Type, span: SourceSpan) throws {
    if case .opaque(let defId) = type {
      let typeName = context.getName(defId) ?? type.description
      throw SemanticError(.opaqueTypeCannotBeInstantiated(typeName: typeName), span: span)
    }
  }

  /// An opaque `type foreign X {}` has no layout: it may only live behind `*`.
  /// A bare one -- including one sitting inside a by-value `[N]T` -- names an
  /// incomplete-type object that no C declaration can hold.
  func assertNotOpaqueValueType(_ type: Type, span: SourceSpan) throws {
    switch type {
    case .opaque:
      try assertNotOpaqueType(type, span: span)
    case .fixedArray(_, let element):
      try assertNotOpaqueValueType(element, span: span)
    // A generic argument is a by-value slot in the instantiated layout
    // (`List[FILE]`'s element has no more layout than `FILE` itself). An
    // argument behind `*` is a pointer and falls through.
    case .genericStruct(_, let args), .genericEnum(_, let args):
      for arg in args {
        try assertNotOpaqueValueType(arg, span: span)
      }
    case .structure(let defId), .`enum`(let defId):
      for arg in context.getTypeArguments(defId) ?? [] {
        try assertNotOpaqueValueType(arg, span: span)
      }
    default:
      return
    }
  }

  /// Returns whether a field with the given access can be referenced from the
  /// current checking context.
  func isSameSourceFile(_ lhs: String, _ rhs: String) -> Bool {
    if lhs == rhs { return true }

    let left = normalizedSourceFile(lhs)
    let right = normalizedSourceFile(rhs)

    if left == right { return true }
    if left.isEmpty || right.isEmpty { return false }

    // Handle absolute vs relative display-name differences while keeping
    // private visibility file-scoped.
    if left.hasSuffix("/" + right) || right.hasSuffix("/" + left) {
      return true
    }

    return false
  }

  func isFieldAccessibleFromCurrentContext(fieldAccess: AccessModifier, defId: DefId) -> Bool {
    switch fieldAccess {
    case .public:
      return true
    case .private:
      let defSourceFile = context.getSourceFile(defId) ?? ""
      return isSameSourceFile(defSourceFile, currentSourceFile)
    case .internal:
      let defModulePath = context.getModulePath(defId) ?? []
      return defModulePath == currentModulePath
    case .protected:
      guard !currentPackageID.isEmpty else { return false }
      return context.getPackageID(defId) == currentPackageID
    }
  }

  /// Constructor calls are only allowed when all fields are visible from the
  /// current call site.
  func ensureStructConstructionAccess(
    typeName: String,
    defId: DefId,
    members: [(name: String, type: Type, mutable: Bool, access: AccessModifier, named: Bool, defaultValue: ExpressionNode?)],
    span: SourceSpan
  ) throws {
    if let blocked = members.first(where: { !isFieldAccessibleFromCurrentContext(fieldAccess: $0.access, defId: defId) }) {
      let accessLabel = blocked.access.description
      throw SemanticError(
        .generic("Cannot directly construct type '\(typeName)' because field '\(blocked.name)' is \(accessLabel). Use a public factory method instead."),
        span: span
      )
    }
  }

  /// 为方法调用创建临时物化
  /// 当 base 是右值且方法期望 `*self` 时，生成 makeLetBlock 包装临时变量和方法调用
  /// 
  /// 例如：`"hello".count_byte()` 转换为：
  /// ```
  /// blockExpression([
  ///   variableDeclaration(__koral_temp_recv_1, "hello"),
  ///   break call(
  ///     callee: methodReference(
  ///       base: referenceExpression(variable(__koral_temp_recv_1)),
  ///       method: count_byte
  ///     ),
  ///     arguments: []
  ///   ))
  /// ])
  /// ```
  /// Records an instantiation request for deferred monomorphization.
  /// This method collects all generic instantiation points during type checking
  /// so they can be processed later by the Monomorphizer.
  func recordInstantiation(_ request: InstantiationRequest) {
    instantiationRequests.insert(request)
  }

  /// Records a trait placeholder method instantiation request when the base type is concrete.
  func recordTraitPlaceholderInstantiation(
    baseType: Type,
    methodName: String,
    methodTypeArgs: [Type]
  ) {
    _ = baseType
    _ = methodName
    _ = methodTypeArgs
  }

  func checkFunctionBody(
    _ params: [Symbol],
    _ returnType: Type,
    _ body: ExpressionNode
  ) throws -> (TypedExpressionNode, Type) {
    let previousFunctionSelfType = currentFunctionSelfType
    if let selfType = currentScope.resolveType("Self") {
      currentFunctionSelfType = selfType
    }
    defer { currentFunctionSelfType = previousFunctionSelfType }
    if returnType.containsBorrowedReference {
      throw SemanticError(.generic("function return type cannot contain borrowed `ref` / `ref mutable` types: '\(returnType)'"), span: currentSpan)
    }
    let previousReturnType = currentFunctionReturnType
    currentFunctionReturnType = returnType
    defer {
      currentFunctionReturnType = previousReturnType
    }

    return try withNewScope {
      // Add parameters to new scope
      for param in params {
        if let name = context.getName(param.defId) {
          try currentScope.defineLocal(name, defId: param.defId, span: currentSpan)
        }
      }

      var typedBody = try inferTypedExpression(body, expectedType: returnType, usage: .value)
      if typedBody.type != returnType,
         let implicitDeref = makeImplicitDereference(typedBody, expectedType: returnType) {
        typedBody = implicitDeref
      }
      typedBody = try coerceLiteral(typedBody, to: returnType)
      if typedBody.type != .never && typedBody.type != .error && returnType != .error
        && (typedBody.type != returnType || !sendableSlotsCompatible(typedBody.type, returnType)) {
        throw SemanticError.typeMismatch(
          expected: returnType.description, got: typedBody.type.description)
      }
      let functionType = Type.function(
        parameters: params.map {
          Parameter(type: $0.type, kind: passKindForParameterType($0.type))
        }, returns: returnType, isSendable: false)
      return (typedBody, functionType)
    }
  }

  func compoundOpToArithmeticOp(_ op: CompoundAssignmentOperator) -> ArithmeticOperator? {
    switch op {
    case .plus: return .plus
    case .minus: return .minus
    case .multiply: return .multiply
    case .divide: return .divide
    case .remainder: return .remainder
    case .bitwiseAnd, .bitwiseOr, .bitwiseXor, .shiftLeft, .shiftRight:
      return nil  // Bitwise operators are not arithmetic operators
    }
  }

  func compoundOpToBitwiseOp(_ op: CompoundAssignmentOperator) -> BitwiseOperator? {
    switch op {
    case .bitwiseAnd: return .and
    case .bitwiseOr: return .or
    case .bitwiseXor: return .xor
    case .shiftLeft: return .shiftLeft
    case .shiftRight: return .shiftRight
    case .plus, .minus, .multiply, .divide, .remainder:
      return nil  // Arithmetic operators are not bitwise operators
    }
  }

  func withNewScope<R>(_ body: () throws -> R) rethrows -> R {
    let previousScope = currentScope
    let previousTraitBounds = genericTraitBounds
    currentScope = currentScope.createChild()
    defer {
      currentScope = previousScope
      genericTraitBounds = previousTraitBounds
    }
    return try body()
  }

  func checkArithmeticOp(_ op: ArithmeticOperator, _ lhs: Type, _ rhs: Type) throws
    -> Type
  {
    if lhs == rhs {
      if isIntegerType(lhs) { return lhs }
      if isFloatType(lhs) { return lhs }
    }
    throw SemanticError.invalidOperation(
      op: String(describing: op), type1: lhs.description, type2: rhs.description)
  }

  func checkComparisonOp(_ op: ComparisonOperator, _ lhs: Type, _ rhs: Type) throws
    -> Type
  {
    if lhs == rhs {
      return .bool
    }
    throw SemanticError.invalidOperation(
      op: String(describing: op), type1: lhs.description, type2: rhs.description)
  }

  /// Resolve enum cases for exhaustiveness checking.
  /// For generic enums, this looks up the template and substitutes type parameters.
  func resolveEnumCasesForExhaustiveness(_ type: Type) -> [EnumCase]? {
    switch type {
    case .`enum`(let defId):
      return context.getEnumCases(defId)
      
    case .genericEnum(let tplDefId, let typeArgs):
      // Look up the enum template and substitute type parameters
      guard let template = currentScope.genericEnumTemplate(defId: tplDefId) else {
        return nil
      }
      
      // Create substitution map
      var substitution: [String: Type] = [:]
      for (i, param) in template.typeParameters.enumerated() {
        if i < typeArgs.count {
          substitution[param.name] = typeArgs[i]
        }
      }
      
      // Resolve case parameter types with substitution. 解构位不带类型义务
      // （书面位置则，同字段访问/模式绑定）：穷尽性分析只为数案，载荷类型
      // 归声明那张表管。
      do {
        let resolvedCases: [EnumCase] = try template.cases.map { caseDef in
          let resolvedParams: [(name: String, type: Type, access: AccessModifier, named: Bool, defaultValue: ExpressionNode?)] = try caseDef.parameters.map { param in
            let resolvedType = try withNewScope {
              for (paramName, paramType) in substitution {
                try currentScope.defineType(paramName, type: paramType)
              }
              let outerSkipImport = skipImportVisibility
              skipImportVisibility = true
              defer { skipImportVisibility = outerSkipImport }
              return try resolveTypeNode(param.type)
            }
            return (name: param.name, type: resolvedType, access: AccessModifier.public, named: param.named, defaultValue: param.defaultValue)
          }
          return EnumCase(name: caseDef.name, parameters: resolvedParams)
        }
        return resolvedCases
      } catch {
        return nil
      }
      
    default:
      return nil
    }
  }

  /// Unifies two types and extracts generic parameter bindings.
  /// This is used to infer method-level type parameters from argument types.
  /// - Parameters:
  ///   - expected: The expected type (may contain generic parameters)
  ///   - actual: The actual type (should be concrete)
  ///   - bindings: Dictionary to store inferred bindings
  /// - Returns: true if unification succeeded, false otherwise
  func unifyTypes(_ expected: Type, _ actual: Type, bindings: inout [String: Type]) -> Bool {
    switch (expected, actual) {
    case (.genericParameter(let name), _):
      if let existing = bindings[name] {
        return existing == actual
      }
      bindings[name] = actual
      return true
      
    case (.function(let expectedParams, let expectedReturn, _), .function(let actualParams, let actualReturn, _)):
      guard expectedParams.count == actualParams.count else { return false }
      for (ep, ap) in zip(expectedParams, actualParams) {
        if !unifyTypes(ep.type, ap.type, bindings: &bindings) {
          return false
        }
      }
      return unifyTypes(expectedReturn, actualReturn, bindings: &bindings)
      
    case _ where expected.compatibleIndirectionInners(with: actual) != nil:
      let (expectedInner, actualInner) = expected.compatibleIndirectionInners(with: actual)!
      return unifyTypes(expectedInner, actualInner, bindings: &bindings)

    case (.genericStruct(let tplDefId, let expectedArgs), .genericStruct(let actualDefId, let actualArgs)):
      // Declarations, not spellings -- and not one binding twice. A read-only
      // Slice pattern also accepts a MUTABLE window (the pointer/reference
      // rule: `!mutable || actual`).
      guard (tplDefId == actualDefId
             || (isSliceWindowTemplate(tplDefId, isMutable: false)
                 && isSliceWindowTemplate(actualDefId, isMutable: true))),
            expectedArgs.count == actualArgs.count else { return false }
      for (ea, aa) in zip(expectedArgs, actualArgs) {
        if !unifyTypes(ea, aa, bindings: &bindings) {
          return false
        }
      }
      return true
      
    case (.genericEnum(let tplDefId, let expectedArgs), .genericEnum(let actualDefId, let actualArgs)):
      guard tplDefId == actualDefId && expectedArgs.count == actualArgs.count else { return false }
      for (ea, aa) in zip(expectedArgs, actualArgs) {
        if !unifyTypes(ea, aa, bindings: &bindings) {
          return false
        }
      }
      return true
      
    default:
      // For non-generic types, they must be equal
      return expected == actual || !context.containsGenericParameter(expected)
    }
  }

  /// Extracts generic parameter names from a type in order of first appearance.
  /// This is used to determine the order of method-level type parameters.
  func extractGenericParameterNames(from type: Type) -> [String] {
    var names: [String] = []
    var seen: Set<String> = []
    extractGenericParameterNamesHelper(from: type, names: &names, seen: &seen)
    return names
  }
  
  private func extractGenericParameterNamesHelper(from type: Type, names: inout [String], seen: inout Set<String>) {
    switch type {
    case .genericParameter(let name):
      if !seen.contains(name) {
        seen.insert(name)
        names.append(name)
      }
    case .function(let params, let returns, _):
      for param in params {
        extractGenericParameterNamesHelper(from: param.type, names: &names, seen: &seen)
      }
      extractGenericParameterNamesHelper(from: returns, names: &names, seen: &seen)
    case .reference(let inner):
      extractGenericParameterNamesHelper(from: inner, names: &names, seen: &seen)
    case .mutableReference(let inner):
      extractGenericParameterNamesHelper(from: inner, names: &names, seen: &seen)
    case .borrowedReference(let inner):
      extractGenericParameterNamesHelper(from: inner, names: &names, seen: &seen)
    case .mutableBorrowedReference(let inner):
      extractGenericParameterNamesHelper(from: inner, names: &names, seen: &seen)
    case .pointer(let element):
      extractGenericParameterNamesHelper(from: element, names: &names, seen: &seen)
    case .mutablePointer(let element):
      extractGenericParameterNamesHelper(from: element, names: &names, seen: &seen)
    case .weakReference(let inner):
      extractGenericParameterNamesHelper(from: inner, names: &names, seen: &seen)
    case .mutableWeakReference(let inner):
      extractGenericParameterNamesHelper(from: inner, names: &names, seen: &seen)
    case .genericStruct(_, let args), .genericEnum(_, let args):
      for arg in args {
        extractGenericParameterNamesHelper(from: arg, names: &names, seen: &seen)
      }
    default:
      break
    }
  }
}
