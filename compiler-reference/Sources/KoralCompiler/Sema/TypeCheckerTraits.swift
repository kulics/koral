import Foundation

// MARK: - Trait Handling Extension
// This extension contains methods for trait validation, lookup, and trait method signatures.

extension TypeChecker {

  func qualifiedTraitKey(_ name: String, modulePath: [String]) -> String {
    guard !modulePath.isEmpty else { return name }
    return modulePath.joined(separator: ".") + "." + name
  }

  /// The trait `name` denotes in `modulePath`: its own declaration, or one it
  /// imported under that spelling. Both land on the same key.
  ///
  /// The unqualified index (`traits[name]`) is NOT consulted here. It is
  /// last-wins across modules, so it cannot answer "which `Tag`?" -- and
  /// answering from it is what let a bound written against one module's trait
  /// be satisfied by another's. That index exists only to name the declaring
  /// module in the "Import it explicitly" diagnostic.
  func traitInfo(_ name: String, modulePath: [String]) -> TraitDeclInfo? {
    return qualifiedTraits[qualifiedTraitKey(name, modulePath: modulePath)]
  }

  func visibleTraitInfo(_ name: String) -> TraitDeclInfo? {
    return traitInfo(name, modulePath: currentModulePath)
  }

  func validateTraitInheritanceGraph(_ traitName: String) throws {
    var visited: Set<String> = []
    var stack: [String] = []
    try validateTraitInheritanceGraph(traitName, visited: &visited, stack: &stack)
  }

  private func validateTraitInheritanceGraph(
    _ traitName: String,
    visited: inout Set<String>,
    stack: inout [String]
  ) throws {
    if let cycleStart = stack.firstIndex(of: traitName) {
      let cycle = Array(stack[cycleStart...] + [traitName]).joined(separator: " -> ")
      throw SemanticError(.generic("Cyclic trait inheritance: \(cycle)"), span: currentSpan)
    }
    guard visited.insert(traitName).inserted else {
      return
    }
    guard let traitInfo = visibleTraitInfo(traitName) else {
      return
    }

    stack.append(traitName)
    defer { _ = stack.popLast() }

    for parent in traitInfo.superTraits {
      try validateTraitInheritanceGraph(parent.baseName, visited: &visited, stack: &stack)
    }
  }

  // Wrapper for shared utility function from SemaUtils.swift
  private func resolveTraitName(from node: TypeNode) throws -> String {
    return try SemaUtils.resolveTraitName(from: node)
  }

  func validateTraitName(_ name: String, span blameSpan: SourceSpan? = nil) throws {
    guard let traitInfo = visibleTraitInfo(name) else {
      // Callers that hold a span for where the name is being used pass it (the
      // trait-parent path passes the trait declaration's head, where koralc
      // blames it). Callers with no span fall back to the line-first-column
      // shape the other sites still use.
      let span = blameSpan ?? SourceSpan(location: SourceLocation(line: currentLine, column: 1))
      throw SemanticError(.generic("Undefined trait: \(name)"), span: span)
    }

    let traitModulePath = traitInfo.modulePath
    if traitModulePath.isEmpty || traitModulePath == currentModulePath {
      return
    }

    do {
      try visibilityChecker.checkSymbolVisibility(
        symbolModulePath: traitModulePath,
        symbolName: name,
        currentModulePath: currentModulePath,
        currentSourceFile: currentSourceFile,
        importGraph: importGraph
      )
    } catch let error as VisibilityError {
      throw SemanticError(.generic(error.description), span: currentSpan)
    }
  }

  /// The flattened methods of the trait DECLARATION at `defId`.
  ///
  /// For callers that hold the identity -- a trait-object type carries it.
  /// Spelling the declaration out and resolving the name again is a
  /// DefId -> name -> DefId round-trip, and the name lands in whichever module
  /// is checking rather than the one that wrote the expectation.
  func flattenedTraitMethods(forDefId defId: DefId) throws -> [String: TraitMethodSignature] {
    guard let decl = traitDeclsByDefId[defId] else {
      let span = SourceSpan(location: SourceLocation(line: currentLine, column: 1))
      throw SemanticError(.generic("Undefined trait: \(defId)"), span: span)
    }
    let cacheKey = "d\(defId.id)"
    if let cached = flattenedTraitMethodsCache[cacheKey] {
      return cached
    }
    var visited: Set<UInt64> = []
    let result = try flattenedTraitMethodsHelper(decl, name: decl.name, visited: &visited)
    flattenedTraitMethodsCache[cacheKey] = result
    return result
  }

