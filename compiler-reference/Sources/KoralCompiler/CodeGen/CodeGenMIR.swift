import Foundation

private struct MIRValueCleanup {
  let name: String
  let type: Type
}

private struct MIRValueEmission {
  let expression: String
  let cleanups: [MIRValueCleanup]
}

private struct MIRPlaceAccess {
  let path: String
  let cleanups: [MIRValueCleanup]
}

private struct MIRLocalLifetimePlan {
  let rootLocals: [MIRLocalID]
  let localsByScope: [MIRScopeID: [MIRLocalID]]
  let hoistedDeclarationLocals: [MIRLocalID]
  let blockLocalDeclarationsByBlock: [MIRBlockID: [MIRLocalID]]
  let blockLocalDeclarationLocals: Set<MIRLocalID>
}

fileprivate struct MIRFunctionEmitPlan {
  let localByID: [MIRLocalID: MIRLocal]
  let localNameByID: [MIRLocalID: String]
  let nonOwningLocalIDs: Set<MIRLocalID>
  let borrowedForwardingLocalIDs: Set<MIRLocalID>
  let initFlagByLocalID: [MIRLocalID: String]
  let lifetimePlan: MIRLocalLifetimePlan
  let blockLabelByID: [MIRBlockID: String]

  static func build(
    codeGen: CodeGen,
    function: MIRFunction,
    localNameOverridesByDefId: [UInt64: String] = [:]
  ) -> MIRFunctionEmitPlan {
    let localByID = Dictionary(uniqueKeysWithValues: function.locals.map { ($0.id, $0) })

    var localNameByID: [MIRLocalID: String] = [:]
    for local in function.locals {
      if let symbol = local.symbol {
        localNameByID[local.id] = localNameOverridesByDefId[symbol.defId.id] ?? codeGen.cIdentifier(for: symbol)
      } else {
        let base = sanitizeCIdentifier(local.name)
        let stem = base.isEmpty ? "mir_local" : base
        localNameByID[local.id] = "__mir_\(stem)_\(local.id.rawValue)"
      }
    }

    let borrowedForwardingLocalIDs = MIRFunctionCodeEmitter.computeBorrowedForwardingLocals(
      codeGen: codeGen,
      function: function
    )
    let nonOwningLocalIDs =
      MIRFunctionCodeEmitter.computeNonOwningLocals(function: function)
      .union(borrowedForwardingLocalIDs)

    var initFlagByLocalID: [MIRLocalID: String] = [:]
    for local in function.locals
    where local.storage != .capture
      && local.type != .void
      && local.type != .never
      && codeGen.needsDrop(local.type)
      && !nonOwningLocalIDs.contains(local.id) {
      initFlagByLocalID[local.id] = "__mir_init_\(local.id.rawValue)"
    }

    let lifetimePlan = MIRFunctionCodeEmitter.buildLifetimePlan(
      function: function,
      trackedLocalIDs: Set(initFlagByLocalID.keys),
      needsDrop: codeGen.needsDrop
    )
    let blockLabelByID = Dictionary(
      uniqueKeysWithValues: function.blocks.map { ($0.id, "__mir_bb_\($0.id.rawValue)") }
    )

    return MIRFunctionEmitPlan(
      localByID: localByID,
      localNameByID: localNameByID,
      nonOwningLocalIDs: nonOwningLocalIDs,
      borrowedForwardingLocalIDs: borrowedForwardingLocalIDs,
      initFlagByLocalID: initFlagByLocalID,
      lifetimePlan: lifetimePlan,
      blockLabelByID: blockLabelByID
    )
  }
}

fileprivate struct MIRFunctionRenderResult {
  let definitions: String
  let body: String
  // Whether the body emitted an alloc_memory. Functions that allocate are
  // emitted KORAL_NOINLINE (see std/koral_runtime.h): inlined into a hot loop
  // they drag growth code over the C inliner threshold and every iteration
  // then pays a call. Mirrors koralc's `saw_alloc_memory`.
  let allocates: Bool
}

final class MIRFunctionCodeEmitter {
  private let codeGen: CodeGen
  private let function: MIRFunction
  private let resolver: MIRTypeResolver
  private let localByID: [MIRLocalID: MIRLocal]
  private let localNameByID: [MIRLocalID: String]
  private let nonOwningLocalIDs: Set<MIRLocalID>
  private let borrowedForwardingLocalIDs: Set<MIRLocalID>
  private let initFlagByLocalID: [MIRLocalID: String]
  private let lifetimePlan: MIRLocalLifetimePlan
  private let blockLabelByID: [MIRBlockID: String]
  // Keep one cleanup/return epilogue instead of cloning the complete
  // guarded-drop ledger at every early return.
  private let usesSharedReturnCleanup: Bool
  // Outlining every cleanup regresses compiler runtime. Only large functions
  // need it to stay below the C inliner's growth budget; small functions keep
  // their direct drop fast path.
  private let outlinesGuardedDrops: Bool
  private var lambdaCounter = 0
  private var nestedTypeDefinitions = ""
  private var nestedFunctionDefinitions = ""
  private var consumedLocalIDs = Set<MIRLocalID>()
  private(set) var sawAllocMemory = false

  var generatedDefinitions: String {
    nestedTypeDefinitions + nestedFunctionDefinitions
  }

  fileprivate init(codeGen: CodeGen, function: MIRFunction, plan: MIRFunctionEmitPlan) {
    self.codeGen = codeGen
    self.function = function
    self.resolver = MIRTypeResolver(function: function, context: codeGen.context)
    self.localByID = plan.localByID
    self.localNameByID = plan.localNameByID
    self.nonOwningLocalIDs = plan.nonOwningLocalIDs
    self.borrowedForwardingLocalIDs = plan.borrowedForwardingLocalIDs
    self.initFlagByLocalID = plan.initFlagByLocalID
    self.lifetimePlan = plan.lifetimePlan
    self.blockLabelByID = plan.blockLabelByID
    let returnCount = function.blocks.reduce(into: 0) { count, block in
      if case .returnValue = block.terminator {
        count += 1
      }
    }
    self.usesSharedReturnCleanup = returnCount > 1 && !plan.initFlagByLocalID.isEmpty
    self.outlinesGuardedDrops = plan.initFlagByLocalID.count > 64
  }

  func emitBody() {
    emitLocalDeclarations()
    for block in function.blocks {
      emitBlock(block)
    }
    emitSharedReturnCleanup()
  }

  fileprivate static func buildLifetimePlan(
    function: MIRFunction,
    trackedLocalIDs: Set<MIRLocalID>,
    needsDrop: (Type) -> Bool
  ) -> MIRLocalLifetimePlan {
    var parentScopeByScope: [MIRScopeID: MIRScopeID] = [:]
    var declaredScopeByLocal: [MIRLocalID: MIRScopeID] = [:]
    var declaredBlockByLocal: [MIRLocalID: MIRBlockID] = [:]
    var declarationOrderByLocal: [MIRLocalID: Int] = [:]
    var useScopesByLocal: [MIRLocalID: [Set<MIRScopeID>]] = [:]
    var useBlocksByLocal: [MIRLocalID: Set<MIRBlockID>] = [:]
    // Locals whose ADDRESS is taken: a derived pointer can outlive the
    // block the local was declared in, so the local must live at function
    // scope -- a block-scoped declaration lets the C compiler reuse the
    // slot and the escaped pointer reads dead stack (seen under -O2).
    var addressTakenLocals: Set<MIRLocalID> = []
    var activeScopes: [MIRScopeID] = []
    var currentBlock = function.entryBlock
    var position = 0

    func markAddressTaken(_ place: MIRPlace) {
      var current = place
      while true {
        switch current {
        case .local(let local):
          addressTakenLocals.insert(local)
          return
        case .field(let base, _),
             .enumPayload(let base, _, _, _, _):
          current = base
        case .global,
             .deref,
             .pointerElement:
          return
        }
      }
    }

    func recordUse(_ local: MIRLocalID) {
      useScopesByLocal[local, default: []].append(Set(activeScopes))
      useBlocksByLocal[local, default: []].insert(currentBlock)
    }

    func walkOperand(_ operand: MIROperand) {
      if case .local(let local) = operand {
        recordUse(local)
      }
    }

    func walkPlace(_ place: MIRPlace) {
      switch place {
      case .local(let local):
        recordUse(local)
      case .global:
        break
      case .field(let base, _),
           .enumPayload(let base, _, _, _, _):
        walkPlace(base)
      case .deref(let base, _),
           .pointerElement(let base, _):
        walkValue(base)
      }
    }

    func walkIntrinsic(_ intrinsic: MIRIntrinsic) {
      switch intrinsic {
      case .allocMemory(let count, _), .allocString(let count, _),
           .allocBlock(let count, _, _):
        walkValue(count)
      case .emptyBlock, .emptyWeakRef:
        break
      case .deallocMemory(let ptr),
           .deinitMemory(let ptr),
           .takeMemory(let ptr, _),
           .downgradeRef(let ptr, _),
           .upgradeRef(let ptr, _),
           .traitObjectMatches(let ptr, _, _, _, _),
           .traitObjectDowncast(let ptr, _):
        walkValue(ptr)
      case .copyMemory(let dest, let source, let count),
           .moveMemory(let dest, let source, let count),
           .compareMemory(let dest, let source, let count):
        walkValue(dest)
        walkValue(source)
        walkValue(count)
      case .initMemory(let ptr, let owner):
        walkValue(ptr)
        walkValue(owner)
      case .nullPtr:
        break
      case .fixedArrayLiteral(_, let elements):
        for element in elements {
          walkValue(element)
        }
      case .spawnParallel(let outHandle, let outTid, let closure, let stackSize), .spawnConcurrent(let outHandle, let outTid, let closure, let stackSize):
        walkValue(outHandle)
        walkValue(outTid)
        walkValue(closure)
        walkValue(stackSize)
      }
    }

    func walkValue(_ value: MIRValue) {
      switch value {
      case .operand(let operand):
        walkOperand(operand)
      case .placeRead(let place, _):
        walkPlace(place)
      case .pointer(let place):
        markAddressTaken(place)
        walkPlace(place)
      case .binary(let operation):
        walkOperand(operation.left)
        walkOperand(operation.right)
      case .unary(let operation):
        walkOperand(operation.operand)
      case .call(let call):
        walkOperand(call.callee)
        for argument in call.arguments {
          walkValue(argument)
        }
      case .aggregate(let aggregate):
        for field in aggregate.fields {
          walkValue(field)
        }
      case .enumCase(let construction):
        for argument in construction.arguments {
          walkValue(argument)
        }
      case .enumTag(let tag):
        walkValue(tag.subject)
      case .traitObjectConversion(let conversion):
        walkValue(conversion.inner)
      case .traitMethodCall(let call):
        walkValue(call.receiver)
        for argument in call.arguments {
          walkValue(argument)
        }
      case .ref(let place, _, _):
        markAddressTaken(place)
        walkPlace(place)
      case .cast(let operand, _, _):
        walkOperand(operand)
      case .intrinsic(let intrinsic):
        walkIntrinsic(intrinsic)
      case .lambda(let lambda):
        for source in lambda.captureSources {
          walkPlace(source)
        }
      }
    }

    for block in function.blocks {
      currentBlock = block.id
      for statement in block.statements {
        position += 1
        switch statement {
        case .scopeEnter(let scope):
          if let parent = activeScopes.last {
            parentScopeByScope[scope] = parent
          }
          activeScopes.append(scope)
        case .scopeExit(let scope):
          if let index = activeScopes.lastIndex(of: scope) {
            activeScopes.remove(at: index)
          }
        case .declare(let local):
          if let scope = activeScopes.last {
            declaredScopeByLocal[local] = scope
          }
          declaredBlockByLocal[local] = currentBlock
          declarationOrderByLocal[local] = position
          recordUse(local)
        case .assign(let place, let value):
          walkPlace(place)
          walkValue(value)
        case .atomicLoad(let target, let place):
          recordUse(target)
          walkPlace(place)
        case .atomicStore(let place, let value):
          walkPlace(place)
          walkValue(value)
        case .exchange(let place, let oldTarget, let value):
          recordUse(oldTarget)
          walkPlace(place)
          walkValue(value)
        case .drop(let place):
          walkPlace(place)
        case .retain(let value),
             .release(let value),
             .evaluate(let value):
          walkValue(value)
        case .lock(let lock), .unlock(let lock):
          switch lock {
          case .objectLock(let handle):
            recordUse(handle)
          case .globalLock:
            break
          }
        case .debugSource:
          break
        }
      }

      position += 1
      switch block.terminator {
      case .branch(let condition, _, _):
        walkOperand(condition)
      case .switchValue(let operand, _, _):
        walkOperand(operand)
      case .returnValue(let operand):
        if let operand {
          walkOperand(operand)
        }
      case .goto,
           .unreachable:
        break
      }
    }

    var rootLocals: [MIRLocalID] = []
    var localsByScope: [MIRScopeID: [MIRLocalID]] = [:]
    var hoistedDeclarationLocals: [MIRLocalID] = []
    var blockLocalDeclarationsByBlock: [MIRBlockID: [MIRLocalID]] = [:]
    var blockLocalDeclarationLocals: Set<MIRLocalID> = []

    for local in function.locals where local.type != .void && local.type != .never && needsDrop(local.type) {
      var scope = declaredScopeByLocal[local.id]
      let useScopes = useScopesByLocal[local.id] ?? []
      while let scopeID = scope,
            useScopes.contains(where: { !$0.contains(scopeID) }) {
        scope = parentScopeByScope[scopeID]
      }

      if let scope {
        localsByScope[scope, default: []].append(local.id)
      } else {
        rootLocals.append(local.id)
      }
    }

    for local in function.locals where local.storage != .parameter && local.storage != .capture && local.type != .void && local.type != .never {
      if !trackedLocalIDs.contains(local.id),
         !addressTakenLocals.contains(local.id),
         let declarationBlock = declaredBlockByLocal[local.id],
         let useBlocks = useBlocksByLocal[local.id],
         useBlocks.count == 1,
         useBlocks.contains(declarationBlock) {
        blockLocalDeclarationsByBlock[declarationBlock, default: []].append(local.id)
        blockLocalDeclarationLocals.insert(local.id)
      } else {
        hoistedDeclarationLocals.append(local.id)
      }
    }

    let sortByDeclaration: (MIRLocalID, MIRLocalID) -> Bool = { lhs, rhs in
      (declarationOrderByLocal[lhs] ?? Int.min) < (declarationOrderByLocal[rhs] ?? Int.min)
    }
    rootLocals.sort(by: sortByDeclaration)
    hoistedDeclarationLocals.sort(by: sortByDeclaration)
    for key in localsByScope.keys {
      localsByScope[key]?.sort(by: sortByDeclaration)
    }
    for key in blockLocalDeclarationsByBlock.keys {
      blockLocalDeclarationsByBlock[key]?.sort(by: sortByDeclaration)
    }

    return MIRLocalLifetimePlan(
      rootLocals: rootLocals,
      localsByScope: localsByScope,
      hoistedDeclarationLocals: hoistedDeclarationLocals,
      blockLocalDeclarationsByBlock: blockLocalDeclarationsByBlock,
      blockLocalDeclarationLocals: blockLocalDeclarationLocals
    )
  }

  fileprivate static func computeNonOwningLocals(function: MIRFunction) -> Set<MIRLocalID> {
    var assignedValuesByLocal: [MIRLocalID: [MIRValue]] = [:]

    for block in function.blocks {
      for statement in block.statements {
        guard case .assign(let place, let value) = statement,
              case .local(let localID) = place else {
          continue
        }
        assignedValuesByLocal[localID, default: []].append(value)
      }
    }

    var nonOwning: Set<MIRLocalID> = []
    for local in function.locals {
      if local.storage == .parameter, Self.isBorrowedReferenceLikeType(local.type) {
        nonOwning.insert(local.id)
        continue
      }

      // 视图返回的函数（结果是裸指针/借用引用）形参按 +0 借入：句柄不归它
      // 释放，调用方的临时活到语句尾（koralc 的 borrowed-self 约定两半之
      // 一；另一半在 MIRLowerer 的实参 ownership 选择）。
      if local.storage == .parameter, mirResultBorrowsArguments(function.returnType) {
        nonOwning.insert(local.id)
        continue
      }

      guard let assignedValues = assignedValuesByLocal[local.id], !assignedValues.isEmpty else {
        continue
      }
      if assignedValues.allSatisfy({ Self.isNonOwningLocalValue($0, targetType: local.type) }) {
        nonOwning.insert(local.id)
      }
    }

    return nonOwning
  }

