import Foundation

struct MIRVerificationError: Error, CustomStringConvertible, LocalizedError {
  let message: String

  var description: String { message }
  var errorDescription: String? { message }
}

final class MIRVerifier {
  private let program: MIRProgram
  private var context: CompilerContext { program.context }
  private lazy var traitVTablesByKey: [MIRTraitVTableKey: MIRTraitVTable] = {
    var result: [MIRTraitVTableKey: MIRTraitVTable] = [:]
    for global in program.globals {
      guard case .traitVTable(let vtable) = global else { continue }
      result[vtable.key] = vtable
    }
    return result
  }()
  private lazy var traitVTableKeys: Set<MIRTraitVTableKey> = Set(
    program.globals.compactMap { global in
      guard case .traitVTable(let vtable) = global else { return nil }
      return vtable.key
    }
  )

  init(program: MIRProgram) {
    self.program = program
  }

  func verify() throws {
    try verifyTraitVTableInventory()
    for global in program.globals {
      try verify(global)
    }
    for function in program.functions {
      try verify(function)
    }
  }

  private func verifyTraitVTableInventory() throws {
    let keys: [MIRTraitVTableKey] = program.globals.compactMap { global in
      guard case .traitVTable(let vtable) = global else { return nil }
      return vtable.key
    }
    if Set(keys).count != keys.count {
      throw MIRVerificationError(message: "MIR verification failed in trait vtable inventory: duplicate vtable key")
    }
  }

  private func verify(_ global: MIRGlobal) throws {
    switch global {
    case .traitVTable(let vtable):
      if vtable.traitName.isEmpty {
        throw MIRVerificationError(message: "MIR verification failed in trait vtable: empty trait name")
      }
      if context.containsGenericParameter(vtable.concreteType) {
        throw MIRVerificationError(message: "MIR verification failed in trait vtable \(vtable.traitName): unresolved concrete type")
      }
      for argument in vtable.traitTypeArguments where context.containsGenericParameter(argument) {
        throw MIRVerificationError(message: "MIR verification failed in trait vtable \(vtable.traitName): unresolved trait type argument")
      }
      let traitRef = CanonicalTraitRef(
        traitName: vtable.traitName,
        traitDefId: vtable.traitDefId,
        traitTypeArgs: vtable.traitTypeArguments
      )
      let witnessKey = ConformanceWitness.key(selfType: vtable.concreteType, traitRef: traitRef)
      guard let witness = program.conformanceWitnesses[witnessKey] else {
        throw MIRVerificationError(message: "MIR verification failed in trait vtable \(vtable.traitName): missing conformance witness")
      }
      if witness.requirementSlots.count != vtable.methods.count {
        throw MIRVerificationError(message: "MIR verification failed in trait vtable \(vtable.traitName): witness slot count does not match vtable method count")
      }
      for (slot, method) in zip(witness.requirementSlots, vtable.methods) {
        if slot.index < 0 || slot.index >= vtable.methods.count {
          throw MIRVerificationError(message: "MIR verification failed in trait vtable \(vtable.traitName): invalid witness slot index \(slot.index)")
        }
        if slot.index >= 0 && vtable.methods[slot.index].name != slot.methodName {
          throw MIRVerificationError(message: "MIR verification failed in trait vtable \(vtable.traitName): witness slot \(slot.index) does not align with method '\(slot.methodName)'")
        }
        if method.name != slot.methodName {
          throw MIRVerificationError(message: "MIR verification failed in trait vtable \(vtable.traitName): vtable method order does not match witness order")
        }
        if method.parameters.count != slot.parameters.count {
          throw MIRVerificationError(message: "MIR verification failed in trait vtable \(vtable.traitName).\(method.name): parameter count does not match witness slot")
        }
        for (parameter, slotParameter) in zip(method.parameters, slot.parameters) {
          guard let parameterType = parameter.type else {
            throw MIRVerificationError(message: "MIR verification failed in trait vtable \(vtable.traitName).\(method.name): missing parameter type")
          }
          if parameter.name != slotParameter.name || parameter.isSelf != (slotParameter.name == "self") || parameterType != slotParameter.type {
            throw MIRVerificationError(message: "MIR verification failed in trait vtable \(vtable.traitName).\(method.name): parameter metadata does not match witness slot")
          }
        }
        if method.returnType != slot.returnType {
          throw MIRVerificationError(message: "MIR verification failed in trait vtable \(vtable.traitName).\(method.name): return type does not match witness slot")
        }
        if witness.localImplementationDefIdsByTraitMethodDefId[slot.traitMethodDefId] == nil &&
            !witness.directParentTraitRefs.contains(where: { parent in
              parent == slot.declaringTraitRef
            }) &&
            slot.declaringTraitRef == witness.traitRef {
          throw MIRVerificationError(message: "MIR verification failed in trait vtable \(vtable.traitName).\(method.name): requirement slot has no implementation witness")
        }
      }
    default:
      break
    }
  }

