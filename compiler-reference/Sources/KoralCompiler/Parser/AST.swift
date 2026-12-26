// Define AST node types using enums

// Method declaration used inside given blocks; same shape as a global function

public enum AccessModifier: String, Sendable {
  case `public`
  case `private`
  case `internal`
  case `protected`
}

extension AccessModifier: CustomStringConvertible {
  public var description: String { rawValue }
}

/// Declaration-site cross-thread shareability modifier (concurrency-design.md):
/// `unsafe`? `sendable`. It only appears in a nominal type's declaration modifier
/// slot; `unsafe` must be accompanied by `sendable` (rejected at parse time).
public enum TypeSendability: Equatable {
  case unmarked
  case sendable
  case unsafeSendable

  /// The spelling used in "cannot be marked ..." diagnostics. Only consulted for
  /// a written modifier (`.sendable` / `.unsafeSendable`), matching koralc's
  /// `sendability_label`.
  public var modifierLabel: String {
    switch self {
    case .unmarked, .sendable: return "sendable"
    case .unsafeSendable: return "unsafe sendable"
    }
  }

  /// Debug-print note: `no` / `sendable` / `unsafe sendable`.
  public var debugNote: String {
    switch self {
    case .unmarked: return "no"
    case .sendable: return "sendable"
    case .unsafeSendable: return "unsafe sendable"
    }
  }
}

// MARK: - Module System Types

/// One item of a `using` import list (§3.3): `Name`, `Name as Alias`, or
/// `not Name` on an exclusion.
///
/// `excluded` is only meaningful alongside `importAll`: `{ not a, ... }` takes
/// everything but `a`. A positive item with `importAll` is a rename that stays
/// in force while the rest of the module's surface comes along (`{ a as b, ... }`).
public struct UsingModuleItem {
  public let name: String
  public let alias: String?
  public let excluded: Bool

  public init(name: String, alias: String? = nil, excluded: Bool = false) {
    self.name = name
    self.alias = alias
    self.excluded = excluded
  }
}

/// The body of `using "spec" { ... }` -- a filter over a module's members (§3.3).
///
/// `importAll` marks the `...` base set: with it, the items are renames that
/// survive the sweep (`{ a as b, ... }`) or exclusions removed from it
/// (`{ not a, ... }`). Without it the items are the whole answer (`{ a, b }`).
public struct UsingImportList {
  public let items: [UsingModuleItem]
  public let importAll: Bool

  public init(items: [UsingModuleItem], importAll: Bool) {
    self.items = items
    self.importAll = importAll
  }
}

/// `using "<specifier>" ("{" items "}")?;`
///
/// The OPERATION follows from the braces (§3): bare is a merge (the target
/// joins this module, boundary gone), braces are an import (the boundary stays
/// and the list filters members). The specifier only says where the target is
/// (§3.1): `./` or `../` is a local module's entry file, anything else is the
/// full name of a registered module, `package[/subpath]`.
///
/// `items == nil` means the braces were omitted. `importAll` is only meaningful
/// alongside braces: it is the `...` base set (§3.3).
public struct UsingDeclaration {
  public let specifier: String
  public let items: [UsingModuleItem]?
  public let importAll: Bool
  public let span: SourceSpan

  public init(specifier: String, items: [UsingModuleItem]?, importAll: Bool = false, span: SourceSpan) {
    self.specifier = specifier
    self.items = items
    self.importAll = importAll
    self.span = span
  }

  /// A specifier that names a file to merge, rather than a module (§3.1).
  public var isFileMerge: Bool {
    specifier.hasPrefix("./") || specifier.hasPrefix("../")
      || specifier.hasPrefix(".\\") || specifier.hasPrefix("..\\")
  }
}

// Re-export SourceSpan for AST nodes
public typealias ASTSpan = SourceSpan
public indirect enum ASTNode {
  case program(globalNodes: [GlobalNode])
}

public typealias TypeParameterDecl = (name: String, constraints: [Bound])

/// A type as WRITTEN.
///
/// `span` is where the type appears. A diagnostic that names a type
/// (`Undefined type: X`, `FFI incompatible type 'Y'`) has to point at the
/// spelling that is wrong; without it the only location available is whatever
/// declaration or statement happens to contain the annotation.
public indirect enum TypeNode: CustomStringConvertible {
  case identifier(String, span: SourceSpan)
  case reference(TypeNode, mutable: Bool, span: SourceSpan)
  case pointer(TypeNode, mutable: Bool, span: SourceSpan)
  /// Slice window: `[]T` / `[]mutable T` (slice-design).
  case slice(TypeNode, mutable: Bool, span: SourceSpan)
  case weakReference(TypeNode, mutable: Bool, span: SourceSpan)
  case generic(base: String, args: [TypeNode], span: SourceSpan)
  case inferredSelf(span: SourceSpan)
  /// Function type: (ParamType1, ParamType2, ...) -> ReturnType
  case functionType(paramTypes: [TypeNode], returnType: TypeNode, span: SourceSpan)
  /// Fixed-size array: `[N]Element`
  case fixedArray(size: Int64, element: TypeNode, span: SourceSpan)
  /// Foreign function pointer: `foreign (A, B) -> R`
  case foreignFunction(paramTypes: [TypeNode], returnType: TypeNode, span: SourceSpan)
  /// `sendable` qualifier (concurrency-design.md): `sendable (A) -> R`,
  /// `sendable Trait`. The qualifier only holds on function types and trait
  /// objects; the resolver decides (koralc `TypeNode.SendableQualified`).
  case sendableQualified(TypeNode)

  /// Where this type is written.
  public var span: SourceSpan {
    switch self {
    case .identifier(_, let span): return span
    case .reference(_, _, let span): return span
    case .pointer(_, _, let span): return span
    case .slice(_, _, let span): return span
    case .weakReference(_, _, let span): return span
    case .generic(_, _, let span): return span
    case .inferredSelf(let span): return span
    case .functionType(_, _, let span): return span
    case .fixedArray(_, _, let span): return span
    case .foreignFunction(_, _, let span): return span
    // No span slot of its own: the anchor follows the qualified type's span
    // (same on every resolution path).
    case .sendableQualified(let inner): return inner.span
    }
  }

  public var description: String {
    switch self {
    case .identifier(let name, _):
      return name
    case .reference(let inner, let mutable, _):
      return mutable ? "*mutable \(inner)" : "*\(inner)"
    case .pointer(let inner, let mutable, _):
      return mutable ? "*mutable \(inner)" : "*\(inner)"
    case .slice(let inner, let mutable, _):
      return mutable ? "[]mutable \(inner)" : "[]\(inner)"
    case .weakReference(let inner, _, _):
      // Surface spelling is `?T`; the old `?*T` form is rejected at parse.
      return "?\(inner)"
    case .generic(let base, let args, _):
      let argsStr = args.map { $0.description }.joined(separator: ", ")
      return "\(base)[\(argsStr)]"
    case .inferredSelf:
      return "Self"
    case .functionType(let paramTypes, let returnType, _):
      let paramsStr = paramTypes.map { $0.description }.joined(separator: ", ")
      return "(\(paramsStr)) -> \(returnType)"
    case .fixedArray(let size, let element, _):
      return "[\(size)]\(element)"
    case .foreignFunction(let paramTypes, let returnType, _):
      let paramsStr = paramTypes.map { $0.description }.joined(separator: ", ")
      return "foreign (\(paramsStr)) -> \(returnType)"
    case .sendableQualified(let inner):
      return "sendable \(inner)"
    }
  }
}