  fileprivate static func computeBorrowedForwardingLocals(
    codeGen: CodeGen,
    function: MIRFunction
  ) -> Set<MIRLocalID> {
    var heapOwnedRefLocals: Set<MIRLocalID> = []
    var localUseCounts: [MIRLocalID: Int] = [:]
    var localHasUnsafeUses: Set<MIRLocalID> = []
    var copiedFromByLocal: [MIRLocalID: MIRLocalID] = [:]

    func recordUse(_ localID: MIRLocalID) {
      localUseCounts[localID, default: 0] += 1
    }

    func markUnsafe(_ localID: MIRLocalID) {
      var current: MIRLocalID? = localID
      while let candidate = current, !localHasUnsafeUses.contains(candidate) {
        localHasUnsafeUses.insert(candidate)
        current = copiedFromByLocal[candidate]
      }
    }

    func walkOperand(_ operand: MIROperand) {
      if case .local(let localID) = operand {
        recordUse(localID)
        markUnsafe(localID)
      }
    }

    func walkPlace(_ place: MIRPlace) {
      switch place {
      case .local(let localID):
        recordUse(localID)
      case .global:
        break
      case .field(let base, _),
           .enumPayload(let base, _, _, _, _):
        walkPlace(base)
      case .deref(let base, _),
           .pointerElement(let base, _):
        walkValue(base)
      }
    }

    func walkBorrowLikePlace(_ place: MIRPlace) {
      switch place {
      case .local(let localID):
        recordUse(localID)
      case .global:
        break
      case .field(let base, _),
           .enumPayload(let base, _, _, _, _):
        walkBorrowLikePlace(base)
      case .deref(let base, _),
           .pointerElement(let base, _):
        walkValue(base)
      }
    }

    func walkValue(_ value: MIRValue) {
      switch value {
      case .operand(let operand):
        walkOperand(operand)
      case .placeRead(let place, let ownership):
        switch ownership {
        case .borrow:
          walkBorrowLikePlace(place)
        case .copy, .move, .take:
          walkPlace(place)
          if case .local(let localID) = place {
            markUnsafe(localID)
          }
        }
      case .pointer(let place):
        walkBorrowLikePlace(place)
      case .binary(let operation):
        walkOperand(operation.left)
        walkOperand(operation.right)
      case .unary(let operation):
        walkOperand(operation.operand)
      case .call(let call):
        walkOperand(call.callee)
        for argument in call.arguments {
          walkValue(argument)
        }
      case .aggregate(let aggregate):
        for field in aggregate.fields {
          walkValue(field)
        }
      case .enumCase(let construction):
        for argument in construction.arguments {
          walkValue(argument)
        }
      case .enumTag(let tag):
        walkValue(tag.subject)
      case .traitObjectConversion(let conversion):
        walkValue(conversion.inner)
      case .traitMethodCall(let call):
        walkValue(call.receiver)
        for argument in call.arguments {
          walkValue(argument)
        }
      case .ref(let place, _, _):
        walkPlace(place)
        if case .local(let localID) = place {
          markUnsafe(localID)
        }
      case .cast(let operand, _, _):
        walkOperand(operand)
      case .intrinsic:
        break
      case .lambda(let lambda):
        for source in lambda.captureSources {
          walkPlace(source)
          if case .local(let localID) = source {
            markUnsafe(localID)
          }
        }
      }
    }

    func copiedLocal(from value: MIRValue) -> MIRLocalID? {
      switch value {
      case .operand(.local(let localID)):
        return localID
      case .placeRead(.local(let localID), _):
        return localID
      case .cast(.local(let localID), _, _):
        return localID
      default:
        return nil
      }
    }

    for block in function.blocks {
      for statement in block.statements {
        switch statement {
        case .assign(let place, let value):
           if case .local(let localID) = place,
             case .ref(_, _, let allocation) = value,
             allocation != .stackBorrow {
            heapOwnedRefLocals.insert(localID)
          }
          if case .local(let destLocal) = place,
             let sourceLocal = copiedLocal(from: value),
             copiedFromByLocal[destLocal] == nil || copiedFromByLocal[destLocal] == sourceLocal {
            copiedFromByLocal[destLocal] = sourceLocal
            recordUse(sourceLocal)
            continue
          }
          walkValue(value)
        case .atomicLoad(let target, let place):
          recordUse(target)
          walkPlace(place)
        case .atomicStore(let place, let value):
          walkPlace(place)
          walkValue(value)
        case .exchange(let place, let oldTarget, let value):
          recordUse(oldTarget)
          walkPlace(place)
          walkValue(value)
        case .evaluate(let value),
             .retain(let value),
             .release(let value):
          walkValue(value)
        case .drop(let place):
          walkPlace(place)
        case .declare, .scopeEnter, .scopeExit, .debugSource, .lock, .unlock:
          break
        }
      }

      switch block.terminator {
      case .returnValue(let operand):
        if let operand, case .local(let localID) = operand {
          recordUse(localID)
          markUnsafe(localID)
        }
      case .branch(let condition, _, _):
        walkOperand(condition)
      case .switchValue(let operand, _, _):
        walkOperand(operand)
      case .goto, .unreachable:
        break
      }
    }

    func parameters(for callee: MIROperand) -> [Parameter] {
      switch callee {
      case .function(let symbol):
        if let parameters = codeGen.callParameters(for: symbol) {
          return parameters
        }
        if case .function(let parameters, _, _) = symbol.type {
          return parameters
        }
        return []
      default:
        return []
      }
    }

    func localForwarded(in value: MIRValue) -> MIRLocalID? {
      switch value {
      case .operand(.local(let localID)):
        return localID
      case .placeRead(.local(let localID), _):
        return localID
      default:
        return nil
      }
    }

    func isBorrowedParameterType(_ type: Type) -> Bool {
      switch type {
      case .borrowedReference, .mutableBorrowedReference:
        return true
      default:
        return false
      }
    }

    func isManagedReferenceParameterType(_ type: Type) -> Bool {
      switch type {
      case .reference, .mutableReference, .weakReference, .mutableWeakReference:
        return true
      default:
        return false
      }
    }

    // Follow the copy chain from a local back to find the originating
    // heapOwnedRefLocal.  When a heapOwned ref flows through copies
    // (e.g. %3 -> %5 -> %6) the intermediate locals are NOT in
    // heapOwnedRefLocals, so a direct .contains() check misses them.
    // The chain is a functional graph, not a tree: a handle swap records
    // tmp->a, a->b, b->tmp and closes a cycle, so the walk needs a visited
    // set or it spins forever (the whole compile hangs in dictionary lookups).
    func findHeapOwnedRoot(_ localID: MIRLocalID) -> MIRLocalID? {
      var current: MIRLocalID? = localID
      var visited: Set<MIRLocalID> = []
      while let candidate = current, visited.insert(candidate).inserted {
        if heapOwnedRefLocals.contains(candidate) { return candidate }
        current = copiedFromByLocal[candidate]
      }
      return nil
    }

    var result: Set<MIRLocalID> = []
    for block in function.blocks {
      for statement in block.statements {
        let value: MIRValue
        switch statement {
        case .assign(_, let rhs), .evaluate(let rhs):
          value = rhs
        default:
          continue
        }

        guard case .call(let call) = value else { continue }
        let parameterList = parameters(for: call.callee)
        for (index, argument) in call.arguments.enumerated() {
          guard index < parameterList.count,
                let localID = localForwarded(in: argument),
                let rootLocal = findHeapOwnedRoot(localID) else {
            continue
          }
          let parameter = parameterList[index]
          let parameterType = parameter.type
          if parameter.kind == .byMutRef, localUseCounts[localID] == 1 {
            result.insert(rootLocal)
            continue
          }
          if isBorrowedParameterType(parameterType), localUseCounts[localID] == 1 {
            result.insert(rootLocal)
            continue
          }
          if isManagedReferenceParameterType(parameterType) {
            markUnsafe(rootLocal)
          }
        }
      }
    }

    for localID in heapOwnedRefLocals where !localHasUnsafeUses.contains(localID) {
      result.insert(localID)
    }

    return result
  }

  private static func isBorrowedReferenceLikeType(_ type: Type) -> Bool {
    guard let info = type.indirectionCompatibilityInfo else {
      return false
    }
    return info.family == .managedReference || info.family == .weakReference
  }

  private static func isOwnershipPreservingReferenceLikeCast(sourceType: Type, targetType: Type) -> Bool {
    sourceType.compatibleIndirectionInners(with: targetType) != nil
      || targetType.compatibleIndirectionInners(with: sourceType) != nil
  }

  private static func isNonOwningLocalValue(_ value: MIRValue, targetType: Type) -> Bool {
    switch value {
    case .ref(_, _, let allocation):
      return allocation == .stackBorrow
    case .placeRead(_, let ownership):
      return ownership == .borrow && isBorrowedReferenceLikeType(targetType)
    default:
      return false
    }
  }

  private func emitLocalDeclarations() {
    for localID in lifetimePlan.hoistedDeclarationLocals {
      guard let local = localByID[localID], let name = localNameByID[local.id] else { continue }
      codeGen.addIndent()
      codeGen.appendToBuffer("\(codeGen.cTypeName(local.type)) \(name);\n")
    }

    for local in function.locals where initFlagByLocalID[local.id] != nil {
      guard let flag = initFlagByLocalID[local.id] else { continue }
      let initial = local.storage == .parameter ? "1" : "0"
      codeGen.addIndent()
      codeGen.appendToBuffer("_Bool \(flag) = \(initial);\n")
    }
    if usesSharedReturnCleanup,
       function.returnType != .void,
       function.returnType != .never {
      codeGen.addIndent()
      codeGen.appendToBuffer("\(codeGen.cTypeName(function.returnType)) __mir_return_value;\n")
    }
  }

  private func emitBlock(_ block: MIRBasicBlock) {
    guard let label = blockLabelByID[block.id] else { return }
    let preservedLocal = preservedReturnLocal(for: block.terminator)
    let wrapsBlock = lifetimePlan.blockLocalDeclarationsByBlock[block.id]?.isEmpty == false
    codeGen.addIndent()
    if wrapsBlock {
      codeGen.appendToBuffer("\(label): {\n")
      codeGen.withIndent {
        for statement in block.statements {
          emitStatement(statement, preserving: preservedLocal)
        }
        emitTerminator(block.terminator, preserving: preservedLocal)
      }
      codeGen.addIndent()
      codeGen.appendToBuffer("}\n")
      return
    }
    codeGen.appendToBuffer("\(label):;\n")
    for statement in block.statements {
      emitStatement(statement, preserving: preservedLocal)
    }
    emitTerminator(block.terminator, preserving: preservedLocal)
  }

  private func emitStatement(_ statement: MIRStatement, preserving preservedLocal: MIRLocalID?) {
    switch statement {
    case .declare(let local):
      guard lifetimePlan.blockLocalDeclarationLocals.contains(local),
            let info = localByID[local],
            let name = localNameByID[local] else {
        break
      }
      if info.type == .void || info.type == .never {
        break
      }
      codeGen.addIndent()
      codeGen.appendToBuffer("\(codeGen.cTypeName(info.type)) \(name);\n")
    case .assign(let place, let value):
      emitAssign(place: place, value: value)
    case .atomicLoad(let target, let place):
      emitAtomicLoad(target: target, place: place)
    case .atomicStore(let place, let value):
      emitAtomicStore(place: place, value: value)
    case .exchange(let place, let oldTarget, let value):
      emitExchange(place: place, oldTarget: oldTarget, value: value)
    case .drop(let place):
      emitDrop(place)
    case .retain(let value):
      emitRetain(value)
    case .release(let value):
      emitRelease(value)
    case .evaluate(let value):
      emitEvaluate(value)
    case .lock(let lock):
      emitLockOp(lock, acquire: true)
    case .unlock(let lock):
      emitLockOp(lock, acquire: false)
    case .scopeEnter:
      break
    case .scopeExit(let scope):
      emitScopeCleanup(scope, excluding: preservedLocal)
    case .debugSource:
      break
    }
  }

  private func emitTerminator(_ terminator: MIRTerminator, preserving preservedLocal: MIRLocalID?) {
    switch terminator {
    case .goto(let block):
      emitGoto(block)
    case .branch(let condition, let thenBlock, let elseBlock):
      let conditionExpr = emitOperandExpression(condition)
      codeGen.addIndent()
      codeGen.appendToBuffer("if (\(conditionExpr)) { goto \(label(for: thenBlock)); }\n")
      codeGen.addIndent()
      codeGen.appendToBuffer("goto \(label(for: elseBlock));\n")
    case .switchValue(let operand, let cases, let defaultBlock):
      let switchExpr = emitOperandExpression(operand)
      codeGen.addIndent()
      codeGen.appendToBuffer("switch (\(switchExpr)) {\n")
      codeGen.withIndent {
        for switchCase in cases {
          codeGen.addIndent()
          codeGen.appendToBuffer("case \(switchCaseExpression(switchCase.value)): goto \(label(for: switchCase.target));\n")
        }
        codeGen.addIndent()
        if let defaultBlock {
          codeGen.appendToBuffer("default: goto \(label(for: defaultBlock));\n")
        } else {
          codeGen.appendToBuffer("default: __builtin_trap();\n")
        }
      }
      codeGen.addIndent()
      codeGen.appendToBuffer("}\n")
    case .returnValue(let operand):
      emitReturn(operand, preserving: preservedLocal)
    case .unreachable:
      codeGen.addIndent()
      codeGen.appendToBuffer("__builtin_trap();\n")
    }
  }

  private func emitAssign(place: MIRPlace, value: MIRValue) {
    let access = emitPlaceAccess(place)
    let destinationType = resolver.type(of: place) ?? function.returnType
    let localID = localTargetID(for: place)
    let valueToEmit: MIRValue
    if let localID,
       borrowedForwardingLocalIDs.contains(localID),
       case .ref(let refPlace, let kind, let allocation) = value,
       allocation != .stackBorrow {
      valueToEmit = .ref(refPlace, kind: kind, allocation: .stackBorrow)
    } else {
      valueToEmit = value
    }
    let valueEmission = emitValue(valueToEmit)

    if destinationType == .void || destinationType == .never {
      consumeMovedSource(valueToEmit)
      emitCleanups(access.cleanups)
      emitCleanups(residualCleanups(for: valueEmission, consumedExpression: true))
      if let localID, initFlagByLocalID[localID] != nil {
        setInitFlag(localID, to: true)
      }
      return
    }

    // When MIR assigns a void constant to a struct/enum result (dead branch of when/if),
    // emit memset instead of invalid `struct_var = 0`.
    if isVoidConstant(value) && codeGen.needsDrop(destinationType) {
      if let localID {
        if let flag = initFlagByLocalID[localID] {
          emitGuardedDrop(flag: flag, type: destinationType, expression: access.path)
        }
      }
      codeGen.addIndent()
      codeGen.appendToBuffer("memset(&(\(access.path)), 0, sizeof(\(access.path)));\n")
      consumeMovedSource(valueToEmit)
      emitCleanups(access.cleanups)
      if let localID, initFlagByLocalID[localID] != nil {
        setInitFlag(localID, to: true)
      }
      return
    }

    if let localID {
      if let flag = initFlagByLocalID[localID], localByID[localID]?.type == destinationType {
        emitGuardedDrop(flag: flag, type: destinationType, expression: access.path)
      }
      codeGen.emitCopyOrMove(type: destinationType, source: valueEmission.expression, dest: access.path, isLvalue: false)
      consumeMovedSource(valueToEmit)
      emitCleanups(access.cleanups)
      emitCleanups(residualCleanups(for: valueEmission, consumedExpression: true))
      if initFlagByLocalID[localID] != nil {
        setInitFlag(localID, to: true)
      }
      return
    }

    if codeGen.needsDrop(destinationType) {
      codeGen.appendDropStatement(for: destinationType, value: access.path, indent: codeGen.indent)
      // Move the value directly into the destination.  `emitCopyOrMove` with
      // `isLvalue: false` generates a plain C struct assignment (no retain).
      // The `prepared` temp from `emitValue` already holds the value with the
      // correct refcount, so moving it balances the refcount: the destination
      // takes ownership and the source local is consumed.
      codeGen.emitCopyOrMove(type: destinationType, source: valueEmission.expression, dest: access.path, isLvalue: false)
      consumeMovedSource(valueToEmit)
      emitCleanups(access.cleanups)
      emitCleanups(residualCleanups(for: valueEmission, consumedExpression: true))
      return
    }

    codeGen.emitCopyOrMove(type: destinationType, source: valueEmission.expression, dest: access.path, isLvalue: false)
    consumeMovedSource(valueToEmit)
    emitCleanups(access.cleanups)
    emitCleanups(residualCleanups(for: valueEmission, consumedExpression: true))
  }

  private func isVoidConstant(_ value: MIRValue) -> Bool {
    if case .operand(.constant(.void)) = value {
      return true
    }
    return false
  }

  private func isDerefPlace(_ place: MIRPlace) -> Bool {
    switch place {
    case .deref:
      return true
    case .field(let base, _),
         .enumPayload(let base, _, _, _, _):
      return isDerefPlace(base)
    case .local, .global, .pointerElement:
      return false
    }
  }

  /// Scalar-slot atomic load (concurrency-design.md §对象锁语义).
  private func emitAtomicLoad(target: MIRLocalID, place: MIRPlace) {
    let access = emitPlaceAccess(place)
    let name = localName(for: target)
    codeGen.addIndent()
    codeGen.appendToBuffer("__koral_atomic_load_n(&\(name), &\(access.path), sizeof(\(name)));\n")
    emitCleanups(access.cleanups)
  }

  /// Scalar-slot atomic store (sequential consistency). The value binds to a
  /// temp first (`&` is only legal on an lvalue).
  private func emitAtomicStore(place: MIRPlace, value: MIRValue) {
    let access = emitPlaceAccess(place)
    let valueEmission = emitValue(value)
    let temp = codeGen.nextTempWithDecl(cType: codeGen.cTypeName(resolver.type(of: place) ?? .void))
    codeGen.addIndent()
    codeGen.appendToBuffer("\(temp) = \(valueEmission.expression);\n")
    codeGen.addIndent()
    codeGen.appendToBuffer("__koral_atomic_store_n(&\(access.path), &\(temp), sizeof(\(access.path)));\n")
    consumeMovedSource(value)
    emitCleanups(access.cleanups)
    emitCleanups(residualCleanups(for: valueEmission, consumedExpression: true))
  }