  private func verify(_ function: MIRFunction) throws {
    guard !function.blocks.isEmpty else {
      try fail(function, "function has no basic blocks")
    }

    let blockIDs = Set(function.blocks.map(\.id))
    guard blockIDs.count == function.blocks.count else {
      try fail(function, "function has duplicate basic block IDs")
    }
    guard blockIDs.contains(function.entryBlock) else {
      try fail(function, "entry block \(function.entryBlock) is missing")
    }

    let localIDs = Set(function.locals.map(\.id))
    guard localIDs.count == function.locals.count else {
      try fail(function, "function has duplicate local IDs")
    }

    let parameterLocals = function.locals.filter { $0.storage == .parameter }
    guard parameterLocals.count == function.parameters.count else {
      try fail(function, "parameter local count does not match parameter count")
    }

    for (index, parameter) in function.parameters.enumerated() {
      guard index < parameterLocals.count else { break }
      if parameterLocals[index].type != parameter.type {
        try fail(function, "parameter local \(index) type does not match parameter type")
      }
    }

    if context.containsGenericParameter(function.identifier.type) {
      try fail(function, "generic function type reached MIR lowering")
    }

    for local in function.locals where context.containsGenericParameter(local.type) {
      try fail(function, "local \(local.id) \(local.name) has unresolved generic type \(context.getDebugName(local.type))")
    }

    for block in function.blocks {
      for statement in block.statements {
        try verifyStatement(statement, in: function, localIDs: localIDs)
      }
      try verifyTerminator(block.terminator, in: function, blockIDs: blockIDs, localIDs: localIDs)
    }
  }

  private func verifyStatement(
    _ statement: MIRStatement,
    in function: MIRFunction,
    localIDs: Set<MIRLocalID>
  ) throws {
    switch statement {
    case .declare(let local):
      try verifyLocal(local, in: function, localIDs: localIDs)
    case .assign(let place, let value):
      try verifyPlace(place, in: function, localIDs: localIDs)
      try verifyValue(value, in: function, localIDs: localIDs)
    case .atomicLoad(let target, let place):
      try verifyLocal(target, in: function, localIDs: localIDs)
      try verifyPlace(place, in: function, localIDs: localIDs)
    case .atomicStore(let place, let value):
      try verifyPlace(place, in: function, localIDs: localIDs)
      try verifyValue(value, in: function, localIDs: localIDs)
    case .exchange(let place, let oldTarget, let value):
      try verifyPlace(place, in: function, localIDs: localIDs)
      try verifyLocal(oldTarget, in: function, localIDs: localIDs)
      try verifyValue(value, in: function, localIDs: localIDs)
    case .drop(let place):
      try verifyPlace(place, in: function, localIDs: localIDs)
    case .retain(let value),
         .release(let value),
          .evaluate(let value):
      try verifyValue(value, in: function, localIDs: localIDs)
    case .lock(let lock), .unlock(let lock):
      switch lock {
      case .objectLock(let handle):
        try verifyLocal(handle, in: function, localIDs: localIDs)
      case .globalLock:
        break
      }
    case .scopeEnter, .scopeExit, .debugSource:
      break
    }
  }