public struct TraitMethodSignature {
  public let name: String
  public let typeParameters: [TypeParameterDecl]  // 方法级泛型参数
  public let parameters: [(name: String, mutable: Bool, type: TypeNode, named: Bool, defaultValue: ExpressionNode?)]
  public let returnType: TypeNode
  /// The trait DECLARATION's access level. A trait requirement has no
  /// visibility of its own -- it is visible exactly where its trait is.
  public let access: AccessModifier
  /// `unsafe` marker (unsafe-design.md §B): calling the requirement needs an
  /// unsafe context; the implementation method must carry the same marker.
  public let isUnsafe: Bool

  public init(
    name: String,
    typeParameters: [TypeParameterDecl] = [],
    parameters: [(name: String, mutable: Bool, type: TypeNode, named: Bool, defaultValue: ExpressionNode?)],
    returnType: TypeNode,
    access: AccessModifier,
    isUnsafe: Bool = false
  ) {
    self.name = name
    self.typeParameters = typeParameters
    self.parameters = parameters
    self.returnType = returnType
    self.access = access
    self.isUnsafe = isUnsafe
  }
}

public struct EnumCaseDeclaration {
  public let name: String
  public let parameters: [(name: String, type: TypeNode, named: Bool, defaultValue: ExpressionNode?)]
}

public struct TestMetadata {
  public let timeoutNanoseconds: Int64?
  public let expectedPanic: String?
  public let expectedExit: Int?

  public init(
    timeoutNanoseconds: Int64? = nil,
    expectedPanic: String? = nil,
    expectedExit: Int? = nil
  ) {
    self.timeoutNanoseconds = timeoutNanoseconds
    self.expectedPanic = expectedPanic
    self.expectedExit = expectedExit
  }
}

public indirect enum GlobalNode {
  // Using declaration (must appear at the beginning of a file)
  case usingDeclaration(UsingDeclaration)

  /// A `#test`-marked top-level declaration. The wrapper is intentional:
  /// ordinary builds discard it during `#if` selection, while test builds
  /// retain the complete declaration long enough for signature validation.
  case testDeclaration(
    declaration: GlobalNode,
    explicitAccess: AccessModifier?,
    forbiddenModifiers: [String],
    metadata: TestMetadata,
    span: SourceSpan
  )

  case compileTimeLetDeclaration(
    name: String, type: TypeNode, value: ExpressionNode, access: AccessModifier,
    span: SourceSpan, nameSpan: SourceSpan)
  case globalVariableDeclaration(
    name: String, type: TypeNode?, value: ExpressionNode, mutable: Bool, access: AccessModifier,
    span: SourceSpan, nameSpan: SourceSpan)
  case globalFunctionDeclaration(
    name: String,
    typeParameters: [TypeParameterDecl],
    parameters: [(name: String, mutable: Bool, type: TypeNode, named: Bool, defaultValue: ExpressionNode?)],
    returnType: TypeNode,
    body: ExpressionNode,
    access: AccessModifier,
    isUnsafe: Bool,
    span: SourceSpan,
    nameSpan: SourceSpan
  )
  case intrinsicFunctionDeclaration(
    name: String,
    typeParameters: [TypeParameterDecl],
    parameters: [(name: String, mutable: Bool, type: TypeNode, named: Bool, defaultValue: ExpressionNode?)],
    returnType: TypeNode,
    access: AccessModifier,
    isUnsafe: Bool,
    span: SourceSpan,
    nameSpan: SourceSpan
  )
  case foreignFunctionDeclaration(
    name: String,
    parameters: [(name: String, mutable: Bool, type: TypeNode, named: Bool, defaultValue: ExpressionNode?)],
    returnType: TypeNode,
    body: ExpressionNode?,
    cname: String?,
    access: AccessModifier,
    isUnsafe: Bool,
    span: SourceSpan,
    nameSpan: SourceSpan
  )
  case globalStructDeclaration(
    name: String,
    typeParameters: [TypeParameterDecl],
    parameters: [(name: String, type: TypeNode, mutable: Bool, access: AccessModifier, named: Bool, defaultValue: ExpressionNode?)],
    isMutable: Bool,
    sendability: TypeSendability,
    access: AccessModifier,
    span: SourceSpan,
    nameSpan: SourceSpan
  )
  case globalEnumDeclaration(
    name: String,
    typeParameters: [TypeParameterDecl],
    cases: [EnumCaseDeclaration],
    sendability: TypeSendability,
    access: AccessModifier,
    isNonExhaustive: Bool,
    span: SourceSpan,
    nameSpan: SourceSpan
  )
  case intrinsicTypeDeclaration(
    name: String,
    typeParameters: [TypeParameterDecl],
    access: AccessModifier,
    span: SourceSpan,
    nameSpan: SourceSpan
  )
  case foreignTypeDeclaration(
    name: String,
    fields: [(name: String, type: TypeNode)]?,
    cname: String?,
    sendability: TypeSendability,
    access: AccessModifier,
    span: SourceSpan,
    nameSpan: SourceSpan
  )

  case foreignLetDeclaration(
    name: String,
    type: TypeNode,
    mutable: Bool,
    initializer: ExpressionNode?,
    cname: String?,
    access: AccessModifier,
    isUnsafe: Bool,
    span: SourceSpan,
    nameSpan: SourceSpan
  )

  // trait [sendable] Name [SuperTrait ...] { methodSignatures... }
  case traitDeclaration(
    name: String,
    isSendable: Bool,
    typeParameters: [TypeParameterDecl],
    superTraits: [TypeNode],
    methods: [TraitMethodSignature],
    access: AccessModifier,
    span: SourceSpan,
    nameSpan: SourceSpan
  )

  // given [T] Type { ...methods... }
  case givenDeclaration(
    typeParams: [TypeParameterDecl] = [], type: TypeNode,
    methods: [MethodDeclaration], span: SourceSpan)
  // given [T] Type as Trait { ... }
  case givenTraitDeclaration(
    typeParams: [TypeParameterDecl] = [], type: TypeNode,
    trait: TypeNode,
    methods: [MethodDeclaration], span: SourceSpan)
  case intrinsicGivenDeclaration(
    typeParams: [TypeParameterDecl] = [], type: TypeNode,
    methods: [IntrinsicMethodDeclaration], span: SourceSpan)
  case typeAliasDeclaration(
    name: String,
    typeParams: [TypeParameterDecl] = [],
    targetType: TypeNode,
    access: AccessModifier,
    span: SourceSpan,
    nameSpan: SourceSpan
  )
}

