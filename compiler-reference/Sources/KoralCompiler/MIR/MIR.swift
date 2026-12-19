import Foundation

struct MIRBlockID: Hashable, CustomStringConvertible {
  let rawValue: Int

  init(rawValue: Int) {
    self.rawValue = rawValue
  }

  var description: String { "bb\(rawValue)" }
}

struct MIRLocalID: Hashable, CustomStringConvertible {
  let rawValue: Int

  init(rawValue: Int) {
    self.rawValue = rawValue
  }

  var description: String { "%\(rawValue)" }
}

struct MIRScopeID: Hashable, CustomStringConvertible {
  let rawValue: Int

  init(rawValue: Int) {
    self.rawValue = rawValue
  }

  var description: String { "scope\(rawValue)" }
}

struct MIRProgram {
  let globals: [MIRGlobal]
  /// Pruned to the reachable set at codegen time (see CodeGenReachability.swift).
  var functions: [MIRFunction]
  let context: CompilerContext
  let staticMethodLookup: [MethodInstanceKey: DefId]
  let traits: [String: TraitDeclInfo]
  /// Traits indexed by DECLARATION. `traits` is keyed by spelling; identity
  /// questions must be answered here.
  let traitDeclsByDefId: [DefId: TraitDeclInfo]
  let conformanceWitnesses: [String: ConformanceWitness]
  let receiverMethodDispatch: [DefId: ReceiverMethodDispatchInfo]

  /// Look up an instantiated static method by the receiver's owner identity AND
  /// its instantiation arguments -- `List[String].new` and `List[Rune].new` are
  /// two entries.
  func lookupStaticMethod(receiverType: Type, methodDefId: DefId) -> DefId? {
    staticMethodLookup[context.receiverMethodKey(receiverType, methodDefId)]
  }
}

enum MIRGlobal {
  /// `isDefinition` marks a C ABI export (body-bearing `let foreign`).
  case foreignFunction(identifier: Symbol, parameters: [Symbol], isDefinition: Bool)
  case foreignType(identifier: Symbol)
  case foreignStruct(identifier: Symbol, fields: [(name: String, type: Type)])
  /// `initializer` is a C static initializer (constant literal) when present.
  case foreignGlobalVariable(identifier: Symbol, mutable: Bool, initializer: TypedExpressionNode?)
  case globalVariable(identifier: Symbol, initializerFunction: Symbol, kind: VariableKind)
  case structDeclaration(identifier: Symbol, parameters: [Symbol])
  case enumDeclaration(identifier: Symbol, cases: [EnumCase])
  case function(identifier: Symbol, parameters: [Symbol], kind: MIRFunctionKind)
  case given(type: Type, trait: TypedTraitConformance?, methods: [Symbol])
  case traitVTable(MIRTraitVTable)
  case templatePlaceholder(name: String)
}

struct MIRTraitVTable {
  let concreteType: Type
  /// Display and C mangling only.
  let traitName: String
  /// Identity of the trait's declaration -- what the vtable is keyed on.
  let traitDefId: DefId
  let traitTypeArguments: [Type]
  let methods: [MIRTraitVTableMethod]

  var key: MIRTraitVTableKey {
    MIRTraitVTableKey(
      concreteType: concreteType,
      traitDefId: traitDefId,
      traitTypeArguments: traitTypeArguments
    )
  }
}

struct MIRTraitVTableMethod {
  let traitMethodDefId: DefId
  let name: String
  let returnType: Type?
  let parameters: [MIRTraitVTableParameter]
  let selfByValue: Bool
}

struct MIRTraitVTableParameter {
  let name: String
  let type: Type?
  let isSelf: Bool
}

/// Identity of a vtable: (concrete type, trait declaration, trait arguments).
/// Deliberately does NOT contain the trait's spelling -- two same-named traits
/// from different modules are different traits and need different vtables.
struct MIRTraitVTableKey: Hashable {
  let concreteType: Type
  let traitDefId: DefId
  let traitTypeArguments: [Type]
}

enum MIRFunctionKind {
  case global
  case given(type: Type, trait: TypedTraitConformance?)
}

/// A function whose result is a raw pointer / borrowed reference RETURNS A
/// VIEW INTO ITS ARGUMENTS' MEMORY. Such a call must pass +0 (borrowed)
/// handles and the callee must not release them -- koralc's borrowed-self
/// convention (`codegen_borrowed_self.koral`). Both halves matter: with only
/// one, the callee releases a consumed handle (or the caller releases a +0
/// one) and the returned view dangles -- the `TimeZone.offset_at` →
/// `CString.from_string_unchecked(n).borrow_ptr()` shape.
func mirResultBorrowsArguments(_ t: Type) -> Bool {
  switch t {
  case .pointer, .mutablePointer, .borrowedReference, .mutableBorrowedReference:
    return true
  default:
    return false
  }
}