  private func verifyTerminator(
    _ terminator: MIRTerminator,
    in function: MIRFunction,
    blockIDs: Set<MIRBlockID>,
    localIDs: Set<MIRLocalID>
  ) throws {
    switch terminator {
    case .goto(let target):
      try verifyTarget(target, in: function, blockIDs: blockIDs)
    case .branch(let condition, let thenBlock, let elseBlock):
      try verifyOperand(condition, in: function, localIDs: localIDs)
      try verifyTarget(thenBlock, in: function, blockIDs: blockIDs)
      try verifyTarget(elseBlock, in: function, blockIDs: blockIDs)
    case .switchValue(let operand, let cases, let defaultBlock):
      try verifyOperand(operand, in: function, localIDs: localIDs)
      for switchCase in cases {
        try verifyConstant(switchCase.value, in: function)
        try verifyTarget(switchCase.target, in: function, blockIDs: blockIDs)
      }
      if let defaultBlock {
        try verifyTarget(defaultBlock, in: function, blockIDs: blockIDs)
      }
    case .returnValue(let operand):
      if let operand {
        try verifyOperand(operand, in: function, localIDs: localIDs)
      }
    case .unreachable:
      break
    }
  }

  private func verifyPlace(
    _ place: MIRPlace,
    in function: MIRFunction,
    localIDs: Set<MIRLocalID>
  ) throws {
    switch place {
    case .local(let local):
      try verifyLocal(local, in: function, localIDs: localIDs)
    case .global:
      break
    case .field(let base, let field):
      try verifyPlace(base, in: function, localIDs: localIDs)
      try verifyConcrete(field.type, in: function, description: "field place has unresolved generic type")
    case .enumPayload(let base, _, _, _, let fieldType):
      try verifyPlace(base, in: function, localIDs: localIDs)
      try verifyConcrete(fieldType, in: function, description: "enum payload place has unresolved generic type")
    case .deref(let base, let pointee),
         .pointerElement(let base, let pointee):
      try verifyValue(base, in: function, localIDs: localIDs)
      try verifyConcrete(pointee, in: function, description: "place projection has unresolved generic type")
    }
  }

  private func verifyValue(
    _ value: MIRValue,
    in function: MIRFunction,
    localIDs: Set<MIRLocalID>
  ) throws {
    switch value {
    case .operand(let operand):
      try verifyOperand(operand, in: function, localIDs: localIDs)
    case .placeRead(let place, _):
      try verifyPlace(place, in: function, localIDs: localIDs)
    case .binary(let operation):
      try verifyOperand(operation.left, in: function, localIDs: localIDs)
      try verifyOperand(operation.right, in: function, localIDs: localIDs)
      try verifyConcrete(operation.type, in: function, description: "binary operation has unresolved generic type")
    case .unary(let operation):
      try verifyOperand(operation.operand, in: function, localIDs: localIDs)
      try verifyConcrete(operation.type, in: function, description: "unary operation has unresolved generic type")
    case .call(let call):
      try verifyOperand(call.callee, in: function, localIDs: localIDs)
      try verifyConcrete(call.type, in: function, description: "call result has unresolved generic type")
      if call.argumentOwnerships.count != call.arguments.count {
        try fail(function, "call argument ownership count does not match argument count")
      }
      for argument in call.arguments {
        try verifyValue(argument, in: function, localIDs: localIDs)
      }
    case .aggregate(let aggregate):
      try verifyConcrete(aggregate.type, in: function, description: "aggregate has unresolved generic type")
      for field in aggregate.fields {
        try verifyValue(field, in: function, localIDs: localIDs)
      }
    case .enumCase(let construction):
      try verifyConcrete(construction.type, in: function, description: "enum construction has unresolved generic type")
      for argument in construction.arguments {
        try verifyValue(argument, in: function, localIDs: localIDs)
      }
    case .enumTag(let tag):
      try verifyConcrete(tag.enumType, in: function, description: "enum tag has unresolved generic type")
      try verifyValue(tag.subject, in: function, localIDs: localIDs)
    case .traitObjectConversion(let conversion):
      try verifyTraitObjectConversion(conversion, in: function, localIDs: localIDs)
    case .traitMethodCall(let call):
      try verifyTraitMethodCall(call, in: function, localIDs: localIDs)
    case .ref(let place, _, _),
         .pointer(let place):
      try verifyPlace(place, in: function, localIDs: localIDs)
    case .cast(let operand, let type, _):
      try verifyOperand(operand, in: function, localIDs: localIDs)
      try verifyConcrete(type, in: function, description: "cast target has unresolved generic type")
    case .intrinsic(let intrinsic):
      try verifyIntrinsic(intrinsic, in: function)
    case .lambda(let lambda):
      try verifyLambda(lambda, in: function, localIDs: localIDs)
    }
  }