  /// Handle swap: the old value moves into `old_target` (bit-copy, no retain),
  /// then the new value is written. The old value is released AFTER the
  /// caller's unlock -- a destructor never runs inside the lock.
  private func emitExchange(place: MIRPlace, oldTarget: MIRLocalID, value: MIRValue) {
    let access = emitPlaceAccess(place)
    let valueEmission = emitValue(value)
    let name = localName(for: oldTarget)
    codeGen.addIndent()
    codeGen.appendToBuffer("\(name) = \(access.path);\n")
    if initFlagByLocalID[oldTarget] != nil {
      setInitFlag(oldTarget, to: true)
    }
    codeGen.addIndent()
    codeGen.appendToBuffer("\(access.path) = \(valueEmission.expression);\n")
    consumeMovedSource(value)
    emitCleanups(access.cleanups)
    emitCleanups(residualCleanups(for: valueEmission, consumedExpression: true))
  }

  private func emitDrop(_ place: MIRPlace) {
    let access = emitPlaceAccess(place)
    if let localID = localTargetID(for: place) {
      if let flag = initFlagByLocalID[localID] {
        emitGuardedDrop(flag: flag, type: resolver.type(of: place) ?? .void, expression: access.path)
      }
      emitCleanups(access.cleanups)
      return
    }

    codeGen.appendDropStatement(for: resolver.type(of: place) ?? .void, value: access.path, indent: codeGen.indent)
    if let rootLocal = rootLocal(of: place) {
      setInitFlag(rootLocal, to: false)
    }
    emitCleanups(access.cleanups)
  }

  private func emitRetain(_ value: MIRValue) {
    let emission = emitValue(value, sourceMode: true)
    let type = resolver.type(of: value) ?? .void
    switch type {
    case .reference, .mutableReference, .borrowedReference, .mutableBorrowedReference, .traitObject:
      codeGen.addIndent()
      codeGen.appendToBuffer("__koral_retain_value((\(emission.expression)).ptr);\n")
    case .weakReference, .mutableWeakReference:
      codeGen.addIndent()
      codeGen.appendToBuffer("__koral_weak_retain((\(emission.expression)).control);\n")
    case .function:
      codeGen.addIndent()
      codeGen.appendToBuffer("__koral_closure_retain(\(emission.expression));\n")
    default:
      fatalError("Unsupported retain type in MIR codegen: \(type)")
    }
    emitCleanups(emission.cleanups)
  }

  private func emitRelease(_ value: MIRValue) {
    let emission = emitValue(value, sourceMode: true)
    codeGen.appendDropStatement(for: resolver.type(of: value) ?? .void, value: emission.expression, indent: codeGen.indent)
    // The drop above IS the owned temporary's own release; residual cleanups
    // must skip its self-named cleanup or the reference is released twice.
    emitCleanups(residualCleanups(for: emission, consumedExpression: true))
  }

  private func emitEvaluate(_ value: MIRValue) {
    let emission = emitValue(value)
    let type = resolver.type(of: value) ?? .void
    if shouldDropDiscardedValue(value: value, type: type) {
      if case .operand(.local(let local)) = value {
        if let flag = initFlagByLocalID[local] {
          emitGuardedDrop(flag: flag, type: type, expression: emission.expression)
        }
      } else {
        codeGen.appendDropStatement(for: type, value: emission.expression, indent: codeGen.indent)
      }
      emitCleanups(residualCleanups(for: emission, consumedExpression: true))
      if case .operand(.local(let local)) = value {
        setInitFlag(local, to: false)
      }
      return
    }

    emitCleanups(emission.cleanups)
  }

  /// Object-lock critical-section boundary (concurrency-design.md).
  ///
  /// `objectLock(handle)`: the lock is the payload's hidden first field;
  /// `handle.ptr` is the payload pointer, so the lock address is
  /// `&payload->__lock` (not relying on the first field's offset-0
  /// coincidence). `globalLock(defId)`: the per-variable static lock of a
  /// `let mutable` global (static zero-init is a valid fresh state -- owner=0
  /// / recursion=0 is the runtime's idle state, no startup init needed).
  private func emitLockOp(_ lock: MIRLockTarget, acquire: Bool) {
    let lockFn: String
    let lockExpr: String
    let castType: String
    switch lock {
    case .objectLock(let handle):
      lockFn = acquire ? "__koral_reentrant_lock_acquire" : "__koral_reentrant_lock_release"
      castType = "__koral_ReentrantLock"
      let name = localName(for: handle)
      let handleType = localByID[handle]?.type ?? .error
      let payloadType = codeGen.managedPayloadTypeName(for: handleType)
      lockExpr = "&((struct \(payloadType)*)\(name).ptr)->__lock"
    case .globalLock(let defId):
      lockFn = acquire ? "__koral_lock_acquire" : "__koral_lock_release"
      castType = "__koral_Lock"
      let name: String
      if let symbolType = codeGen.context.getSymbolType(defId),
         let symbolKind = codeGen.context.getSymbolKind(defId) {
        name = codeGen.cIdentifier(for: Symbol(defId: defId, type: symbolType, kind: symbolKind))
      } else {
        name = codeGen.cIdentifierByDefId[codeGen.defIdKey(defId)]
          ?? codeGen.context.getCIdentifier(defId)
          ?? sanitizeCIdentifier(codeGen.context.getName(defId) ?? "global_\(defId.id)")
      }
      lockExpr = "&__koral_glock_\(name)"
    }
    codeGen.addIndent()
    codeGen.appendToBuffer("\(lockFn)((struct \(castType)*)\(lockExpr));\n")
  }

  private func emitScopeCleanup(_ scope: MIRScopeID, excluding preservedLocal: MIRLocalID?) {
    let locals = lifetimePlan.localsByScope[scope] ?? []
    for local in locals.reversed() {
      if local == preservedLocal {
        continue
      }
      guard let flag = initFlagByLocalID[local], let info = localByID[local], let name = localNameByID[local] else {
        continue
      }
      emitGuardedDrop(flag: flag, type: info.type, expression: name)
    }
  }

  private func isReferenceLikeType(_ type: Type) -> Bool {
    switch type {
    case .reference, .mutableReference, .borrowedReference, .mutableBorrowedReference, .weakReference, .mutableWeakReference, .traitObject:
      return true
    default:
      return false
    }
  }

  private func isParameterOperand(_ operand: MIROperand) -> Bool {
    guard case .local(let local) = operand,
          let info = localByID[local] else {
      return false
    }
    return info.storage == .parameter
  }

  private func emitReturn(_ operand: MIROperand?, preserving preservedLocal: MIRLocalID?) {
    if let operand {
      // A generic method instantiated at a Void return still carries a Void
      // value operand (`return result` at R := Void) -- a C void function
      // must not return a value.
      if resolver.type(of: operand) == .void {
        emitSharedReturnJump()
        return
      }
      let emission = emitOperandValue(operand)
      let returnType = resolver.type(of: operand) ?? .void
      let shouldCopy = shouldCopyReturnedOperand(operand, type: returnType)
      let returnExpression: String
      if shouldCopy {
        returnExpression = codeGen.emitTempCopyOrMove(type: returnType, source: emission.expression, isLvalue: true)
        if !usesSharedReturnCleanup {
          emitReturnCleanup(excluding: nil)
        }
      } else {
        let returnedLocal = preservedLocal ?? preservedReturnLocal(for: operand, emission: emission)
        setInitFlag(returnedLocal, to: false)
        if !usesSharedReturnCleanup {
          emitReturnCleanup(excluding: returnedLocal)
        }
        // For borrowed reference parameters, retain before returning so the
        // caller receives an owned reference. Without this, the caller and
        // the callee parameter share the same control block, and both
        // releases cause a double-free.
        if isParameterOperand(operand),
           isReferenceLikeType(returnType) {
          codeGen.addIndent()
          codeGen.appendToBuffer("__koral_retain_value((\(emission.expression)).ptr);\n")
        }
        returnExpression = emission.expression
      }
      if usesSharedReturnCleanup {
        codeGen.addIndent()
        codeGen.appendToBuffer("__mir_return_value = \(returnExpression);\n")
        emitCleanups(residualCleanups(for: emission, consumedExpression: !shouldCopy))
        emitSharedReturnJump()
        return
      }
      codeGen.addIndent()
      codeGen.appendToBuffer("return \(returnExpression);\n")
      emitCleanups(residualCleanups(for: emission, consumedExpression: !shouldCopy))
      return
    }

    emitSharedReturnJump()
  }

  private func emitSharedReturnJump() {
    if usesSharedReturnCleanup {
      codeGen.addIndent()
      codeGen.appendToBuffer("goto __mir_return_cleanup;\n")
      return
    }
    emitReturnCleanup(excluding: nil)
    codeGen.addIndent()
    codeGen.appendToBuffer("return;\n")
  }

  private func emitSharedReturnCleanup() {
    guard usesSharedReturnCleanup else { return }
    codeGen.addIndent()
    codeGen.appendToBuffer("__mir_return_cleanup:;\n")
    emitReturnCleanup(excluding: nil)
    codeGen.addIndent()
    if function.returnType == .void || function.returnType == .never {
      codeGen.appendToBuffer("return;\n")
    } else {
      codeGen.appendToBuffer("return __mir_return_value;\n")
    }
  }

  private func emitReturnCleanup(excluding preservedLocal: MIRLocalID?) {
    for local in function.locals.map(\.id).reversed() {
      if local == preservedLocal {
        continue
      }
      guard let flag = initFlagByLocalID[local],
            let info = localByID[local],
            let name = localNameByID[local] else {
        continue
      }
      emitGuardedDrop(flag: flag, type: info.type, expression: name)
    }
  }

  private func emitRootCleanup(excluding preservedLocal: MIRLocalID?) {
    for local in lifetimePlan.rootLocals.reversed() {
      if local == preservedLocal {
        continue
      }
      guard let flag = initFlagByLocalID[local], let info = localByID[local], let name = localNameByID[local] else {
        continue
      }
      emitGuardedDrop(flag: flag, type: info.type, expression: name)
    }
  }

  private func preservedReturnLocal(for operand: MIROperand, emission: MIRValueEmission) -> MIRLocalID? {
    if case .local(let local) = operand {
      return local
    }

    return localNameByID.first(where: { $0.value == emission.expression })?.key
  }

  private func preservedReturnLocal(for terminator: MIRTerminator) -> MIRLocalID? {
    guard case .returnValue(let operand?) = terminator else {
      return nil
    }

    if case .local(let local) = operand {
      return local
    }

    return nil
  }

  private func shouldCopyReturnedOperand(_ operand: MIROperand, type: Type) -> Bool {
    guard codeGen.needsDrop(type) else {
      return false
    }

    guard case .local(let local) = operand,
          let info = localByID[local] else {
      return false
    }

    if info.storage == .capture {
      return true
    }

    // Reference-like parameters can be returned by retaining their control block.
    // Value-shape parameters with nontrivial drop semantics (for example
    // Option[String]) must still be copied before return.
    if info.storage == .parameter {
      return !isReferenceLikeType(type)
    }

    return nonOwningLocalIDs.contains(local)
  }

  private func emitGuardedDrop(flag: String, type: Type, expression: String) {
    if !outlinesGuardedDrops {
      codeGen.addIndent()
      codeGen.appendToBuffer("if (\(flag)) {\n")
      codeGen.withIndent {
        codeGen.appendDropStatement(for: type, value: expression, indent: codeGen.indent)
        codeGen.addIndent()
        codeGen.appendToBuffer("\(flag) = 0;\n")
      }
      codeGen.addIndent()
      codeGen.appendToBuffer("}\n")
      return
    }
    codeGen.addIndent()
    codeGen.appendToBuffer(
      "__koral_guarded_drop(&(\(flag)), &(\(expression)), \(codeGen.guardedDropDtorName(for: type)));\n"
    )
  }

  private func emitValue(_ value: MIRValue, sourceMode: Bool = false) -> MIRValueEmission {
    switch value {
    case .operand(let operand):
      return emitOperandValue(operand)
    case .placeRead(let place, let ownership):
      return emitPlaceRead(place: place, ownership: ownership, sourceMode: sourceMode)
    case .binary(let operation):
      return emitBinary(operation)
    case .unary(let operation):
      return emitUnary(operation)
    case .call(let call):
      return emitCall(call)
    case .aggregate(let aggregate):
      return emitAggregate(aggregate)
    case .enumCase(let construction):
      return emitEnumCase(construction)
    case .enumTag(let tag):
      return emitEnumTag(tag)
    case .traitObjectConversion(let conversion):
      return emitTraitObjectConversion(conversion)
    case .traitMethodCall(let call):
      return emitTraitMethodCall(call)
    case .ref(let place, let kind, let allocation):
      return emitReference(place: place, kind: kind, allocation: allocation)
    case .pointer(let place):
      return emitPointer(place)
    case .cast(let operand, let type, let span):
      return emitCastOperand(operand, targetType: type, span: span)
    case .intrinsic(let intrinsic):
      return emitIntrinsic(intrinsic)
    case .lambda(let lambda):
      return emitLambda(lambda)
    }
  }

  private func emitLambda(_ lambda: MIRLambda) -> MIRValueEmission {
    var captureSourceOverrides: [UInt64: String] = [:]
    var captureSourceCleanups: [MIRValueCleanup] = []
    for (capture, source) in zip(lambda.captures, lambda.captureSources) {
      let access = emitPlaceAccess(source)
      captureSourceOverrides[capture.symbol.defId.id] = access.path
      captureSourceCleanups.append(contentsOf: access.cleanups)
    }
    let closure = generateLambdaExpression(lambda, captureSourceOverrides: captureSourceOverrides)
    emitCleanups(captureSourceCleanups)
    return MIRValueEmission(
      expression: closure,
      cleanups: cleanupForTemporaryResult(expression: closure, type: lambda.type)
    )
  }

  private func nextLambdaName() -> String {
    let owner = codeGen.cIdentifier(for: function.identifier)
    let name = "__koral_lambda_\(moduleIdentityHash("lambda\u{0}\(owner)\u{0}\(lambdaCounter)"))"
    lambdaCounter += 1
    return name
  }

  private func captureFieldName(for symbol: Symbol) -> String {
    codeGen.cIdentifier(for: symbol)
  }

  private func generateLambdaExpression(
    _ lambda: MIRLambda,
    captureSourceOverrides: [UInt64: String]
  ) -> String {
    guard case .function(let functionParameters, let returnType, _) = lambda.type else {
      fatalError("Lambda expression must have function type")
    }

    let lambdaName = nextLambdaName()
    if lambda.captures.isEmpty {
      generateNoCaptureLambdaFunction(
        name: lambdaName,
        parameters: lambda.parameters,
        functionParameters: functionParameters,
        returnType: returnType,
        mirFunction: lambda.function
      )
      return codeGen.nextTempWithInit(
        cType: "struct __koral_Closure",
        initExpr: "{ .fn = (void*)\(lambdaName), .env = NULL, .drop = NULL }"
      )
    }

    let envStructName = "\(lambdaName)_env"
    generateLambdaEnvStruct(name: envStructName, captures: lambda.captures)
    generateCaptureLambdaFunction(
      name: lambdaName,
      envStructName: envStructName,
      parameters: lambda.parameters,
      functionParameters: functionParameters,
      returnType: returnType,
      captures: lambda.captures,
      mirFunction: lambda.function
    )

    let envVar = codeGen.nextTempWithInit(
      cType: "struct \(envStructName)*",
      initExpr: "(struct \(envStructName)*)__koral_alloc_array(1, sizeof(struct \(envStructName)))"
    )
    codeGen.addIndent()
    codeGen.appendToBuffer("\(envVar)->__refcount = 1;\n")

    for capture in lambda.captures {
      let fieldName = captureFieldName(for: capture.symbol)
      guard let source = captureSourceOverrides[capture.symbol.defId.id] else {
        fatalError("Missing MIR lambda capture source for \(capture.symbol.defId.id)")
      }
      let dest = "\(envVar)->\(fieldName)"
      codeGen.addIndent()
      // Closure capture is copy-only: sema rejects a mutable capture outright
      // (`Cannot capture mutable variable ... hold the state in a Cell and
      // capture the cell instead`), so there is no pointer-to-original form.
      // For ref-containing types (like AtomicBool), _copy retains internal refs.
      // For plain structs, _copy is a simple struct copy.
      // The original variable remains valid and will be dropped by its own scope.
      codeGen.appendCopyAssignment(for: capture.symbol.type, source: source, dest: dest, indent: "")
    }

    return codeGen.nextTempWithInit(
      cType: "struct __koral_Closure",
      initExpr: "{ .fn = (void*)\(lambdaName), .env = \(envVar), .drop = __koral_\(envStructName)_drop }"
    )
  }

  private func renderMIRFunctionBody(
    _ mirFunction: MIRFunction,
    localNameOverridesByDefId: [UInt64: String] = [:]
  ) -> MIRFunctionRenderResult {
    let savedBuffer = codeGen.buffer
    let savedIndent = codeGen.indent
    let savedTempVarCounter = codeGen.tempVarCounter
    codeGen.buffer = ""
    codeGen.indent = "  "
    codeGen.tempVarCounter = 0

    let planStart = DispatchTime.now()
    let plan = MIRFunctionEmitPlan.build(
      codeGen: codeGen,
      function: mirFunction,
      localNameOverridesByDefId: localNameOverridesByDefId
    )
    codeGen.recordMIRFunctionPlanDuration(DispatchTime.now().uptimeNanoseconds - planStart.uptimeNanoseconds)
    let emitter = MIRFunctionCodeEmitter(
      codeGen: codeGen,
      function: mirFunction,
      plan: plan
    )
    let emitStart = DispatchTime.now()
    emitter.emitBody()
    codeGen.recordMIRFunctionEmitDuration(DispatchTime.now().uptimeNanoseconds - emitStart.uptimeNanoseconds)
    codeGen.recordMIRFunctionRender()
    let result = MIRFunctionRenderResult(
      definitions: emitter.generatedDefinitions,
      body: codeGen.buffer,
      allocates: emitter.sawAllocMemory
    )

    codeGen.buffer = savedBuffer
    codeGen.indent = savedIndent
    codeGen.tempVarCounter = savedTempVarCounter
    return result
  }

