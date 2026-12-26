// Typed AST node definitions for semantic analysis phase

import Foundation

public enum ValueCategory {
  case lvalue
  case rvalue
}
public enum SymbolKind {
  case variable(VariableKind)
  case function
  case type
  case module(ModuleSymbolInfo)
}

/// 符号的导入方式
/// 用于决定符号是否可以直接访问
public enum ImportKind {
  /// 当前模块定义的符号（包括文件合并）
  case local
  /// 显式成员导入：using "std/io" { Symbol } / using "std/io" { Symbol as Alias }
  case memberImport
  /// 导入模块全部可见成员：using "std";（不写列表）
  case batchImport
  /// 内部导入边，表示当前文件可见该模块但符号不直接可用
  case moduleImport
  
  /// 是否可以直接访问
  public var isDirectlyAccessible: Bool {
    switch self {
    case .local, .memberImport, .batchImport:
      return true
    case .moduleImport:
      return false
    }
  }
}

/// 模块符号信息
public struct ModuleSymbolInfo {
  /// 模块路径
  public let modulePath: [String]
  /// 模块中的公开符号（函数、类型等）
  public var publicSymbols: [String: Symbol]
  /// 模块中的公开类型
  public var publicTypes: [String: Type]
  
  public init(modulePath: [String], publicSymbols: [String: Symbol] = [:], publicTypes: [String: Type] = [:]) {
    self.modulePath = modulePath
    self.publicSymbols = publicSymbols
    self.publicTypes = publicTypes
  }
}
public enum VariableKind {
  case Value
  case MutableValue
  case Reference
  case MutableReference

  public var isMutable: Bool {
    switch self {
    case .MutableValue, .MutableReference:
      return true
    case .Value, .Reference:
      return false
    }
  }
}

/// Capture kind for lambda closures
///
/// Capture is copy-only. A mutable binding cannot be captured at all -- the
/// closure would hold a pointer to storage it does not own, so an escaping
/// closure would dangle -- so there is no mutable-capture case. sema enforces
/// this: `Cannot capture mutable variable '...'; hold the state in a Cell and
/// capture the cell instead`.
public enum CaptureKind {
  /// Value capture: copy the variable's value
  case byValue
  /// Reference capture: capture reference type, increment reference count
  case byReference
}

/// Captured variable information for lambda closures
public struct CapturedVariable {
  /// The captured variable symbol
  public let symbol: Symbol
  /// How the variable is captured
  public let captureKind: CaptureKind
  /// The FIRST use of the capture inside the closure (blame anchor for
  /// capture diagnostics, koralc's `Dict[def_id, Pair[Symbol, SourceSpan]]`).
  public let span: SourceSpan

  public init(symbol: Symbol, captureKind: CaptureKind, span: SourceSpan = .unknown) {
    self.symbol = symbol
    self.captureKind = captureKind
    self.span = span
  }
}
/// A `#let`'s fully typed, declaration-local literal payload.
public enum CompileTimeLiteral {
  case integer(value: String, type: Type)
  case float(value: String, type: Type)
  case boolean(Bool)
  case string(value: String, type: Type)
  case rune(value: String, type: Type)
  case nullPointer(type: Type)

  public var type: Type {
    switch self {
    case .integer(_, let type), .float(_, let type),
         .string(_, let type), .rune(_, let type),
         .nullPointer(let type):
      return type
    case .boolean:
      return .bool
    }
  }
}

public struct Symbol {
  public let defId: DefId
  public let type: Type
  public let kind: SymbolKind

  public init(
    defId: DefId,
    type: Type,
    kind: SymbolKind
  ) {
    self.defId = defId
    self.type = type
    self.kind = kind
  }

  public func isMutable() -> Bool {
    switch kind {
    case .variable(let varKind):
      switch varKind {
      case .MutableValue, .MutableReference:
        return true
      case .Value, .Reference:
        return false
      }
    case .function, .type, .module:
      return false
    }
  }
}
public indirect enum TypedProgram {
  case program(globalNodes: [TypedGlobalNode])
}