  func flattenedTraitMethods(_ traitName: String) throws -> [String: TraitMethodSignature] {
    guard let decl = visibleTraitInfo(traitName) else {
      let span = SourceSpan(location: SourceLocation(line: currentLine, column: 1))
      throw SemanticError(.generic("Undefined trait: \(traitName)"), span: span)
    }
    let cacheKey = qualifiedTraitKey(traitName, modulePath: currentModulePath)
    if let cached = flattenedTraitMethodsCache[cacheKey] {
      return cached
    }
    var visited: Set<UInt64> = []
    let result = try flattenedTraitMethodsHelper(decl, name: traitName, visited: &visited)
    flattenedTraitMethodsCache[cacheKey] = result
    return result
  }

  func traitMethodDefId(traitDefId: DefId, methodName: String) -> DefId? {
    guard let decl = traitDeclsByDefId[traitDefId] else {
      return nil
    }
    var visited: Set<UInt64> = []
    return traitMethodDefId(in: decl, methodName: methodName, visited: &visited)
  }

  private func traitMethodDefId(
    in decl: TraitDeclInfo,
    methodName: String,
    visited: inout Set<UInt64>
  ) -> DefId? {
    if visited.contains(decl.defId.id) {
      return nil
    }
    visited.insert(decl.defId.id)

    if decl.methods.contains(where: { $0.name == methodName }),
       let defId = methodDefIdsByOwner[decl.name]?[methodName] {
      return defId
    }

    for parent in decl.superTraits {
      guard let parentDecl = traitInfo(parent.baseName, modulePath: decl.modulePath) else {
        continue
      }
      if let defId = traitMethodDefId(in: parentDecl, methodName: methodName, visited: &visited) {
        return defId
      }
    }
    return nil
  }

  /// Walks the trait DECLARATION and its parents by identity. Looking the name
  /// up again under the trait's own module path is wrong the moment the name is
  /// an import alias -- `AlphaTag` is bound in the importing module's key
  /// space, not in the module that declares the trait it names.
  private func flattenedTraitMethodsHelper(
    _ decl: TraitDeclInfo,
    name: String,
    visited: inout Set<UInt64>
  ) throws -> [String: TraitMethodSignature] {
    if visited.contains(decl.defId.id) {
      return [:]
    }
    visited.insert(decl.defId.id)

    var methods: [String: TraitMethodSignature] = [:]
    for parent in decl.superTraits {
      guard let parentDecl = traitInfo(parent.baseName, modulePath: decl.modulePath) else {
        let span = SourceSpan(location: SourceLocation(line: currentLine, column: 1))
        throw SemanticError(.generic("Undefined trait: \(parent.baseName)"), span: span)
      }
      let parentMethods = try flattenedTraitMethodsHelper(parentDecl, name: parent.baseName, visited: &visited)
      for (name, sig) in parentMethods {
        methods[name] = sig
      }
    }
    for method in decl.methods {
      methods[method.name] = method
    }
    return methods
  }

  /// Builds a canonical trait reference. The spelling is resolved to the trait
  /// declaration's identity here, once; every later comparison uses the
  /// identity, not the spelling. An unresolvable spelling yields `.invalid`,
  /// which the caller is expected to reject through `validateCanonicalTraitRef`.
  func canonicalTraitRef(
    traitName: String,
    traitDefId: DefId = .invalid,
    traitTypeArgs: [Type] = []
  ) -> CanonicalTraitRef {
    let resolved = traitDefId.isValid ? traitDefId : (visibleTraitInfo(traitName)?.defId ?? .invalid)
    return CanonicalTraitRef(traitName: traitName, traitDefId: resolved, traitTypeArgs: traitTypeArgs)
  }

  func resolveCanonicalTraitRef(from constraint: TraitConstraint) throws -> CanonicalTraitRef {
    try resolveCanonicalTraitRef(from: constraint, substitution: [:])
  }

  func resolveCanonicalTraitRef(
    from constraint: TraitConstraint,
    substitution: [String: Type]
  ) throws -> CanonicalTraitRef {
    switch constraint {
    case .trait(let defId, let name, let args):
      let resolvedArgs = try args.map { try resolveTypeNodeWithSubstitution($0, substitution: substitution) }
      return canonicalTraitRef(traitName: name, traitDefId: defId, traitTypeArgs: resolvedArgs)
    case .mutable:
      // `mutable` is a shape requirement, not a trait, so it has no canonical
      // trait reference. Callers look up bounds with `try?` and skip this.
      throw SemanticError.invalidOperation(
        op: "invalid trait bound",
        type1: "mutable",
        type2: ""
      )
    case .foreign:
      // `foreign` is a shape requirement too, with no trait declaration.
      throw SemanticError.invalidOperation(
        op: "invalid trait bound",
        type1: "foreign",
        type2: ""
      )
    case .sendable:
      // `sendable` is a shape requirement too, with no trait declaration.
      throw SemanticError.invalidOperation(
        op: "invalid trait bound",
        type1: "sendable",
        type2: ""
      )
    }
  }