extension GlobalNode {
  public var span: SourceSpan {
    switch self {
    case .usingDeclaration(let decl):
      return decl.span
    case .testDeclaration(_, _, _, _, let span):
      return span
    case .compileTimeLetDeclaration(_, _, _, _, let span, _):
      return span
    case .globalVariableDeclaration(_, _, _, _, _, let span, _):
      return span
    case .globalFunctionDeclaration(_, _, _, _, _, _, _, let span, _):
      return span
    case .intrinsicFunctionDeclaration(_, _, _, _, _, _, let span, _):
      return span
    case .foreignFunctionDeclaration(_, _, _, _, _, _, _, let span, _):
      return span
    case .globalStructDeclaration(_, _, _, _, _, _, let span, _):
      return span
    case .globalEnumDeclaration(_, _, _, _, _, _, let span, _):
      return span
    case .intrinsicTypeDeclaration(_, _, _, let span, _):
      return span
    case .foreignTypeDeclaration(_, _, _, _, _, let span, _):
      return span
    case .foreignLetDeclaration(_, _, _, _, _, _, _, let span, _):
      return span
    case .traitDeclaration(_, _, _, _, _, _, let span, _):
      return span
    case .givenDeclaration(_, _, _, let span):
      return span
    case .givenTraitDeclaration(_, _, _, _, let span):
      return span
    case .intrinsicGivenDeclaration(_, _, _, let span):
      return span
    case .typeAliasDeclaration(_, _, _, _, let span, _):
      return span
    }
  }

  /// Where this declaration's NAME is written. A diagnostic that names the
  /// symbol points here -- `Duplicate definition: f` blames `f`, not the
  /// `foreign`/`public` keyword the declaration starts at.
  public var nameSpan: SourceSpan {
    switch self {
    case .usingDeclaration(let decl):
      return decl.span
    case .testDeclaration(let declaration, _, _, _, _):
      return declaration.nameSpan
    case .compileTimeLetDeclaration(_, _, _, _, _, let nameSpan):
      return nameSpan
    case .globalVariableDeclaration(_, _, _, _, _, _, let nameSpan):
      return nameSpan
    case .globalFunctionDeclaration(_, _, _, _, _, _, _, _, let nameSpan):
      return nameSpan
    case .intrinsicFunctionDeclaration(_, _, _, _, _, _, _, let nameSpan):
      return nameSpan
    case .foreignFunctionDeclaration(_, _, _, _, _, _, _, _, let nameSpan):
      return nameSpan
    case .globalStructDeclaration(_, _, _, _, _, _, _, let nameSpan):
      return nameSpan
    case .globalEnumDeclaration(_, _, _, _, _, _, _, let nameSpan):
      return nameSpan
    case .intrinsicTypeDeclaration(_, _, _, _, let nameSpan):
      return nameSpan
    case .foreignTypeDeclaration(_, _, _, _, _, _, let nameSpan):
      return nameSpan
    case .foreignLetDeclaration(_, _, _, _, _, _, _, _, let nameSpan):
      return nameSpan
    case .traitDeclaration(_, _, _, _, _, _, _, let nameSpan):
      return nameSpan
    case .givenDeclaration(_, _, _, let span):
      return span
    case .givenTraitDeclaration(_, _, _, _, let span):
      return span
    case .intrinsicGivenDeclaration(_, _, _, let span):
      return span
    case .typeAliasDeclaration(_, _, _, _, let span, _):
      return span
    }
  }
}

public struct IntrinsicMethodDeclaration {
  public let name: String
  public let typeParameters: [TypeParameterDecl]
  public let parameters: [(name: String, mutable: Bool, type: TypeNode, named: Bool, defaultValue: ExpressionNode?)]
  public let returnType: TypeNode
  public let access: AccessModifier
  /// See `TraitMethodSignature.isUnsafe`.
  public let isUnsafe: Bool