public struct TypedTraitConformance {
  public let traitDefId: DefId
  public let traitName: String
  public let traitTypeArgs: [Type]

  public init(traitDefId: DefId, traitName: String, traitTypeArgs: [Type]) {
    self.traitDefId = traitDefId
    self.traitName = traitName
    self.traitTypeArgs = traitTypeArgs
  }
}

public indirect enum TypedGlobalNode {
  /// `body != nil` is a C ABI export definition (`docs/design/cffi-design.md` §B).
  case foreignFunction(identifier: Symbol, parameters: [Symbol], body: TypedExpressionNode?)
  case foreignType(identifier: Symbol)
  case foreignStruct(identifier: Symbol, fields: [(name: String, type: Type)])
  /// `initializer != nil` is a C variable definition; otherwise this is an
  /// extern reference. `mutable` is a Koral-side write permission only.
  case foreignGlobalVariable(identifier: Symbol, mutable: Bool, initializer: TypedExpressionNode?)
  case globalVariable(identifier: Symbol, value: TypedExpressionNode, kind: VariableKind)
  case globalFunction(
    identifier: Symbol,
    parameters: [Symbol],
    body: TypedExpressionNode
  )
  case globalStructDeclaration(
    identifier: Symbol,
    parameters: [Symbol]
  )
  case globalEnumDeclaration(identifier: Symbol, cases: [EnumCase], isNonExhaustive: Bool)
  case genericTypeTemplate(name: String)
  case givenDeclaration(type: Type, trait: TypedTraitConformance?, methods: [TypedMethodDeclaration])
  case genericFunctionTemplate(name: String)
}
public struct TypedMethodDeclaration {
  public let identifier: Symbol
  public let parameters: [Symbol]
  public let body: TypedExpressionNode
  public let returnType: Type
}
public struct TypedStatementMatchCase {
  public let pattern: TypedPattern
  /// The arm guard, nil when the arm has none.
  public let guardExpr: TypedExpressionNode?
  public let body: TypedExpressionNode
}
public indirect enum TypedStatementNode {
  case variableDeclaration(identifier: Symbol, value: TypedExpressionNode, mutable: Bool)
  /// Tuple variable declaration: `let (a, _, c) = expr`
  /// Desugared into: temp = expr, then each slot binds the struct field at the
  /// same position. The fields come from the SUBJECT's declaration order; `nil`
  /// marks a discarded slot.
  case tupleVariableDeclaration(
    tupleSymbol: Symbol, tupleValue: TypedExpressionNode,
    bindings: [Symbol?])
  case assignment(
    target: TypedExpressionNode, operator: CompoundAssignmentOperator?, value: TypedExpressionNode,
    span: SourceSpan)
  case expression(TypedExpressionNode)
  case ifStatement(
    condition: TypedExpressionNode,
    thenBranch: TypedExpressionNode,
    elseBranch: TypedExpressionNode?)
  case ifPatternStatement(
    subject: TypedExpressionNode,
    pattern: TypedPattern,
    bindings: [(String, Bool, Type)],
    thenBranch: TypedExpressionNode,
    elseBranch: TypedExpressionNode?)
  case whileStatement(condition: TypedExpressionNode, body: TypedExpressionNode)
  case whilePatternStatement(
    subject: TypedExpressionNode,
    pattern: TypedPattern,
    bindings: [(String, Bool, Type)],
    body: TypedExpressionNode)
  case whenStatement(subject: TypedExpressionNode, cases: [TypedStatementMatchCase])
  case `return`(value: TypedExpressionNode?)
  case `break`
  case `continue`
  case deferStatement(expression: TypedExpressionNode)
}
public indirect enum TypedExpressionNode {
  case integerLiteral(value: String, type: Type)  // Store as string to support arbitrary precision
  case floatLiteral(value: String, type: Type)    // Store as string to support arbitrary precision
  case stringLiteral(value: String, type: Type)
  case interpolatedString(parts: [TypedInterpolatedPart], type: Type)
  case booleanLiteral(value: Bool, type: Type)
  case castExpression(expression: TypedExpressionNode, type: Type, span: SourceSpan)
  case arithmeticExpression(
    left: TypedExpressionNode, op: ArithmeticOperator, right: TypedExpressionNode, type: Type,
    span: SourceSpan)
  case wrappingArithmeticExpression(
    left: TypedExpressionNode, op: ArithmeticOperator, right: TypedExpressionNode, type: Type,
    span: SourceSpan)
  case comparisonExpression(
    left: TypedExpressionNode, op: ComparisonOperator, right: TypedExpressionNode, type: Type)
  case identityExpression(
    left: TypedExpressionNode, op: IdentityOperator, right: TypedExpressionNode, type: Type)
  case andExpression(left: TypedExpressionNode, right: TypedExpressionNode, type: Type)
  case orExpression(left: TypedExpressionNode, right: TypedExpressionNode, type: Type)
  case notExpression(expression: TypedExpressionNode, type: Type)
  /// Pattern matching test expression: `expr is pattern` → Bool
  /// - subject: The expression being tested
  /// - pattern: The pattern to match against
  /// - type: Always Bool
  case isExpression(subject: TypedExpressionNode, pattern: TypedPattern, type: Type)
  /// Negated pattern matching test expression: `expr is not pattern` → Bool
  /// - subject: The expression being tested
  /// - pattern: The pattern to match against
  /// - type: Always Bool
  case isNotExpression(subject: TypedExpressionNode, pattern: TypedPattern, type: Type)
  case bitwiseExpression(
    left: TypedExpressionNode, op: BitwiseOperator, right: TypedExpressionNode, type: Type,
    span: SourceSpan)
  case bitwiseNotExpression(expression: TypedExpressionNode, type: Type)
  case derefExpression(expression: TypedExpressionNode, type: Type)
  case unsafeDerefExpression(expression: TypedExpressionNode, type: Type)
  case referenceExpression(expression: TypedExpressionNode, type: Type)
  case ptrExpression(expression: TypedExpressionNode, type: Type)
  case variable(identifier: Symbol)
  case blockExpression(
    statements: [TypedStatementNode], tailExpression: TypedExpressionNode?, type: Type)
  case ifExpression(
    condition: TypedExpressionNode, thenBranch: TypedExpressionNode,
    elseBranch: TypedExpressionNode?, type: Type)
  /// Conditional pattern matching expression (if expr is pattern then body else ...)
  /// - subject: The expression being matched against
  /// - pattern: The pattern to match
  /// - bindings: Variable bindings introduced by the pattern (name, isMutable, type)
  /// - thenBranch: Expression to evaluate when pattern matches
  /// - elseBranch: Optional expression to evaluate when pattern doesn't match
  /// - type: The result type of the expression
  case ifPatternExpression(
    subject: TypedExpressionNode,
    pattern: TypedPattern,
    bindings: [(String, Bool, Type)],
    thenBranch: TypedExpressionNode,
    elseBranch: TypedExpressionNode?,
    type: Type)
  case call(callee: TypedExpressionNode, arguments: [TypedExpressionNode], type: Type)
  case genericCall(functionName: String, typeArgs: [Type], arguments: [TypedExpressionNode], type: Type)
  /// Method reference prepared for call lowering.
  /// - base: Receiver expression after sema receiver adjustment/materialization.
  /// - method: Unbound method symbol whose function type still includes the receiver parameter.
  /// - type: Must remain equal to `method.type`; bound callable conversion is not represented here.
  case methodReference(base: TypedExpressionNode, method: Symbol, typeArgs: [Type]?, methodTypeArgs: [Type]?, type: Type)
  /// Static method call on a type (e.g., `[Int]List.new()`, `Pair.new(1, 2)`)
  /// - baseType: The type on which the static method is called
  /// - methodName: The logical method name (before emitted symbol specialization)
  /// - typeArgs: Type arguments for generic types (e.g., [Int] for [Int]List)
  /// - methodTypeArgs: Method-level generic type arguments (e.g., [R] in Bool.[R]random)
  /// - arguments: Method arguments
  /// - type: Return type
  case staticMethodCall(baseType: Type, methodName: String, typeArgs: [Type], methodTypeArgs: [Type], arguments: [TypedExpressionNode], type: Type)
  case typeConstruction(identifier: Symbol, typeArgs: [Type]?, arguments: [TypedExpressionNode], type: Type)
  case memberPath(source: TypedExpressionNode, path: [Symbol])
  case enumConstruction(type: Type, caseName: String, arguments: [TypedExpressionNode])
  case intrinsicCall(TypedIntrinsic)
  case whenExpression(subject: TypedExpressionNode, cases: [TypedMatchCase], type: Type)
  /// Lambda expression (closure)
  /// - parameters: Typed parameter symbols
  /// - captures: Captured variables from outer scope
  /// - body: Lambda body expression
  /// - type: Function type of the lambda
  case lambdaExpression(
    parameters: [Symbol],
    captures: [CapturedVariable],
    body: TypedExpressionNode,
    type: Type
  )
  case lockedExpression(
    subject: TypedExpressionNode,
    identifier: Symbol,
    body: TypedExpressionNode,
    type: Type
  )
  /// Trait method placeholder for generic parameter method calls
  /// - traitName: The name of the trait (e.g., "Iterator", "Equatable")
  /// - traitMethodDefId: The trait method declaration identity.
  /// - methodName: The name of the method (e.g., "next", "equals")
  /// - base: The base expression (generic parameter reference)
  /// - methodTypeArgs: Method-level type arguments (for generic methods)
  /// - type: The expected function type of the method
  case traitMethodPlaceholder(
    traitName: String,
    /// Identity of the trait's declaration. `traitName` is display and C
    /// mangling only; comparisons use this.
    traitDefId: DefId,
    traitMethodDefId: DefId,
    methodName: String,
    base: TypedExpressionNode,
    methodTypeArgs: [Type],
    type: Type
  )
  /// Trait object conversion: wraps a concrete type value/reference into a trait object reference
  /// - inner: The original expression (concrete type value or reference)
  /// - traitName: The target trait name
  /// - traitTypeArgs: The trait's type arguments
  /// - concreteType: The concrete type being converted
  /// - type: The result type: reference(traitObject(...))
  case traitObjectConversion(
    inner: TypedExpressionNode,
    traitName: String,
    traitDefId: DefId,
    traitTypeArgs: [Type],
    concreteType: Type,
    type: Type
  )
  /// Trait object method call: dynamic dispatch through vtable
  /// - receiver: The trait object reference expression
  /// - traitName: The trait name
  /// - methodName: The method name
  /// - methodIndex: The method's index in the vtable
  /// - arguments: Method arguments (excluding receiver)
  /// - type: The return type
  case traitMethodCall(
    receiver: TypedExpressionNode,
    traitName: String,
    traitDefId: DefId,
    methodName: String,
    methodIndex: Int,
    arguments: [TypedExpressionNode],
    type: Type
  )
}