  func traitTypeSubstitution(for traitRef: CanonicalTraitRef, selfType: Type) -> [String: Type] {
    var substitution: [String: Type] = ["Self": selfType]
    guard let traitInfo = visibleTraitInfo(traitRef.traitName) else {
      return substitution
    }
    for (index, parameter) in traitInfo.typeParameters.enumerated() where index < traitRef.traitTypeArgs.count {
      substitution[parameter.name] = traitRef.traitTypeArgs[index]
    }
    return substitution
  }

  func directParentTraitRefs(for traitRef: CanonicalTraitRef, selfType: Type) throws -> [CanonicalTraitRef] {
    guard let traitInfo = visibleTraitInfo(traitRef.traitName) else {
      return []
    }

    let substitution = traitTypeSubstitution(for: traitRef, selfType: selfType)
    return try traitInfo.superTraits.map {
      try resolveCanonicalTraitRef(from: $0, substitution: substitution)
    }
  }

  func canUpcastTraitObject(from source: Type, to target: Type) throws -> Bool {
    guard case .traitObject(let sourceDefId, let sourceArgs, _) = peelReferenceWrappers(source),
          case .traitObject(let targetDefId, let targetArgs, _) = peelReferenceWrappers(target)
    else {
      return false
    }
    var pending = [CanonicalTraitRef(
      traitName: Type.spelling(sourceDefId),
      traitDefId: sourceDefId,
      traitTypeArgs: sourceArgs
    )]
    var seen: Set<String> = []
    while let current = pending.popLast() {
      guard seen.insert(current.cacheKey).inserted else { continue }
      if current.traitDefId == targetDefId && current.traitTypeArgs == targetArgs {
        return true
      }
      pending.append(contentsOf: try directParentTraitRefs(
        for: current, selfType: source))
    }
    return false
  }

  func requirementSlots(for traitRef: CanonicalTraitRef, selfType: Type) throws -> [RequirementSlot] {
    var slots: [RequirementSlot] = []
    var seenMethods: Set<String> = []
    var visitedTraitRefs: Set<String> = []

    func collect(_ current: CanonicalTraitRef) throws {
      guard visitedTraitRefs.insert(current.cacheKey).inserted else {
        return
      }
      let parents = try directParentTraitRefs(for: current, selfType: selfType)
      for parent in parents {
        try collect(parent)
      }

      guard let traitInfo = visibleTraitInfo(current.traitName) else {
        return
      }
      let substitution = traitTypeSubstitution(for: current, selfType: selfType)

      for method in traitInfo.methods where seenMethods.insert(method.name).inserted {
        let slot = try withNewScope {
          for methodTypeParam in method.typeParameters {
            let genericType: Type = .genericParameter(name: methodTypeParam.name)
            currentScope.defineGenericParameter(methodTypeParam.name, type: genericType)
            try currentScope.defineType(methodTypeParam.name, type: genericType)
          }

          let parameters = try method.parameters.map { parameter in
            RequirementSlotParameter(
              name: parameter.name,
              mutable: parameter.mutable,
              type: try resolveTypeNodeWithSubstitution(parameter.type, substitution: substitution),
              named: parameter.named
            )
          }
          let returnType = try resolveTypeNodeWithSubstitution(method.returnType, substitution: substitution)
          return RequirementSlot(
            declaringTraitRef: current,
            traitMethodDefId: traitMethodDefId(traitDefId: current.traitDefId, methodName: method.name) ?? .invalid,
            methodName: method.name,
            parameters: parameters,
            returnType: returnType,
            index: slots.count
          )
        }
        slots.append(
          slot
        )
      }
    }

    try collect(traitRef)
    return slots
  }

  func resolvedTraitBound(
    _ paramName: String,
    traitName: String,
    traitTypeArgs: [Type]? = nil
  ) -> CanonicalTraitRef? {
    guard let bounds = genericTraitBounds[paramName] else {
      return nil
    }

    let genericSelfType: Type = .genericParameter(name: paramName)

    if let traitTypeArgs {
      let expected = canonicalTraitRef(traitName: traitName, traitTypeArgs: traitTypeArgs)
      for bound in bounds {
        guard let actual = try? resolveCanonicalTraitRef(from: bound) else {
          continue
        }
        if let matched = resolvedInheritedTraitRef(
          from: actual,
          selfTypeForInheritance: genericSelfType,
          matching: expected
        ) {
          return matched
        }
      }
      return nil
    }

    for bound in bounds {
      guard let actual = try? resolveCanonicalTraitRef(from: bound) else {
        continue
      }
      if let matched = resolvedInheritedTraitRef(
        from: actual,
        selfTypeForInheritance: genericSelfType,
        matchingTraitName: traitName
      ) {
        return matched
      }
    }
    return nil
  }