  private func verifyOperand(
    _ operand: MIROperand,
    in function: MIRFunction,
    localIDs: Set<MIRLocalID>
  ) throws {
    switch operand {
    case .local(let local):
      try verifyLocal(local, in: function, localIDs: localIDs)
    case .constant(let constant):
      try verifyConstant(constant, in: function)
    case .function(let symbol):
      try verifyConcrete(symbol.type, in: function, description: "function operand has unresolved generic type")
    }
  }

  private func verifyConstant(_ constant: MIRConstant, in function: MIRFunction) throws {
    switch constant {
    case .integer(_, let type),
         .float(_, let type),
         .string(_, let type):
      try verifyConcrete(type, in: function, description: "constant has unresolved generic type")
    case .boolean, .void:
      break
    }
  }

  private func verifyIntrinsic(_ intrinsic: MIRIntrinsic, in function: MIRFunction) throws {
    switch intrinsic {
    case .allocMemory(let count, let resultType),
         .allocString(let count, let resultType):
      try verifyValue(count, in: function, localIDs: Set(function.locals.map(\.id)))
      try verifyConcrete(resultType, in: function, description: "intrinsic has unresolved generic type")
    case .allocBlock(let cap, let elemType, let resultType):
      try verifyValue(cap, in: function, localIDs: Set(function.locals.map(\.id)))
      try verifyConcrete(resultType, in: function, description: "intrinsic has unresolved generic type")
      try verifyConcrete(elemType, in: function, description: "intrinsic has unresolved generic type")
    case .emptyBlock(let resultType), .emptyWeakRef(let resultType):
      try verifyConcrete(resultType, in: function, description: "intrinsic has unresolved generic type")
    case .deallocMemory(let ptr),
         .deinitMemory(let ptr),
         .takeMemory(let ptr, _):
      try verifyValue(ptr, in: function, localIDs: Set(function.locals.map(\.id)))
    case .copyMemory(let dest, let source, let count),
         .moveMemory(let dest, let source, let count),
         .compareMemory(let dest, let source, let count):
      let localIDs = Set(function.locals.map(\.id))
      try verifyValue(dest, in: function, localIDs: localIDs)
      try verifyValue(source, in: function, localIDs: localIDs)
      try verifyValue(count, in: function, localIDs: localIDs)
    case .downgradeRef(let value, _),
         .upgradeRef(let value, _):
      try verifyValue(value, in: function, localIDs: Set(function.locals.map(\.id)))
    case .traitObjectMatches(let value, let traitName, let traitDefId, let traitTypeArguments, let concreteType):
      let localIDs = Set(function.locals.map(\.id))
      try verifyValue(value, in: function, localIDs: localIDs)
      try verifyConcrete(concreteType, in: function, description: "trait object match intrinsic has unresolved concrete type")
      for argument in traitTypeArguments where context.containsGenericParameter(argument) {
        try fail(function, "trait object match intrinsic has unresolved trait type argument \(context.getDebugName(argument))")
      }
      let typeResolver = MIRTypeResolver(function: function, context: context)
      guard let valueType = typeResolver.type(of: value),
            let actual = traitObjectReferenceInfo(valueType) else {
        try fail(function, "trait object match intrinsic value is not a trait object")
      }
      if actual.traitDefId != traitDefId || actual.typeArguments != traitTypeArguments {
        try fail(function, "trait object match intrinsic value type does not match intrinsic trait metadata")
      }
      let key = MIRTraitVTableKey(
        concreteType: concreteType,
        traitDefId: traitDefId,
        traitTypeArguments: traitTypeArguments
      )
      guard traitVTableKeys.contains(key) else {
        try fail(function, "trait object match intrinsic has no matching vtable \(render(key))")
      }
    case .traitObjectDowncast(let value, let resultType):
      let localIDs = Set(function.locals.map(\.id))
      try verifyValue(value, in: function, localIDs: localIDs)
      try verifyConcrete(resultType, in: function, description: "trait object downcast intrinsic has unresolved result type")
      let typeResolver = MIRTypeResolver(function: function, context: context)
      guard let valueType = typeResolver.type(of: value),
            traitObjectReferenceInfo(valueType) != nil else {
        try fail(function, "trait object downcast intrinsic value is not a trait object")
      }
      switch resultType {
      case .reference(let inner), .mutableReference(let inner):
        if case .traitObject = inner {
          try fail(function, "trait object downcast intrinsic result type must be a concrete reference")
        }
      case .structure, .enum, .genericStruct, .genericEnum:
        // New syntax: bare concrete type (no * prefix) — valid downcast result
        break
      default:
        try fail(function, "trait object downcast intrinsic result is not a valid type: \(context.getDebugName(resultType))")
      }
    case .initMemory(let ptr, let owner):
      let localIDs = Set(function.locals.map(\.id))
      try verifyValue(ptr, in: function, localIDs: localIDs)
      try verifyValue(owner, in: function, localIDs: localIDs)
    case .nullPtr(let resultType):
      try verifyConcrete(resultType, in: function, description: "intrinsic has unresolved generic type")
    case .fixedArrayLiteral(let resultType, let elements):
      try verifyConcrete(resultType, in: function, description: "intrinsic has unresolved generic type")
      let localIDs = Set(function.locals.map(\.id))
      for element in elements {
        try verifyValue(element, in: function, localIDs: localIDs)
      }
    case .spawnParallel(let outHandle, let outTid, let closure, let stackSize), .spawnConcurrent(let outHandle, let outTid, let closure, let stackSize):
      let localIDs = Set(function.locals.map(\.id))
      try verifyValue(outHandle, in: function, localIDs: localIDs)
      try verifyValue(outTid, in: function, localIDs: localIDs)
      try verifyValue(closure, in: function, localIDs: localIDs)
      try verifyValue(stackSize, in: function, localIDs: localIDs)
    }
  }