  private func generateNoCaptureLambdaFunction(
    name: String,
    parameters: [Symbol],
    functionParameters: [Parameter],
    returnType: Type,
    mirFunction: MIRFunction
  ) {
    let returnCType = codeGen.cTypeName(returnType)
    let params = parameters.enumerated().filter {
      functionParameters[$0.offset].type != .void
        && functionParameters[$0.offset].type != .never
    }.map { index, parameter in
      let type = functionParameters[index].type
      return "\(codeGen.cTypeName(type)) \(codeGen.cIdentifier(for: parameter))"
    }
    let paramsStr = params.isEmpty ? "void" : params.joined(separator: ", ")
    let nested = renderMIRFunctionBody(mirFunction)

    let noinline = nested.allocates ? "KORAL_NOINLINE " : ""
    nestedFunctionDefinitions += [
      nested.definitions,
      "\nstatic \(noinline)\(returnCType) \(name)(\(paramsStr));\n",
      "static \(noinline)\(returnCType) \(name)(\(paramsStr)) {\n",
      nested.body,
      "}\n"
    ].joined()
  }

  private func generateCaptureLambdaFunction(
    name: String,
    envStructName: String,
    parameters: [Symbol],
    functionParameters: [Parameter],
    returnType: Type,
    captures: [CapturedVariable],
    mirFunction: MIRFunction
  ) {
    let returnCType = codeGen.cTypeName(returnType)
    var params = ["void* __env"]
    for (index, parameter) in parameters.enumerated() {
      let type = functionParameters[index].type
      if type != .void, type != .never {
        params.append("\(codeGen.cTypeName(type)) \(codeGen.cIdentifier(for: parameter))")
      }
    }

    var localNameOverridesByDefId: [UInt64: String] = [:]
    for capture in captures {
      localNameOverridesByDefId[capture.symbol.defId.id] = "__captured->\(captureFieldName(for: capture.symbol))"
    }
    let nested = renderMIRFunctionBody(mirFunction, localNameOverridesByDefId: localNameOverridesByDefId)

    let paramsSignature = params.joined(separator: ", ")
    let noinline = nested.allocates ? "KORAL_NOINLINE " : ""
    nestedFunctionDefinitions += [
      nested.definitions,
      "\nstatic \(noinline)\(returnCType) \(name)(\(paramsSignature));\n",
      "static \(noinline)\(returnCType) \(name)(\(paramsSignature)) {\n",
      "  struct \(envStructName)* __captured = (struct \(envStructName)*)__env;\n",
      nested.body,
      "}\n"
    ].joined()
  }

  private func generateLambdaEnvStruct(name: String, captures: [CapturedVariable]) {
    func appendIndented(_ code: String, to buffer: inout String, indent: String) {
      let trimmed = code.trimmingCharacters(in: .whitespacesAndNewlines)
      guard !trimmed.isEmpty else { return }
      for line in trimmed.split(separator: "\n", omittingEmptySubsequences: true) {
        buffer += "\(indent)\(line)\n"
      }
    }

    func dropCodeForCapturedField(_ type: Type, fieldExpr: String) -> String {
      switch type {
      case .function:
        return "__koral_closure_release(\(fieldExpr));\n"
      case .structure(let defId):
        if codeGen.context.isForeignStruct(defId) { return "" }
        let typeName = codeGen.cIdentifierByDefId[codeGen.defIdKey(defId)] ?? codeGen.context.getCIdentifier(defId) ?? "T_\(defId.id)"
        return "__koral_\(typeName)_drop(&(\(fieldExpr)));\n"
      case .enum(let defId):
        let typeName = codeGen.cIdentifierByDefId[codeGen.defIdKey(defId)] ?? codeGen.context.getCIdentifier(defId) ?? "U_\(defId.id)"
        return "__koral_\(typeName)_drop(&(\(fieldExpr)));\n"
      case .borrowedReference, .mutableBorrowedReference:
        return ""
      case .weakReference, .mutableWeakReference:
        return "__koral_weak_release((\(fieldExpr)).control);\n"
      case .reference(let inner), .mutableReference(let inner):
        if case .traitObject = inner {
          return "__koral_release_value((\(fieldExpr)).ptr, ((const struct __koral_VTableHeader*)(\(fieldExpr)).vtable)->destroy);\n"
        }
        return "__koral_release_value((\(fieldExpr)).ptr, \(codeGen.dropFunctionPointer(for: inner)));\n"
      case .traitObject:
        return "__koral_release_value((\(fieldExpr)).ptr, ((const struct __koral_VTableHeader*)(\(fieldExpr)).vtable)->destroy);\n"
      default:
        return TypeHandlerRegistry.shared.generateDropCode(type, value: fieldExpr)
      }
    }

    var structBuffer = "\nstruct \(name) {\n"
    structBuffer += "  _Atomic intptr_t __refcount;\n"
    for capture in captures {
      structBuffer += "  \(codeGen.cTypeName(capture.symbol.type)) \(captureFieldName(for: capture.symbol));\n"
    }
    structBuffer += "};\n"

    structBuffer += "\nstatic void __koral_\(name)_drop(void* raw_env) {\n"
    structBuffer += "  struct \(name)* env = (struct \(name)*)raw_env;\n"
    for capture in captures {
      // Every capture is copy-only and owned by the environment, so every
      // field is dropped. There is no pointer-capture form to skip.
      let fieldExpr = "env->\(captureFieldName(for: capture.symbol))"
      appendIndented(dropCodeForCapturedField(capture.symbol.type, fieldExpr: fieldExpr), to: &structBuffer, indent: "  ")
    }
    structBuffer += "  free(raw_env);\n"
    structBuffer += "}\n"
    nestedTypeDefinitions += structBuffer
  }

  /// A float constant's spelling is a decimal literal, and C reads an
  /// unsuffixed one as `double`. A `Float32` operand has to compare and compute
  /// at `float` width, so it carries the `f` suffix: without it `y == 1.1` for
  /// `y: Float32` promotes the subject and compares `(double)1.1f` against
  /// `1.1`, which is false. A synthesized constant may carry an integer
  /// spelling (`0`); the suffix only attaches to a real floating token, so
  /// that one becomes `0.0f` -- `0f` is not valid C.
  private func floatConstantLiteral(_ value: String, type: Type) -> String {
    guard type == .float32 else { return value }
    if value.contains(".") || value.contains("e") || value.contains("E") {
      return "\(value)f"
    }
    return "\(value).0f"
  }

  private func emitOperandValue(_ operand: MIROperand) -> MIRValueEmission {
    switch operand {
    case .local(let local):
      return MIRValueEmission(expression: localName(for: local), cleanups: [])
    case .function(let symbol):
      if case .foreignFunction = symbol.type {
        // A `let foreign` function value IS the bare C function pointer.
        return MIRValueEmission(expression: codeGen.callableName(for: symbol), cleanups: [])
      }
      let funcName = codeGen.callableName(for: symbol)
      let closureExpr = codeGen.nextTempWithInit(
        cType: "struct __koral_Closure",
        initExpr: "{ .fn = (void*)\(funcName), .env = NULL, .drop = NULL }"
      )
      return MIRValueEmission(expression: closureExpr, cleanups: cleanupForTemporaryResult(expression: closureExpr, type: symbol.type))
    case .constant(let constant):
      switch constant {
      case .integer(let value, _):
        return MIRValueEmission(expression: integerConstantLiteral(value), cleanups: [])
      case .float(let value, let type):
        return MIRValueEmission(expression: floatConstantLiteral(value, type: type), cleanups: [])
      case .boolean(let value):
        return MIRValueEmission(expression: value ? "1" : "0", cleanups: [])
      case .void:
        return MIRValueEmission(expression: "0", cleanups: [])
      case .string(let value, let type):
        let expression = codeGen.generateStringLiteral(value, type: type)
        return MIRValueEmission(expression: expression, cleanups: cleanupForTemporaryResult(expression: expression, type: type))
      }
    }
  }

  private func emitPlaceRead(place: MIRPlace, ownership: MIROwnershipUse, sourceMode: Bool) -> MIRValueEmission {
    let access = emitPlaceAccess(place)
    let type = resolver.type(of: place) ?? .void

    var mustCopy = false
    if ownership == .move {
      if placeIsConsumable(place) {
        consumeMovedPlace(place)
      } else {
        // A move read with an unconsumable root (pointer-element / global /
        // deref places, capture / non-owning locals) is a mere alias: the
        // source keeps its reference and drops it later. Materialize a copy
        // (retain) so the emission owns its own reference -- otherwise any
        // stash site holds an ownerless reference that the source's drop
        // frees along with its own (double release).
        mustCopy = true
      }
    }

    if !mustCopy && (sourceMode || ownership != .copy || !codeGen.needsDrop(type)) {
      return MIRValueEmission(expression: access.path, cleanups: access.cleanups)
    }

    let temp = codeGen.emitTempCopyOrMove(type: type, source: access.path, isLvalue: true)
    emitCleanups(access.cleanups)
    return MIRValueEmission(expression: temp, cleanups: cleanupForTemporaryResult(expression: temp, type: type))
  }

  /// Places whose consume really suppresses a drop: the root is a local with
  /// an init flag (captures / non-owning locals have none -- clearing their
  /// flag would be a no-op).
  private func placeIsConsumable(_ place: MIRPlace) -> Bool {
    guard let local = rootLocal(of: place) else { return false }
    return initFlagByLocalID[local] != nil
  }

  private func emitBinary(_ operation: MIRBinaryOperation) -> MIRValueEmission {
    let left = emitOperandExpression(operation.left)
    let right = emitOperandExpression(operation.right)
    let resultType = operation.type
    let cType = codeGen.cTypeName(resultType)
    let locLiteral = codeGen.panicLocLiteral(operation.span)

    let expression: String
    switch operation.operatorKind {
    case .arithmetic(let op, let checked):
      if checked && resultType.isIntegerType {
        let functionName = codeGen.checkedArithmeticFuncName(op: op, type: resultType)
        expression = codeGen.nextTempWithInit(cType: cType, initExpr: "\(functionName)(\(left), \(right), \(locLiteral))")
      } else {
        expression = codeGen.nextTempWithInit(cType: cType, initExpr: "\(left) \(codeGen.arithmeticOpToC(op)) \(right)")
      }
    case .wrappingArithmetic(let op):
      expression = codeGen.nextTempWithInit(
        cType: cType,
        initExpr: codeGen.wrappingArithmeticInitExpr(op: op, left: left, right: right, type: resultType, locLiteral: locLiteral))
    case .comparison(let op):
      expression = codeGen.nextTempWithInit(cType: cType, initExpr: "\(left) \(codeGen.comparisonOpToC(op)) \(right)")
    case .identity(let negated, let traitObject):
      let identityOp = negated ? "!=" : "=="
      let field = traitObject ? "identity" : "ptr"
      expression = codeGen.nextTempWithInit(
        cType: cType, initExpr: "\(left).\(field) \(identityOp) \(right).\(field)")
    case .logicalAnd:
      expression = codeGen.nextTempWithInit(cType: "_Bool", initExpr: "\(left) && \(right)")
    case .logicalOr:
      expression = codeGen.nextTempWithInit(cType: "_Bool", initExpr: "\(left) || \(right)")
    case .bitwise(let op, let checkedShift):
      if checkedShift && resultType.isIntegerType {
        let functionName = codeGen.shiftFuncName(op: op, type: resultType)
        expression = codeGen.nextTempWithInit(cType: cType, initExpr: "\(functionName)(\(left), \(right), \(locLiteral))")
      } else {
        expression = codeGen.nextTempWithInit(cType: cType, initExpr: "\(left) \(codeGen.bitwiseOpToC(op)) \(right)")
      }
    }

    return MIRValueEmission(expression: expression, cleanups: cleanupForTemporaryResult(expression: expression, type: resultType))
  }

  private func emitUnary(_ operation: MIRUnaryOperation) -> MIRValueEmission {
    let operand = emitOperandExpression(operation.operand)
    let resultType = operation.type
    switch operation.operatorKind {
    case .logicalNot:
      let expression = codeGen.nextTempWithInit(cType: "_Bool", initExpr: "!\(operand)")
      return MIRValueEmission(expression: expression, cleanups: [])
    case .bitwiseNot:
      let expression = codeGen.nextTempWithInit(cType: codeGen.cTypeName(resultType), initExpr: "~\(operand)")
      return MIRValueEmission(expression: expression, cleanups: cleanupForTemporaryResult(expression: expression, type: resultType))
    }
  }

  private func emitCall(_ call: MIRCall) -> MIRValueEmission {
    let parameterTypes: [Type]
    switch call.callee {
    case .function(let symbol):
      if let exactParameterTypes = globalFunctionParameterTypes(for: symbol) {
        parameterTypes = exactParameterTypes
      } else if case .function(let parameters, _, _) = codeGen.context.getSymbolType(symbol.defId) ?? symbol.type {
        parameterTypes = parameters.map(\.type)
      } else if case .foreignFunction(let parameters, _) = codeGen.context.getSymbolType(symbol.defId) ?? symbol.type {
        parameterTypes = parameters.map(\.type)
      } else {
        parameterTypes = []
      }
    default:
      let calleeType = resolver.type(of: call.callee) ?? .void
      if case .function(let parameters, _, _) = calleeType {
        parameterTypes = parameters.map(\.type)
      } else if case .foreignFunction(let parameters, _) = calleeType {
        parameterTypes = parameters.map(\.type)
      } else {
        parameterTypes = []
      }
    }

    let argumentEmissions = zip(call.arguments, call.argumentOwnerships).enumerated().map { index, pair in
      let expectedType = index < parameterTypes.count ? parameterTypes[index] : nil
      return emitDirectCallArgument(pair.0, ownership: pair.1, expectedType: expectedType)
    }
    let argumentList = argumentEmissions.enumerated().filter { index, _ in
      !(index < parameterTypes.count
        && (parameterTypes[index] == .void || parameterTypes[index] == .never))
    }.map { _, emission in
      emission.expression
    }

    let expression: String
    switch call.callee {
    case .function(let symbol):
      expression = emitDirectCall(functionName: codeGen.callableName(for: symbol), arguments: argumentList, returnType: call.type)
    default:
      let calleeType = resolver.type(of: call.callee) ?? .void
      switch calleeType {
      case .function(let parameters, let returns, _):
        let calleeExpr = emitOperandExpression(call.callee)
        expression = emitClosureCall(closureExpr: calleeExpr, parameters: parameters, returnType: returns, arguments: argumentList)
      case .foreignFunction:
        // A bare C function pointer: a plain C call through the pointer.
        let calleeExpr = emitOperandExpression(call.callee)
        expression = "(\(calleeExpr))(\(argumentList.joined(separator: ", ")))"
      default:
        fatalError("Unsupported MIR callee type in \(function.identifier.defId.id): \(calleeType)")
      }
    }

    for (argument, ownership) in zip(call.arguments, call.argumentOwnerships) {
      if ownership == .move || ownership == .take {
        consumeMovedSource(argument)
      }
    }
    for ((emission, ownership), argument) in zip(zip(argumentEmissions, call.argumentOwnerships), call.arguments) {
      // move/take: caller gives up ownership, no cleanup needed.
      // copy from borrow: the copy must be released after the call (borrowed receiver case).
      // copy from other: the function consumes the copy, no caller cleanup.
      let consumedExpression: Bool
      switch ownership {
      case .move, .take:
        consumedExpression = true
      case .copy:
        if case .placeRead(_, .borrow) = argument {
          consumedExpression = false
        } else {
          consumedExpression = true
        }
      case .borrow:
        consumedExpression = false
      }
      emitCleanups(residualCleanups(for: emission, consumedExpression: consumedExpression))
    }

    if call.type == .void || call.type == .never {
      return MIRValueEmission(expression: "", cleanups: [])
    }
    return MIRValueEmission(expression: expression, cleanups: cleanupForTemporaryResult(expression: expression, type: call.type))
  }

  private func emitDirectCallArgument(_ value: MIRValue, ownership: MIROwnershipUse, expectedType: Type?) -> MIRValueEmission {
    if let borrowed = emitBorrowedCallArgumentIfNeeded(value, expectedType: expectedType) {
      return borrowed
    }
    let type = resolver.type(of: value) ?? .void
    switch ownership {
    case .copy:
      let emission = emitValue(value)
      guard codeGen.needsDrop(type) else {
        return emission
      }
      if case .placeRead(_, .copy) = value {
        return emission
      }
      let temp = codeGen.emitTempCopyOrMove(type: type, source: emission.expression, isLvalue: true)
      emitCleanups(emission.cleanups)
      return MIRValueEmission(expression: temp, cleanups: cleanupForTemporaryResult(expression: temp, type: type))
    case .borrow:
      return emitValue(value, sourceMode: true)
    case .move, .take:
      let emission = emitValue(value, sourceMode: true)
      // When passing a managed nominal value that was read from another
      // managed nominal's payload (or from a local holding a managed nominal
      // that was returned from a function), we must retain it.  The callee
      // will drop the value; without a retain the payload's reference to the
      // nested field will have an under-counted refcount, leading to
      // use-after-free when the outer object is dropped.
      //
      // We check: the value is a PlaceRead of a .field where the base type
      // is managed nominal and the field type is also managed nominal.
      if case .placeRead(let place, _) = value,
         case .field(let base, _) = place,
         let baseType = resolver.type(of: base),
         let fieldType = resolver.type(of: place),
         codeGen.usesManagedNominalRepresentation(baseType),
         codeGen.usesManagedNominalRepresentation(fieldType),
         codeGen.needsDrop(fieldType) {
        let temp = codeGen.emitTempCopyOrMove(type: fieldType, source: emission.expression, isLvalue: true)
        emitCleanups(emission.cleanups)
        return MIRValueEmission(expression: temp, cleanups: cleanupForTemporaryResult(expression: temp, type: fieldType))
      }
      return emission
    }
  }