  private func resolvedInheritedTraitRef(
    from actual: CanonicalTraitRef,
    selfTypeForInheritance: Type,
    matching expected: CanonicalTraitRef
  ) -> CanonicalTraitRef? {
    var visited: Set<String> = []
    return resolvedInheritedTraitRef(
      from: actual,
      selfTypeForInheritance: selfTypeForInheritance,
      matching: expected,
      visited: &visited
    )
  }

  private func resolvedInheritedTraitRef(
    from actual: CanonicalTraitRef,
    selfTypeForInheritance: Type,
    matching expected: CanonicalTraitRef,
    visited: inout Set<String>
  ) -> CanonicalTraitRef? {
    guard visited.insert(actual.cacheKey).inserted else {
      return nil
    }
    if actual == expected {
      return actual
    }

    // `actual` already carries its declaration; go straight to it rather than
    // re-resolving the spelling (which may be an alias, or a same-named trait
    // from another module).
    guard let traitInfo = traitDeclsByDefId[actual.traitDefId] else {
      return nil
    }

    var substitution: [String: Type] = ["Self": selfTypeForInheritance]
    for (index, typeParam) in traitInfo.typeParameters.enumerated() where index < actual.traitTypeArgs.count {
      substitution[typeParam.name] = actual.traitTypeArgs[index]
    }

    for parent in traitInfo.superTraits {
      guard let parentRef = try? resolveCanonicalTraitRef(from: parent, substitution: substitution) else {
        continue
      }
      if let matched = resolvedInheritedTraitRef(
        from: parentRef,
        selfTypeForInheritance: selfTypeForInheritance,
        matching: expected,
        visited: &visited
      ) {
        return matched
      }
    }

    return nil
  }

  private func resolvedInheritedTraitRef(
    from actual: CanonicalTraitRef,
    selfTypeForInheritance: Type,
    matchingTraitName traitName: String
  ) -> CanonicalTraitRef? {
    var visited: Set<String> = []
    return resolvedInheritedTraitRef(
      from: actual,
      selfTypeForInheritance: selfTypeForInheritance,
      matchingTraitName: traitName,
      visited: &visited
    )
  }

  private func resolvedInheritedTraitRef(
    from actual: CanonicalTraitRef,
    selfTypeForInheritance: Type,
    matchingTraitName traitName: String,
    visited: inout Set<String>
  ) -> CanonicalTraitRef? {
    guard visited.insert(actual.cacheKey).inserted else {
      return nil
    }
    // Identity is the declaration, not the spelling.
    if actual.traitDefId == (visibleTraitInfo(traitName)?.defId ?? .invalid) {
      return actual
    }

    // `actual` already carries its declaration; go straight to it.
    guard let traitInfo = traitDeclsByDefId[actual.traitDefId] else {
      return nil
    }

    var substitution: [String: Type] = ["Self": selfTypeForInheritance]
    for (index, typeParam) in traitInfo.typeParameters.enumerated() where index < actual.traitTypeArgs.count {
      substitution[typeParam.name] = actual.traitTypeArgs[index]
    }

    for parent in traitInfo.superTraits {
      guard let parentRef = try? resolveCanonicalTraitRef(from: parent, substitution: substitution) else {
        continue
      }
      if let matched = resolvedInheritedTraitRef(
        from: parentRef,
        selfTypeForInheritance: selfTypeForInheritance,
        matchingTraitName: traitName,
        visited: &visited
      ) {
        return matched
      }
    }

    return nil
  }

  /// Checks if a type parameter has a trait bound, including inherited traits.
  /// For example, if K has bound HashKey and HashKey extends Equatable,
  /// then hasTraitBound("K", "Equatable") returns true.
  func hasTraitBound(_ paramName: String, _ traitName: String) -> Bool {
    resolvedTraitBound(paramName, traitName: traitName) != nil
  }

  func hasTraitBound(_ paramName: String, traitName: String, traitTypeArgs: [Type]) -> Bool {
    resolvedTraitBound(paramName, traitName: traitName, traitTypeArgs: traitTypeArgs) != nil
  }
  
  /// Checks if a trait inherits from another trait (directly or transitively).
  private func hasTraitInheritance(_ traitName: String, _ targetTrait: String) -> Bool {
    var visited: Set<String> = []
    return hasTraitInheritance(traitName, targetTrait, visited: &visited)
  }

  private func hasTraitInheritance(_ traitName: String, _ targetTrait: String, visited: inout Set<String>) -> Bool {
    guard visited.insert(traitName).inserted else {
      return false
    }
    guard let traitInfo = visibleTraitInfo(traitName) else {
      return false
    }
    // "Is this the trait?" is a question about declarations, not spellings.
    let targetDefId = visibleTraitInfo(targetTrait)?.defId ?? .invalid
    if traitInfo.defId == targetDefId {
      return true
    }

    for superTrait in traitInfo.superTraits {
      if case .trait(let defId, _, _) = resolveBound(superTrait), defId == targetDefId {
        return true
      }
      if hasTraitInheritance(superTrait.baseName, targetTrait, visited: &visited) {
        return true
      }
    }

    return false
  }