  private func verifyLambda(
    _ lambda: MIRLambda,
    in function: MIRFunction,
    localIDs: Set<MIRLocalID>
  ) throws {
    try verifyConcrete(lambda.type, in: function, description: "lambda has unresolved generic type")
    guard lambda.captureSources.count == lambda.captures.count else {
      try fail(function, "lambda capture source count mismatch")
    }
    for source in lambda.captureSources {
      try verifyPlace(source, in: function, localIDs: localIDs)
    }
    try verify(lambda.function)
  }

  private func verifyLocal(
    _ local: MIRLocalID,
    in function: MIRFunction,
    localIDs: Set<MIRLocalID>
  ) throws {
    guard localIDs.contains(local) else {
      try fail(function, "use of unknown local \(local)")
    }
  }

  private func verifyConcrete(_ type: Type, in function: MIRFunction, description: String) throws {
    if context.containsGenericParameter(type) {
      try fail(function, description)
    }
  }

  private func verifyTraitObjectConversion(
    _ conversion: MIRTraitObjectConversion,
    in function: MIRFunction,
    localIDs: Set<MIRLocalID>
  ) throws {
    let typeResolver = MIRTypeResolver(function: function, context: context)
    if conversion.traitName.isEmpty {
      try fail(function, "trait object conversion has empty trait name")
    }
    try verifyConcrete(conversion.type, in: function, description: "trait object conversion has unresolved generic type")
    try verifyConcrete(conversion.concreteType, in: function, description: "trait object conversion concrete type has unresolved generic type")
    for argument in conversion.traitTypeArguments where context.containsGenericParameter(argument) {
      try fail(function, "trait object conversion has unresolved trait type argument \(context.getDebugName(argument))")
    }
    let traitObjectSource: Bool = {
      switch conversion.concreteType {
      case .traitObject: return true
      case .reference(let inner), .mutableReference(let inner),
        .borrowedReference(let inner), .mutableBorrowedReference(let inner):
        if case .traitObject = inner { return true }
        return false
      default: return false
      }
    }()
    if !traitObjectSource && !traitVTableKeys.contains(conversion.vtableKey) {
      try fail(function, "trait object conversion has no matching vtable \(render(conversion.vtableKey))")
    }
    guard let innerType = typeResolver.type(of: conversion.inner) else {
      try fail(function, "trait object conversion inner value has unknown type")
    }
    guard let referencedConcreteType = referencedType(innerType) else {
      try fail(function, "trait object conversion inner value is not a reference type: \(context.getDebugName(innerType))")
    }
    if referencedConcreteType != conversion.concreteType {
      try fail(
        function,
        "trait object conversion concrete type \(context.getDebugName(conversion.concreteType)) does not match inner reference type \(context.getDebugName(referencedConcreteType))"
      )
    }
    guard let target = traitObjectReferenceInfo(conversion.type) else {
      try fail(function, "trait object conversion result is not a trait object reference: \(context.getDebugName(conversion.type))")
    }
    if target.traitDefId != conversion.traitDefId || target.typeArguments != conversion.traitTypeArguments {
      try fail(function, "trait object conversion result type does not match conversion trait metadata")
    }
    try verifyValue(conversion.inner, in: function, localIDs: localIDs)
  }