  public init(
    name: String,
    typeParameters: [TypeParameterDecl],
    parameters: [(name: String, mutable: Bool, type: TypeNode, named: Bool, defaultValue: ExpressionNode?)],
    returnType: TypeNode,
    access: AccessModifier,
    isUnsafe: Bool = false
  ) {
    self.name = name
    self.typeParameters = typeParameters
    self.parameters = parameters
    self.returnType = returnType
    self.access = access
    self.isUnsafe = isUnsafe
  }
}
public struct MethodDeclaration {
  public let name: String
  public let typeParameters: [TypeParameterDecl]
  public let parameters: [(name: String, mutable: Bool, type: TypeNode, named: Bool, defaultValue: ExpressionNode?)]
  public let returnType: TypeNode
  public let body: ExpressionNode
  public let access: AccessModifier
  /// See `TraitMethodSignature.isUnsafe`.
  public let isUnsafe: Bool
  public let defId: DefId

  public init(
    name: String,
    typeParameters: [TypeParameterDecl],
    parameters: [(name: String, mutable: Bool, type: TypeNode, named: Bool, defaultValue: ExpressionNode?)],
    returnType: TypeNode,
    body: ExpressionNode,
    access: AccessModifier,
    isUnsafe: Bool = false,
    defId: DefId = .invalid
  ) {
    self.name = name
    self.typeParameters = typeParameters
    self.parameters = parameters
    self.returnType = returnType
    self.body = body
    self.access = access
    self.isUnsafe = isUnsafe
    self.defId = defId
  }
}
/// A single binding inside a tuple destructuring: `[mutable] name [Type]`, `_`,
/// or a nested tuple binding `(a, (b, c))`. Nested groups are expanded by the
/// parser into a sequence of flat tuple lets, so after parsing every element
/// the type checker sees has `nested == nil`.
public struct PairBindingElement {
  public let name: String        // "_" for discard
  public let type: TypeNode?
  public let mutable: Bool
  public let isDiscard: Bool
  public let span: SourceSpan
  public let nested: [PairBindingElement]?

  public init(
    name: String, type: TypeNode?, mutable: Bool, isDiscard: Bool, span: SourceSpan,
    nested: [PairBindingElement]? = nil
  ) {
    self.name = name
    self.type = type
    self.mutable = mutable
    self.isDiscard = isDiscard
    self.span = span
    self.nested = nested
  }
}

private func bindingElementDescription(_ binding: PairBindingElement) -> String {
  if let children = binding.nested {
    return "(\(children.map(bindingElementDescription).joined(separator: ", ")))"
  }
  if binding.isDiscard {
    return "_"
  }

  var parts: [String] = []
  if binding.mutable {
    parts.append("mutable")
  }
  parts.append(binding.name)
  if let type = binding.type {
    parts.append(type.description)
  }
  return parts.joined(separator: " ")
}

public indirect enum StatementNode {
  case variableDeclaration(
    name: String, type: TypeNode?, value: ExpressionNode, mutable: Bool, span: SourceSpan)
  /// `let (a, b, c) = expr;` -- positional destructuring of a struct with
  /// exactly that many fields, in declaration order. The comma marks the
  /// tuple, so N >= 1 and `(x,)` is the one-slot form.
  case tupleVariableDeclaration(
    bindings: [PairBindingElement], value: ExpressionNode, span: SourceSpan)
  case assignment(
    target: ExpressionNode, operator: CompoundAssignmentOperator?, value: ExpressionNode, span: SourceSpan)
  case expression(ExpressionNode, span: SourceSpan)
  case `return`(value: ExpressionNode?, span: SourceSpan)
  case `break`(span: SourceSpan)
  case `continue`(span: SourceSpan)
  case deferStatement(expression: ExpressionNode, span: SourceSpan)
}

extension StatementNode {
  /// The source span of this statement
  public var span: SourceSpan {
    switch self {
    case .variableDeclaration(_, _, _, _, let span): return span
    case .tupleVariableDeclaration(_, _, let span): return span
    case .assignment(_, _, _, let span): return span
    case .expression(_, let span): return span
    case .return(_, let span): return span
    case .break(let span): return span
    case .continue(let span): return span
    case .deferStatement(_, let span): return span
    }
  }
}

public enum CompoundAssignmentOperator {
  case plus
  case minus
  case multiply
  case divide
  case remainder
  case bitwiseAnd
  case bitwiseOr
  case bitwiseXor
  case shiftLeft
  case shiftRight
}
public enum AssignmentTarget {
  case variable(name: String)
  case memberAccess(base: String, memberPath: [String])
}
public enum ArithmeticOperator {
  case plus
  case minus
  case multiply
  case divide
  case remainder
}
public enum ComparisonOperator {
  case equal
  case notEqual
  case greater
  case less
  case greaterEqual
  case lessEqual
}
public enum IdentityOperator {
  case equal
  case notEqual
}
public enum BitwiseOperator {
  case and
  case or
  case xor
  case shiftLeft
  case shiftRight
}

/// Range operator types for range expressions
public enum RangeOperator {
  case closed        // ..    a..b   : start <= x <= end
  case closedOpen    // ..<   a..<b  : start <= x < end
  case openClosed    // <..   a<..b  : start < x <= end
  case open          // <..<  a<..<b : start < x < end
  case from          // ..    a..    : start <= x <= max
  case fromOpen      // <..   a<..   : start < x <= max
  case to            // ..    ..b    : min <= x <= end
  case toOpen        // ..<   ..<b   : min <= x < end
  case full          // ..    ..     : min <= x <= max
}

/// Comparison pattern operator types for comparison patterns
public enum ComparisonPatternOperator {
  case greater       // >
  case less          // <
  case greaterEqual  // >=
  case lessEqual     // <=
}