  func expectedFunctionTypeForTraitMethod(
    _ method: TraitMethodSignature,
    selfType: Type,
    traitInfo: TraitDeclInfo? = nil,
    traitTypeArgs: [Type] = []
  ) throws -> Type {
    return try withNewScope {
      // Bind both `Self` and inferred self placeholder.
      let normalizedSelfType = selfType
      try currentScope.defineType("Self", type: normalizedSelfType)

      // Bind trait-level type parameters to their actual type arguments
      // For example, for [T]Iterator with constraint [A]Iterator, bind T -> A
      if let traitInfo = traitInfo {
        for (i, typeParam) in traitInfo.typeParameters.enumerated() {
          if i < traitTypeArgs.count {
            try currentScope.defineType(typeParam.name, type: traitTypeArgs[i])
          }
        }
      }

      // Propagate type parameter bindings from ancestor traits in the inheritance chain.
      // For example, if FloatingPoint inherits Numeric which inherits [Self]Add,
      // then Add's type parameter R should be bound to Self.
      if let traitInfo = traitInfo {
        var visited = Set<String>()
        func bindAncestorParams(_ traitName: String, substitution: [String: Type]) {
          guard !visited.contains(traitName) else { return }
          visited.insert(traitName)
          guard let info = self.traitInfo(traitName, modulePath: traitInfo.modulePath) else { return }
          for parent in info.superTraits {
            let parentName = parent.baseName
            guard let parentInfo = self.traitInfo(parentName, modulePath: info.modulePath) else { continue }
            if case .trait(_, _, let argNodes) = parent, !parentInfo.typeParameters.isEmpty {
              for (i, typeParam) in parentInfo.typeParameters.enumerated() {
                if i < argNodes.count {
                  // Resolve the arg node using the current substitution context
                  if let argType = try? resolveTypeNodeWithSubstitution(argNodes[i], substitution: substitution) {
                    try? currentScope.defineType(typeParam.name, type: argType)
                  }
                }
              }
            }
            bindAncestorParams(parentName, substitution: substitution)
          }
        }
        // Build substitution from trait's own type params + Self
        var sub: [String: Type] = ["Self": normalizedSelfType]
        for (i, tp) in traitInfo.typeParameters.enumerated() {
          if i < traitTypeArgs.count {
            sub[tp.name] = traitTypeArgs[i]
          }
        }
        bindAncestorParams(traitInfo.name, substitution: sub)
      }
      // Bind method-level type parameters as generic parameters
      for typeParam in method.typeParameters {
        currentScope.defineGenericParameter(typeParam.name, type: .genericParameter(name: typeParam.name))
      }

      let params: [Parameter] = try method.parameters.map { param in
        let resolvedType = try resolveTypeNode(param.type)
        let t = adjustReceiverParameterType(
          paramName: param.name,
          resolvedType: resolvedType,
          receiverMutable: isMutableNominalReceiverType(normalizedSelfType)
        )
        return Parameter(
          type: t,
          kind: passKindForResolvedParameter(
            paramName: param.name,
            type: t,
            receiverMutable: isMutableNominalReceiverType(normalizedSelfType))
        )
      }
      let ret = try resolveTypeNode(method.returnType)
      return Type.function(parameters: params, returns: ret, isSendable: false)
    }
  }

  func formatTraitMethodSignature(
    _ method: TraitMethodSignature,
    selfType: Type,
    traitInfo: TraitDeclInfo? = nil,
    traitTypeArgs: [Type] = []
  ) throws -> String {
    return try withNewScope {
      try currentScope.defineType("Self", type: selfType)
      
      // Bind trait-level type parameters to their actual type arguments
      if let traitInfo = traitInfo {
        for (i, typeParam) in traitInfo.typeParameters.enumerated() {
          if i < traitTypeArgs.count {
            try currentScope.defineType(typeParam.name, type: traitTypeArgs[i])
          }
        }
      }
      
      // Bind method-level type parameters as generic parameters
      for typeParam in method.typeParameters {
        currentScope.defineGenericParameter(typeParam.name, type: .genericParameter(name: typeParam.name))
      }

      let paramsDesc = try method.parameters.map { param -> String in
        let resolvedType = try resolveTypeNode(param.type)
        let mutPrefix = param.mutable ? "mutable " : ""
        return "\(mutPrefix)\(param.name) \(resolvedType)"
      }.joined(separator: ", ")

      let ret = try resolveTypeNode(method.returnType)
      return "\(method.name)(\(paramsDesc)) \(ret)"
    }
  }

  // MARK: - Object Safety Check