  private func verifyTraitMethodCall(
    _ call: MIRTraitMethodCall,
    in function: MIRFunction,
    localIDs: Set<MIRLocalID>
  ) throws {
    let typeResolver = MIRTypeResolver(function: function, context: context)
    if call.traitName.isEmpty {
      try fail(function, "trait method call has empty trait name")
    }
    if call.methodName.isEmpty {
      try fail(function, "trait method call has empty method name")
    }
    if call.methodIndex < 0 {
      try fail(function, "trait method call has negative method index")
    }
    if call.argumentOwnerships.count != call.arguments.count {
      try fail(function, "trait method call argument ownership count does not match argument count")
    }
    try verifyConcrete(call.type, in: function, description: "trait method call has unresolved generic type")
    for argument in call.traitTypeArguments where context.containsGenericParameter(argument) {
      try fail(function, "trait method call has unresolved trait type argument \(context.getDebugName(argument))")
    }
    guard let receiverType = typeResolver.type(of: call.receiver) else {
      try fail(function, "trait method call receiver has unknown type")
    }
    guard let receiver = traitObjectReferenceInfo(receiverType) else {
      try fail(function, "trait method call receiver is not a trait object reference: \(context.getDebugName(receiverType))")
    }
    if receiver.traitDefId != call.traitDefId || receiver.typeArguments != call.traitTypeArguments {
      try fail(function, "trait method call receiver type does not match call trait metadata")
    }
    // The call's shape is checked against every available account of the
    // trait's requirement order: emitted vtables first (they carry the
    // instantiated slot list), then any conformance witness of the same trait
    // metadata (RequirementSlot keeps methodName/index). A program that boxes
    // nothing of this trait still has the trait declaration keeping the call
    // honest -- the other compiler reads the declaration here, so with
    // neither a vtable nor a witness in range the structural checks above
    // stand alone rather than refusing a dead dispatch.
    let candidateTables = traitVTablesByKey.values.filter {
      $0.traitDefId == call.traitDefId && $0.traitTypeArguments == call.traitTypeArguments
    }
    if !candidateTables.isEmpty {
      for vtable in candidateTables {
        if call.methodIndex >= vtable.methods.count {
          try fail(function, "trait method call method index \(call.methodIndex) is out of range for vtable \(render(vtable.key))")
        }
        let slot = vtable.methods[call.methodIndex]
        if slot.name != call.methodName {
          try fail(function, "trait method call method index \(call.methodIndex) resolves to '\(slot.name)', not '\(call.methodName)'")
        }
      }
    } else {
      let candidateWitnesses = program.conformanceWitnesses.values.filter {
        $0.traitRef.traitDefId == call.traitDefId && $0.traitRef.traitTypeArgs == call.traitTypeArguments
      }
      for witness in candidateWitnesses {
        if call.methodIndex >= witness.requirementSlots.count {
          try fail(function, "trait method call method index \(call.methodIndex) is out of range for trait requirements")
        }
        let slot = witness.requirementSlots[call.methodIndex]
        if slot.methodName != call.methodName {
          try fail(function, "trait method call method index \(call.methodIndex) resolves to '\(slot.methodName)', not '\(call.methodName)'")
        }
      }
    }
    for (index, argument) in call.arguments.enumerated() {
      if typeResolver.type(of: argument) == nil {
        try fail(function, "trait method call argument \(index) has unknown type")
      }
    }
    try verifyValue(call.receiver, in: function, localIDs: localIDs)
    for argument in call.arguments { try verifyValue(argument, in: function, localIDs: localIDs) }
  }