public enum TypedInterpolatedPart {
  case literal(String)
  case expression(TypedExpressionNode)
}
public indirect enum TypedIntrinsic {
  // Memory Management
  case allocMemory(count: TypedExpressionNode, resultType: Type)
  case allocString(len: TypedExpressionNode, resultType: Type)
  /// Unified storage block allocation: `alloc_block[T](cap)` (slice-design).
  case allocBlock(cap: TypedExpressionNode, elemType: Type, resultType: Type)
  /// Immortal empty block: `empty_block[T]()` (slice-design; no allocation).
  case emptyBlock(resultType: Type)
  case deallocMemory(ptr: TypedExpressionNode)
  case copyMemory(
    dest: TypedExpressionNode, source: TypedExpressionNode, count: TypedExpressionNode)
  case moveMemory(
    dest: TypedExpressionNode, source: TypedExpressionNode, count: TypedExpressionNode)
  case compareMemory(a: TypedExpressionNode, b: TypedExpressionNode, count: TypedExpressionNode)

  // Weak Reference Operations
  case emptyWeakRef(resultType: Type)
  case downgradeRef(val: TypedExpressionNode, resultType: Type)
  case upgradeRef(val: TypedExpressionNode, resultType: Type)

  // Pointer Operations
  case initMemory(ptr: TypedExpressionNode, val: TypedExpressionNode)
  case deinitMemory(ptr: TypedExpressionNode)
  case takeMemory(ptr: TypedExpressionNode)
  case nullPtr(resultType: Type)
  case fixedArrayLiteral(resultType: Type, elements: [TypedExpressionNode])

  // Thread Operations
  case spawnParallel(outHandle: TypedExpressionNode, outTid: TypedExpressionNode, closure: TypedExpressionNode, stackSize: TypedExpressionNode)
  case spawnConcurrent(outHandle: TypedExpressionNode, outTid: TypedExpressionNode, closure: TypedExpressionNode, stackSize: TypedExpressionNode)



  public var type: Type {
    switch self {
    case .allocMemory(_, let resultType), .allocString(_, let resultType),
         .allocBlock(_, _, let resultType), .emptyBlock(let resultType): return resultType
    case .deallocMemory: return .void
    case .copyMemory: return .void
    case .moveMemory: return .void
    case .compareMemory: return .int
    case .emptyWeakRef(let resultType): return resultType
    case .downgradeRef(_, let resultType): return resultType
    case .upgradeRef(_, let resultType): return resultType
    case .initMemory: return .void
    case .deinitMemory: return .void
    case .takeMemory(let ptr):
      if case .pointer(let element) = ptr.type { return element }
      if case .mutablePointer(let element) = ptr.type { return element }
      fatalError("takeMemory on non-pointer")
    case .nullPtr(let resultType): return resultType
    case .fixedArrayLiteral(let resultType, _): return resultType
    case .spawnParallel, .spawnConcurrent: return .int32


    }
  }
}
public indirect enum TypedPattern: CustomStringConvertible {
  case booleanLiteral(value: Bool)
  /// Null pointer literal pattern `null`: compared against the subject with
  /// the subject's own pointer type. That type is carried here so the MIR
  /// lowerer emits the `nullPtr` intrinsic at the joined flavor/pointee.
  case nullLiteral(resultType: Type)
  case integerLiteral(value: String)  // Store as string to support arbitrary precision
  /// Float literal pattern; the spelling is kept and the value takes the
  /// subject's width (`1.1` against `Float32` is `Float32(1.1)`).
  case floatLiteral(value: String)
  case stringLiteral(value: String)
  case wildcard
  case variable(symbol: Symbol)
  case traitObjectType(targetType: Type)
  case traitObjectTypeBinding(symbol: Symbol, targetType: Type)
  /// Weak-reference unpacking `?name` / `?TypeName(name)`: matches when the
  /// handle is still alive and binds the strong reference.
  case weakBinding(symbol: Symbol)
  case enumCase(caseName: String, tagIndex: Int, elements: [TypedPattern])
  
  // Comparison pattern - matches values based on comparison operators
  // - operator: The comparison operator (>, <, >=, <=)
  // - value: The literal to compare against. A rune is desugared to its code
  //   point here, so the spelling carries the subject's domain: integer
  //   digits, a code point, or a float spelling.
  case comparisonPattern(operator: ComparisonPatternOperator, value: String)
  
  // Combination patterns for logical composition of patterns
  case andPattern(left: TypedPattern, right: TypedPattern)
  case orPattern(left: TypedPattern, right: TypedPattern)
  case notPattern(pattern: TypedPattern)
  /// Struct destructuring pattern (type-checked)
  /// - typeName: struct type name
  /// - elements: type-checked sub-patterns, ordered by field declaration order
  case structPattern(typeName: String, elements: [TypedPattern])
  /// List destructuring pattern (type-checked). Element slots are checked
  /// against the list's element type; a rest slot makes the length a lower
  /// bound instead of an exact count.
  ///
  /// `ops` carries the std methods the MIR lowerer needs to read the subject's
  /// length and elements. They are resolved here, where the subject's element
  /// type is known, exactly as an ordinary `xs.count()` call resolves them.
  case listPattern(elements: [TypedPattern], ops: ListPatternOps)
  /// Rest slot `...`: swallows zero or more of the remaining slots. It never
  /// binds, so it contributes no symbols and no type of its own.
  case restPattern

  public var description: String {
    switch self {
    case .booleanLiteral(let v): return "\(v)"
    case .nullLiteral: return "null"
    case .integerLiteral(let v): return "\(v)"
    case .floatLiteral(let v): return Self.canonicalFloatPatternDescription(v)
    case .stringLiteral(let v): return "\"\(v)\""
    case .wildcard: return "_"
    case .variable(let s):
      // The NAME, never the DefId number: two compilers number their DefIds
      // differently, so a message quoting `def#3` can never agree with one
      // quoting `sym#7`. The name is also the thing the reader wrote.
      let name =
        SemanticErrorContext.currentCompilerContext?.getName(s.defId)
        ?? "<binding>"
      return s.isMutable() ? "mutable \(name)" : name
    case .traitObjectType(let targetType): return targetType.description
    case .traitObjectTypeBinding(let symbol, let targetType):
      _ = symbol
      return targetType.description
    case .weakBinding(let symbol):
      let name = SemanticErrorContext.currentCompilerContext?.getName(symbol.defId) ?? "<binding>"
      return "?\(name)"
    case .enumCase(let name, _, let elements):
      let args = elements.map { $0.description }.joined(separator: ", ")
      return ".\(name)(\(args))"
    case .comparisonPattern(let op, let value):
      let opStr: String
      switch op {
      case .greater: opStr = ">"
      case .less: opStr = "<"
      case .greaterEqual: opStr = ">="
      case .lessEqual: opStr = "<="
      }
      return "\(opStr) \(value)"
    case .andPattern(let left, let right):
      return "(\(left) and \(right))"
    case .orPattern(let left, let right):
      return "(\(left) or \(right))"
    case .notPattern(let pattern):
      return "not \(pattern)"
    case .structPattern(let typeName, let elements):
      let args = elements.map { $0.description }.joined(separator: ", ")
      return "\(typeName)(\(args))"
    case .listPattern(let elements, _):
      let args = elements.map { $0.description }.joined(separator: ", ")
      return "[\(args)]"
    case .restPattern:
      return "..."
    }
  }

  private static func canonicalFloatPatternDescription(_ value: String) -> String {
    let spelling = value.replacingOccurrences(of: "_", with: "")
    if let parsed = Double(spelling), parsed == 0 {
      return "0.0"
    }
    return value
  }
}