/// Which operand kind a comparison pattern wrote (`> 5`, `> 1.5`, `> 'a'`,
/// `> limit`). `compileTimeLiteral` stores the #let name in the pattern's
/// `value` slot. Literal and #let operands lower to the same typed pattern.
public enum ComparisonPatternValueKind {
  case integer
  case float
  case rune
  case compileTimeLiteral
}

/// Interpolated string parts
public enum InterpolatedPart {
  case literal(String)
  case expression(ExpressionNode)
}

public struct CallArg {
    public let label: String?
  public let expression: ExpressionNode?
  /// The `label = value` pair as written. Argument-shape diagnostics -- an
  /// unknown label, a label on a positional parameter -- are about this pair,
  /// not about the call and not about the bare value, so it needs its own span.
  /// Defaults to `.unknown` for arguments the compiler synthesises.
  public let span: SourceSpan

    public init(label: String? = nil, expression: ExpressionNode, span: SourceSpan = .unknown) {
        self.label = label
        self.expression = expression
    self.span = span
    }
}

public struct PatternArg {
    public let label: String?
    public let pattern: PatternNode
    
    public init(label: String? = nil, pattern: PatternNode) {
        self.label = label
        self.pattern = pattern
    }
}

public indirect enum ExpressionNode {
  case integerLiteral(String, span: SourceSpan)  // Store as string
  case floatLiteral(String, span: SourceSpan)    // Store as string
  case stringLiteral(String, span: SourceSpan)
  case runeLiteral(String, span: SourceSpan)     // Rune/byte literal, e.g.: 'A', '\n'
  case interpolatedString(parts: [InterpolatedPart], span: SourceSpan)
  case booleanLiteral(Bool, span: SourceSpan)
  /// Compiler assertion used by the testing language surface. The source
  /// location is materialized in the parser so monomorphization cannot lose it.
  case expectExpression(
    condition: ExpressionNode,
    message: ExpressionNode?,
    file: String,
    line: Int,
    column: Int,
    span: SourceSpan
  )
  /// Null pointer literal `null`. A pointer literal: it JOINS the expected
  /// pointer type (`*T` / `*mutable T`, any pointee) and has no type of its
  /// own -- an unconstrained `null` is an inference error.
  case nullLiteral(span: SourceSpan)
  /// `expr as Type` -- pointer reinterpretation or trait-object upcast. A
  /// `Type(args)` call is left as `.call`; the type checker turns it into a
  /// numeric cast or a construction.
  case castExpression(type: TypeNode, expression: ExpressionNode, span: SourceSpan)
  case arithmeticExpression(
    left: ExpressionNode, operator: ArithmeticOperator, right: ExpressionNode, span: SourceSpan)
  case comparisonExpression(
    left: ExpressionNode, operator: ComparisonOperator, right: ExpressionNode, span: SourceSpan)
  case identityExpression(
    left: ExpressionNode, operator: IdentityOperator, right: ExpressionNode, span: SourceSpan)
  case comparisonChainExpression(
    operands: [ExpressionNode], operators: [ComparisonOperator], span: SourceSpan)
  case bitwiseExpression(
    left: ExpressionNode, operator: BitwiseOperator, right: ExpressionNode, span: SourceSpan)
  case andExpression(left: ExpressionNode, right: ExpressionNode, span: SourceSpan)
  case orExpression(left: ExpressionNode, right: ExpressionNode, span: SourceSpan)
  case unaryMinusExpression(ExpressionNode, span: SourceSpan)
  case notExpression(ExpressionNode, span: SourceSpan)
  case bitwiseNotExpression(ExpressionNode, span: SourceSpan)
  case addressOfExpression(ExpressionNode, mutable: Bool, span: SourceSpan)
  case derefExpression(ExpressionNode, span: SourceSpan)
  case unsafeDerefExpression(ExpressionNode, span: SourceSpan)
  case ptrExpression(ExpressionNode, mutable: Bool, span: SourceSpan)
  /// Weak-reference upgrade `?expr` — evaluates to `Option[T]`.
  case upgradeExpr(ExpressionNode, span: SourceSpan)
  case identifier(String, span: SourceSpan)
  case blockExpression(statements: [StatementNode], tailExpression: ExpressionNode?, span: SourceSpan)
  /// `unsafe { … }` (unsafe-design.md §A): the block's lexical scope is the
  /// unsafe context. Exists only in the untyped AST -- it disappears after type
  /// checking (it just wraps a block and returns the typed block), so MIR /
  /// codegen never see it and the ABI is unchanged.
  case unsafeExpression(block: ExpressionNode, span: SourceSpan)
  /// `locked <subject> as <name> in <body>`: a reentrant object-lock scope.
  /// Only the exact binder name may access mutable fields inside the body.
  case lockedExpression(
    subject: ExpressionNode,
    name: String,
    body: ExpressionNode,
    span: SourceSpan
  )
  case ifExpression(
    condition: ExpressionNode, thenBranch: ExpressionNode, elseBranch: ExpressionNode?, span: SourceSpan)
  case call(callee: ExpressionNode, arguments: [CallArg], span: SourceSpan)
  case whileExpression(condition: ExpressionNode, body: ExpressionNode, span: SourceSpan)
  // 连续成员访问聚合为路径
  case memberPath(base: ExpressionNode, path: [String], span: SourceSpan)
  /// Generic method call with explicit type arguments: obj.[Type]method(args)
  /// - base: The object expression
  /// - methodTypeArgs: The explicit type arguments for the method
  /// - methodName: The method name
  /// - arguments: The method arguments
  case genericMethodCall(base: ExpressionNode, methodTypeArgs: [TypeNode], methodName: String, arguments: [CallArg], span: SourceSpan)
  /// Qualified method call -- a composite node. Two spellings, both of which
  /// MUST carry the method call; the `expr(Trait)` / `Type(Trait)` prefix is
  /// not a standalone expression:
  ///   Type(Trait[Args]).method(args)      -- type-qualified; an instance
  ///     method's receiver is the first argument, a static trait method takes
  ///     no receiver.
  ///   expr(Trait[Args]).method(args)      -- receiver-qualified; the receiver
  ///     is the base expression and is not written again in the arguments.
  case qualifiedMethodCall(base: ExpressionNode, trait: TypeNode, methodName: String, arguments: [CallArg], span: SourceSpan)
  /// Qualified generic method call: base(Trait[Args]).method[TypeArgs](args)
  case qualifiedGenericMethodCall(base: ExpressionNode, trait: TypeNode, methodTypeArgs: [TypeNode], methodName: String, arguments: [CallArg], span: SourceSpan)
  case genericInstantiation(base: String, args: [TypeNode], span: SourceSpan)
  /// Collection literal: [e1, e2, ...]
  case collectionLiteral(elements: [ExpressionNode], span: SourceSpan)
  /// Dict literal: [k1: v1, k2: v2, ...]
  case dictLiteral(entries: [(key: ExpressionNode, value: ExpressionNode)], span: SourceSpan)
  /// Empty collection literal: []
  case emptyLiteral(span: SourceSpan)
  case subscriptExpression(base: ExpressionNode, arguments: [ExpressionNode], span: SourceSpan)
  case whenExpression(subject: ExpressionNode, cases: [MatchCaseNode], span: SourceSpan)
  /// Static method call on a type: TypeName.methodName(args) or [T]TypeName.methodName(args)
  /// - typeName: The type name (e.g., "String", "List")
  /// - typeArgs: Optional type arguments for generic types (e.g., [Int] for List)
  /// - methodName: The method name (e.g., "empty", "new")
  /// - arguments: The method arguments
  case staticMethodCall(typeName: String, typeArgs: [TypeNode], methodName: String, arguments: [CallArg], span: SourceSpan)
  /// A parenthesized type head in expression position with no nameable
  /// spelling: `(*Int)`, `(?Box)`, `((T) -> R)`, `(Self)`. A type has no
  /// value; this node only exists so the postfix chain can continue on the
  /// type and inference can say so.
  case typeReference(TypeNode, span: SourceSpan)
  /// Static method call on a parenthesized type head with no nameable
  /// spelling: `(*Foo).f(args)`. The nameable heads (`(Point).origin()`)
  /// desugar to the string-keyed `staticMethodCall` instead.
  case typedStaticMethodCall(base: TypeNode, methodName: String, methodTypeArgs: [TypeNode], arguments: [CallArg], span: SourceSpan)
  /// For loop expression: `for <match-pattern> in <iterable> ("where" <guard>)? then <body>`.
  /// The binding is a full match pattern and must be irrefutable; the guard
  /// filters -- a false guard skips the element and moves on.
  case forExpression(
    pattern: PatternNode, iterable: ExpressionNode, body: ExpressionNode,
    guardExpr: ExpressionNode?, span: SourceSpan)
  /// Range expression with operator and operands
  /// - operator: The range operator type
  /// - left: Left operand (nil for To, Until, Full)
  /// - right: Right operand (nil for From, After, Full)
  case rangeExpression(operator: RangeOperator, left: ExpressionNode?, right: ExpressionNode?, span: SourceSpan)
  /// Lambda expression: (params) [ReturnType] => body
  /// - parameters: Parameter list with optional type annotations
  /// - returnType: Optional return type annotation
  /// - body: Lambda body expression
  /// - span: Source location
  case lambdaExpression(
    parameters: [(name: String, type: TypeNode?)],
    returnType: TypeNode?,
    body: ExpressionNode,
    span: SourceSpan
  )
  /// Implicit member expression: .memberName(args)
  /// Used for enum case construction or static method calls when the expected type is known.
  /// - memberName: The member name (enum case name or static method name)
  /// - arguments: The arguments to pass
  /// - span: Source location
  case implicitMemberExpression(
    memberName: String,
    arguments: [CallArg],
    span: SourceSpan
  )
  /// or else <expr> — value coalescing / early exit (via block expression with return)
  /// - operand: The Option/Result expression being operated on
  /// - defaultExpr: The expression after `or else` (can be a block expression)
  /// - span: Source location
  case orElseExpression(
    operand: ExpressionNode,
    defaultExpr: ExpressionNode,
    span: SourceSpan
  )
  /// and then <expr> — receiver-elided map
  /// - operand: The Option/Result expression being operated on
  /// - transformExpr: The expression after `and then` (any expression, including block)
  /// - span: Source location
  case andThenExpression(
    operand: ExpressionNode,
    transformExpr: ExpressionNode,
    span: SourceSpan
  )
  /// or return — early-return sugar for Option/Result propagation
  /// - operand: The Option/Result expression being propagated
  /// - span: Source location
  case orReturnExpression(
    operand: ExpressionNode,
    span: SourceSpan
  )
  /// The elided receiver of an `and then .member()` chain: the unwrapped value.
  /// Only ever the base of that chain, never standalone.
  /// - span: Source location
  case flowReceiver(span: SourceSpan)
  /// `and then .f(x).g` — a postfix chain on the elided receiver. The wrapper is
  /// what tells printer and sema that this is the chain form rather than an
  /// implicit member; `chain`'s base is a `flowReceiver`.
  /// - chain: The postfix chain built on the elided receiver
  /// - span: Source location
  case flowChainExpression(
    chain: ExpressionNode,
    span: SourceSpan
  )
  /// `let name in body` — an explicit binder for the flow payload. Like a
  /// lambda body, it consumes a complete expression.
  /// - name: The bound name
  /// - body: The expression the name is in scope for
  /// - span: Source location
  case flowBindExpression(
    name: String,
    body: ExpressionNode,
    span: SourceSpan
  )
  /// Pattern matching expression: expr is pattern — returns Bool
  /// - subject: The expression being tested
  /// - pattern: The pattern to match against
  /// - span: Source location
  case isExpression(
    subject: ExpressionNode,
    pattern: PatternNode,
    span: SourceSpan
  )
  /// Negated pattern matching expression: expr is not pattern — returns Bool
  /// - subject: The expression being tested
  /// - pattern: The pattern to match against
  /// - span: Source location
  case isNotExpression(
    subject: ExpressionNode,
    pattern: PatternNode,
    span: SourceSpan
  )
}