  /// Checks whether a trait is object-safe (can be used as a trait object).
  /// Returns (isObjectSafe, reasons) where reasons lists why it's not safe.
  /// Uses objectSafetyCache for memoization and visited set for cycle detection.
  func checkObjectSafety(_ traitName: String) throws -> (Bool, [String]) {
    // The spelling resolves ONCE, in the module whose scope names it -- an
    // aliased import exists only there, so re-resolving it in the DECLARING
    // module (the old walk key) said "Undefined trait" for every alias. The
    // walk below is on the declaration the spelling lands on.
    guard let entryInfo = visibleTraitInfo(traitName) else {
      throw SemanticError(.generic("Undefined trait: \(traitName)"), span: currentSpan)
    }
    let cacheKey = qualifiedTraitKey(traitName, modulePath: currentModulePath)
    if let cached = objectSafetyCache[cacheKey] {
      return cached
    }
    var visited: Set<String> = []
    let result = try checkObjectSafetyHelper(entryInfo, displayName: traitName, visited: &visited)
    objectSafetyCache[cacheKey] = result
    return result
  }

  private func checkObjectSafetyHelper(
    _ traitInfo: TraitDeclInfo,
    displayName: String,
    visited: inout Set<String>
  ) throws -> (Bool, [String]) {
    let visitKey = qualifiedTraitKey(displayName, modulePath: traitInfo.modulePath)
    // Cycle detection: if already in the check chain, treat as safe to avoid infinite recursion
    if visited.contains(visitKey) {
      return (true, [])
    }
    visited.insert(visitKey)

    // Cache hit
    if let cached = objectSafetyCache[visitKey] {
      return cached
    }

    var reasons: [String] = []

    // Check all methods (including inherited)
    var flattenVisited: Set<UInt64> = []
    let allMethods = try flattenedTraitMethodsHelper(traitInfo, name: displayName, visited: &flattenVisited)

    for (name, method) in allMethods {
      // Rule 1: method must not have generic type parameters
      if !method.typeParameters.isEmpty {
        reasons.append("method '\(name)' has generic type parameters")
      }

      if let receiver = method.parameters.first, receiver.name == "self",
         !isObjectSafeReceiverType(receiver.type)
      {
        reasons.append("method '\(name)' receiver must be 'self'")
      }

      // Rule 2: Self must not appear in parameter types (except receiver) or return type
      for (i, param) in method.parameters.enumerated() {
        if i == 0 && param.name == "self" { continue }
        if containsSelfType(param.type) {
          reasons.append("method '\(name)' uses Self in parameter '\(param.name)'")
        }
      }
      if containsSelfType(method.returnType) {
        reasons.append("method '\(name)' uses Self in return type")
      }
    }

    // Check parent traits' object safety (using visited to prevent cycles)
    for superTrait in traitInfo.superTraits {
      // The bound carries the parent's DECLARATION; the parent's spelling is
      // written in THIS trait's own source, so a name fallback resolves it
      // against this trait's module -- never the bare index.
      let parentInfo: TraitDeclInfo
      if let boundDefId = superTrait.defId, boundDefId.isValid, let byDef = traitDeclsByDefId[boundDefId] {
        parentInfo = byDef
      } else if let byName = self.traitInfo(superTrait.baseName, modulePath: traitInfo.modulePath) {
        parentInfo = byName
      } else {
        throw SemanticError(.generic("Undefined trait: \(superTrait.baseName)"), span: currentSpan)
      }
      let (parentSafe, parentReasons) = try checkObjectSafetyHelper(parentInfo, displayName: superTrait.baseName, visited: &visited)
      if !parentSafe {
        reasons.append(contentsOf: parentReasons.map { "inherited from \(superTrait.baseName): \($0)" })
      }
    }

    let result = (reasons.isEmpty, reasons)
    objectSafetyCache[visitKey] = result
    return result
  }

  /// Recursively checks if a TypeNode contains Self type (excluding receiver position).
  private func containsSelfType(_ node: TypeNode) -> Bool {
    switch node {
    case .inferredSelf:
      return true
    case .identifier(let name, _):
      return name == "Self"
    case .reference(let inner, _, _):
      return containsSelfType(inner)
    case .pointer(let inner, _, _):
      return containsSelfType(inner)
    case .slice(let inner, _, _):
      return containsSelfType(inner)
    case .weakReference(let inner, _, _):
      return containsSelfType(inner)
    case .generic(_, let args, _):
      return args.contains { containsSelfType($0) }
    case .functionType(let paramTypes, let returnType, _):
      return paramTypes.contains { containsSelfType($0) } || containsSelfType(returnType)
    case .fixedArray(_, let element, _):
      return containsSelfType(element)
    case .foreignFunction(let paramTypes, let returnType, _):
      return paramTypes.contains { containsSelfType($0) } || containsSelfType(returnType)
    case .sendableQualified(let inner):
      return containsSelfType(inner)
    }
  }