/// The std operations a list pattern needs at MIR time.
public struct ListPatternOps {
  /// The subject's `List` type. Monomorphization re-resolves the methods below
  /// against this once it is concrete -- a symbol kept from the template would
  /// name a function that is never emitted.
  public let listType: Type
  /// The list's element type -- what every non-rest slot is checked against.
  public let elementType: Type
  /// `List.count()`, returning the subject's length.
  public let countSymbol: Symbol
  /// `List.__index_get(Int)`, reading one element by position.
  public let indexSymbol: Symbol

  public init(listType: Type, elementType: Type, countSymbol: Symbol, indexSymbol: Symbol) {
    self.listType = listType
    self.elementType = elementType
    self.countSymbol = countSymbol
    self.indexSymbol = indexSymbol
  }
}
public struct TypedMatchCase {
  public let pattern: TypedPattern
  /// The arm guard, nil when the arm has none.
  public let guardExpr: TypedExpressionNode?
  public let body: TypedExpressionNode
}
extension TypedExpressionNode {
  var type: Type {
    switch self {
    case .integerLiteral(_, let type),
      .floatLiteral(_, let type),
      .stringLiteral(_, let type),
      .interpolatedString(_, let type),
      .booleanLiteral(_, let type),
      .castExpression(_, let type, _),
      .arithmeticExpression(_, _, _, let type, _),
      .wrappingArithmeticExpression(_, _, _, let type, _),
      .comparisonExpression(_, _, _, let type),
      .identityExpression(_, _, _, let type),
      .andExpression(_, _, let type),
      .orExpression(_, _, let type),
      .notExpression(_, let type),
      .isExpression(_, _, let type),
      .isNotExpression(_, _, let type),
      .bitwiseExpression(_, _, _, let type, _),
      .bitwiseNotExpression(_, let type),
      .derefExpression(_, let type),
      .unsafeDerefExpression(_, let type),
      .referenceExpression(_, let type),
      .ptrExpression(_, let type),
      .blockExpression(_, _, let type),
      .ifExpression(_, _, _, let type),
      .ifPatternExpression(_, _, _, _, _, let type),
      .call(_, _, let type),
      .genericCall(_, _, _, let type),
      .methodReference(_, _, _, _, let type),
      .staticMethodCall(_, _, _, _, _, let type),
      .typeConstruction(_, _, _, let type),
      .enumConstruction(let type, _, _):
      return type
    case .variable(let identifier):
      return identifier.type
    case .memberPath(_, let path):
      return path.last?.type ?? .void
    case .intrinsicCall(let node):
      return node.type
    case .whenExpression(_, _, let type):
      return type
    case .lambdaExpression(_, _, _, let type):
      return type
    case .lockedExpression(_, _, _, let type):
      return type
    case .traitMethodPlaceholder(_, _, _, _, _, _, let type):
      return type
    case .traitObjectConversion(_, _, _, _, _, let type):
      return type
    case .traitMethodCall(_, _, _, _, _, _, let type):
      return type
    }
  }