public indirect enum PatternNode: CustomStringConvertible {
  case booleanLiteral(value: Bool, span: SourceSpan)
  /// Null pointer literal pattern `null`: matches a null pointer. The pattern
  /// joins the subject's pointer type.
  case nullLiteral(span: SourceSpan)
  case integerLiteral(value: String, span: SourceSpan)  // Store as string
  /// Negative integer literal pattern for matching negative integers (e.g., -5)
  case negativeIntegerLiteral(value: String, span: SourceSpan)
  /// Float literal pattern (e.g., 1.5, -2.0). The sign is folded into the
  /// spelling: a float has no unsigned counterpart to exclude.
  case floatLiteral(value: String, span: SourceSpan)
  case stringLiteral(value: String, span: SourceSpan)
  case runeLiteral(value: String, span: SourceSpan)
  case wildcard(span: SourceSpan)
  case variable(name: String, mutable: Bool, span: SourceSpan)
  case enumCase(caseName: String, elements: [PatternArg], span: SourceSpan)
  /// Comparison pattern for matching values using comparison operators (e.g., > 5, <= 10)
  /// - operator: The comparison operator (>, <, >=, <=)
  /// - value: The literal to compare against (stored as string; sign folded)
  /// - valueKind: which literal kind the source wrote
  case comparisonPattern(operator: ComparisonPatternOperator, value: String, valueKind: ComparisonPatternValueKind, span: SourceSpan)
  /// A named `#let` value pinned by `== name` / `!= name`.
  case compileTimeLiteralPattern(name: String, negated: Bool, span: SourceSpan)
  /// And pattern for combining two patterns with logical AND
  case andPattern(left: PatternNode, right: PatternNode, span: SourceSpan)
  /// Or pattern for combining two patterns with logical OR
  case orPattern(left: PatternNode, right: PatternNode, span: SourceSpan)
  /// Not pattern for negating a pattern
  case notPattern(pattern: PatternNode, span: SourceSpan)
  /// Exact implementation-type pattern for trait objects: `Concrete` /
  /// `Concrete[Arg]`.
  case traitObjectType(targetType: TypeNode, span: SourceSpan)
  /// Binding exact implementation-type pattern for trait objects:
  /// `name: Concrete`.
  case traitObjectTypeBinding(name: String, mutable: Bool, targetType: TypeNode, span: SourceSpan)
  /// Weak-reference unpacking pattern: `?name` binds the strong reference if
  /// the handle is still alive; `?TypeName(name)` additionally checks the
  /// target type. `subject is not ?name` matches when the object is dead.
  case weakBinding(name: String, targetType: TypeNode?, span: SourceSpan)
  /// Struct destructuring pattern: TypeName(pattern1, pattern2, ...)
  case structPattern(typeName: String, elements: [PatternArg], span: SourceSpan)
  /// Positional destructuring pattern: `(a, b, c)` against a STRUCT with
  /// exactly that many fields, in declaration order. The comma marks the
  /// tuple, so N >= 1; `(p)` is a parenthesized pattern error while `(p,)`
  /// is the one-slot form. `Pair` is destructured this way too -- it is simply
  /// a two-field struct. Identity comes from the subject's declaration.
  case tuplePattern(elements: [PatternArg], span: SourceSpan)
  /// List destructuring pattern: `[a, b]` against a `List[T]`, each slot
  /// checked against `T`. Without a rest slot the length must match exactly;
  /// with one it is a lower bound (see `restPattern`).
  case listPattern(elements: [PatternNode], span: SourceSpan)
  /// Rest pattern: `...`. In a list element list it swallows the unwritten
  /// slots; in a struct or enum-case element list it must be the ONLY slot and
  /// means "ignore every field", named or not. It never binds -- there is no
  /// name to attach the swallowed slots to -- so it is only ever a slot of an
  /// enclosing element list, at most one per list.
  case restPattern(span: SourceSpan)

  public var description: String {
    switch self {
    case .booleanLiteral(let value, _): return "\(value)"
    case .nullLiteral: return "null"
    case .integerLiteral(let value, _):
      return "\(value)"
    case .negativeIntegerLiteral(let value, _):
      return "-\(value)"
    case .floatLiteral(let value, _):
      return value
    case .stringLiteral(let value, _): return "\"\(value)\""
    case .runeLiteral(let value, _): return "'\(value)'"
    case .wildcard: return "_"
    case .variable(let name, let mutable, _): return mutable ? "mutable \(name)" : name
    case .enumCase(let name, let elements, _):
      let args = elements.map { arg in
        if let label = arg.label {
          return "\(label): \(arg.pattern.description)"
        } else {
          return arg.pattern.description
        }
      }.joined(separator: ", ")
      return ".\(name)(\(args))"
    case .comparisonPattern(let op, let value, let valueKind, _):
      let opStr: String
      switch op {
      case .greater: opStr = ">"
      case .less: opStr = "<"
      case .greaterEqual: opStr = ">="
      case .lessEqual: opStr = "<="
      }
      let rendered: String
      switch valueKind {
      case .integer, .float: rendered = value
      case .rune: rendered = "'\(value)'"
      case .compileTimeLiteral: rendered = value
      }
      return "\(opStr) \(rendered)"
    case .compileTimeLiteralPattern(let name, let negated, _):
      return negated ? "!= \(name)" : "== \(name)"
    case .andPattern(let left, let right, _):
      return "(\(left.description) and \(right.description))"
    case .orPattern(let left, let right, _):
      return "(\(left.description) or \(right.description))"
    case .notPattern(let pattern, _):
      return "not \(pattern.description)"
    case .traitObjectType(let targetType, _):
      return targetType.description
    case .traitObjectTypeBinding(let name, let mutable, let targetType, _):
      return mutable ? "mutable \(name) \(targetType.description)" : "\(name) \(targetType.description)"
    case .weakBinding(let name, let targetType, _):
      if let targetType {
        return "?\(targetType.description)(\(name))"
      }
      return "?\(name)"
    case .structPattern(let typeName, let elements, _):
      let args = elements.map { arg in
        if let label = arg.label {
          return "\(label): \(arg.pattern.description)"
        } else {
          return arg.pattern.description
        }
      }.joined(separator: ", ")
      return "\(typeName)(\(args))"
    case .tuplePattern(let elements, _):
      let args = elements.map { $0.pattern.description }.joined(separator: ", ")
      return "(\(args))"
    case .listPattern(let elements, _):
      let args = elements.map { $0.description }.joined(separator: ", ")
      return "[\(args)]"
    case .restPattern:
      return "..."
    }
  }
  
  /// The source span of this pattern
  public var span: SourceSpan {
    switch self {
    case .booleanLiteral(_, let span): return span
    case .nullLiteral(let span): return span
    case .integerLiteral(_, let span): return span
    case .negativeIntegerLiteral(_, let span): return span
    case .floatLiteral(_, let span): return span
    case .stringLiteral(_, let span): return span
    case .runeLiteral(_, let span): return span
    case .wildcard(let span): return span
    case .variable(_, _, let span): return span
    case .enumCase(_, _, let span): return span
    case .comparisonPattern(_, _, _, let span): return span
    case .compileTimeLiteralPattern(_, _, let span): return span
    case .andPattern(_, _, let span): return span
    case .orPattern(_, _, let span): return span
    case .notPattern(_, let span): return span
    case .traitObjectType(_, let span): return span
    case .traitObjectTypeBinding(_, _, _, let span): return span
    case .weakBinding(_, _, let span): return span
    case .structPattern(_, _, let span): return span
    case .tuplePattern(_, let span): return span
    case .listPattern(_, let span): return span
    case .restPattern(let span): return span
    }
  }
}