  private func emitBorrowedCallArgumentIfNeeded(_ value: MIRValue, expectedType: Type?) -> MIRValueEmission? {
    guard let expectedType else { return nil }
    let actualType = resolver.type(of: value) ?? .void

    func placeForBorrow(_ value: MIRValue) -> MIRPlace? {
      switch value {
      case .placeRead(let place, _):
        return place
      case .operand(.local(let localID)):
        return .local(localID)
      default:
        return nil
      }
    }

    switch expectedType {
    case .reference(let inner), .borrowedReference(let inner):
      guard borrowCompatible(actualType: actualType, expectedInner: inner) else { return nil }
      if isReferenceLikeType(actualType) {
        return emitValue(value, sourceMode: true)
      }
      guard let place = placeForBorrow(value) else { return nil }
      let allocation: MIRReferenceAllocation = {
        switch expectedType {
        case .reference:
          return .heapOwned
        default:
          return .stackBorrow
        }
      }()
      return emitReference(place: place, kind: .shared, allocation: allocation)
    case .mutableReference(let inner), .mutableBorrowedReference(let inner):
      guard borrowCompatible(actualType: actualType, expectedInner: inner) else { return nil }
      if isReferenceLikeType(actualType) {
        return emitValue(value, sourceMode: true)
      }
      guard let place = placeForBorrow(value) else { return nil }
      let allocation: MIRReferenceAllocation = {
        switch expectedType {
        case .mutableReference:
          return .heapOwned
        default:
          return .stackBorrow
        }
      }()
      return emitReference(place: place, kind: .mutable, allocation: allocation)
    case .weakReference(let inner):
      guard borrowCompatible(actualType: actualType, expectedInner: inner) else { return nil }
      if isReferenceLikeType(actualType) {
        return emitValue(value, sourceMode: true)
      }
      guard let place = placeForBorrow(value) else { return nil }
      return emitReference(place: place, kind: .weak, allocation: .stackBorrow)
    case .mutableWeakReference(let inner):
      guard borrowCompatible(actualType: actualType, expectedInner: inner) else { return nil }
      if isReferenceLikeType(actualType) {
        return emitValue(value, sourceMode: true)
      }
      guard let place = placeForBorrow(value) else { return nil }
      return emitReference(place: place, kind: .mutableWeak, allocation: .stackBorrow)
    default:
      return nil
    }
  }

  private func borrowCompatible(actualType: Type, expectedInner: Type) -> Bool {
    if actualType == expectedInner || codeGen.context.containsGenericParameter(expectedInner) {
      return true
    }
    guard let info = actualType.indirectionCompatibilityInfo else {
      return true
    }
    guard info.family == .managedReference || info.family == .weakReference else {
      return true
    }
    return codeGen.context.getLayoutKey(info.inner) == codeGen.context.getLayoutKey(expectedInner)
  }

  private func globalFunctionParameterTypes(for symbol: Symbol) -> [Type]? {
    codeGen.callParameterTypes(for: symbol)
  }

  private func emitAggregate(_ aggregate: MIRAggregate) -> MIRValueEmission {
    let fieldEmissions = aggregate.fields.map { emitValue($0) }
    guard case .structure(let defId) = aggregate.type,
          let members = codeGen.context.getStructMembers(defId),
          members.count == aggregate.fields.count else {
      let args = fieldEmissions.map(\.expression).joined(separator: ", ")
      let expression = codeGen.nextTempWithInit(cType: codeGen.cTypeName(aggregate.type), initExpr: "{\(args)}")
      for (value, emission) in zip(aggregate.fields, fieldEmissions) {
        consumeMovedSource(value)
        emitCleanups(residualCleanups(for: emission, consumedExpression: true))
      }
      return MIRValueEmission(expression: expression, cleanups: cleanupForTemporaryResult(expression: expression, type: aggregate.type))
    }

    if codeGen.usesManagedNominalRepresentation(aggregate.type) {
      let expression = codeGen.nextTempWithDecl(cType: codeGen.cTypeName(aggregate.type))
      let payloadType = codeGen.managedPayloadTypeName(for: aggregate.type)
      codeGen.addIndent()
      codeGen.appendToBuffer("\(expression).ptr = __koral_payload_of(__koral_alloc_array(1, sizeof(struct __koral_Control) + sizeof(struct \(payloadType))));\n")
      codeGen.addIndent()
      codeGen.appendToBuffer("__koral_control_of(\(expression).ptr)->strong_count = 1;\n")
      codeGen.addIndent()
      codeGen.appendToBuffer("__koral_control_of(\(expression).ptr)->weak_count = 1;\n")
      if codeGen.context.isLockedType(aggregate.type) {
        // A locked type's built-in object lock initializes on the
        // construction path (concurrency-design.md). The lock holds no
        // resources, so destruction needs no action.
        codeGen.addIndent()
        codeGen.appendToBuffer("__koral_reentrant_lock_init(&((struct \(payloadType)*)\(expression).ptr)->__lock);\n")
      }
      let payloadExpr = "((struct \(payloadType)*)\(expression).ptr)"
      for ((value, emission), member) in zip(zip(aggregate.fields, fieldEmissions), members) {
        let fieldName = sanitizeCIdentifier(member.name)
        codeGen.addIndent()
        codeGen.emitCopyOrMove(
          type: member.type,
          source: emission.expression,
          dest: "\(payloadExpr)->\(fieldName)",
          isLvalue: shouldCopyBorrowedAggregateField(value)
        )
        consumeMovedSource(value)
        emitCleanups(residualCleanups(for: emission, consumedExpression: true))
      }
      return MIRValueEmission(expression: expression, cleanups: cleanupForTemporaryResult(expression: expression, type: aggregate.type))
    }

    let expression = codeGen.nextTempWithDecl(cType: codeGen.cTypeName(aggregate.type))
    for ((value, emission), member) in zip(zip(aggregate.fields, fieldEmissions), members) {
      let fieldName = sanitizeCIdentifier(member.name)
      codeGen.addIndent()
      codeGen.emitCopyOrMove(
        type: member.type,
        source: emission.expression,
        dest: "\(expression).\(fieldName)",
        isLvalue: shouldCopyBorrowedAggregateField(value)
      )
      consumeMovedSource(value)
      emitCleanups(residualCleanups(for: emission, consumedExpression: true))
    }
    return MIRValueEmission(expression: expression, cleanups: cleanupForTemporaryResult(expression: expression, type: aggregate.type))
  }

  private func emitEnumCase(_ construction: MIREnumConstruction) -> MIRValueEmission {
    guard case .enum(let defId) = construction.type else {
      fatalError("MIR enum construction requires enum type")
    }

    let cases = codeGen.context.getEnumCases(defId) ?? []
    guard let caseIndex = cases.firstIndex(where: { $0.name == construction.caseName }) else {
      fatalError("Unknown enum case \(construction.caseName) in MIR codegen")
    }

    let caseInfo = cases[caseIndex]
    let fieldEmissions = construction.arguments.map { emitValue($0) }
    if codeGen.usesManagedNominalRepresentation(construction.type) {
      let expression = codeGen.nextTempWithDecl(cType: codeGen.cTypeName(construction.type))
      let payloadType = codeGen.managedPayloadTypeName(for: construction.type)
      // A field-less case carries no observable state (enums can never be
      // `type mutable`, so weak references cannot reach one; equality is
      // structural): every construction of one can be the address of a shared
      // static [Control | payload] box with strong/weak = -1 (immortal).
      // Construction degenerates to an address-of and every retain/release
      // early-returns. GATE: when the enum type has a user Drop method each
      // value owes one destructor run, which a static would swallow -- keep
      // mallocing there (pin: empty_case_with_drop_runs_destructor).
      let isFieldless = caseInfo.parameters.allSatisfy { $0.type == .void }
      if isFieldless {
        let typeName: String
        if case .enum(let gateDefId) = construction.type {
          typeName = codeGen.cIdentifierByDefId[codeGen.defIdKey(gateDefId)]
            ?? codeGen.context.getCIdentifier(gateDefId) ?? "U_\(gateDefId.id)"
        } else {
          typeName = codeGen.cTypeName(construction.type)
        }
        if codeGen.getUserDefinedDrop(for: typeName) == nil {
          // Under niche layout the empty case's payload is the zero value
          // (the null pattern is NULL), so OMIT the payload initializer and
          // let aggregate zero-fill do it -- `{ 0 }` is invalid when the
          // union's first member is an empty struct ("initializer for
          // aggregate with no elements requires explicit braces"). Under tag
          // layout store the case index (first member is the tag scalar).
          let initText = codeGen.enumNicheLayout(for: construction.type) != nil
            ? "{ { -1, -1 } }"
            : "{ { -1, -1 }, { \(caseIndex) } }"
          let storageVarName = "\(expression)_storage"
          codeGen.addIndent()
          codeGen.appendToBuffer("static const struct { struct __koral_Control ctrl; struct \(payloadType) payload; } \(storageVarName) = \(initText);\n")
          codeGen.addIndent()
          codeGen.appendToBuffer("\(expression).ptr = (void*)&\(storageVarName).payload;\n")
          return MIRValueEmission(
            expression: expression,
            cleanups: cleanupForTemporaryResult(expression: expression, type: construction.type)
          )
        }
      }
      codeGen.addIndent()
      codeGen.appendToBuffer("\(expression).ptr = __koral_payload_of(__koral_alloc_array(1, sizeof(struct __koral_Control) + sizeof(struct \(payloadType))));\n")
      codeGen.addIndent()
      codeGen.appendToBuffer("__koral_control_of(\(expression).ptr)->strong_count = 1;\n")
      codeGen.addIndent()
      codeGen.appendToBuffer("__koral_control_of(\(expression).ptr)->weak_count = 1;\n")
      let payloadExpr = "((struct \(payloadType)*)\(expression).ptr)"
      if let niche = codeGen.enumNicheLayout(for: construction.type) {
        if caseInfo.parameters.isEmpty {
          // niche 布局：空 case 没有自己的存储，必须把空位模式写进 payload case 的字段，
          // 否则后面 niche 测试读到脏值会判成 payload case。
          codeGen.addIndent()
          codeGen.appendToBuffer(codeGen.nicheNullAssignment(
            niche.payloadFieldType,
            fieldPath: "\(payloadExpr)->data.\(sanitizeCIdentifier(niche.payloadCaseName)).\(sanitizeCIdentifier(niche.payloadFieldName))"
          ))
        }
      } else {
        codeGen.addIndent()
        codeGen.appendToBuffer("\(payloadExpr)->tag = \(caseIndex);\n")
      }
      let memberBase = "\(payloadExpr)->data.\(sanitizeCIdentifier(construction.caseName))"
      var emissionIndex = 0
      for parameter in caseInfo.parameters {
        if parameter.type == .void {
          continue
        }
        let emission = fieldEmissions[emissionIndex]
        let fieldName = sanitizeCIdentifier(parameter.name)
        codeGen.addIndent()
        codeGen.emitCopyOrMove(
          type: parameter.type,
          source: emission.expression,
          dest: "\(memberBase).\(fieldName)",
          isLvalue: shouldCopyBorrowedAggregateField(construction.arguments[emissionIndex])
        )
        consumeMovedSource(construction.arguments[emissionIndex])
        emitCleanups(residualCleanups(for: emission, consumedExpression: true))
        emissionIndex += 1
      }
      return MIRValueEmission(expression: expression, cleanups: cleanupForTemporaryResult(expression: expression, type: construction.type))
    }

    let expression = codeGen.nextTempWithDecl(cType: codeGen.cTypeName(construction.type))
    if let niche = codeGen.enumNicheLayout(for: construction.type) {
      if caseInfo.parameters.isEmpty {
        codeGen.addIndent()
        codeGen.appendToBuffer(codeGen.nicheNullAssignment(
          niche.payloadFieldType,
          fieldPath: "\(expression).data.\(sanitizeCIdentifier(niche.payloadCaseName)).\(sanitizeCIdentifier(niche.payloadFieldName))"
        ))
      }
    } else {
      codeGen.addIndent()
      codeGen.appendToBuffer("\(expression).tag = \(caseIndex);\n")
    }
    let memberBase = "\(expression).data.\(sanitizeCIdentifier(construction.caseName))"
    var emissionIndex = 0
    for parameter in caseInfo.parameters {
      if parameter.type == .void {
        continue
      }
      let emission = fieldEmissions[emissionIndex]
      let fieldName = sanitizeCIdentifier(parameter.name)
      codeGen.addIndent()
      codeGen.emitCopyOrMove(
        type: parameter.type,
        source: emission.expression,
        dest: "\(memberBase).\(fieldName)",
        isLvalue: shouldCopyBorrowedAggregateField(construction.arguments[emissionIndex])
      )
      consumeMovedSource(construction.arguments[emissionIndex])
      emitCleanups(residualCleanups(for: emission, consumedExpression: true))
      emissionIndex += 1
    }

    return MIRValueEmission(expression: expression, cleanups: cleanupForTemporaryResult(expression: expression, type: construction.type))
  }

  private func emitEnumTag(_ tag: MIREnumTag) -> MIRValueEmission {
    let subject = emitValue(tag.subject, sourceMode: true)
    let niche = codeGen.enumNicheLayout(for: tag.enumType)
    let tagExpr: String
    if codeGen.usesManagedNominalRepresentation(tag.enumType) {
      let payloadType = codeGen.managedPayloadTypeName(for: tag.enumType)
      if let niche {
        let valueExpr = "((struct \(payloadType)*)\(subject.expression).ptr)->data.\(sanitizeCIdentifier(niche.payloadCaseName)).\(sanitizeCIdentifier(niche.payloadFieldName))"
        tagExpr = codeGen.nicheTagExpression(layout: niche, valueExpr: valueExpr)
      } else {
        tagExpr = "((struct \(payloadType)*)\(subject.expression).ptr)->tag"
      }
    } else if let niche {
      let valueExpr = "\(subject.expression).data.\(sanitizeCIdentifier(niche.payloadCaseName)).\(sanitizeCIdentifier(niche.payloadFieldName))"
      tagExpr = codeGen.nicheTagExpression(layout: niche, valueExpr: valueExpr)
    } else {
      tagExpr = "\(subject.expression).tag"
    }
    let expression = codeGen.nextTempWithInit(cType: codeGen.cTypeName(.int), initExpr: tagExpr)
    emitCleanups(subject.cleanups)
    return MIRValueEmission(expression: expression, cleanups: [])
  }

  private func emitTraitObjectConversion(_ conversion: MIRTraitObjectConversion) -> MIRValueEmission {
    let inner = emitValue(conversion.inner, sourceMode: true)
    let innerType = resolver.type(of: conversion.inner) ?? conversion.type
    let expression = codeGen.generateTraitObjectConversionABI(
      innerResult: inner.expression,
      innerType: innerType,
      sourceOwnership: conversion.sourceOwnership,
      traitName: conversion.traitName,
      traitDefId: conversion.traitDefId,
      traitTypeArgs: conversion.traitTypeArguments,
      concreteType: conversion.concreteType
    )
    if conversion.sourceOwnership == .move {
      consumeMovedSource(conversion.inner)
    }
    emitCleanups(residualCleanups(for: inner, consumedExpression: conversion.sourceOwnership == .move))
    return MIRValueEmission(expression: expression, cleanups: cleanupForTemporaryResult(expression: expression, type: conversion.type))
  }

  private func emitTraitMethodCall(_ call: MIRTraitMethodCall) -> MIRValueEmission {
    let receiver = emitValue(call.receiver, sourceMode: true)
    let arguments = call.arguments.map { emitValue($0, sourceMode: true) }
    let abiArguments = zip(arguments, zip(call.arguments, call.argumentOwnerships)).map { emission, payload in
      CodeGenTraitCallArgument(value: emission.expression, type: resolver.type(of: payload.0) ?? .void, ownership: payload.1)
    }
    let expression = codeGen.generateTraitMethodCallABI(
      receiverResult: receiver.expression,
      receiverOwnership: call.receiverOwnership,
      traitName: call.traitName,
      traitDefId: call.traitDefId,
      traitTypeArgs: call.traitTypeArguments,
      methodName: call.methodName,
      arguments: abiArguments,
      type: call.type
    )
    if call.receiverOwnership == .move {
      consumeMovedSource(call.receiver)
    }
    emitCleanups(residualCleanups(for: receiver, consumedExpression: call.receiverOwnership == .move))
    for ((value, ownership), emission) in zip(zip(call.arguments, call.argumentOwnerships), arguments) {
      if ownership == .move {
        consumeMovedSource(value)
      }
      emitCleanups(residualCleanups(for: emission, consumedExpression: ownership == .move))
    }
    if call.type == .void || call.type == .never {
      return MIRValueEmission(expression: "", cleanups: [])
    }
    return MIRValueEmission(expression: expression, cleanups: cleanupForTemporaryResult(expression: expression, type: call.type))
  }