  private func isObjectSafeReceiverType(_ node: TypeNode) -> Bool {
    switch node {
    case .inferredSelf:
      return true
    case .identifier(let name, _):
      return name == "Self"
    default:
      return false
    }
  }

  // MARK: - Vtable Method Index

  /// Returns an ordered list of trait methods for vtable layout.
  /// Parent trait methods come first (in declaration order), then the trait's own methods.
  /// The spelling resolves once, in this module's scope (an aliased import
  /// exists only here); the walk is on the declaration it lands on.
  func orderedTraitMethods(_ traitName: String) throws -> [(name: String, signature: TraitMethodSignature)] {
    guard let info = visibleTraitInfo(traitName) else {
      throw SemanticError(.generic("Undefined trait: \(traitName)"), span: currentSpan)
    }
    return try orderedTraitMethods(forDefId: info.defId)
  }

  /// The trait a receiver's type names, by DECLARATION.
  ///
  /// Identity in, declaration out. A name lookup here would pick whichever
  /// trait of that spelling is registered first, and two modules may declare
  /// the same trait name.
  func traitObjectDeclId(of type: Type) -> DefId? {
    switch type {
    case .traitObject(let defId, _, _):
      return defId
    case .reference(let inner),
         .mutableReference(let inner),
         .borrowedReference(let inner),
         .mutableBorrowedReference(let inner):
      return traitObjectDeclId(of: inner)
    default:
      return nil
    }
  }

  /// The ordered methods of the trait declared at `defId`.
  /// Parent trait methods come first (in declaration order), then the trait's own.
  func orderedTraitMethods(forDefId defId: DefId) throws -> [(name: String, signature: TraitMethodSignature)] {
    guard let decl = traitDeclsByDefId[defId] else {
      throw SemanticError(.generic("Undefined trait: \(defId)"), span: currentSpan)
    }
    var result: [(name: String, signature: TraitMethodSignature)] = []
    var seen: Set<String> = []
    for parent in decl.superTraits {
      guard let parentDecl = visibleTraitInfo(parent.baseName) else { continue }
      let parentMethods = try orderedTraitMethods(forDefId: parentDecl.defId)
      for entry in parentMethods where !seen.contains(entry.name) {
        result.append(entry)
        seen.insert(entry.name)
      }
    }
    for m in decl.methods where !seen.contains(m.name) {
      result.append((name: m.name, signature: m))
      seen.insert(m.name)
    }
    return result
  }

  /// Computes the vtable index for a method in a trait.
  /// Methods are ordered by declaration order, with parent trait methods first.
  func vtableMethodIndex(traitName: String, methodName: String) throws -> Int {
    let ordered = try orderedTraitMethods(traitName)
    guard let index = ordered.firstIndex(where: { $0.name == methodName }) else {
      throw SemanticError(
        .generic("Method '\(methodName)' not found in trait '\(traitName)'"),
        span: currentSpan
      )
    }
    return index
  }

  /// Same, keyed by the trait's DECLARATION rather than its spelling.
  func vtableMethodIndex(traitDefId: DefId, methodName: String) throws -> Int {
    let ordered = try orderedTraitMethods(forDefId: traitDefId)
    guard let index = ordered.firstIndex(where: { $0.name == methodName }) else {
      throw SemanticError(
        .generic("Method '\(methodName)' not found in trait '\(traitDefId)'"),
        span: currentSpan
      )
    }
    return index
  }

  // MARK: - Trait Tool Methods

  func flattenedTraitToolMethods(_ traitName: String) throws -> [String: MethodDeclaration] {
    let entries = try flattenedTraitToolMethodEntries(traitName)
    var methods: [String: MethodDeclaration] = [:]
    for (name, entry) in entries {
      methods[name] = entry.method
    }
    return methods
  }

  func flattenedTraitToolMethodEntries(_ traitName: String) throws -> [String: (method: MethodDeclaration, typeParams: [TypeParameterDecl])] {
    var visited: Set<String> = []
    return try flattenedTraitToolMethodEntriesHelper(traitName, visited: &visited)
  }

  private func flattenedTraitToolMethodEntriesHelper(
    _ traitName: String,
    visited: inout Set<String>
  ) throws -> [String: (method: MethodDeclaration, typeParams: [TypeParameterDecl])] {
    if visited.contains(traitName) {
      return [:]
    }
    visited.insert(traitName)

    guard let traitInfo = visibleTraitInfo(traitName) else {
      throw SemanticError(.generic("Undefined trait: \(traitName)"), span: currentSpan)
    }

    var result: [String: (method: MethodDeclaration, typeParams: [TypeParameterDecl])] = [:]

    for parent in traitInfo.superTraits {
      let parentMethods = try flattenedTraitToolMethodEntriesHelper(parent.baseName, visited: &visited)
      for (name, method) in parentMethods {
        if let existing = result[name] {
          if existing.method.defId != method.method.defId {
            throw SemanticError(.generic("Ambiguous tool method '\(name)' inherited in trait '\(traitName)'"), span: currentSpan)
          }
          continue
        }
        result[name] = method
      }
    }

    if let blocks = traitToolBlocks[traitName] {
      for block in blocks {
        for method in block.methods {
          if let existing = result[method.name] {
            if existing.method.defId != method.defId {
              throw SemanticError(.generic("Trait tool method conflict '\(method.name)' in trait '\(traitName)'"), span: currentSpan)
            }
            continue
          }
          result[method.name] = (method: method, typeParams: block.traitTypeParams)
        }
      }
    }

    return result
  }