public struct MatchCaseNode {
  public let pattern: PatternNode
  /// Arm guard (`pat if cond then body`): evaluated with the pattern's
  /// bindings in scope; a false guard falls through to the next arm. The
  /// guard is arm-level, never on a sub-pattern.
  public let guardExpr: ExpressionNode?
  public let body: ExpressionNode

  public init(pattern: PatternNode, guardExpr: ExpressionNode? = nil, body: ExpressionNode) {
    self.pattern = pattern
    self.guardExpr = guardExpr
    self.body = body
  }
}

extension ExpressionNode {
  public var span: SourceSpan {
    switch self {
    case .integerLiteral(_, let span):
      return span
    case .floatLiteral(_, let span):
      return span
    case .stringLiteral(_, let span):
      return span
    case .runeLiteral(_, let span):
      return span
    case .booleanLiteral(_, let span):
      return span
    case .expectExpression(_, _, _, _, _, let span):
      return span
    case .nullLiteral(let span):
      return span
    case .identifier(_, let span):
      return span
    case .call(_, _, let span):
      return span
    case .memberPath(_, _, let span):
      return span
    case .interpolatedString(_, let span):
      return span
    case .whenExpression(_, _, let span):
      return span
    case .lambdaExpression(_, _, _, let span):
      return span
    case .implicitMemberExpression(_, _, let span):
      return span
    case .orElseExpression(_, _, let span):
      return span
    case .andThenExpression(_, _, let span):
      return span
    case .orReturnExpression(_, let span):
      return span
    case .flowReceiver(let span):
      return span
    case .flowChainExpression(_, let span):
      return span
    case .flowBindExpression(_, _, let span):
      return span
    case .isExpression(_, _, let span):
      return span
    case .isNotExpression(_, _, let span):
      return span
    case .comparisonChainExpression(_, _, let span):
      return span
    case .ptrExpression(_, _, let span):
      return span
    case .upgradeExpr(_, let span):
      return span
    case .collectionLiteral(_, let span):
      return span
    case .dictLiteral(_, let span):
      return span
    case .emptyLiteral(let span):
      return span
    case .castExpression(_, _, let span):
      return span
    case .arithmeticExpression(_, _, _, let span):
      return span
    case .comparisonExpression(_, _, _, let span):
      return span
    case .identityExpression(_, _, _, let span):
      return span
    case .bitwiseExpression(_, _, _, let span):
      return span
    case .andExpression(_, _, let span):
      return span
    case .orExpression(_, _, let span):
      return span
    case .unaryMinusExpression(_, let span):
      return span
    case .notExpression(_, let span):
      return span
    case .bitwiseNotExpression(_, let span):
      return span
    case .addressOfExpression(_, _, let span):
      return span
    case .derefExpression(_, let span):
      return span
    case .unsafeDerefExpression(_, let span):
      return span
    case .blockExpression(_, _, let span):
      return span
    case .unsafeExpression(_, let span):
      return span
    case .lockedExpression(_, _, _, let span):
      return span
    case .ifExpression(_, _, _, let span):
      return span
    case .whileExpression(_, _, let span):
      return span
    case .genericMethodCall(_, _, _, _, let span):
      return span
    case .qualifiedMethodCall(_, _, _, _, let span):
      return span
    case .qualifiedGenericMethodCall(_, _, _, _, _, let span):
      return span
    case .genericInstantiation(_, _, let span):
      return span
    case .subscriptExpression(_, _, let span):
      return span
    case .staticMethodCall(_, _, _, _, let span):
      return span
    case .typeReference(_, let span):
      return span
    case .typedStaticMethodCall(_, _, _, _, let span):
      return span
    case .forExpression(_, _, _, _, let span):
      return span
    case .rangeExpression(_, _, _, let span):
      return span
    }
  }
}