  private func referencedType(_ type: Type) -> Type? {
    switch type {
    case .reference(let inner),
         .mutableReference(let inner),
         .borrowedReference(let inner),
         .mutableBorrowedReference(let inner):
      return inner
    default:
      return nil
    }
  }

  /// The identity of a trait object type: the DECLARATION of its trait plus the
  /// trait arguments. The spelling is returned for messages only.
  private func traitObjectReferenceInfo(
    _ type: Type
  ) -> (traitName: String, traitDefId: DefId, typeArguments: [Type])? {
    switch type {
    case .traitObject(let traitDefId, let typeArguments, _):
      return (Type.spelling(traitDefId), traitDefId, typeArguments)
    case .reference(let inner),
         .mutableReference(let inner),
         .borrowedReference(let inner),
         .mutableBorrowedReference(let inner):
      if case .traitObject(let traitDefId, let typeArguments, _) = inner {
        return (Type.spelling(traitDefId), traitDefId, typeArguments)
      }
      return nil
    default:
      return nil
    }
  }

  private func render(_ key: MIRTraitVTableKey) -> String {
    // The key carries the trait's declaration identity; the spelling is looked
    // back up only to print a message.
    let traitName = context.getName(key.traitDefId) ?? "<trait d\(key.traitDefId.id)>"
    let renderedArguments = key.traitTypeArguments.map { context.getDebugName($0) }.joined(separator: ", ")
    let renderedTrait = renderedArguments.isEmpty ? traitName : "\(traitName)<\(renderedArguments)>"
    return "\(renderedTrait) for \(context.getDebugName(key.concreteType))"
  }

  private func verifyTarget(
    _ target: MIRBlockID,
    in function: MIRFunction,
    blockIDs: Set<MIRBlockID>
  ) throws {
    guard blockIDs.contains(target) else {
      try fail(function, "terminator targets missing block \(target)")
    }
  }

  private func fail(_ function: MIRFunction, _ message: String) throws -> Never {
    let name = context.getQualifiedName(function.identifier.defId)
      ?? context.getName(function.identifier.defId)
      ?? "def#\(function.identifier.defId.id)"
    throw MIRVerificationError(message: "MIR verification failed in \(name): \(message)")
  }
}