  /// The single trait declaration whose own name is `name`, when the
  /// compilation holds exactly one. An ambiguous spelling resolves to nothing:
  /// picking whichever registered last is the bare-index bug.
  private func uniqueTraitNamed(_ name: String) -> TraitDeclInfo? {
    var found: TraitDeclInfo?
    for (_, info) in traitDeclsByDefId where info.name == name {
      if found != nil { return nil }
      found = info
    }
    return found
  }

  /// The flattened tool methods of the trait DECLARATION at `defId`, walking
  /// parents by identity. The `given Trait { ... }` spelling resolves only in
  /// the module that wrote it, so a name-keyed walk cannot reach a trait
  /// imported under an alias and shares one bucket between same-named traits.
  func flattenedTraitToolMethodEntries(
    forDefId defId: DefId
  ) throws -> [String: (method: MethodDeclaration, typeParams: [TypeParameterDecl])] {
    var visited: Set<UInt64> = []
    return try flattenedTraitToolMethodEntriesHelperForDef(defId, visited: &visited)
  }

  /// The tool method `name` of the trait DECLARATION at `defId`, or nil.
  func traitToolMethod(
    forDefId defId: DefId,
    named name: String
  ) throws -> (method: MethodDeclaration, typeParams: [TypeParameterDecl])? {
    return try flattenedTraitToolMethodEntries(forDefId: defId)[name]
  }

  private func flattenedTraitToolMethodEntriesHelperForDef(
    _ traitDefId: DefId,
    visited: inout Set<UInt64>
  ) throws -> [String: (method: MethodDeclaration, typeParams: [TypeParameterDecl])] {
    if visited.contains(traitDefId.id) {
      return [:]
    }
    visited.insert(traitDefId.id)
    guard let traitInfo = traitDeclsByDefId[traitDefId] else {
      throw SemanticError(.generic("Undefined trait: \(traitDefId)"), span: currentSpan)
    }

    var result: [String: (method: MethodDeclaration, typeParams: [TypeParameterDecl])] = [:]

    for parent in traitInfo.superTraits {
      // The bound carries the parent's DECLARATION; a bound recorded before
      // identity falls back to the unique declaration of its spelling.
      let parentDefId: DefId
      if let boundDefId = parent.defId, boundDefId.isValid {
        parentDefId = boundDefId
      } else {
        parentDefId = uniqueTraitNamed(parent.baseName)?.defId ?? .invalid
      }
      guard parentDefId.isValid else { continue }
      let parentMethods = try flattenedTraitToolMethodEntriesHelperForDef(parentDefId, visited: &visited)
      for (name, method) in parentMethods {
        if let existing = result[name] {
          if existing.method.defId != method.method.defId {
            throw SemanticError(.generic("Ambiguous tool method '\(name)' inherited in trait '\(traitInfo.name)'"), span: currentSpan)
          }
          continue
        }
        result[name] = method
      }
    }

    if let blocks = traitToolBlocksByDefId[traitDefId] {
      for block in blocks {
        for method in block.methods {
          if let existing = result[method.name] {
            if existing.method.defId != method.defId {
              throw SemanticError(.generic("Trait tool method conflict '\(method.name)' in trait '\(traitInfo.name)'"), span: currentSpan)
            }
            continue
          }
          result[method.name] = (method: method, typeParams: block.traitTypeParams)
        }
      }
    }

    return result
  }

  func expectedFunctionTypeForToolMethod(
    _ method: MethodDeclaration,
    selfType: Type
  ) throws -> Type {
    return try withNewScope {
      try currentScope.defineType("Self", type: selfType)

      for typeParam in method.typeParameters {
        currentScope.defineGenericParameter(typeParam.name, type: .genericParameter(name: typeParam.name))
      }

      let params: [Parameter] = try method.parameters.map { param in
        let t = try resolveTypeNode(param.type)
        return Parameter(
          type: t,
          kind: passKindForResolvedParameter(
            paramName: param.name,
            type: t,
            receiverMutable: isMutableNominalReceiverType(selfType))
        )
      }
      let ret = try resolveTypeNode(method.returnType)
      return Type.function(parameters: params, returns: ret, isSendable: false)
    }
  }
}