  private func emitReference(
    place: MIRPlace,
    kind: MIRReferenceKind,
    allocation: MIRReferenceAllocation
  ) -> MIRValueEmission {
    let resultType = resolver.type(of: .ref(place, kind: kind, allocation: allocation)) ?? .void
    if kind == .weak || kind == .mutableWeak {
      // A weak "reference" is the runtime's weak HANDLE over the place's
      // referent -- the same construction `expr as ?T` lowers to
      // (`__koral_downgrade_ref`). There is no weak pointer value to emit.
      return emitWeakHandle(place: place, resultType: resultType)
    }
    guard kind == .shared || kind == .mutable else {
      fatalError("Unsupported MIR reference kind in direct emission: \(kind)")
    }

    if allocation == .heapOwned || allocation == .heapOwnedMove {
      return emitHeapReference(place: place, resultType: resultType, allocation: allocation)
    }
    return emitBorrowedReference(place: place, resultType: resultType)
  }

  private func emitWeakHandle(place: MIRPlace, resultType: Type) -> MIRValueEmission {
    let access = emitPlaceAccess(place)
    let pointeeType = resolver.type(of: place) ?? .void
    let needsWrap = codeGen.usesManagedNominalRepresentation(pointeeType)
    let refExpr = needsWrap
      ? "(struct __koral_Ref){\(access.path).ptr}"
      : access.path
    let expression = codeGen.nextTempWithInit(
      cType: codeGen.cTypeName(resultType),
      initExpr: "__koral_downgrade_ref(\(refExpr))"
    )
    emitCleanups(access.cleanups)
    return MIRValueEmission(expression: expression, cleanups: cleanupForTemporaryResult(expression: expression, type: resultType))
  }

  private func emitBorrowedReference(place: MIRPlace, resultType: Type) -> MIRValueEmission {
    // 瘦借用：只有一个裸指针，指向目标值，不带 control、不 retain/release。
    let access = emitPlaceAccess(place)
    let result = codeGen.nextTempWithDecl(cType: codeGen.cTypeName(resultType))
    codeGen.addIndent()
    codeGen.appendToBuffer("\(result) = &\(access.path);\n")
    emitCleanups(access.cleanups)
    return MIRValueEmission(expression: result, cleanups: [])
  }

  private func emitHeapReference(
    place: MIRPlace,
    resultType: Type,
    allocation: MIRReferenceAllocation
  ) -> MIRValueEmission {
    let access = emitPlaceAccess(place)
    let pointeeType = resolver.type(of: place) ?? .void
    let pointeeCType = codeGen.cTypeName(pointeeType)
    let result = codeGen.nextTempWithDecl(cType: codeGen.cTypeName(resultType))
    // Merged layout: allocate control block + payload in one malloc
    codeGen.addIndent()
    codeGen.appendToBuffer("\(result).ptr = __koral_payload_of(__koral_alloc_array(1, sizeof(struct __koral_Control) + sizeof(\(pointeeCType))));\n")
    codeGen.addIndent()
    codeGen.appendToBuffer("__koral_control_of(\(result).ptr)->strong_count = 1;\n")
    codeGen.addIndent()
    codeGen.appendToBuffer("__koral_control_of(\(result).ptr)->weak_count = 1;\n")
    codeGen.addIndent()
    let shouldTransferOwnership = allocation == .heapOwnedMove
    codeGen.emitCopyOrMove(
      type: pointeeType,
      source: access.path,
      dest: "*(\(pointeeCType)*)\(result).ptr",
      isLvalue: !shouldTransferOwnership
    )
    if shouldTransferOwnership {
      consumeMovedPlace(place)
    }
    // 头里不存析构函数：drop glue 由释放调用点单态化后传入。
    emitCleanups(access.cleanups)
    return MIRValueEmission(expression: result, cleanups: cleanupForTemporaryResult(expression: result, type: resultType))
  }

  private func emitPointer(_ place: MIRPlace) -> MIRValueEmission {
    let access = emitPlaceAccess(place)
    let type = resolver.type(of: .pointer(place)) ?? .void
    let expression = codeGen.nextTempWithInit(cType: codeGen.cTypeName(type), initExpr: "&\(access.path)")
    emitCleanups(access.cleanups)
    return MIRValueEmission(expression: expression, cleanups: cleanupForTemporaryResult(expression: expression, type: type))
  }

  private func emitCastOperand(_ operand: MIROperand, targetType: Type, span: SourceSpan) -> MIRValueEmission {
    let sourceEmission = emitOperandValue(operand)
    let sourceType = resolver.type(of: operand) ?? targetType

    // 同布局名义族强制转（slice-design 的 `[]mutable T` -> `[]T` 收窄）：C 不
    // 允许结构体值转换；语义 = 位拷 + 目标拷贝语义（retain 托管字段）——借目标
    // 拷贝函数传指针强转（布局相同）。源照常清理（拷贝形，非所有权转移），
    // 与 koralc emit_cast_operand 的结构体族分支同形。
    if isNominalStructType(targetType) && isNominalStructType(sourceType) {
      let targetCType = codeGen.cTypeName(targetType)
      let result = codeGen.emitTempCopyOrMove(
        type: targetType,
        source: "(*(const \(targetCType)*)&(\(sourceEmission.expression)))",
        isLvalue: true)
      emitCleanups(sourceEmission.cleanups)
      return MIRValueEmission(
        expression: result,
        cleanups: cleanupForTemporaryResult(expression: result, type: targetType))
    }

    if isOwnershipPreservingCast(sourceType: sourceType, targetType: targetType) {
      // Same ownership semantics: the retyping is a view change with no
      // copy/drop churn, so the source's cleanups pass through untouched. But
      // the two sides can still be spelled differently in C (`*mutable T as
      // *mutable U`), and a bare assignment across spellings is a C type
      // error, not a cast -- retype explicitly, mirroring koralc's cast
      // emission. Spelling-identical views (the struct-handle pairs) keep the
      // bare expression.
      let targetCType = codeGen.cTypeName(targetType)
      if codeGen.cTypeName(sourceType) == targetCType {
        return sourceEmission
      }
      return MIRValueEmission(
        expression: "(\(targetCType))\(sourceEmission.expression)",
        cleanups: sourceEmission.cleanups)
    }

    let expression = emitScalarOrPointerCast(expression: sourceEmission.expression, sourceType: sourceType, targetType: targetType, span: span)
    emitCleanups(sourceEmission.cleanups)
    return MIRValueEmission(expression: expression, cleanups: cleanupForTemporaryResult(expression: expression, type: targetType))
  }

  private func isNominalStructType(_ t: Type) -> Bool {
    switch t {
    case .structure, .genericStruct:
      return true
    default:
      return false
    }
  }

  private func isOwnershipPreservingCast(sourceType: Type, targetType: Type) -> Bool {
    switch (sourceType, targetType) {
    case _ where Self.isOwnershipPreservingReferenceLikeCast(sourceType: sourceType, targetType: targetType),
         (.mutablePointer, .pointer),
         (.mutablePointer, .mutablePointer):
      return true
    default:
      return false
    }
  }

  private func emitIntrinsic(_ intrinsic: MIRIntrinsic) -> MIRValueEmission {
    switch intrinsic {
    case .allocMemory(let count, let resultType):
      sawAllocMemory = true
      let countEmission = emitValue(count, sourceMode: true)
      let elementType: Type
      switch resultType {
      case .pointer(let element), .mutablePointer(let element):
        elementType = element
      default:
        fatalError("alloc_memory expects pointer result type")
      }
      let expression = codeGen.nextTempWithDecl(cType: codeGen.cTypeName(resultType))
      codeGen.addIndent()
      codeGen.appendToBuffer("\(expression) = __koral_alloc_array(\(countEmission.expression), sizeof(\(codeGen.cTypeName(elementType))));\n")
      emitCleanups(countEmission.cleanups)
      return MIRValueEmission(expression: expression, cleanups: [])

    case .allocString(let len, let resultType):
      sawAllocMemory = true
      let lenEmission = emitValue(len, sourceMode: true)
      let expression = codeGen.nextTempWithDecl(cType: codeGen.cTypeName(resultType))
      codeGen.addIndent()
      codeGen.appendToBuffer("\(expression).ptr = __koral_string_alloc(\(lenEmission.expression));\n")
      emitCleanups(lenEmission.cleanups)
      return MIRValueEmission(expression: expression, cleanups: [])

    case .allocBlock(let cap, let elemType, let resultType):
      sawAllocMemory = true
      let capEmission = emitValue(cap, sourceMode: true)
      let expression = codeGen.nextTempWithDecl(cType: codeGen.cTypeName(resultType))
      let elemCType = codeGen.cTypeName(elemType)
      codeGen.addIndent()
      codeGen.appendToBuffer(
        "\(expression).ptr = __koral_block_alloc(\(capEmission.expression), sizeof(\(elemCType)), _Alignof(\(elemCType)));\n")
      emitCleanups(capEmission.cleanups)
      return MIRValueEmission(expression: expression, cleanups: [])

    case .emptyBlock(let resultType):
      let expression = codeGen.nextTempWithDecl(cType: codeGen.cTypeName(resultType))
      codeGen.addIndent()
      codeGen.appendToBuffer("\(expression).ptr = __koral_empty_block();\n")
      return MIRValueEmission(expression: expression, cleanups: [])

    case .deallocMemory(let ptr):
      let ptrEmission = emitValue(ptr, sourceMode: true)
      codeGen.addIndent()
      codeGen.appendToBuffer("free(\(ptrEmission.expression));\n")
      emitCleanups(ptrEmission.cleanups)
      return MIRValueEmission(expression: "", cleanups: [])

    case .copyMemory(let dest, let source, let count):
      return emitMemoryTransfer(functionName: "memcpy", dest: dest, source: source, count: count)

    case .moveMemory(let dest, let source, let count):
      return emitMemoryTransfer(functionName: "memmove", dest: dest, source: source, count: count)

    case .compareMemory(let a, let b, let count):
      let aEmission = emitValue(a, sourceMode: true)
      let bEmission = emitValue(b, sourceMode: true)
      let countEmission = emitValue(count, sourceMode: true)
      let elementType: Type
      switch resolver.type(of: a) ?? .void {
      case .pointer(let element), .mutablePointer(let element):
        elementType = element
      default:
        fatalError("compare_memory expects pointer operands")
      }
      let expression = codeGen.nextTempWithDecl(cType: codeGen.cTypeName(.int))
      codeGen.addIndent()
      codeGen.appendToBuffer("\(expression) = (intptr_t)__koral_memcmp((uint8_t*)(\(aEmission.expression)), (uint8_t*)(\(bEmission.expression)), (uintptr_t)(\(countEmission.expression)) * sizeof(\(codeGen.cTypeName(elementType))));\n")
      emitCleanups(aEmission.cleanups)
      emitCleanups(bEmission.cleanups)
      emitCleanups(countEmission.cleanups)
      return MIRValueEmission(expression: expression, cleanups: [])

    case .emptyWeakRef(let resultType):
      let cType = codeGen.cTypeName(resultType)
      let expression = codeGen.nextTempWithInit(cType: cType, initExpr: "(\(cType)){0}")
      return MIRValueEmission(
        expression: expression,
        cleanups: cleanupForTemporaryResult(expression: expression, type: resultType)
      )

    case .downgradeRef(let value, let resultType):
      let valueEmission = emitValue(value, sourceMode: true)
      let expression: String
      let valueType = resolver.type(of: value) ?? .void
      switch valueType {
      case .reference(let inner) where isTraitObjectType(inner),
           .mutableReference(let inner) where isTraitObjectType(inner),
           .borrowedReference(let inner) where isTraitObjectType(inner),
           .mutableBorrowedReference(let inner) where isTraitObjectType(inner):
        expression = codeGen.nextTempWithDecl(cType: "struct __koral_TraitWeakRef")
        let weakTemp = codeGen.nextTempWithDecl(cType: "struct __koral_WeakRef")
        codeGen.addIndent()
        codeGen.appendToBuffer("\(weakTemp) = __koral_downgrade_ref((struct __koral_Ref){\(valueEmission.expression).ptr});\n")
        codeGen.addIndent()
        codeGen.appendToBuffer("\(expression).control = \(weakTemp).control;\n")
        codeGen.addIndent()
        codeGen.appendToBuffer("\(expression).vtable = \(valueEmission.expression).vtable;\n")
        codeGen.addIndent()
        codeGen.appendToBuffer("\(expression).identity = \(valueEmission.expression).identity;\n")
      default:
        // For managed nominals (type mutable / has Drop), wrap value as __koral_Ref
        let needsWrap = codeGen.usesManagedNominalRepresentation(valueType)
        let refExpr = needsWrap
          ? "(struct __koral_Ref){\(valueEmission.expression).ptr}"
          : valueEmission.expression
        expression = codeGen.nextTempWithInit(cType: codeGen.cTypeName(resultType), initExpr: "__koral_downgrade_ref(\(refExpr))")
      }
      emitCleanups(valueEmission.cleanups)
      return MIRValueEmission(expression: expression, cleanups: cleanupForTemporaryResult(expression: expression, type: resultType))

    case .upgradeRef(let value, let resultType):
      let valueEmission = emitValue(value, sourceMode: true)
      let successVar = codeGen.nextTempWithDecl(cType: "int")
      let expression: String
      switch resolver.type(of: value) ?? .void {
      case .weakReference(let inner) where isTraitObjectType(inner),
           .mutableWeakReference(let inner) where isTraitObjectType(inner):
        let upgraded = codeGen.nextTempWithInit(cType: "struct __koral_Ref", initExpr: "__koral_upgrade_ref((struct __koral_WeakRef){\(valueEmission.expression).control}, &\(successVar))")
        expression = codeGen.nextTempWithDecl(cType: codeGen.cTypeName(resultType))
        let nicheLayout = codeGen.enumNicheLayout(for: resultType)
        codeGen.addIndent()
        codeGen.appendToBuffer("if (\(successVar)) {\n")
        codeGen.withIndent {
          if nicheLayout == nil {
            codeGen.addIndent()
            codeGen.appendToBuffer("\(expression).tag = 1;\n")
          }
          codeGen.addIndent()
          codeGen.appendToBuffer("\(expression).data.Some.value.ptr = \(upgraded).ptr;\n")
          codeGen.addIndent()
          codeGen.appendToBuffer("\(expression).data.Some.value.vtable = \(valueEmission.expression).vtable;\n")
          codeGen.addIndent()
          codeGen.appendToBuffer("\(expression).data.Some.value.identity = \(valueEmission.expression).identity;\n")
        }
        codeGen.addIndent()
        codeGen.appendToBuffer("} else {\n")
        codeGen.withIndent {
          if let nicheLayout {
            codeGen.addIndent()
            codeGen.appendToBuffer(codeGen.nicheNullAssignment(
              nicheLayout.payloadFieldType,
              fieldPath: "\(expression).data.\(sanitizeCIdentifier(nicheLayout.payloadCaseName)).\(sanitizeCIdentifier(nicheLayout.payloadFieldName))"
            ))
          } else {
            codeGen.addIndent()
            codeGen.appendToBuffer("\(expression).tag = 0;\n")
          }
        }
        codeGen.addIndent()
        codeGen.appendToBuffer("}\n")
      default:
        let upgraded = codeGen.nextTempWithInit(cType: "struct __koral_Ref", initExpr: "__koral_upgrade_ref(\(valueEmission.expression), &\(successVar))")
        expression = codeGen.nextTempWithDecl(cType: codeGen.cTypeName(resultType))
        let nicheLayout = codeGen.enumNicheLayout(for: resultType)
        codeGen.addIndent()
        codeGen.appendToBuffer("if (\(successVar)) {\n")
        codeGen.withIndent {
          if nicheLayout == nil {
            codeGen.addIndent()
            codeGen.appendToBuffer("\(expression).tag = 1;\n")
          }
          codeGen.addIndent()
          // For managed nominals, assign fields individually since C type names differ
          let valueType = resolver.type(of: value) ?? .void
          var needsFieldWiseAssign = false
          if case .weakReference(let inner) = valueType {
            needsFieldWiseAssign = codeGen.usesManagedNominalRepresentation(inner)
          } else if case .mutableWeakReference(let inner) = valueType {
            needsFieldWiseAssign = codeGen.usesManagedNominalRepresentation(inner)
          }
          if needsFieldWiseAssign {
            codeGen.appendToBuffer("\(expression).data.Some.value.ptr = \(upgraded).ptr;\n")
          } else {
            codeGen.appendToBuffer("\(expression).data.Some.value = \(upgraded);\n")
          }
        }
        codeGen.addIndent()
        codeGen.appendToBuffer("} else {\n")
        codeGen.withIndent {
          if let nicheLayout {
            codeGen.addIndent()
            codeGen.appendToBuffer(codeGen.nicheNullAssignment(
              nicheLayout.payloadFieldType,
              fieldPath: "\(expression).data.\(sanitizeCIdentifier(nicheLayout.payloadCaseName)).\(sanitizeCIdentifier(nicheLayout.payloadFieldName))"
            ))
          } else {
            codeGen.addIndent()
            codeGen.appendToBuffer("\(expression).tag = 0;\n")
          }
        }
        codeGen.addIndent()
        codeGen.appendToBuffer("}\n")
      }
      emitCleanups(valueEmission.cleanups)
      return MIRValueEmission(expression: expression, cleanups: cleanupForTemporaryResult(expression: expression, type: resultType))

    case .traitObjectMatches(let value, let traitName, let traitDefId, let traitTypeArguments, let concreteType):
      let valueEmission = emitValue(value, sourceMode: true)
      // DEBUG
      let concreteTypeCName = codeGen.concreteTypeCIdentifier(concreteType) ?? codeGen.cTypeName(concreteType)
      let vtableName = codeGen.vtableInstanceName(
        concreteTypeCName: concreteTypeCName,
        traitName: traitName,
        traitDefId: traitDefId,
        traitTypeArgs: traitTypeArguments
      )
      let expression = codeGen.nextTempWithInit(
        cType: "int",
        initExpr: "(\(valueEmission.expression).vtable == &\(vtableName))"
      )
      emitCleanups(valueEmission.cleanups)
      return MIRValueEmission(expression: expression, cleanups: [])

    case .traitObjectDowncast(let value, let resultType):
      let valueEmission = emitValue(value, sourceMode: true)
      let expression = codeGen.nextTempWithDecl(cType: codeGen.cTypeName(resultType))
      if codeGen.usesManagedNominalRepresentation(resultType) {
        // A managed nominal is stored in the trait object's payload as its C
        // value -- the thin handle -- so the payload address is NOT the handle.
        // Load the handle out of the payload, the same read the vtable wrapper
        // makes, then take a reference to the payload the handle points at.
        // Aliasing the payload address as the handle reads the handle's own
        // bytes as if they were the object's payload.
        let managedCType = codeGen.cTypeName(resultType)
        codeGen.addIndent()
        codeGen.appendToBuffer("\(expression) = *(\(managedCType)*)\(valueEmission.expression).ptr;\n")
        codeGen.addIndent()
        codeGen.appendToBuffer("__koral_retain_value(\(expression).ptr);\n")
      } else {
        // Plain type: the binding must OWN a real copy (`_copy` retains the
        // inner RC). The old shape was a raw struct copy plus a net-zero
        // retain/release pair on the box -- ownership hung in the air, and
        // every downstream move-chain end drop or consuming by-value self
        // became an unbalanced release (heap corruption in downcast loops;
        // 2026-12-04, koralc codegen_mir.koral same fix).
        let concreteCType = codeGen.cTypeName(resultType)
        codeGen.addIndent()
        codeGen.appendCopyAssignment(
          for: resultType,
          source: "*(\(concreteCType)*)\(valueEmission.expression).ptr",
          dest: expression,
          indent: ""
        )
      }
      emitCleanups(valueEmission.cleanups)
      return MIRValueEmission(expression: expression, cleanups: cleanupForTemporaryResult(expression: expression, type: resultType))

    case .initMemory(let ptr, let value):
      let ptrEmission = emitValue(ptr, sourceMode: true)
      let valueEmission = emitValue(value, sourceMode: true)
      let elementType: Type
      switch resolver.type(of: ptr) ?? .void {
      case .pointer(let element), .mutablePointer(let element):
        elementType = element
      default:
        fatalError("init_memory expects pointer operand")
      }
      // init_memory's value operand comes from emitValue(sourceMode:) -- the
      // raw place expression with no ownership materialization -- so the store
      // must follow ownership exactly:
      //   move -- consumeMovedSource really takes ownership (.operand(.local),
      //     .placeRead(_, .move), .ref(_, .heapOwnedMove)), or the emission is
      //     an owned temporary (its cleanup names the expression itself, and
      //     residualCleanups skips it = ownership rides with the temporary);
      //   copy -- everything else (.borrow/.copy/.take place reads, casts,
      //     ...): the source still holds its own reference and drops it at
      //     scope end, so the store must retain.
      // The old unconditional copy plus consumeMovedSource leaked one handle
      // per call on consumed sources (every Dict/List insert); keying only on
      // the place family instead moves sources that keep ownership -- double
      // release.
      // A self-named cleanup (the emission names its own temporary) is never
      // dropped in either direction: on a move the ownership rides into the
      // slot, on a copy it is only an alias carrier.
      let isOwnedTemp = valueEmission.cleanups.contains { $0.name == valueEmission.expression }
      let transferred = sourceIsConsumed(value) || isOwnedTemp
      let dest = "*(\(codeGen.cTypeName(elementType))*)\(ptrEmission.expression)"
      if transferred {
        codeGen.emitCopyOrMove(type: elementType, source: valueEmission.expression, dest: dest, isLvalue: false)
      } else {
        codeGen.appendCopyAssignment(for: elementType, source: valueEmission.expression, dest: dest, indent: codeGen.indent)
      }
      consumeMovedSource(value)
      emitCleanups(ptrEmission.cleanups)
      emitCleanups(residualCleanups(for: valueEmission, consumedExpression: true))
      return MIRValueEmission(expression: "", cleanups: [])

    case .deinitMemory(let ptr):
      let ptrEmission = emitValue(ptr, sourceMode: true)
      let elementType: Type
      switch resolver.type(of: ptr) ?? .void {
      case .pointer(let element), .mutablePointer(let element):
        elementType = element
      default:
        fatalError("deinit_memory expects pointer operand")
      }
      let path = "*(\(codeGen.cTypeName(elementType))*)\(ptrEmission.expression)"
      codeGen.appendDropStatement(for: elementType, value: path, indent: codeGen.indent)
      emitCleanups(ptrEmission.cleanups)
      return MIRValueEmission(expression: "", cleanups: [])

    case .takeMemory(let ptr, let resultType):
      let ptrEmission = emitValue(ptr, sourceMode: true)
      let expression = codeGen.nextTempWithInit(cType: codeGen.cTypeName(resultType), initExpr: "*(\(codeGen.cTypeName(resultType))*)\(ptrEmission.expression)")
      emitCleanups(ptrEmission.cleanups)
      return MIRValueEmission(expression: expression, cleanups: cleanupForTemporaryResult(expression: expression, type: resultType))

    case .nullPtr(let resultType):
      let expression = codeGen.nextTempWithInit(cType: codeGen.cTypeName(resultType), initExpr: "NULL")
      return MIRValueEmission(expression: expression, cleanups: [])

    case .fixedArrayLiteral(let resultType, let elements):
      let cType = codeGen.cTypeName(resultType)
      if elements.isEmpty {
        // The `{0}` idiom zeroes the whole wrapper.
        let expression = codeGen.nextTempWithInit(cType: cType, initExpr: "(\(cType)){0}")
        return MIRValueEmission(expression: expression, cleanups: [])
      }
      var parts: [String] = []
      var literalCleanups: [MIRValueCleanup] = []
      for element in elements {
        let emission = emitValue(element, sourceMode: true)
        parts.append(emission.expression)
        literalCleanups.append(contentsOf: emission.cleanups)
      }
      let expression = codeGen.nextTempWithInit(
        cType: cType,
        initExpr: "(\(cType)){ .data = { \(parts.joined(separator: ", ")) } }"
      )
      emitCleanups(literalCleanups)
      return MIRValueEmission(expression: expression, cleanups: [])

    case .spawnParallel(let outHandle, let outTid, let closure, let stackSize):
      let outHandleEmission = emitValue(outHandle, sourceMode: true)
      let outTidEmission = emitValue(outTid, sourceMode: true)
      let closureEmission = emitValue(closure, sourceMode: true)
      let stackSizeEmission = emitValue(stackSize, sourceMode: true)
      let expression = codeGen.nextTempWithInit(
        cType: "int32_t",
        initExpr: "__koral_spawn_parallel(\(outHandleEmission.expression), \(outTidEmission.expression), \(closureEmission.expression), \(stackSizeEmission.expression))"
      )
      emitCleanups(outHandleEmission.cleanups + outTidEmission.cleanups + closureEmission.cleanups + stackSizeEmission.cleanups)
      return MIRValueEmission(expression: expression, cleanups: [])
    case .spawnConcurrent(let outHandle, let outTid, let closure, let stackSize):
      let outHandleEmission = emitValue(outHandle, sourceMode: true)
      let outTidEmission = emitValue(outTid, sourceMode: true)
      let closureEmission = emitValue(closure, sourceMode: true)
      let stackSizeEmission = emitValue(stackSize, sourceMode: true)
      let expression = codeGen.nextTempWithInit(
        cType: "int32_t",
        initExpr: "__koral_spawn_concurrent(\(outHandleEmission.expression), \(outTidEmission.expression), \(closureEmission.expression), \(stackSizeEmission.expression))"
      )
      emitCleanups(outHandleEmission.cleanups + outTidEmission.cleanups + closureEmission.cleanups + stackSizeEmission.cleanups)
      return MIRValueEmission(expression: expression, cleanups: [])
    }
  }