struct MIRFunction {
  let identifier: Symbol
  let parameters: [Symbol]
  let returnType: Type
  let kind: MIRFunctionKind
  let entryBlock: MIRBlockID
  var locals: [MIRLocal]
  var blocks: [MIRBasicBlock]
}

/// A local slot.
///
/// There is no mutability on it: mutability is a SEMA property, enforced when
/// the binding is declared. MIR only needs to know which storage a local lives
/// in and which `Symbol` it came from. `mutability` used to be carried here and
/// was never read -- including the capture case, which decided it from
/// `capture.isMutable()` and then never looked at the answer (and could not
/// have: sema rejects a mutable capture outright, `Cannot capture mutable
/// variable ... hold the state in a Cell and capture the cell instead`).
struct MIRLocal {
  let id: MIRLocalID
  let name: String
  let type: Type
  let storage: MIRStorage
  let symbol: Symbol?
}

enum MIRStorage {
  case parameter
  case capture
  case local
  case temporary
}

struct MIRBasicBlock {
  let id: MIRBlockID
  var statements: [MIRStatement]
  var terminator: MIRTerminator
}

enum MIRStatement {
  case declare(MIRLocalID)
  case assign(MIRPlace, MIRValue)
  // Scalar-slot atomic access (concurrency-design.md §对象锁语义): sequential-
  // consistency load/store for `mutable` scalar fields and global scalar slots.
  case atomicLoad(MIRLocalID, MIRPlace)
  case atomicStore(MIRPlace, MIRValue)
  // Handle swap: the slot's old value moves into `old_target` (bit-copy, no
  // retain), then the new value is written. The old value is released AFTER
  // the caller's `unlock` -- a destructor never runs inside the lock.
  case exchange(MIRPlace, MIRLocalID, MIRValue)
  case drop(MIRPlace)
  case retain(MIRValue)
  case release(MIRValue)
  case evaluate(MIRValue)
  // Object-lock critical-section boundaries (concurrency-design.md). The
  // lowerer places them in pairs: the lock address is either the hidden first
  // field of a safe `sendable mutable` object's managed payload (`handle.ptr`
  // is the payload pointer) or a per-variable static lock for a `let mutable`
  // global. A critical section is one machine-level access; no user code runs
  // inside (the lock needs no reentrancy).
  case lock(MIRLockTarget)
  case unlock(MIRLockTarget)
  case scopeEnter(MIRScopeID)
  case scopeExit(MIRScopeID)
  case debugSource(SourceSpan)
}

/// The lock target of a `lock`/`unlock` operation.
///
/// `objectLock(handle)`: the handle local holds a managed nominal handle
/// (`struct X { void* ptr; }`); the lock is the payload's hidden first field,
/// and `handle.ptr` cast to the payload type is the lock address (codegen
/// emits `&payload->__lock`, not relying on the offset-0 coincidence).
/// `globalLock(defId)`: the per-variable static lock of a `let mutable`
/// global (static zero-init is a valid fresh state: owner=0 / recursion=0).
enum MIRLockTarget {
  case objectLock(MIRLocalID)
  case globalLock(DefId)
}

enum MIRTerminator {
  case goto(MIRBlockID)
  case branch(condition: MIROperand, thenBlock: MIRBlockID, elseBlock: MIRBlockID)
  case switchValue(MIROperand, cases: [MIRSwitchCase], defaultBlock: MIRBlockID?)
  case returnValue(MIROperand?)
  case unreachable
}

indirect enum MIRPlace {
  case local(MIRLocalID)
  case global(DefId)
  case field(base: MIRPlace, field: Symbol)
  case enumPayload(base: MIRPlace, caseName: String, fieldName: String, fieldIndex: Int, fieldType: Type)
  case deref(base: MIRValue, pointee: Type)
  case pointerElement(base: MIRValue, element: Type)
}

indirect enum MIRValue {
  case operand(MIROperand)
  case placeRead(MIRPlace, ownership: MIROwnershipUse)
  case binary(MIRBinaryOperation)
  case unary(MIRUnaryOperation)
  case call(MIRCall)
  case aggregate(MIRAggregate)
  case enumCase(MIREnumConstruction)
  case enumTag(MIREnumTag)
  case traitObjectConversion(MIRTraitObjectConversion)
  case traitMethodCall(MIRTraitMethodCall)
  case ref(MIRPlace, kind: MIRReferenceKind, allocation: MIRReferenceAllocation)
  case pointer(MIRPlace)
  case cast(MIROperand, to: Type, span: SourceSpan)
  case intrinsic(MIRIntrinsic)
  case lambda(MIRLambda)
}