  /// Where a checked operation was anchored when the operation node was
  /// built -- the same place the reference compiler's `typed_expr_span_at`
  /// blames:
  ///
  /// - binary arithmetic / wrapping / bitwise: the LEFT operand as written
  /// - conversion (`T(x)`): the converted source expression as written
  /// - negation (desugared to `0 - x`): the negated operand as written
  /// - compound assignment (desugared): the assignment target as written
  ///
  /// `.unknown` for the constructs that carry no stamp (compiler-internal
  /// synthesis). A panic on an unstamped operation prints without a source
  /// location rather than with a guessed one.
  var span: SourceSpan {
    switch self {
    case .castExpression(_, _, let span),
      .arithmeticExpression(_, _, _, _, let span),
      .wrappingArithmeticExpression(_, _, _, _, let span),
      .bitwiseExpression(_, _, _, _, let span):
      return span
    default:
      return .unknown
    }
  }

  var valueCategory: ValueCategory {
    switch self {
    case .variable:
      return .lvalue
    case .memberPath(let source, _):
      // member access is lvalue if the source is lvalue
      return source.valueCategory
    case .derefExpression:
      return .lvalue
    case .unsafeDerefExpression:
      return .lvalue
    case .referenceExpression:

      // &expr 是一个临时值（指针）
      return .rvalue
    case .ptrExpression:
      return .rvalue
    case .castExpression(let inner, let type, _):
      // Reference-to-reference casts (identity, ref↔ref mutable) preserve the
      // underlying value category because the C representation is identical
      // (struct __koral_Ref). All other casts produce rvalues.
      switch (inner.type, type) {
      case (.reference, .reference),
           (.reference, .mutableReference),
           (.mutableReference, .reference),
           (.mutableReference, .mutableReference):
        return inner.valueCategory
      default:
        if inner.type == type {
          return inner.valueCategory
        }
        return .rvalue
      }
    default:
      return .rvalue
    }
  }

  /// Creates a block expression that declares a temporary variable and evaluates a body.
  /// This replaces the former `letExpression` node.
  static func makeLetBlock(
    identifier: Symbol, value: TypedExpressionNode, body: TypedExpressionNode, type: Type
  ) -> TypedExpressionNode {
    return .blockExpression(statements: [
      .variableDeclaration(identifier: identifier, value: value, mutable: identifier.isMutable()),
    ], tailExpression: body, type: type)
  }
}