  private func emitMemoryTransfer(
    functionName: String,
    dest: MIRValue,
    source: MIRValue,
    count: MIRValue
  ) -> MIRValueEmission {
    let destEmission = emitValue(dest, sourceMode: true)
    let sourceEmission = emitValue(source, sourceMode: true)
    let countEmission = emitValue(count, sourceMode: true)
    let elementType: Type
    switch resolver.type(of: dest) ?? .void {
    case .pointer(let element), .mutablePointer(let element):
      elementType = element
    default:
      fatalError("memory transfer expects pointer destination")
    }
    codeGen.addIndent()
    codeGen.appendToBuffer(
      "\(functionName)(\(destEmission.expression), \(sourceEmission.expression), \(countEmission.expression) * sizeof(\(codeGen.cTypeName(elementType))));\n"
    )
    emitCleanups(destEmission.cleanups + sourceEmission.cleanups + countEmission.cleanups)
    return MIRValueEmission(expression: "", cleanups: [])
  }

  private func emitDirectCall(functionName: String, arguments: [String], returnType: Type) -> String {
    if returnType == .void || returnType == .never {
      codeGen.addIndent()
      codeGen.appendToBuffer("\(functionName)(\(arguments.joined(separator: ", ")));\n")
      return ""
    }
    return codeGen.nextTempWithInit(
      cType: codeGen.cTypeName(returnType),
      initExpr: "\(functionName)(\(arguments.joined(separator: ", ")) )".replacingOccurrences(of: " )", with: ")")
    )
  }

  private func emitClosureCall(
    closureExpr: String,
    parameters: [Parameter],
    returnType: Type,
    arguments: [String]
  ) -> String {
    let returnCType = codeGen.cTypeName(returnType)
    let nonVoidParameters = parameters.filter { $0.type != .void && $0.type != .never }
    let noCaptureParams = nonVoidParameters.map { codeGen.cTypeName($0.type) }.joined(separator: ", ")
    let noCaptureSignature = noCaptureParams.isEmpty ? "void" : noCaptureParams
    let withCaptureSignature = (["void*"] + nonVoidParameters.map { codeGen.cTypeName($0.type) }).joined(separator: ", ")
    let args = arguments.joined(separator: ", ")
    let argsWithEnv = args.isEmpty ? "\(closureExpr).env" : "\(closureExpr).env, \(args)"

    if returnType == .void || returnType == .never {
      codeGen.addIndent()
      codeGen.appendToBuffer("if (\(closureExpr).env == NULL) {\n")
      codeGen.withIndent {
        codeGen.addIndent()
        codeGen.appendToBuffer("((\(returnCType) (*)(\(noCaptureSignature)))(\(closureExpr).fn))(\(args));\n")
      }
      codeGen.addIndent()
      codeGen.appendToBuffer("} else {\n")
      codeGen.withIndent {
        codeGen.addIndent()
        codeGen.appendToBuffer("((\(returnCType) (*)(\(withCaptureSignature)))(\(closureExpr).fn))(\(argsWithEnv));\n")
      }
      codeGen.addIndent()
      codeGen.appendToBuffer("}\n")
      return ""
    }

    let result = codeGen.nextTempWithDecl(cType: returnCType)
    codeGen.addIndent()
    codeGen.appendToBuffer("if (\(closureExpr).env == NULL) {\n")
    codeGen.withIndent {
      codeGen.addIndent()
      codeGen.appendToBuffer("\(result) = ((\(returnCType) (*)(\(noCaptureSignature)))(\(closureExpr).fn))(\(args));\n")
    }
    codeGen.addIndent()
    codeGen.appendToBuffer("} else {\n")
    codeGen.withIndent {
      codeGen.addIndent()
      codeGen.appendToBuffer("\(result) = ((\(returnCType) (*)(\(withCaptureSignature)))(\(closureExpr).fn))(\(argsWithEnv));\n")
    }
    codeGen.addIndent()
    codeGen.appendToBuffer("}\n")
    return result
  }

  private func emitPlaceAccess(_ place: MIRPlace) -> MIRPlaceAccess {
    switch place {
    case .local(let local):
      let name = localName(for: local)
      return MIRPlaceAccess(path: name, cleanups: [])
    case .global(let defId):
      let name = codeGen.cIdentifierByDefId[codeGen.defIdKey(defId)]
        ?? codeGen.context.getCIdentifier(defId)
        ?? sanitizeCIdentifier(codeGen.context.getName(defId) ?? "global_\(defId.id)")
      if codeGen.isForeignGlobalVar(defId) {
        // A foreign global is a bare extern (no initializer of ours to run).
        return MIRPlaceAccess(path: name, cleanups: [])
      }
      // Koral globals go through their accessor so the initializer is
      // guaranteed to have run before the storage is touched.
      return MIRPlaceAccess(path: "(*__koral_gptr_\(name)())", cleanups: [])
    case .field(let base, let field):
      let baseAccess = emitPlaceAccess(base)
      let baseType = resolver.type(of: base) ?? .void
      let memberName = sanitizeCIdentifier(codeGen.context.getName(field.defId) ?? "field")
      switch baseType {
      case _ where codeGen.usesManagedNominalRepresentation(baseType):
        let payloadType = codeGen.managedPayloadTypeName(for: baseType)
        let path = "((struct \(payloadType)*)\(baseAccess.path).ptr)->\(memberName)"
        return MIRPlaceAccess(path: path, cleanups: baseAccess.cleanups)
      case .borrowedReference(let inner), .mutableBorrowedReference(let inner):
        // 瘦借用：base 就是目标值的裸指针。
        let path = "((\(codeGen.cTypeName(inner))*)\(baseAccess.path))->\(memberName)"
        return MIRPlaceAccess(path: path, cleanups: baseAccess.cleanups)
      case .reference(let inner), .mutableReference(let inner):
        let path = "((\(codeGen.cTypeName(inner))*)\(baseAccess.path).ptr)->\(memberName)"
        return MIRPlaceAccess(path: path, cleanups: baseAccess.cleanups)
      case .pointer(let pointee), .mutablePointer(let pointee):
        let path: String
        if codeGen.usesManagedNominalRepresentation(pointee) {
          let payloadType = codeGen.managedPayloadTypeName(for: pointee)
          path = "((struct \(payloadType)*)\(baseAccess.path)->ptr)->\(memberName)"
        } else {
          path = "\(baseAccess.path)->\(memberName)"
        }
        return MIRPlaceAccess(path: path, cleanups: baseAccess.cleanups)
      default:
        let path = "\(baseAccess.path).\(memberName)"
        return MIRPlaceAccess(path: path, cleanups: baseAccess.cleanups)
      }
    case .enumPayload(let base, let caseName, let fieldName, _, _):
      let baseAccess = emitPlaceAccess(base)
      let baseType = resolver.type(of: base) ?? .void
      let path: String
      if codeGen.usesManagedNominalRepresentation(baseType) {
        let payloadType = codeGen.managedPayloadTypeName(for: baseType)
        path = "((struct \(payloadType)*)\(baseAccess.path).ptr)->data.\(sanitizeCIdentifier(caseName)).\(sanitizeCIdentifier(fieldName))"
      } else {
        path = "\(baseAccess.path).data.\(sanitizeCIdentifier(caseName)).\(sanitizeCIdentifier(fieldName))"
      }
      return MIRPlaceAccess(path: path, cleanups: baseAccess.cleanups)
    case .deref(let base, let pointee):
      let baseEmission = emitValue(base, sourceMode: true)
      let baseType = resolver.type(of: base) ?? .void
      switch baseType {
      case .borrowedReference, .mutableBorrowedReference:
        // 瘦借用：base 就是目标值的裸指针，无 control。
        let path = "(*(\(codeGen.cTypeName(pointee))*)\(baseEmission.expression))"
        return MIRPlaceAccess(path: path, cleanups: baseEmission.cleanups)
      case .reference(let inner), .mutableReference(let inner):
        // Check if the inner type is a trait object — if so, treat as flat struct
        if case .traitObject = inner {
          return MIRPlaceAccess(path: baseEmission.expression, cleanups: baseEmission.cleanups)
        }
        let path = "(*(\(codeGen.cTypeName(pointee))*)\(baseEmission.expression).ptr)"
        return MIRPlaceAccess(path: path, cleanups: baseEmission.cleanups)
      case .traitObject:
        // Trait object surface types are represented as a fat-ref value.
        // Deref on this path should treat the value itself as the pointee view.
        return MIRPlaceAccess(path: baseEmission.expression, cleanups: baseEmission.cleanups)
      case .pointer, .mutablePointer:
        let path = "(*(\(codeGen.cTypeName(pointee))*)\(baseEmission.expression))"
        return MIRPlaceAccess(path: path, cleanups: baseEmission.cleanups)
      default:
        fatalError("MIR deref base is not a reference or pointer: \(baseType)")
      }
    case .pointerElement(let base, let element):
      let baseEmission = emitValue(base, sourceMode: true)
      let path = "(*(\(codeGen.cTypeName(element))*)\(baseEmission.expression))"
      return MIRPlaceAccess(path: path, cleanups: baseEmission.cleanups)
    }
  }