enum MIROperand {
  case local(MIRLocalID)
  case constant(MIRConstant)
  case function(Symbol)
}

enum MIRConstant {
  case integer(String, Type)
  case float(String, Type)
  case string(String, Type)
  case boolean(Bool)
  case void
}

enum MIROwnershipUse {
  case copy
  case move
  case borrow
  case take
}

struct MIRBinaryOperation {
  let left: MIROperand
  let operatorKind: MIRBinaryOperator
  let right: MIROperand
  let type: Type
  /// The panic anchor of a checked operation (see `TypedExpressionNode.span`).
  /// Defaults to `.unknown` for the operations that cannot panic.
  var span: SourceSpan = .unknown
}

enum MIRBinaryOperator {
  case arithmetic(ArithmeticOperator, checked: Bool)
  case wrappingArithmetic(ArithmeticOperator)
  case comparison(ComparisonOperator)
  case identity(negated: Bool, traitObject: Bool)
  case logicalAnd
  case logicalOr
  case bitwise(BitwiseOperator, checkedShift: Bool)
}

struct MIRUnaryOperation {
  let operatorKind: MIRUnaryOperator
  let operand: MIROperand
  let type: Type
}

enum MIRUnaryOperator {
  case logicalNot
  case bitwiseNot
}

enum MIRReferenceKind {
  case shared
  case mutable
  case weak
  case mutableWeak
}

enum MIRReferenceAllocation {
  case stackBorrow
  case heapOwned
  case heapOwnedMove
}

struct MIRCall {
  let callee: MIROperand
  let arguments: [MIRValue]
  let argumentOwnerships: [MIROwnershipUse]
  let type: Type
}

struct MIRAggregate {
  let type: Type
  let fields: [MIRValue]
}

struct MIREnumConstruction {
  let type: Type
  let caseName: String
  let arguments: [MIRValue]
}

struct MIREnumTag {
  let subject: MIRValue
  let enumType: Type
}

struct MIRTraitObjectConversion {
  let inner: MIRValue
  let sourceOwnership: MIROwnershipUse
  let traitName: String
  let traitDefId: DefId
  let traitTypeArguments: [Type]
  let concreteType: Type
  let type: Type

  var vtableKey: MIRTraitVTableKey {
    MIRTraitVTableKey(
      concreteType: concreteType,
      traitDefId: traitDefId,
      traitTypeArguments: traitTypeArguments
    )
  }
}

struct MIRTraitMethodCall {
  let receiver: MIRValue
  let receiverOwnership: MIROwnershipUse
  let traitName: String
  let traitDefId: DefId
  let traitTypeArguments: [Type]
  let methodName: String
  let methodIndex: Int
  let arguments: [MIRValue]
  let argumentOwnerships: [MIROwnershipUse]
  let type: Type
}

struct MIRLambda {
  let parameters: [Symbol]
  let captures: [CapturedVariable]
  let captureSources: [MIRPlace]
  let function: MIRFunction
  let type: Type
}

indirect enum MIRIntrinsic {
  case allocMemory(count: MIRValue, resultType: Type)
  case allocString(len: MIRValue, resultType: Type)
  case allocBlock(cap: MIRValue, elemType: Type, resultType: Type)
  case emptyBlock(resultType: Type)
  case deallocMemory(ptr: MIRValue)
  case copyMemory(dest: MIRValue, source: MIRValue, count: MIRValue)
  case moveMemory(dest: MIRValue, source: MIRValue, count: MIRValue)
  case compareMemory(a: MIRValue, b: MIRValue, count: MIRValue)
  case emptyWeakRef(resultType: Type)
  case downgradeRef(value: MIRValue, resultType: Type)
  case upgradeRef(value: MIRValue, resultType: Type)
  case traitObjectMatches(value: MIRValue, traitName: String, traitDefId: DefId, traitTypeArguments: [Type], concreteType: Type)
  case traitObjectDowncast(value: MIRValue, resultType: Type)
  case initMemory(ptr: MIRValue, value: MIRValue)
  case deinitMemory(ptr: MIRValue)
  case takeMemory(ptr: MIRValue, resultType: Type)
  case nullPtr(resultType: Type)
  case fixedArrayLiteral(resultType: Type, elements: [MIRValue])
  case spawnParallel(outHandle: MIRValue, outTid: MIRValue, closure: MIRValue, stackSize: MIRValue)
  case spawnConcurrent(outHandle: MIRValue, outTid: MIRValue, closure: MIRValue, stackSize: MIRValue)
}

struct MIRSwitchCase {
  let value: MIRConstant
  let target: MIRBlockID
}

struct MIRExprResult {
  let type: Type
  let category: ValueCategory
  let operand: MIROperand?
  let place: MIRPlace?
}