  private func emitScalarOrPointerCast(expression: String, sourceType: Type, targetType: Type, span: SourceSpan) -> String {
    if sourceType == targetType {
      return expression
    }
    // Every runtime check below panics with the source place of the
    // conversion -- the same anchor the reference compiler bakes in.
    let locLiteral = codeGen.panicLocLiteral(span)

    func isFloat(_ type: Type) -> Bool {
      switch type {
      case .float32, .float64:
        return true
      default:
        return false
      }
    }

    func isSignedInt(_ type: Type) -> Bool {
      switch type {
      case .int, .int8, .int16, .int32, .int64,
           .wrappingInt, .wrappingInt8, .wrappingInt16, .wrappingInt32, .wrappingInt64:
        return true
      default:
        return false
      }
    }

    func isUnsignedInt(_ type: Type) -> Bool {
      switch type {
      case .uint, .uint8, .uint16, .uint32, .uint64,
           .wrappingUInt, .wrappingUInt8, .wrappingUInt16, .wrappingUInt32, .wrappingUInt64:
        return true
      default:
        return false
      }
    }

    func minMaxMacros(for type: Type) -> (String, String)? {
      switch type {
      case .int8, .wrappingInt8: return ("INT8_MIN", "INT8_MAX")
      case .int16, .wrappingInt16: return ("INT16_MIN", "INT16_MAX")
      case .int32, .wrappingInt32: return ("INT32_MIN", "INT32_MAX")
      case .int64, .wrappingInt64: return ("INT64_MIN", "INT64_MAX")
      case .int, .wrappingInt: return ("INTPTR_MIN", "INTPTR_MAX")
      case .uint8, .wrappingUInt8: return ("0", "UINT8_MAX")
      case .uint16, .wrappingUInt16: return ("0", "UINT16_MAX")
      case .uint32, .wrappingUInt32: return ("0", "UINT32_MAX")
      case .uint64, .wrappingUInt64: return ("0", "UINT64_MAX")
      case .uint, .wrappingUInt: return ("0", "UINTPTR_MAX")
      default: return nil
      }
    }

    let targetCType = codeGen.cTypeName(targetType)

    // The TARGET decides the conversion policy (numeric-families design):
    // a wrapping-family target truncates to the target width's low bits and
    // never panics; a plain-family target is checked whenever the value sets
    // differ (width change or signedness flip). Only a same-width,
    // same-signedness pair is a lossless retype either way.
    if targetType.isWrappingIntegerType {
      if isFloat(sourceType) {
        // Float -> Wrapping is two steps. Domain first: NaN and +-inf have no
        // truncatable integer value and panic regardless of family. Then the
        // truncated-toward-zero value takes the target width's low bits.
        return codeGen.nextTempWithInit(
          cType: targetCType,
          initExpr: "(\(targetCType))__koral_wrapping_bits_from_f64((double)\(expression), (unsigned)(sizeof(\(targetCType)) * 8), \(locLiteral))"
        )
      }
      // Integer -> Wrapping is a pure C cast: narrowing takes the low bits,
      // widening sign/zero-extends. It never panics.
      return codeGen.nextTempWithInit(cType: targetCType, initExpr: "(\(targetCType))\(expression)")
    }

    // Float -> regular int is two steps (numeric-families design §浮点):
    // truncate toward zero first, then range-check the integer value. The
    // half-open double bounds say exactly "trunc(v) fits in [MIN, MAX]" --
    // below 64 bits `> MIN-1 && < MAX+1` is exact; at 64 bits the boundary
    // neighbourhood contains only integers, so `>= -2^63 && < 2^63` (signed)
    // and `> -1.0 && < 2^64` (unsigned) are exact. `(double)INT64_MAX` rounds
    // UP to 2^63, so a `<= (double)MAX` test would wave `2^63` through into
    // undefined behaviour. NaN and +-inf fail both comparisons and take the
    // same panic, so the truncating cast after the guard is always defined.
    func floatTruncRangeCondition(for type: Type, value: String) -> String? {
      switch type {
      case .int8: return "\(value) > -129.0 && \(value) < 128.0"
      case .int16: return "\(value) > -32769.0 && \(value) < 32768.0"
      case .int32: return "\(value) > -2147483649.0 && \(value) < 2147483648.0"
      case .int64, .int: return "\(value) >= -9223372036854775808.0 && \(value) < 9223372036854775808.0"
      case .uint8: return "\(value) > -1.0 && \(value) < 256.0"
      case .uint16: return "\(value) > -1.0 && \(value) < 65536.0"
      case .uint32: return "\(value) > -1.0 && \(value) < 4294967296.0"
      case .uint64, .uint: return "\(value) > -1.0 && \(value) < 18446744073709551616.0"
      default: return nil
      }
    }

    if isFloat(sourceType) && (isSignedInt(targetType) || isUnsignedInt(targetType)), let condition = floatTruncRangeCondition(for: targetType, value: "") {
      let floatValue = codeGen.nextTempWithInit(cType: "double", initExpr: "(double)\(expression)")
      let boundTest = floatTruncRangeCondition(for: targetType, value: floatValue) ?? condition
      codeGen.addIndent()
      codeGen.appendToBuffer("if (!(\(boundTest))) {\n")
      codeGen.withIndent {
        codeGen.addIndent()
        codeGen.appendToBuffer("__koral_panic_numeric_conversion_overflow(\(locLiteral));\n")
      }
      codeGen.addIndent()
      codeGen.appendToBuffer("}\n")
      return codeGen.nextTempWithInit(cType: targetCType, initExpr: "(\(targetCType))\(floatValue)")
    }

    // A numeric conversion is checked whenever the two types do not hold the
    // same values (numeric-families design §转换语义): a width change OR a
    // signedness flip. Only a same-width, same-signedness pair -- identical
    // value sets -- is a free retype.
    //
    // Two guards, each covering what the other is blind to: the round trip
    // catches what the target cannot hold when the WIDTHS differ (left to the
    // C compiler via `sizeof`, so it disappears for equal-width pairs and the
    // rule holds on every target regardless of how wide `Int` is there); the
    // signedness guard catches sign flips INCLUDING same-width ones -- the
    // round trip alone is blind across signedness (`(int)(unsigned)(-1) == -1`
    // comes back unchanged), so that guard sits OUTSIDE the `sizeof` block. A
    // same-width signed <-> unsigned conversion is a value conversion and is
    // checked like any other, never a bit reinterpretation.
    // One shared C type makes both guards unnecessary; skip the emission and
    // let the pure-cast tail below return the same value.
    if (isSignedInt(sourceType) || isUnsignedInt(sourceType)) && (isSignedInt(targetType) || isUnsignedInt(targetType)) && codeGen.cTypeName(sourceType) != codeGen.cTypeName(targetType) {
      let sourceCType = codeGen.cTypeName(sourceType)
      let sourceValue = codeGen.nextTempWithInit(cType: sourceCType, initExpr: expression)
      let converted = codeGen.nextTempWithInit(cType: targetCType, initExpr: "(\(targetCType))\(sourceValue)")
      if isSignedInt(sourceType) && isUnsignedInt(targetType) {
        codeGen.addIndent()
        codeGen.appendToBuffer("if (\(sourceValue) < 0) {\n")
        codeGen.withIndent {
          codeGen.addIndent()
          codeGen.appendToBuffer("__koral_panic_numeric_conversion_overflow(\(locLiteral));\n")
        }
        codeGen.addIndent()
        codeGen.appendToBuffer("}\n")
      }
      if isUnsignedInt(sourceType) && isSignedInt(targetType), let (_, maxMacro) = minMaxMacros(for: targetType) {
        codeGen.addIndent()
        codeGen.appendToBuffer("if ((unsigned long long)\(sourceValue) > (unsigned long long)\(maxMacro)) {\n")
        codeGen.withIndent {
          codeGen.addIndent()
          codeGen.appendToBuffer("__koral_panic_numeric_conversion_overflow(\(locLiteral));\n")
        }
        codeGen.addIndent()
        codeGen.appendToBuffer("}\n")
      }
      codeGen.addIndent()
      codeGen.appendToBuffer("if (sizeof(\(sourceCType)) != sizeof(\(targetCType))) {\n")
      codeGen.withIndent {
        codeGen.addIndent()
        codeGen.appendToBuffer("if (((\(sourceCType))\(converted)) != (\(sourceCType))\(sourceValue)) {\n")
        codeGen.withIndent {
          codeGen.addIndent()
          codeGen.appendToBuffer("__koral_panic_numeric_conversion_overflow(\(locLiteral));\n")
        }
        codeGen.addIndent()
        codeGen.appendToBuffer("}\n")
      }
      codeGen.addIndent()
      codeGen.appendToBuffer("}\n")
      return converted
    }

    let targetIsPointer: Bool = {
      switch targetType {
      case .pointer, .mutablePointer:
        return true
      default:
        return false
      }
    }()

    let sourceIsPointer: Bool = {
      switch sourceType {
      case .pointer, .mutablePointer:
        return true
      default:
        return false
      }
    }()

    if targetIsPointer {
      switch sourceType {
      case .uint:
        return codeGen.nextTempWithInit(cType: targetCType, initExpr: "(\(targetCType))(uintptr_t)\(expression)")
      case .int:
        return codeGen.nextTempWithInit(cType: targetCType, initExpr: "(\(targetCType))(intptr_t)\(expression)")
      default:
        return codeGen.nextTempWithInit(cType: targetCType, initExpr: "(\(targetCType))\(expression)")
      }
    }

    if sourceIsPointer {
      return codeGen.nextTempWithInit(cType: targetCType, initExpr: "(\(targetCType))\(expression)")
    }

    return codeGen.nextTempWithInit(cType: targetCType, initExpr: "(\(targetCType))\(expression)")
  }

  private func emitOperandExpression(_ operand: MIROperand) -> String {
    switch operand {
    case .local(let local):
      if resolver.type(of: operand) == .void || resolver.type(of: operand) == .never {
        return "0"
      }
      return localName(for: local)
    case .function(let symbol):
      return codeGen.callableName(for: symbol)
    case .constant(let constant):
      switch constant {
      case .integer(let value, _):
        return integerConstantLiteral(value)
      case .float(let value, let type):
        return floatConstantLiteral(value, type: type)
      case .boolean(let value):
        return value ? "1" : "0"
      case .void:
        return "0"
      case .string:
        fatalError("String constants must be materialized before direct operand emission")
      }
    }
  }

  private func emitGoto(_ block: MIRBlockID) {
    codeGen.addIndent()
    codeGen.appendToBuffer("goto \(label(for: block));\n")
  }

  private func label(for block: MIRBlockID) -> String {
    blockLabelByID[block] ?? "__mir_bb_\(block.rawValue)"
  }

  private func localName(for local: MIRLocalID) -> String {
    localNameByID[local] ?? "__mir_local_\(local.rawValue)"
  }

  private func emitCleanups(_ cleanups: [MIRValueCleanup]) {
    for cleanup in cleanups.reversed() {
      codeGen.appendDropStatement(for: cleanup.type, value: cleanup.name, indent: codeGen.indent)
    }
  }

  private func residualCleanups(for emission: MIRValueEmission, consumedExpression: Bool) -> [MIRValueCleanup] {
    guard consumedExpression else { return emission.cleanups }
    return emission.cleanups.filter { $0.name != emission.expression }
  }

  private func cleanupForTemporaryResult(expression: String, type: Type) -> [MIRValueCleanup] {
    guard !expression.isEmpty, codeGen.needsDrop(type) else { return [] }
    return [MIRValueCleanup(name: expression, type: type)]
  }

  private func shouldDropDiscardedValue(value: MIRValue, type: Type) -> Bool {
    guard codeGen.needsDrop(type) else { return false }
    switch value {
    case .placeRead(_, .borrow):
      return false
    default:
      return true
    }
  }

  private func shouldCopyBorrowedAggregateField(_ value: MIRValue) -> Bool {
    switch value {
    case .placeRead(_, .borrow):
      return true
    default:
      return false
    }
  }

  private func localTargetID(for place: MIRPlace) -> MIRLocalID? {
    if case .local(let local) = place {
      return local
    }
    return nil
  }

  private func rootLocal(of place: MIRPlace) -> MIRLocalID? {
    switch place {
    case .local(let local):
      return local
    case .field(let base, _),
         .enumPayload(let base, _, _, _, _):
      return rootLocal(of: base)
    case .global,
         .deref,
         .pointerElement:
      return nil
    }
  }

  private func setInitFlag(_ local: MIRLocalID?, to value: Bool) {
    guard let local, let flag = initFlagByLocalID[local] else { return }
    codeGen.addIndent()
    codeGen.appendToBuffer("\(flag) = \(value ? "1" : "0");\n")
  }

  private func consumeMovedPlace(_ place: MIRPlace) {
    if let local = rootLocal(of: place) {
      setInitFlag(local, to: false)
      consumedLocalIDs.insert(local)
    }
  }

  private func consumeMovedSource(_ value: MIRValue) {
    switch value {
    case .operand(.local(let local)):
      setInitFlag(local, to: false)
    case .placeRead(let place, let ownership):
      if ownership == .move {
        consumeMovedPlace(place)
      }
    case .cast(let operand, let targetType, _):
      let sourceType = resolver.type(of: operand) ?? targetType
      guard isOwnershipPreservingCast(sourceType: sourceType, targetType: targetType) else {
        break
      }
      if case .local(let local) = operand {
        setInitFlag(local, to: false)
      }
    case .ref(let place, _, let allocation):
      if allocation == .heapOwnedMove {
        consumeMovedPlace(place)
      }
    default:
      break
    }
  }

  /// Whether init_memory's store must transfer or keep ownership, isomorphic
  /// with consumeMovedSource: shapes consume really takes over -> transfer
  /// (move store, no retain); everything else keeps the source's own
  /// reference -> keep (copy store, retain).
  /// A .move place read only counts as transferred when its root is
  /// consumable (a local whose init flag consume can clear to suppress the
  /// source's drop); a move read with an unconsumable root (pointer-element /
  /// global / deref places) is a mere alias -- the source keeps its reference
  /// and drops it later, so the store must retain or the source's drop frees
  /// the reference the store is holding (double release).
  private func sourceIsConsumed(_ value: MIRValue) -> Bool {
    switch value {
    case .operand(.local(let local)):
      return initFlagByLocalID[local] != nil
    case .placeRead(let place, let ownership):
      return ownership == .move && placeIsConsumable(place)
    case .cast(let operand, let targetType, _):
      let sourceType = resolver.type(of: operand) ?? targetType
      guard isOwnershipPreservingCast(sourceType: sourceType, targetType: targetType) else {
        return false
      }
      return sourceIsConsumed(.operand(operand))
    case .ref(let place, _, let allocation):
      return allocation == .heapOwnedMove && placeIsConsumable(place)
    default:
      return false
    }
  }


  private func isTraitObjectType(_ type: Type) -> Bool {
    if case .traitObject = type {
      return true
    }
    return false
  }

  private func switchCaseExpression(_ constant: MIRConstant) -> String {
    switch constant {
    case .integer(let value, _):
      return integerConstantLiteral(value)
    case .boolean(let value):
      return value ? "1" : "0"
    case .float, .string, .void:
      fatalError("Unsupported MIR switch constant in codegen: \(constant)")
    }
  }
}

extension CodeGen {
  fileprivate func renderMIRFunctionBody(
    _ mirFunction: MIRFunction,
    localNameOverridesByDefId: [UInt64: String] = [:]
  ) -> MIRFunctionRenderResult {
    let savedBuffer = buffer
    let savedIndent = indent
    buffer = ""
    indent = "  "

    let plan = MIRFunctionEmitPlan.build(
      codeGen: self,
      function: mirFunction,
      localNameOverridesByDefId: localNameOverridesByDefId
    )
    let emitter = MIRFunctionCodeEmitter(codeGen: self, function: mirFunction, plan: plan)
    emitter.emitBody()
    let result = MIRFunctionRenderResult(
      definitions: emitter.generatedDefinitions,
      body: buffer,
      allocates: emitter.sawAllocMemory
    )

    buffer = savedBuffer
    indent = savedIndent
    return result
  }

  func emitMIRFunctionBody(_ mirFunction: MIRFunction, localNameOverridesByDefId: [UInt64: String] = [:]) {
    let rendered = renderMIRFunctionBody(mirFunction, localNameOverridesByDefId: localNameOverridesByDefId)
    if !rendered.definitions.isEmpty {
      buffer += rendered.definitions
    }
    buffer += rendered.body
  }

  func generateMIRGlobalFunction(
    _ identifier: Symbol,
    _ params: [Symbol],
    _ mirFunction: MIRFunction
  ) -> String {
    let cName = cIdentifier(for: identifier)
    let returnType = getFunctionReturnType(identifier.type)
    let paramList = makeCParameterList(params)

    let savedBuffer = buffer
    buffer = ""
    let rendered = renderMIRFunctionBody(mirFunction)
    let noinline = rendered.allocates ? "KORAL_NOINLINE " : ""
    // 定义与声明同缀（声明侧 generateFunctionDeclaration 按 .never 发
    // `_Noreturn`）：属性失配会让 clang 丢掉 noreturn，调用点退化成全量
    // clobber 的 MemoryDef，打断热循环里句柄/len 的 store→load 转发链。
    var noreturn = ""
    if case .function(_, let ret, _) = identifier.type, ret == .never {
      noreturn = "_Noreturn "
    }
    let functionCode = [
      rendered.definitions,
      "\(noreturn)\(noinline)\(returnType) \(cName)(\(paramList)) {\n",
      rendered.body,
      "}\n"
    ].joined()
    buffer = savedBuffer

    return functionCode
  }
}

/// An integer constant's spelling is the source literal. C reads a decimal
/// literal too large for `long long` as implicitly unsigned and warns; values
/// at or above 2^63 carry an explicit `ULL` suffix instead. Non-decimal
/// spellings size themselves in C and stay as written.
func integerConstantLiteral(_ value: String) -> String {
  if value.hasPrefix("-") { return value }
  let lower = value.lowercased()
  if lower.hasPrefix("0x") || lower.hasPrefix("0b") || lower.hasPrefix("0o") { return value }
  let overSigned =
    value.count > 19 || (value.count == 19 && value >= "9223372036854775808")
  return overSigned ? value + "ULL" : value
}
