
// MARK: - Method Lookup and Call Handling Extension
// This extension contains methods for resolving methods and handling intrinsic calls.

extension TypeChecker {
  // MARK: - Method Face (§3.4)

  /// Stamp a method as inherent (`given X { m }`) -- always callable.
  func markInherentMethod(owner: MethodOwner, name: String) {
    var set = inherentMethodNames[owner] ?? []
    set.insert(name)
    inherentMethodNames[owner] = set
  }

  /// Stamp the TRAIT that provides a method (`given X as T { m }`, or a
  /// `given T { … }` tool member materialised onto `X`). One method may be
  /// stamped by several traits; the slot is open if ANY of them is in scope.
  func markTraitProvidedMethod(owner: MethodOwner, name: String, traitDefId: DefId) {
    guard traitDefId != .invalid else { return }
    var byName = methodProviderTraits[owner] ?? [:]
    var traits = byName[name] ?? []
    if !traits.contains(traitDefId) {
      traits.append(traitDefId)
    }
    byName[name] = traits
    methodProviderTraits[owner] = byName
  }

  /// Is this trait DECLARATION in scope in the file being checked?
  ///
  /// Deliberately not "can this file write the spelling": `{ T as A }` leaves
  /// `T` unwritable but the trait is still in scope, and its methods are called
  /// by their own names. Rust agrees -- `use std::io::Read as R;` still permits
  /// `f.read()`. `{ }` answers false: it is a dependency edge with no member
  /// surface and no methods.
  func traitInScope(_ traitDefId: DefId) -> Bool {
    guard traitDefId != .invalid else { return true }
    guard let modulePath = context.getModulePath(traitDefId) else { return true }
    guard let graph = importGraph else { return true }
    let traitName = context.getName(traitDefId) ?? ""
    return graph.traitDeclarationInScope(
      traitModulePath: modulePath,
      traitName: traitName,
      currentModulePath: currentModulePath,
      currentSourceFile: currentSourceFile.isEmpty ? nil : currentSourceFile)
  }

  /// Does the method face admit `owner.name` here?
  func methodFaceAllows(owner: MethodOwner, name: String) -> Bool {
    if inherentMethodNames[owner]?.contains(name) == true {
      return true
    }
    let traits = methodProviderTraits[owner]?[name] ?? []
    if traits.isEmpty {
      return true
    }
    let ok = traits.contains(where: { traitInScope($0) })
    return ok
  }

  /// The instance slot declaring `name` for exactly `selfArgs`, if any. No
  /// fallback: an instance slot answers for one instantiation only. Mirrors
  /// koralc `MethodTable.instance_slot`.
  func instanceMethodSlot(owner: MethodOwner, name: String, selfArgs: [Type]) -> InstanceMethodSlot? {
    guard let slots = instanceExtensionMethods[owner]?[name] else { return nil }
    return slots.first(where: { $0.selfArgs == selfArgs })
  }

  /// A given member's declaration kind: inherent (no trait), a REQUIREMENT
  /// witness (the trait declares the method), or a trait-delivered helper/tool
  /// copy that never owns its name. Mirrors koralc `collect_given_signatures`'s
  /// `decl_kind`.
  func givenMemberDeclKind(providingTrait: DefId?, methodName: String) -> MethodDeclKind {
    guard let trait = providingTrait else { return .inherent }
    if traitMethodDefId(traitDefId: trait, methodName: methodName) != nil {
      return .requirement(trait: trait)
    }
    return .tool(trait: trait)
  }

  /// The name-bearing shape of a default literal expression, or nil for a
  /// scope-free literal. Used to verify a recorded default before reuse:
  /// span identity is POSITION-ONLY (SourceLocation hashes without its file),
  /// so a same-position default from another file must either match this
  /// shape -- and the fill's expected type -- or the match fails and the fill
  /// takes the normal path. Never a silent mis-fill.
  func defaultLiteralShape(_ expr: ExpressionNode) -> DefaultLiteralShape? {
    switch expr {
    case .identifier(let name, _):
      return .compileTimeLiteral(name: name)
    case .call(let callee, let arguments, _):
      guard arguments.isEmpty,
            case .memberPath(let base, let path, _) = callee else {
        return nil
      }
      switch base {
      case .identifier(let typeName, _):
        guard path.count == 1 else { return nil }
        return .enumConstruction(typeName: typeName, caseName: path[0])
      case .staticMethodCall(let typeName, _, let methodName, let ctorArgs, _):
        // The duration default literal: `Duration.new(...).unwrap()` -- a
        // static construction wrapped in its Result unwrap.
        guard path == ["unwrap"] else { return nil }
        var valueKey = ""
        for arg in ctorArgs {
          valueKey += "\(arg.label ?? "_"):"
          if let e = arg.expression, case .integerLiteral(let v, _) = e {
            valueKey += v + ";"
          } else {
            return nil
          }
        }
        return .staticCall(typeName: typeName, methodName: methodName, valueKey: valueKey)
      default:
        return nil
      }
    case .implicitMemberExpression(let memberName, let arguments, _):
      guard arguments.isEmpty else { return nil }
      return .enumConstruction(typeName: nil, caseName: memberName)
    case .staticMethodCall(let typeName, _, let methodName, let arguments, _):
      // The value rides in the shape: two same-position `0ms` and `5s`
      // defaults share (typeName, methodName) and the Duration type but mean
      // different things.
      var valueKey = ""
      for arg in arguments {
        valueKey += "\(arg.label ?? "_"):"
        if let e = arg.expression, case .integerLiteral(let v, _) = e {
          valueKey += v + ";"
        } else {
          return nil
        }
      }
      return .staticCall(typeName: typeName, methodName: methodName, valueKey: valueKey)
    default:
      return nil
    }
  }

  /// Type-check a declared default value against its parameter type IN THE
  /// DECLARATION's scope, and record the typed form for fill-time reuse
  /// (批 C item 9: a wrong default must error at the definition, with zero
  /// callers -- defaults used to type only when a call omitted the argument,
  /// and in the CALLER's scope, where a type parameter may shadow the enum
  /// the default names). Errors report at the default's span and do not
  /// abort the declaration.
  func checkDeclaredDefaultLiteral(
    _ defaultExpr: ExpressionNode,
    against paramType: Type,
    contextName: String
  ) {
    let key = defaultLiteralCheckKey(defaultExpr.span)
    if case .identifier(let name, _) = defaultExpr {
      if settledDefaultLiteralCheckKeys.contains(key) {
        return
      }
      if compileTimeLiteralReference(named: name) == nil {
        if !checkingDeferredDefaultLiterals {
          if pendingDefaultLiteralCheckKeys.insert(key).inserted {
            deferredDefaultLiteralChecks.append(
              DeferredDefaultLiteralCheck(
                key: key,
                expression: defaultExpr,
                parameterType: paramType,
                contextName: contextName,
                scope: currentScope,
                sourceFile: currentSourceFile,
                currentFileName: currentFileName,
                modulePath: currentModulePath,
                packageID: currentPackageID,
                isStdLib: isCurrentDeclStdLib
              )
            )
          }
          return
        }
        _ = try? handleError(SemanticError(
          .generic(
            "Default value '\(name)' must name a #let literal (expected a literal default value)"),
          span: defaultExpr.span))
        return
      }
    }
    do {
      var typed = try inferTypedExpression(defaultExpr, expectedType: paramType)
      typed = try coerceLiteral(typed, to: paramType, span: defaultExpr.span)
      if typed.type != .error && paramType != .error
        && (typed.type != paramType || !sendableSlotsCompatible(typed.type, paramType)) {
        throw SemanticError.typeMismatch(
          expected: paramType.description,
          got: typed.type.description)
      }
      if let shape = defaultLiteralShape(defaultExpr) {
        typedDefaultLiterals[defaultExpr.span] = (shape, typed)
      }
    } catch let error as SemanticError {
      // Re-anchor at the default: the declaration owns this error, not the
      // ambient statement span (which points at the whole signature).
      _ = try? handleError(SemanticError(error.kind, span: defaultExpr.span))
    } catch {
      _ = try? handleError(SemanticError(
        .generic("Invalid default value for '\(contextName)': \(error)"),
        span: defaultExpr.span))
    }
  }

  func checkDeferredDefaultLiterals() {
    let pending = deferredDefaultLiteralChecks
    deferredDefaultLiteralChecks.removeAll()
    checkingDeferredDefaultLiterals = true
    defer { checkingDeferredDefaultLiterals = false }

    for record in pending {
      let savedScope = currentScope
      let savedSourceFile = currentSourceFile
      let savedFileName = currentFileName
      let savedModulePath = currentModulePath
      let savedPackageID = currentPackageID
      let savedIsStdLib = isCurrentDeclStdLib

      currentScope = record.scope
      currentSourceFile = record.sourceFile
      currentFileName = record.currentFileName
      currentModulePath = record.modulePath
      currentPackageID = record.packageID
      isCurrentDeclStdLib = record.isStdLib
      checkDeclaredDefaultLiteral(
        record.expression,
        against: record.parameterType,
        contextName: record.contextName
      )
      settledDefaultLiteralCheckKeys.insert(record.key)
      pendingDefaultLiteralCheckKeys.remove(record.key)

      currentScope = savedScope
      currentSourceFile = savedSourceFile
      currentFileName = savedFileName
      currentModulePath = savedModulePath
      currentPackageID = savedPackageID
      isCurrentDeclStdLib = savedIsStdLib
    }
  }

  private func defaultLiteralCheckKey(_ span: SourceSpan) -> String {
    let file = span.fileName ?? currentSourceFile
    return "\(file):\(span.start.line):\(span.start.column):\(span.end.line):\(span.end.column)"
  }

  /// Do two scopes cover a common receiver?
  func methodScopesMeet(_ a: MethodScope, _ b: MethodScope) -> Bool {
    switch (a, b) {
    case (.family, _), (_, .family):
      return true
    case (.instance(let x), .instance(let y)):
      return x == y
    }
  }

  /// One row of the conflict algebra (docs/design/method-namespace.md).
  /// Mirrors koralc `method_decl_conflict`.
  func methodDeclConflict(_ existing: MethodDeclRecord, incoming: MethodDeclRecord) -> DeclConflict? {
    guard methodScopesMeet(existing.scope, incoming.scope) else { return nil }
    let existingIsTool: Bool
    if case .tool = existing.kind { existingIsTool = true } else { existingIsTool = false }
    let incomingIsTool: Bool
    if case .tool = incoming.kind { incomingIsTool = true } else { incomingIsTool = false }
    if existingIsTool || incomingIsTool {
      if existingIsTool && incomingIsTool {
        return nil
      }
      return .ambiguous
    }
    let crossScope: Bool
    switch (existing.scope, incoming.scope) {
    case (.family, .instance), (.instance, .family):
      crossScope = true
    default:
      crossScope = false
    }
    // Both non-tool on one overlapping range: across scope kinds the
    // no-overlap rule is a blanket duplicate; within one scope an inherent or
    // requirement witness owns its name, and two requirement witnesses are
    // the ambiguity the face resolves.
    if crossScope {
      return .duplicate
    }
    if case .inherent = incoming.kind {
      return .duplicate
    }
    if case .inherent = existing.kind {
      return .duplicate
    }
    return .ambiguous
  }

  /// Rank verdicts for combine: the worse news wins.
  func declConflictRank(_ c: DeclConflict) -> Int {
    switch c {
    case .duplicate: return 2
    case .ambiguous: return 1
    }
  }

  func worseDeclConflict(_ a: DeclConflict?, _ b: DeclConflict?) -> DeclConflict? {
    switch (a, b) {
    case (.some(let x), .some(let y)):
      return declConflictRank(y) > declConflictRank(x) ? b : a
    case (.some, .none):
      return a
    default:
      return b
    }
  }

  /// Declare `record` in the namespace and answer the conflict verdict -- the
  /// single declaration-time authority (docs/design/method-namespace.md).
  /// Scope-disjoint declarations never meet; tool/inherent or tool/requirement
  /// occupants collide explicitly regardless of registration order; overlapping
  /// non-tool declarations collide across scope kinds outright and within one
  /// scope by kind. Multiple tool declarations may share a name. Each
  /// call is one declaration occurrence (the callers funnel a member exactly
  /// once), so every arrival is judged -- two same-named members of one block
  /// meet here exactly like two blocks do. Mirrors koralc
  /// `MethodTable.declare_method`.
  func declareMethod(_ record: MethodDeclRecord) -> DeclConflict? {
    var byName = declaredMethodRecords[record.owner] ?? [:]
    var records = byName[record.name] ?? []
    var verdict: DeclConflict? = nil
    for existing in records {
      verdict = worseDeclConflict(verdict, methodDeclConflict(existing, incoming: record))
    }
    records.append(record)
    byName[record.name] = records
    declaredMethodRecords[record.owner] = byName
    return verdict
  }

  /// Register `symbol` for the single instantiation named by `selfArgs`
  /// (`given List[Int] { … }`): the slot replaces the same-args entry, exactly
  /// as the universal map's last-write-wins, and never touches another
  /// instantiation's slot. `inherent` stamps the method as always callable; a
  /// `providingTrait` stamps the trait that delivers it.
  func registerInstanceMethod(
    owner: MethodOwner, name: String, selfArgs: [Type], symbol: Symbol,
    sourceDefId: DefId, inherent: Bool, providingTrait: DefId?
  ) {
    var byName = instanceExtensionMethods[owner] ?? [:]
    var slots = byName[name] ?? []
    var traits: [DefId] = []
    if let idx = slots.firstIndex(where: { $0.selfArgs == selfArgs }) {
      traits = slots[idx].providingTraits
    }
    if let providingTrait, !traits.contains(providingTrait) {
      traits.append(providingTrait)
    }
    let slot = InstanceMethodSlot(
      selfArgs: selfArgs, symbol: symbol, sourceDefId: sourceDefId,
      inherent: inherent, providingTraits: traits)
    if let idx = slots.firstIndex(where: { $0.selfArgs == selfArgs }) {
      slots[idx] = slot
    } else {
      slots.append(slot)
    }
    byName[name] = slots
    instanceExtensionMethods[owner] = byName
  }

  /// METHOD FACE (§3.4) for an instance-scoped slot: inherent is always open;
  /// a trait-delivered slot needs its trait in scope here.
  func instanceFaceAllows(_ slot: InstanceMethodSlot) -> Bool {
    if slot.inherent { return true }
    if slot.providingTraits.isEmpty { return true }
    return slot.providingTraits.contains(where: { traitInScope($0) })
  }

  /// A method-table read with no face gate, instance slots first. Mirrors the
  /// raw `extensionMethods[...]` reads at the static-member sites.
  func rawDeclaredMethod(on selfType: Type, name: String) -> Symbol? {
    let owner = context.methodOwner(of: selfType)
    let selfArgs = context.methodOwnerAndArgs(of: selfType).args
    if let slot = instanceMethodSlot(owner: owner, name: name, selfArgs: selfArgs) {
      return slot.symbol
    }
    return extensionMethods[owner]?[name]
  }

  /// Same-name tool methods from several trait tool sources: an UNQUALIFIED
  /// call does not choose implicitly (guide "Override and Conflict Rules" --
  /// `Type(Trait).method(...)` is the disambiguation). An inherent or
  /// requirement occupant sharing the name with a tool is already reported as
  /// an explicit declaration conflict. Mirrors koralc
  /// `ambiguous_tool_method_at_call`.
  func checkToolMethodAmbiguity(on selfType: Type, name: String) throws {
    let owner = context.methodOwner(of: selfType)
    guard let records = declaredMethodRecords[owner]?[name] else { return }
    // Distinct DECLARATION sources only: one tool delivered via parent/child
    // traits or several conformances is one method, not an ambiguity.
    // Mirrors koralc's `ambiguous_tool_method_at_call`.
    var toolSources: [DefId] = []
    for r in records {
      switch r.kind {
      case .inherent, .requirement:
        return
      case .tool:
        if !toolSources.contains(r.sourceDefId) { toolSources.append(r.sourceDefId) }
      }
    }
    if toolSources.count > 1 {
      // Recoverable (the `handleError` family): one complaint per unqualified
      // call site, resolution continues -- mirrors koralc's
      // `ambiguous_tool_method_at_call`.
      try handleError(SemanticError(.generic(
        "Ambiguous method '\(name)' for type '\(selfType.description)' via trait extensions"
      ), span: currentSpan))
    }
  }

  /// A method-table read that honours the method face (§3.4).
  func visibleDeclaredMethod(on selfType: Type, name: String) throws -> Symbol? {
    try checkToolMethodAmbiguity(on: selfType, name: name)
    let owner = context.methodOwner(of: selfType)
    let selfArgs = context.methodOwnerAndArgs(of: selfType).args
    // An instance-scoped slot (`given List[Int] { … }`) answers first and for
    // exactly this instantiation; no other instantiation ever sees it. An
    // overlap with a universal name is a declaration error (the no-overlap
    // rule), so the ordering never picks between same-named contenders.
    if let slot = instanceMethodSlot(owner: owner, name: name, selfArgs: selfArgs) {
      guard instanceFaceAllows(slot) else { return nil }
      return slot.symbol
    }
    guard let sym = extensionMethods[owner]?[name] else { return nil }
    guard methodFaceAllows(owner: owner, name: name) else { return nil }
    return sym
  }

  /// Traits that provide `name` on `owner` through the GENERIC-TEMPLATE
  /// registry (`given X as T { m }` registered as an extension template).
  ///
  /// Template registration never stamps the method table's provenance, so a
  /// method delivered this way would have no trait to name in the hint. The
  /// template carries its own `conformanceTraitDefId`; that is the same
  /// identity the face gate refuses on. Mirrors koralc
  /// `template_providing_traits`.
  func templateProvidingTraits(owner: MethodOwner, name: String) -> [DefId] {
    var out: [DefId] = []
    for template in genericExtensionMethods[owner] ?? [] where template.method.name == name {
      if let traitDefId = template.conformanceTraitDefId, !out.contains(traitDefId) {
        out.append(traitDefId)
      }
    }
    return out
  }

  /// METHOD FACE (§3.4) for a template-registry method: a template with a
  /// conformance trait is that trait's method, and is callable only when the
  /// trait is in scope here. An inherent template (no conformance trait) has
  /// no gate. Mirrors koralc `resolve_extension_template_signature`'s
  /// `face_allows_trait(template.conformance_trait_def_id)`.
  func extensionTemplateFaceAllows(_ ext: GenericExtensionMethodTemplate) -> Bool {
    guard let traitDefId = ext.conformanceTraitDefId else {
      return true
    }
    let r = traitInScope(traitDefId)
    return r
  }

  /// Why `owner.name` is not callable here, as a sentence to append to
  /// `Member '…' not found`. Rust prints the same at E0599.
  func methodFaceHint(owner: MethodOwner, name: String) -> String? {
    if inherentMethodNames[owner]?.contains(name) == true {
      return nil
    }
    // The method table records provenance for the methods it holds. A
    // template-registered method (`given X as T { m }` on a generic target)
    // never lands there, so its provenance falls back to the extension
    // template's own conformance trait.
    var traits = methodProviderTraits[owner]?[name] ?? []
    if traits.isEmpty {
      traits = templateProvidingTraits(owner: owner, name: name)
    }
    if traits.isEmpty {
      return nil
    }
    if traits.contains(where: { traitInScope($0) }) {
      return nil
    }
    let traitDefId = traits[0]
    let traitName = context.getName(traitDefId) ?? ""
    let modulePath = context.getModulePath(traitDefId) ?? []
    let spec = modulePathToUsingSpecifier(modulePath)
    return
      "Trait '\(traitName)' provides it but is not in scope; import it with using \"\(spec)\" { \(traitName) };"
  }

  /// `Member '…' not found in type '…'`, with the method-face hint appended when
  /// the method exists but its trait is out of scope (§3.4). Mirrors koralc's
  /// `report_missing_member_if_needed`.
  func missingMemberMessage(memberName: String, typeName: String, owner: MethodOwner) -> String {
    let base = "Member '\(memberName)' not found in type '\(typeName)'"
    guard let hint = methodFaceHint(owner: owner, name: memberName) else { return base }
    return "\(base). \(hint)"
  }

  private func lookupDeclaredMethodDirect(on selfType: Type, name: String) throws -> Symbol? {
    switch selfType {
    case .reference(let inner):
      // New: look up Ref generic extension methods first
      if let extensions = genericExtensionMethods[.builtin("Ref")],
         let ext = extensions.first(where: { $0.method.name == name && $0.applies(toTypeArgs: [inner], context: context) })
      {
        return try resolveGenericExtensionMethod(
          baseType: selfType,
          templateName: "Ref",
          typeArgs: [inner],
          methodInfo: ext
        )
      }
      // If not found on Ref, continue auto-deref to inner type
      return try lookupDeclaredMethodDirect(on: inner, name: name)

    case .borrowedReference(let inner):
      if let extensions = genericExtensionMethods[.builtin("Ref")],
         let ext = extensions.first(where: { $0.method.name == name && $0.applies(toTypeArgs: [inner], context: context) })
      {
        return try resolveGenericExtensionMethod(
          baseType: .reference(inner: inner),
          templateName: "Ref",
          typeArgs: [inner],
          methodInfo: ext
        )
      }
      return try lookupDeclaredMethodDirect(on: inner, name: name)

    case .mutableReference(let inner):
      if let extensions = genericExtensionMethods[.builtin("MutRef")],
         let ext = extensions.first(where: { $0.method.name == name && $0.applies(toTypeArgs: [inner], context: context) })
      {
        return try resolveGenericExtensionMethod(
          baseType: selfType,
          templateName: "MutRef",
          typeArgs: [inner],
          methodInfo: ext
        )
      }
      if let extensions = genericExtensionMethods[.builtin("Ref")],
         let ext = extensions.first(where: { $0.method.name == name && $0.applies(toTypeArgs: [inner], context: context) })
      {
        return try resolveGenericExtensionMethod(
          baseType: selfType,
          templateName: "Ref",
          typeArgs: [inner],
          methodInfo: ext
        )
      }
      return try lookupDeclaredMethodDirect(on: inner, name: name)

    case .mutableBorrowedReference(let inner):
      if let extensions = genericExtensionMethods[.builtin("MutRef")],
         let ext = extensions.first(where: { $0.method.name == name && $0.applies(toTypeArgs: [inner], context: context) })
      {
        return try resolveGenericExtensionMethod(
          baseType: .mutableReference(inner: inner),
          templateName: "MutRef",
          typeArgs: [inner],
          methodInfo: ext
        )
      }
      if let extensions = genericExtensionMethods[.builtin("Ref")],
         let ext = extensions.first(where: { $0.method.name == name && $0.applies(toTypeArgs: [inner], context: context) })
      {
        return try resolveGenericExtensionMethod(
          baseType: .reference(inner: inner),
          templateName: "Ref",
          typeArgs: [inner],
          methodInfo: ext
        )
      }
      return try lookupDeclaredMethodDirect(on: inner, name: name)

    case .weakReference(let inner):
      if let extensions = genericExtensionMethods[.builtin("WeakRef")],
         let ext = extensions.first(where: { $0.method.name == name && $0.applies(toTypeArgs: [inner], context: context) })
      {
        return try resolveGenericExtensionMethod(
          baseType: selfType,
          templateName: "WeakRef",
          typeArgs: [inner],
          methodInfo: ext
        )
      }
      if let extensions = genericIntrinsicExtensionMethods[.builtin("WeakRef")],
         let ext = extensions.first(where: { $0.method.name == name })
      {
        return try resolveIntrinsicExtensionMethod(
          baseType: selfType,
          templateName: "WeakRef",
          typeArgs: [inner],
          methodInfo: ext
        )
      }
      return nil

    default: break
    }

    switch selfType {
    case .structure(let defId):
      let typeName = context.getName(defId) ?? ""
      if let sym = try visibleDeclaredMethod(on: selfType, name: name) {
        return sym
      }
      // METHOD FACE (§3.4): an extension template with a conformance trait is
      // that trait's method and is invisible when the trait is not in scope
      // here -- the same gate koralc's `resolve_extension_template_signature`
      // applies.
      if let extensions = genericExtensionMethods[context.methodOwner(of: selfType)],
         let ext = extensions.first(where: {
           $0.method.name == name
             && extensionTemplateFaceAllows($0)
             && $0.applies(toTypeArgs: [], context: context)
         })
      {
        return try resolveGenericExtensionMethod(
          baseType: selfType,
          templateName: typeName,
          typeArgs: [],
          methodInfo: ext
        )
      }
      if let templateName = context.getTemplateName(defId),
         let typeArgs = context.getTypeArguments(defId),
         let extensions = genericExtensionMethods[context.methodOwner(of: selfType)],
         let ext = extensions.first(where: {
           $0.method.name == name
             && extensionTemplateFaceAllows($0)
             && $0.applies(toTypeArgs: typeArgs, context: context)
         })
      {
        return try resolveGenericExtensionMethod(
          baseType: selfType,
          templateName: templateName,
          typeArgs: typeArgs,
          methodInfo: ext
        )
      }
      return nil

    case .`enum`(let defId):
      let typeName = context.getName(defId) ?? ""
      if let sym = try visibleDeclaredMethod(on: selfType, name: name) {
        return sym
      }
      if let extensions = genericExtensionMethods[context.methodOwner(of: selfType)],
         let ext = extensions.first(where: {
           $0.method.name == name
             && extensionTemplateFaceAllows($0)
             && $0.applies(toTypeArgs: [], context: context)
         })
      {
        return try resolveGenericExtensionMethod(
          baseType: selfType,
          templateName: typeName,
          typeArgs: [],
          methodInfo: ext
        )
      }
      if let templateName = context.getTemplateName(defId),
         let typeArgs = context.getTypeArguments(defId),
         let extensions = genericExtensionMethods[context.methodOwner(of: selfType)],
         let ext = extensions.first(where: {
           $0.method.name == name
             && extensionTemplateFaceAllows($0)
             && $0.applies(toTypeArgs: typeArgs, context: context)
         })
      {
        return try resolveGenericExtensionMethod(
          baseType: selfType,
          templateName: templateName,
          typeArgs: typeArgs,
          methodInfo: ext
        )
      }
      return nil

    case .genericStruct(let tplDefId, let args):
      // Instance-scoped slots (`given Block[UInt8] { … }`) answer first and for
      // exactly this instantiation -- the same order the ordinary member
      // lookup uses (visibleDeclaredMethod).
      if let sym = try visibleDeclaredMethod(on: selfType, name: name) {
        return sym
      }
      if let extensions = genericExtensionMethods[context.methodOwner(of: selfType)],
         let ext = extensions.first(where: {
           $0.method.name == name
             && extensionTemplateFaceAllows($0)
             && $0.applies(toTypeArgs: args, context: context)
         })
      {
        return try resolveGenericExtensionMethod(
          baseType: selfType,
          templateName: Type.spelling(tplDefId),
          typeArgs: args,
          methodInfo: ext
        )
      }
      return nil

    case .genericEnum(let tplDefId, let args):
      if let extensions = genericExtensionMethods[context.methodOwner(of: selfType)],
         let ext = extensions.first(where: {
           $0.method.name == name
             && extensionTemplateFaceAllows($0)
             && $0.applies(toTypeArgs: args, context: context)
         })
      {
        return try resolveGenericExtensionMethod(
          baseType: selfType,
          templateName: Type.spelling(tplDefId),
          typeArgs: args,
          methodInfo: ext
        )
      }
      return nil

    case .pointer(let element):
      if let extensions = genericIntrinsicExtensionMethods[.builtin("Ptr")],
        let ext = extensions.first(where: { $0.method.name == name })
      {
        return try resolveIntrinsicExtensionMethod(
          baseType: selfType,
          templateName: "Ptr",
          typeArgs: [element],
          methodInfo: ext
        )
      }

      if let extensions = genericExtensionMethods[.builtin("Ptr")],
        let ext = extensions.first(where: { $0.method.name == name && $0.applies(toTypeArgs: [element], context: context) })
      {
        return try resolveGenericExtensionMethod(
          baseType: selfType,
          templateName: "Ptr",
          typeArgs: [element],
          methodInfo: ext
        )
      }
      return nil
    case .mutableWeakReference(let inner):
      if let extensions = genericIntrinsicExtensionMethods[.builtin("MutWeakRef")],
         let ext = extensions.first(where: { $0.method.name == name })
      {
        return try resolveIntrinsicExtensionMethod(
          baseType: selfType,
          templateName: "MutWeakRef",
          typeArgs: [inner],
          methodInfo: ext
        )
      }
      if let extensions = genericIntrinsicExtensionMethods[.builtin("WeakRef")],
         let ext = extensions.first(where: { $0.method.name == name })
      {
        return try resolveIntrinsicExtensionMethod(
          baseType: selfType,
          templateName: "WeakRef",
          typeArgs: [inner],
          methodInfo: ext
        )
      }
      if let extensions = genericExtensionMethods[.builtin("MutWeakRef")],
         let ext = extensions.first(where: { $0.method.name == name && $0.applies(toTypeArgs: [inner], context: context) })
      {
        return try resolveGenericExtensionMethod(
          baseType: selfType,
          templateName: "MutWeakRef",
          typeArgs: [inner],
          methodInfo: ext
        )
      }
      if let extensions = genericExtensionMethods[.builtin("WeakRef")],
         let ext = extensions.first(where: { $0.method.name == name && $0.applies(toTypeArgs: [inner], context: context) })
      {
        return try resolveGenericExtensionMethod(
          baseType: selfType,
          templateName: "WeakRef",
          typeArgs: [inner],
          methodInfo: ext
        )
      }
      return nil

    case .mutablePointer(let element):
      if let extensions = genericIntrinsicExtensionMethods[.builtin("MutPtr")],
         let ext = extensions.first(where: { $0.method.name == name })
      {
        return try resolveIntrinsicExtensionMethod(
          baseType: selfType,
          templateName: "MutPtr",
          typeArgs: [element],
          methodInfo: ext
        )
      }
      if let extensions = genericIntrinsicExtensionMethods[.builtin("Ptr")],
         let ext = extensions.first(where: { $0.method.name == name })
      {
        return try resolveIntrinsicExtensionMethod(
          baseType: selfType,
          templateName: "Ptr",
          typeArgs: [element],
          methodInfo: ext
        )
      }

      if let extensions = genericExtensionMethods[.builtin("MutPtr")],
         let ext = extensions.first(where: { $0.method.name == name && $0.applies(toTypeArgs: [element], context: context) })
      {
        return try resolveGenericExtensionMethod(
          baseType: selfType,
          templateName: "MutPtr",
          typeArgs: [element],
          methodInfo: ext
        )
      }
      if let extensions = genericExtensionMethods[.builtin("Ptr")],
         let ext = extensions.first(where: { $0.method.name == name && $0.applies(toTypeArgs: [element], context: context) })
      {
        return try resolveGenericExtensionMethod(
          baseType: selfType,
          templateName: "Ptr",
          typeArgs: [element],
          methodInfo: ext
        )
      }
      return nil

    case .int, .int8, .int16, .int32, .int64,
      .uint, .uint8, .uint16, .uint32, .uint64,
      .wrappingInt, .wrappingInt8, .wrappingInt16, .wrappingInt32, .wrappingInt64,
      .wrappingUInt, .wrappingUInt8, .wrappingUInt16, .wrappingUInt32, .wrappingUInt64,
      .float32, .float64,
      .bool:
      let typeName = selfType.description
      if let sym = try visibleDeclaredMethod(on: selfType, name: name) {
        return sym
      }
      if let extensions = genericExtensionMethods[context.methodOwner(of: selfType)],
         let ext = extensions.first(where: { $0.method.name == name && extensionTemplateFaceAllows($0) })
      {
        return try resolveGenericExtensionMethod(
          baseType: selfType,
          templateName: typeName,
          typeArgs: [],
          methodInfo: ext
        )
      }
      return nil

    default:
      return nil
    }
  }

  /// The owner's type-param constraints (`given[T: sendable] Box[T]: Trait`)
  /// are requirements on the BINDING, not formality: `Box[Unmarked]` must not
  /// match the template, or a non-sendable payload would launder through the
  /// conformance. Mirror of the bootstrap's owner-constraint loop in
  /// `compute_generic_trait_conformance_status` (concurrency-design.md
  /// §trait sendability). Shape bounds count alongside trait bounds.
  ///
  /// `nil` means the constraints hold. The bindings come from the recorded
  /// given's original `Type` (the conformance KEY erases parameter names into
  /// `anyGeneric`), matched against the actual receiver.
  func ownerConstraintStatus(matching pattern: ConformanceKey, actualSelfType: Type) -> NominalConformanceFailure? {
    for rec in recordedConformances where rec.traitDefId == pattern.traitDefId {
      guard !rec.ownerConstraints.isEmpty else { continue }
      var bindings: [String: Type] = [:]
      let names = Set(rec.typeParamNames)
      guard unifyGenericTypePattern(
        pattern: rec.selfType, actual: actualSelfType,
        typeParamNames: names, inferred: &bindings) else {
        continue
      }
      for name in rec.typeParamNames {
        guard let boundType = bindings[name],
              let constraints = rec.ownerConstraints[name] else { continue }
        for constraint in constraints {
          switch constraint {
          case .sendable:
            if !satisfiesSendableConstraint(boundType) {
              return .missingConstraint(boundType: boundType, constraint: constraint, paramName: name)
            }
          case .foreign:
            if !satisfiesForeignConstraint(boundType) {
              return .missingConstraint(boundType: boundType, constraint: constraint, paramName: name)
            }
          case .mutable:
            let mutable: Bool
            switch boundType {
            case .structure(let defId):
              mutable = context.isTypeMutable(defId) || context.isGenericStructTemplateMutable(defId)
            case .genericStruct(let templateDefId, _):
              mutable = templateDefId.isValid
                && (context.isTypeMutable(templateDefId) || context.isGenericStructTemplateMutable(templateDefId))
            default:
              mutable = false
            }
            if !mutable {
              return .missingConstraint(boundType: boundType, constraint: constraint, paramName: name)
            }
          case .trait(let defId, let traitName, let args):
            guard let resolvedArgs = try? args.map({
              try resolveTypeNodeWithSubstitution($0, substitution: bindings)
            }) else {
              continue
            }
            if case .genericParameter(let traitParamName) = boundType {
              if !hasTraitBound(traitParamName, traitName: traitName, traitTypeArgs: resolvedArgs) {
                return .missingConstraint(boundType: boundType, constraint: constraint, paramName: name)
              }
            } else if !hasNominalConformance(
              selfType: boundType,
              traitRef: canonicalTraitRef(traitName: traitName, traitDefId: defId, traitTypeArgs: resolvedArgs)
            ) {
              return .missingConstraint(boundType: boundType, constraint: constraint, paramName: name)
            }
          }
        }
      }
      return nil
    }
    return nil
  }

  private func unifyGenericTypePattern(
    pattern: Type,
    actual: Type,
    typeParamNames: Set<String>,
    inferred: inout [String: Type]
  ) -> Bool {
    switch pattern {
    case .genericParameter(let name) where typeParamNames.contains(name):
      if let existing = inferred[name] {
        return existing == actual
      }
      inferred[name] = actual
      return true

    case .reference(let pInner), .borrowedReference(let pInner), .mutableReference(let pInner), .mutableBorrowedReference(let pInner):
      guard let (_, actualInner) = pattern.compatibleIndirectionInners(with: actual) else {
        return false
      }
      return unifyGenericTypePattern(pattern: pInner, actual: actualInner, typeParamNames: typeParamNames, inferred: &inferred)

    case .weakReference(let pInner):
      switch actual {
      case .weakReference(let aInner), .mutableWeakReference(let aInner):
        return unifyGenericTypePattern(pattern: pInner, actual: aInner, typeParamNames: typeParamNames, inferred: &inferred)
      default:
        return false
      }
    case .mutableWeakReference(let pInner):
      guard case .mutableWeakReference(let aInner) = actual else { return false }
      return unifyGenericTypePattern(pattern: pInner, actual: aInner, typeParamNames: typeParamNames, inferred: &inferred)

    case .pointer(let pInner):
      switch actual {
      case .pointer(let aInner), .mutablePointer(let aInner):
        return unifyGenericTypePattern(pattern: pInner, actual: aInner, typeParamNames: typeParamNames, inferred: &inferred)
      default:
        return false
      }

    case .mutablePointer(let pInner):
      guard case .mutablePointer(let aInner) = actual else { return false }
      return unifyGenericTypePattern(pattern: pInner, actual: aInner, typeParamNames: typeParamNames, inferred: &inferred)

    case .genericStruct(let pDefId, let pArgs):
      // Compare DECLARATIONS. The pattern arm used to discard its DefId with
      // `_`, so the guard compared the actual's DefId to itself and accepted
      // any two templates. A read-only Slice pattern also accepts a MUTABLE
      // window (the pointer/reference rule: `!mutable || actual`).
      guard case .genericStruct(let aDefId, let aArgs) = actual,
            (pDefId == aDefId
             || (isSliceWindowTemplate(pDefId, isMutable: false)
                 && isSliceWindowTemplate(aDefId, isMutable: true))),
            pArgs.count == aArgs.count else { return false }
      for (pArg, aArg) in zip(pArgs, aArgs) {
        guard unifyGenericTypePattern(pattern: pArg, actual: aArg, typeParamNames: typeParamNames, inferred: &inferred) else {
          return false
        }
      }
      return true

    case .genericEnum(let pDefId, let pArgs):
      guard case .genericEnum(let aDefId, let aArgs) = actual,
            pDefId == aDefId,
            pArgs.count == aArgs.count else { return false }
      for (pArg, aArg) in zip(pArgs, aArgs) {
        guard unifyGenericTypePattern(pattern: pArg, actual: aArg, typeParamNames: typeParamNames, inferred: &inferred) else {
          return false
        }
      }
      return true

    case .function(let pParams, let pRet, _):
      guard case .function(let aParams, let aRet, _) = actual,
            pParams.count == aParams.count else { return false }
      for (pParam, aParam) in zip(pParams, aParams) {
        guard unifyGenericTypePattern(pattern: pParam.type, actual: aParam.type, typeParamNames: typeParamNames, inferred: &inferred) else {
          return false
        }
      }
      return unifyGenericTypePattern(pattern: pRet, actual: aRet, typeParamNames: typeParamNames, inferred: &inferred)

    default:
      return pattern == actual
    }
  }

  /// The trait type arguments a written conformance pairs with `selfType`.
  ///
  /// Unifies the conformance's own (possibly generic) receiver against the
  /// concrete one to bind its parameters, then substitutes them into the
  /// arguments it was written with.
  private func recordedTraitTypeArgs(selfType: Type, traitDefId: DefId) -> [Type]? {
    for rec in recordedConformances {
      guard rec.traitDefId == traitDefId else { continue }
      var inferred: [String: Type] = [:]
      guard unifyGenericTypePattern(
        pattern: rec.selfType,
        actual: selfType,
        typeParamNames: Set(rec.typeParamNames),
        inferred: &inferred
      ) else {
        continue
      }
      return rec.traitTypeArgs.map {
        SemaUtils.substituteType($0, substitution: inferred, context: context)
      }
    }
    return nil
  }

  func inferTraitTypeArgsForReceiver(_ receiverType: Type, traitName: String) throws -> [Type]? {
    guard let traitInfo = visibleTraitInfo(traitName) else {
      return nil
    }
    if traitInfo.typeParameters.isEmpty {
      return []
    }

    let traitMethods = try flattenedTraitMethods(traitName)
    let typeParamNames = traitInfo.typeParameters.map { $0.name }
    let typeParamNameSet = Set(typeParamNames)
    var inferred: [String: Type] = [:]

    for (_, sig) in traitMethods {
      guard let concreteMethod = try lookupDeclaredMethodDirect(on: receiverType, name: sig.name),
            case .function(let actualParams, let actualReturn, _) = concreteMethod.type else {
        continue
      }

      let expected: (params: [Parameter], ret: Type) = try withNewScope {
        try currentScope.defineType("Self", type: receiverType)
        for typeParam in traitInfo.typeParameters {
          let genericType: Type = .genericParameter(name: typeParam.name)
          currentScope.defineGenericParameter(typeParam.name, type: genericType)
          try currentScope.defineType(typeParam.name, type: genericType)
        }
        let params: [Parameter] = try sig.parameters.map { param in
          let t = try resolveTypeNode(param.type)
          return Parameter(type: t, kind: passKindForParameterType(t))
        }
        let ret = try resolveTypeNode(sig.returnType)
        return (params, ret)
      }

      guard expected.params.count == actualParams.count else {
        continue
      }

      var localInferred = inferred
      var ok = true
      for (expectedParam, actualParam) in zip(expected.params, actualParams) {
        if !unifyGenericTypePattern(
          pattern: expectedParam.type,
          actual: actualParam.type,
          typeParamNames: typeParamNameSet,
          inferred: &localInferred
        ) {
          ok = false
          break
        }
      }

      if ok {
        ok = unifyGenericTypePattern(
          pattern: expected.ret,
          actual: actualReturn,
          typeParamNames: typeParamNameSet,
          inferred: &localInferred
        )
      }

      if ok {
        inferred = localInferred
      }
    }

    let ordered = typeParamNames.compactMap { inferred[$0] }
    if ordered.count == typeParamNames.count {
      return ordered
    }

    // A parameter that appears only in another parameter's bound is invisible
    // in the trait's method signatures -- `Iterable[T, R Iterator[T]]`'s `T`
    // never shows up in `iterator(self) R`. The conformance was written with
    // both arguments, so read the missing ones from there.
    if let recorded = recordedTraitTypeArgs(selfType: receiverType, traitDefId: traitInfo.defId),
       recorded.count == typeParamNames.count {
      var merged = inferred
      for (name, arg) in zip(typeParamNames, recorded) where merged[name] == nil {
        merged[name] = arg
      }
      let all = typeParamNames.compactMap { merged[$0] }
      if all.count == typeParamNames.count {
        return all
      }
    }
    return nil
  }

  func lookupDeclaredMethod(on selfType: Type, name: String) throws -> Symbol? {
    if let direct = try lookupDeclaredMethodDirect(on: selfType, name: name) {
      return direct
    }

    var traitMatchedSymbols: [Symbol] = []
    // The bucket key is an OWNER IDENTITY; "is this a trait?" is answered from the
    // trait's declaration, and the trait's spelling is only used afterwards as a
    // display/re-resolution handle.
    for (owner, templates) in genericExtensionMethods {
      guard case .decl(let ownerDefId) = owner,
        let traitInfo = traits.values.first(where: { $0.defId == ownerDefId })
      else {
        continue
      }
      let traitName = traitInfo.name
      // METHOD FACE (§3.4): a trait tool member is that trait's method, and is
      // callable only when the trait is in scope here.
      guard traitInScope(traitInfo.defId) else {
        continue
      }
      guard let methodTemplate = templates.first(where: { $0.method.name == name }) else {
        continue
      }

      let inferredTraitArgs: [Type]? = try {
        if traitInfo.typeParameters.isEmpty {
          return []
        }
        return try inferTraitTypeArgsForReceiver(selfType, traitName: traitName)
      }()

      guard let traitArgs = inferredTraitArgs else {
        continue
      }
      guard hasNominalConformance(selfType: selfType, traitName: traitName, traitTypeArgs: traitArgs)
      else {
        continue
      }

      let resolved = try resolveGenericExtensionMethod(
        baseType: selfType,
        templateName: traitName,
        typeArgs: traitArgs,
        methodInfo: methodTemplate
      )
      receiverMethodDispatchByDefId[resolved.defId] = ReceiverMethodDispatchInfo(
        methodDefId: resolved.defId,
        methodName: name,
        owner: .extensionTemplate(ownerDefId: traitInfo.defId),
        conformanceTraitName: traitName,
        conformanceTraitDefId: traitInfo.defId
      )
      traitMatchedSymbols.append(resolved)
    }

    if traitMatchedSymbols.count > 1 {
      // The conflict is one problem among several the file may have; a call
      // site that trips over it is not the only thing worth saying.
      try handleError(SemanticError(.generic(
        "Ambiguous method '\(name)' for type '\(selfType.description)' via trait extensions"
      ), span: currentSpan))
    }
    if let matched = traitMatchedSymbols.first {
      return matched
    }

    return nil
  }

  private func makeExtensionTemplateMethodSymbol(
    _ method: MethodDeclaration,
    functionType: Type,
    sourceFile: String,
    modulePath: [String],
    packageID: String
  ) -> Symbol {
    if !method.typeParameters.isEmpty {
      // The symbol keeps the method's own parameters in its function type --
      // they bind at the call site -- so the names have to travel with it.
      context.methodTypeParameterNames[method.defId] = method.typeParameters.map { $0.name }
    }
    return context.createSymbol(
      name: method.name,
      modulePath: modulePath,
      sourceFile: sourceFile,
      type: functionType,
      kind: .function,
      access: method.access,
      span: currentSpan,
      packageID: packageID,
      isMutable: false,
      preferredDefId: method.defId
    )
  }
  
  /// Unify a receiver PATTERN against a concrete receiver argument. Thin
  /// wrapper over the registry's pure `ownerPatternUnifies`.
  private func unifyOwnerPattern(
    _ pattern: Type,
    _ actual: Type,
    _ substitution: inout [String: Type]
  ) -> Bool {
    return ownerPatternUnifies(pattern, actual, &substitution, context: context)
  }

  /// Resolves a generic extension method without instantiating it.
  /// Returns a symbol with the substituted function type and records an instantiation request.
  func resolveGenericExtensionMethod(
    baseType: Type,
    templateName: String,
    typeArgs: [Type],
    methodInfo: GenericExtensionMethodTemplate
  ) throws -> Symbol {
    let typeParams = methodInfo.typeParams
    let method = methodInfo.method
    
    // An instance-scoped template binds no owner parameters: its declared
    // arguments ARE the concrete instantiation, and no other instantiation
    // may reach it (member-not-found there, matching the universal lookup).
    // Owner arguments come in two shapes: a CONCRETE list (instance-scoped
    // `given Box[Int]`) that must match the receiver exactly, or the receiver
    // PATTERN of a generic given (`given[K, V, R] LazyView[Pair[K, V], R]`,
    // 2026-11-29 ruling) whose type parameters bind by unifying that pattern
    // against the receiver's arguments. An empty list is the legacy universal
    // shape and binds positionally.
    let ownerArgs = methodInfo.selfTypeArgs
    let ownerArgsArePattern = ownerArgs.contains { context.containsGenericParameter($0) }
    if !ownerArgs.isEmpty && !ownerArgsArePattern && ownerArgs != typeArgs {
      throw SemanticError(.generic("Member '\(methodInfo.method.name)' not found in type '\(baseType)'"))
    }

    // Create type substitution map
    var substitution: [String: Type] = [:]
    if ownerArgsArePattern {
      guard ownerArgs.count == typeArgs.count else {
        throw SemanticError.typeMismatch(
          expected: "\(ownerArgs.count) type arguments",
          got: "\(typeArgs.count)"
        )
      }
      for (patternArg, actualArg) in zip(ownerArgs, typeArgs) {
        guard unifyOwnerPattern(patternArg, actualArg, &substitution) else {
          throw SemanticError.typeMismatch(
            expected: patternArg.description,
            got: actualArg.description
          )
        }
      }
    } else if ownerArgs.isEmpty {
      // Legacy universal shape: the receiver's args ARE the given's type
      // parameters, positionally. An instance-scoped template (concrete
      // ownerArgs, `given Box[Int]`) binds no owner parameters at all.
      guard typeParams.count == typeArgs.count else {
        throw SemanticError.typeMismatch(
          expected: "\(typeParams.count) type arguments",
          got: "\(typeArgs.count)"
        )
      }
      for (i, param) in typeParams.enumerated() {
        substitution[param.name] = typeArgs[i]
      }
    }
    substitution["Self"] = baseType

    try enforceGenericConstraints(
      typeParameters: typeParams,
      args: typeParams.map { substitution[$0.name] ?? .genericParameter(name: $0.name) })
    
    // Resolve function type with explicit substitution, preferring declaration-time
    // checked types to avoid shadowing/lookup issues on original TypeNode.
    let functionType: Type
    if let checkedReturnType = methodInfo.checkedReturnType,
       let checkedParameters = methodInfo.checkedParameters {
      let returnType = SemaUtils.substituteType(checkedReturnType, substitution: substitution, context: context)
      let receiverMutable = isMutableNominalReceiverType(baseType)
      let params = checkedParameters.enumerated().map { index, param in
        let paramName = index < method.parameters.count ? method.parameters[index].name : ""
        let resolvedParamType = SemaUtils.substituteType(param.type, substitution: substitution, context: context)
        let paramType = adjustReceiverParameterType(
          paramName: paramName,
          resolvedType: resolvedParamType,
          receiverMutable: receiverMutable
        )
        return Parameter(
          type: paramType,
          kind: passKindForResolvedParameter(
            paramName: paramName,
            type: paramType,
            receiverMutable: receiverMutable)
        )
      }
      functionType = Type.function(parameters: params, returns: returnType, isSendable: false)
    } else {
      let returnType = try resolveTypeNodeWithSubstitution(method.returnType, substitution: substitution)
      let receiverMutable = isMutableNominalReceiverType(baseType)
      let params = try method.parameters.map { param -> Parameter in
        let resolvedParamType = try resolveTypeNodeWithSubstitution(param.type, substitution: substitution)
        let paramType = adjustReceiverParameterType(
          paramName: param.name,
          resolvedType: resolvedParamType,
          receiverMutable: receiverMutable
        )
        return Parameter(
          type: paramType,
          kind: passKindForResolvedParameter(
            paramName: param.name,
            type: paramType,
            receiverMutable: receiverMutable)
        )
      }
      functionType = Type.function(parameters: params, returns: returnType, isSendable: false)
    }
    
    // Record instantiation request if type args are concrete
    // Skip if method has method-level type parameters (will be recorded when method call is processed)
    if !typeArgs.contains(where: { context.containsGenericParameter($0) }) && method.typeParameters.isEmpty {
      recordInstantiation(InstantiationRequest(
        kind: .extensionMethod(
          templateName: templateName,
          baseType: baseType,
          template: methodInfo,
          typeArgs: typeArgs,
          methodTypeArgs: []
        ),
        sourceLine: currentLine,
        sourceFileName: currentFileName
      ))
    }
    
    let methodSymbol = makeExtensionTemplateMethodSymbol(
      method,
      functionType: functionType,
      sourceFile: methodInfo.sourceFile,
      modulePath: methodInfo.modulePath,
      packageID: methodInfo.packageID
    )
    registerReceiverStyleMethod(
      methodSymbol,
      parameters: method.parameters,
      declaredName: method.name,
      owner: (context.ownerDefId(of: baseType).map { ReceiverMethodOwner.extensionTemplate(ownerDefId: $0) }
        ?? .concreteType(ownerType: baseType)),
      conformanceTraitName: methodInfo.conformanceTraitName,
      conformanceTraitDefId: methodInfo.conformanceTraitDefId
    )
    return methodSymbol
  }
  
  /// Resolves an intrinsic extension method without instantiating it.
  func resolveIntrinsicExtensionMethod(
    baseType: Type,
    templateName: String,
    typeArgs: [Type],
    methodInfo: (typeParams: [TypeParameterDecl], method: IntrinsicMethodDeclaration)
  ) throws -> Symbol {
    let (typeParams, method) = methodInfo
    
    guard typeParams.count == typeArgs.count else {
      throw SemanticError.typeMismatch(
        expected: "\(typeParams.count) type arguments",
        got: "\(typeArgs.count)"
      )
    }

    try enforceGenericConstraints(typeParameters: typeParams, args: typeArgs)
    
    // Create type substitution map
    var substitution: [String: Type] = [:]
    for (i, param) in typeParams.enumerated() {
      substitution[param.name] = typeArgs[i]
    }
    substitution["Self"] = baseType
    
    // Resolve function type with explicit substitution to avoid scope shadowing
    // by genericParameters with the same name (e.g., method-level T).
    let returnType = try resolveTypeNodeWithSubstitution(method.returnType, substitution: substitution)
    let receiverMutable = isMutableNominalReceiverType(baseType)
    let params = try method.parameters.map { param -> Parameter in
      let resolvedParamType = try resolveTypeNodeWithSubstitution(param.type, substitution: substitution)
      let paramType = adjustReceiverParameterType(
        paramName: param.name,
        resolvedType: resolvedParamType,
        receiverMutable: receiverMutable
      )
      return Parameter(
        type: paramType,
        kind: passKindForResolvedParameter(
          paramName: param.name,
          type: paramType,
          receiverMutable: receiverMutable)
      )
    }
    let functionType = Type.function(parameters: params, returns: returnType, isSendable: false)
    
    let methodSymbol = makeMethodSymbol(
      name: method.name,
      type: functionType,
      access: method.access,
      ownerKey: methodLabelKey(baseType),
      typeParameters: method.typeParameters
    )
    registerReceiverStyleMethod(
      methodSymbol,
      parameters: method.parameters,
      declaredName: method.name,
      owner: (context.ownerDefId(of: baseType).map { ReceiverMethodOwner.extensionTemplate(ownerDefId: $0) }
        ?? .concreteType(ownerType: baseType))
    )
    return methodSymbol
  }

  /// Result type for resolving a generic method with explicit type arguments
  struct GenericMethodResolutionResult {
    let methodSymbol: Symbol
    let methodType: Type
    let typeArgs: [Type]?
    let methodTypeArgs: [Type]
    /// If non-nil, this is a trait method placeholder that should be resolved at monomorphization time
    let traitName: String?
    /// The trait's DECLARATION, taken from the bound that supplied the method.
    /// `traitName` is display only -- re-deriving the identity from it looks up
    /// whichever trait of that spelling is registered first.
    let traitDefId: DefId?
    let parameterMeta: [(name: String, named: Bool, defaultValue: ExpressionNode?)]?

    init(
      methodSymbol: Symbol,
      methodType: Type,
      typeArgs: [Type]?,
      methodTypeArgs: [Type],
      traitName: String? = nil,
      traitDefId: DefId? = nil,
      parameterMeta: [(name: String, named: Bool, defaultValue: ExpressionNode?)]? = nil
    ) {
      self.methodSymbol = methodSymbol
      self.methodType = methodType
      self.typeArgs = typeArgs
      self.methodTypeArgs = methodTypeArgs
      self.traitName = traitName
      self.traitDefId = traitDefId
      self.parameterMeta = parameterMeta
    }
  }

  /// Resolves a generic method with explicit method-level type arguments.
  /// This is used for the `obj.[Type]method(args)` syntax.
  func resolveGenericMethodWithExplicitTypeArgs(
    baseType: Type,
    methodName: String,
    methodTypeArgs: [Type]
  ) throws -> GenericMethodResolutionResult {
    // Handle generic parameter case - look up method in trait bounds
    if case .genericParameter(let paramName) = baseType {
      return try resolveGenericMethodOnGenericParameter(
        paramName: paramName,
        baseType: baseType,
        methodName: methodName,
        methodTypeArgs: methodTypeArgs
      )
    }
    
    // Determine the template name and type args from the base type
    let templateName: String
    let typeArgs: [Type]
    
    switch baseType {
    case .genericStruct(let tplDefId, let args):
      templateName = Type.spelling(tplDefId)
      typeArgs = args
    case .genericEnum(let tplDefId, let args):
      templateName = Type.spelling(tplDefId)
      typeArgs = args
    case .structure(let defId):
      // Non-generic struct - extract base name
      let name = context.getName(defId) ?? ""
      templateName = context.getTemplateName(defId) ?? name
      typeArgs = context.getTypeArguments(defId) ?? []
    case .`enum`(let defId):
      // Non-generic enum - extract base name
      let name = context.getName(defId) ?? ""
      templateName = context.getTemplateName(defId) ?? name
      typeArgs = context.getTypeArguments(defId) ?? []
    case .pointer(let element):
      templateName = "Ptr"
      typeArgs = [element]
    case .mutablePointer(let element):
      templateName = "MutPtr"
      typeArgs = [element]
    case .int:
      templateName = "Int"
      typeArgs = []
    case .int8:
      templateName = "Int8"
      typeArgs = []
    case .int16:
      templateName = "Int16"
      typeArgs = []
    case .int32:
      templateName = "Int32"
      typeArgs = []
    case .int64:
      templateName = "Int64"
      typeArgs = []
    case .uint:
      templateName = "UInt"
      typeArgs = []
    case .uint8:
      templateName = "UInt8"
      typeArgs = []
    case .uint16:
      templateName = "UInt16"
      typeArgs = []
    case .uint32:
      templateName = "UInt32"
      typeArgs = []
    case .uint64:
      templateName = "UInt64"
      typeArgs = []
    case .wrappingInt:
      templateName = "WrappingInt"
      typeArgs = []
    case .wrappingInt8:
      templateName = "WrappingInt8"
      typeArgs = []
    case .wrappingInt16:
      templateName = "WrappingInt16"
      typeArgs = []
    case .wrappingInt32:
      templateName = "WrappingInt32"
      typeArgs = []
    case .wrappingInt64:
      templateName = "WrappingInt64"
      typeArgs = []
    case .wrappingUInt:
      templateName = "WrappingUInt"
      typeArgs = []
    case .wrappingUInt8:
      templateName = "WrappingUInt8"
      typeArgs = []
    case .wrappingUInt16:
      templateName = "WrappingUInt16"
      typeArgs = []
    case .wrappingUInt32:
      templateName = "WrappingUInt32"
      typeArgs = []
    case .wrappingUInt64:
      templateName = "WrappingUInt64"
      typeArgs = []
    case .float32:
      templateName = "Float32"
      typeArgs = []
    case .float64:
      templateName = "Float64"
      typeArgs = []
    case .bool:
      templateName = "Bool"
      typeArgs = []
    default:
      throw SemanticError(.generic("Cannot call generic method on type \(baseType)"), span: currentSpan)
    }

    // Look up the method in generic extension methods
    guard let extensions = genericExtensionMethods[context.methodOwner(of: baseType)] else {
      throw SemanticError(.generic("No extension methods found for type \(templateName)"), span: currentSpan)
    }
    
    guard let methodInfo = extensions.first(where: { $0.method.name == methodName }) else {
      throw SemanticError(.generic("Method '\(methodName)' not found on type \(templateName)"), span: currentSpan)
    }

    try enforceGenericConstraints(typeParameters: methodInfo.typeParams, args: typeArgs)
    
    let method = methodInfo.method
    let methodTypeParams = method.typeParameters
    
    // Validate method type argument count
    guard methodTypeParams.count == methodTypeArgs.count else {
      throw SemanticError.typeMismatch(
        expected: "\(methodTypeParams.count) method type arguments",
        got: "\(methodTypeArgs.count)"
      )
    }
    
    // Validate method type argument constraints
    try enforceGenericConstraints(typeParameters: methodTypeParams, args: methodTypeArgs)
    
    // Create type substitution map
    var substitution: [String: Type] = [:]
    for (i, param) in methodInfo.typeParams.enumerated() {
      substitution[param.name] = typeArgs[i]
    }
    for (i, param) in methodTypeParams.enumerated() {
      substitution[param.name] = methodTypeArgs[i]
    }
    substitution["Self"] = baseType
    
    // Resolve function type with substitution
    let functionType = try withNewScope {
      for (paramName, paramType) in substitution {
        try currentScope.defineType(paramName, type: paramType)
      }
      let receiverMutable = isMutableNominalReceiverType(baseType)
      let selfBindingType = adjustReceiverParameterType(
        paramName: "self",
        resolvedType: baseType,
        receiverMutable: receiverMutable
      )
      currentScope.define("self", selfBindingType, mutable: receiverMutable)
      
      let returnType = try resolveTypeNode(method.returnType)
      let params = try method.parameters.map { param -> Parameter in
        let resolvedParamType = try resolveTypeNode(param.type)
        let paramType = adjustReceiverParameterType(
          paramName: param.name,
          resolvedType: resolvedParamType,
          receiverMutable: receiverMutable
        )
        return Parameter(
          type: paramType,
          kind: passKindForResolvedParameter(
            paramName: param.name,
            type: paramType,
            receiverMutable: receiverMutable)
        )
      }
      
      return Type.function(parameters: params, returns: returnType, isSendable: false)
    }
    
    // Record instantiation request if all type args are concrete
    let allTypeArgs = typeArgs + methodTypeArgs
    if !allTypeArgs.contains(where: { context.containsGenericParameter($0) }) {
      recordInstantiation(InstantiationRequest(
        kind: .extensionMethod(
          templateName: templateName,
          baseType: baseType,
          template: methodInfo,
          typeArgs: typeArgs,
          methodTypeArgs: methodTypeArgs
        ),
        sourceLine: currentLine,
        sourceFileName: currentFileName
      ))
    }
    
    let methodSymbol = makeExtensionTemplateMethodSymbol(
      method,
      functionType: functionType,
      sourceFile: methodInfo.sourceFile,
      modulePath: methodInfo.modulePath,
      packageID: methodInfo.packageID
    )
    
    return GenericMethodResolutionResult(
      methodSymbol: methodSymbol,
      methodType: functionType,
      typeArgs: typeArgs.isEmpty ? nil : typeArgs,
      methodTypeArgs: methodTypeArgs,
      parameterMeta: method.parameters.map {
        (name: $0.name, named: $0.named, defaultValue: $0.defaultValue)
      }
    )
  }
  
  /// Resolves a generic method call on a generic parameter type.
  /// This handles the case where we call a generic method on a type parameter
  /// that has trait bounds defining the method.
  private func resolveGenericMethodOnGenericParameter(
    paramName: String,
    baseType: Type,
    methodName: String,
    methodTypeArgs: [Type]
  ) throws -> GenericMethodResolutionResult {
    // Look up trait bounds for this generic parameter
    guard let bounds = genericTraitBounds[paramName] else {
      throw SemanticError(.generic("Type parameter \(paramName) has no trait bounds"), span: currentSpan)
    }
    
    // Search for the method in all trait bounds
    for traitConstraint in bounds {
      let traitName = traitConstraint.baseName
      let methods = try flattenedTraitMethods(traitName)
      if let sig = methods[methodName] {
        // Found the method - check if it has method-level type parameters
        let methodTypeParams = sig.typeParameters
        
        // Validate method type argument count
        guard methodTypeParams.count == methodTypeArgs.count else {
          throw SemanticError.typeMismatch(
            expected: "\(methodTypeParams.count) method type arguments",
            got: "\(methodTypeArgs.count)"
          )
        }
        
        // Validate method type argument constraints
        try enforceGenericConstraints(typeParameters: methodTypeParams, args: methodTypeArgs)
        
        // Create type substitution map for method type parameters
        var substitution: [String: Type] = [:]
        for (i, param) in methodTypeParams.enumerated() {
          substitution[param.name] = methodTypeArgs[i]
        }
        
        // Resolve function type with substitution
        let functionType = try withNewScope {
          // Bind Self to the generic parameter type
          let normalizedSelfType: Type
          if let (inner, _) = referenceTypeComponents(baseType) {
            normalizedSelfType = inner
          } else {
            normalizedSelfType = baseType
          }
          try currentScope.defineType("Self", type: normalizedSelfType)
          
          // Bind trait type parameters to their actual type arguments
          // For example, for [T]Iterator with constraint [A]Iterator, bind T -> A
          if let traitInfo = visibleTraitInfo(traitName) {
            if case .trait(_, _, let argNodes) = traitConstraint {
              for (i, typeParam) in traitInfo.typeParameters.enumerated() {
                if i < argNodes.count {
                  let argType = try resolveTypeNode(argNodes[i])
                  try currentScope.defineType(typeParam.name, type: argType)
                }
              }
            }
          }
          
          // Bind method type parameters
          for (paramName, paramType) in substitution {
            try currentScope.defineType(paramName, type: paramType)
          }
          
          let returnType = try resolveTypeNode(sig.returnType)
          let params = try sig.parameters.map { param -> Parameter in
            let paramType = try resolveTypeNode(param.type)
            return Parameter(type: paramType, kind: passKindForParameterType(paramType))
          }
          
          return Type.function(parameters: params, returns: returnType, isSendable: false)
        }
        
        // Create a placeholder symbol without __trait_ prefix
        // The traitName field in the result indicates this is a trait method placeholder
        let methodSymbol = makeMethodSymbol(
          name: methodName,
          type: functionType,
          access: sig.access,
          ownerKey: methodName
        )
        recordTraitPlaceholderInstantiation(
          baseType: baseType,
          methodName: methodName,
          methodTypeArgs: methodTypeArgs
        )
        
        return GenericMethodResolutionResult(
          methodSymbol: methodSymbol,
          methodType: functionType,
          typeArgs: nil,
          methodTypeArgs: methodTypeArgs,
          traitName: traitName,
          traitDefId: resolveBound(traitConstraint).defId,
          parameterMeta: sig.parameters.map {
            (name: $0.name, named: $0.named, defaultValue: $0.defaultValue)
          }
        )
      }
    }
    
    throw SemanticError(.generic("Method '\(methodName)' not found in trait bounds of \(paramName)"), span: currentSpan)
  }

  enum BuiltinSubscriptKind {
    case string
    case list(element: Type)
    case deque(element: Type)
    case dict(key: Type, value: Type)
    case frozenList(element: Type)
    case frozenDict(key: Type, value: Type)
    case pointer(element: Type, mutable: Bool)
    case fixedArray(size: Int64, element: Type)
    /// Slice windows (slice-design): std's `Slice` / `MutSlice`.
    case slice(element: Type, mutable: Bool)
  }

  func builtinSubscriptBaseType(_ type: Type) -> Type {
    switch type {
    case .reference(let inner), .mutableReference(let inner),
         .borrowedReference(let inner), .mutableBorrowedReference(let inner):
      return inner
    default:
      return type
    }
  }

  /// What `base[i]` means for `base`.
  ///
  /// Subscripting is built in for std's `String`/`List`/`Deque`/`Dict`/
  /// `FrozenList`/`FrozenDict` and for raw pointers. The frozen forms are
  /// READ ONLY: they carry no `__index_slot`, so a frozen subscript can never
  /// become a write target. Which std type is meant is a question about the
  /// DECLARATION identity -- a user type also named `List` does not get
  /// subscripting.
  func resolveBuiltinSubscriptKind(baseType: Type) -> BuiltinSubscriptKind? {
    let unwrapped = builtinSubscriptBaseType(baseType)
    switch unwrapped {
    case .structure(let defId):
      if context.isStdNominal(defId, context.stdStringDefId) {
        return .string
      }
      if let typeArgs = context.getTypeArguments(defId), !typeArgs.isEmpty {
        if context.isStdNominal(defId, context.stdListTemplateDefId), typeArgs.count == 1 {
          return .list(element: typeArgs[0])
        }
        if context.isStdNominal(defId, context.stdDequeTemplateDefId), typeArgs.count == 1 {
          return .deque(element: typeArgs[0])
        }
        if context.isStdNominal(defId, context.stdDictTemplateDefId), typeArgs.count == 2 {
          return .dict(key: typeArgs[0], value: typeArgs[1])
        }
        if context.isStdNominal(defId, context.stdFrozenListTemplateDefId), typeArgs.count == 1 {
          return .frozenList(element: typeArgs[0])
        }
        if context.isStdNominal(defId, context.stdFrozenDictTemplateDefId), typeArgs.count == 2 {
          return .frozenDict(key: typeArgs[0], value: typeArgs[1])
        }
        if context.isStdNominal(defId, context.stdSliceTemplateDefId), typeArgs.count == 1 {
          return .slice(element: typeArgs[0], mutable: false)
        }
        if context.isStdNominal(defId, context.stdMutSliceTemplateDefId), typeArgs.count == 1 {
          return .slice(element: typeArgs[0], mutable: true)
        }
      }
      return nil
    case .genericStruct(let templateDefId, let args):
      if context.isStdNominal(templateDefId, context.stdListTemplateDefId), args.count == 1 {
        return .list(element: args[0])
      }
      if context.isStdNominal(templateDefId, context.stdDequeTemplateDefId), args.count == 1 {
        return .deque(element: args[0])
      }
      if context.isStdNominal(templateDefId, context.stdDictTemplateDefId), args.count == 2 {
        return .dict(key: args[0], value: args[1])
      }
      if context.isStdNominal(templateDefId, context.stdFrozenListTemplateDefId), args.count == 1 {
        return .frozenList(element: args[0])
      }
      if context.isStdNominal(templateDefId, context.stdFrozenDictTemplateDefId), args.count == 2 {
        return .frozenDict(key: args[0], value: args[1])
      }
      if context.isStdNominal(templateDefId, context.stdSliceTemplateDefId), args.count == 1 {
        return .slice(element: args[0], mutable: false)
      }
      if context.isStdNominal(templateDefId, context.stdMutSliceTemplateDefId), args.count == 1 {
        return .slice(element: args[0], mutable: true)
      }
      return nil
    case .pointer(let element):
      return .pointer(element: element, mutable: false)
    case .mutablePointer(let element):
      return .pointer(element: element, mutable: true)
    case .fixedArray(let size, let element):
      return .fixedArray(size: size, element: element)
    default:
      return nil
    }
  }

  /// The element place of a fixed-array subscript: `*((T*)&base + i)`. The
  /// wrapper struct's first member is the bare C array, so the wrapper's
  /// address IS the data pointer; this rides the pointer arithmetic lowering
  /// and the resulting unsafe-deref is a place inside the array's storage.
  /// (Bounds are unchecked here, as for `*T`.)
  func buildFixedArrayElementPlace(
    base: TypedExpressionNode,
    index: TypedExpressionNode,
    span: SourceSpan
  ) throws -> TypedExpressionNode {
    guard case .fixedArray(let size, let element) = builtinSubscriptBaseType(base.type) else {
      throw SemanticError(.generic("Fixed array subscript requires a fixed array base"), span: span)
    }
    // A non-integer index has no ordering to check and no C arithmetic to
    // ride: reject it here instead of handing it to the walk below (which
    // would emit `ptr + double`-shaped C). Anchored at the subscript, like
    // every other subscript diagnostic.
    if index.type != .error && index.type != .never && !isIntegerType(index.type) {
      throw SemanticError(.generic(
        "Fixed array index must be an integer, got \(index.type.description)"), span: span)
    }
    let checkedIndex = try wrapFixedArrayIndexWithBoundsCheck(index: index, length: size, span: span)
    let ptrOfBase: TypedExpressionNode = .ptrExpression(
      expression: base, type: .mutablePointer(element: builtinSubscriptBaseType(base.type)))
    let dataPtr = TypedExpressionNode.castExpression(
      expression: ptrOfBase, type: .mutablePointer(element: element), span: span)
    let offsetExpr: TypedExpressionNode = .arithmeticExpression(
      left: dataPtr, op: .plus, right: checkedIndex, type: .mutablePointer(element: element), span: span)
    return .unsafeDerefExpression(expression: offsetExpr, type: element)
  }

  /// A fixed array indexes into the array's own storage, so a numeric
  /// subscript is bounds-checked before the pointer walk: `a[i]` evaluates the
  /// index once, panics when it is not in `0..<N`, and hands the checked value
  /// to the element place. Reads, writes and compound writes all pass through the
  /// place, so the check covers every form.
  ///
  /// The desugar is `block { let tmp = index; if tmp < 0 or tmp >= N then
  /// panic(...); tmp }` for signed index widths (`if tmp >= N` alone for
  /// unsigned ones) -- ordinary typed code, with the panic call typed the
  /// way user code's is, so no phase below sema knows the check exists. Raw
  /// pointers stay unchecked on purpose (`*T` walking is the unsafe escape
  /// hatch).
  private func wrapFixedArrayIndexWithBoundsCheck(
    index: TypedExpressionNode,
    length: Int64,
    span: SourceSpan
  ) throws -> TypedExpressionNode {
    // A failed or diverging index has no value to check; it has its own
    // diagnostic and must not cascade here.
    if index.type == .error || index.type == .never {
      return index
    }
    // The check panics through the ordinary `panic`. `--no-std` has no such
    // function: there the subscript stays the unchecked pointer walk it was.
    guard currentScope.lookupWithInfo("panic", sourceFile: currentSourceFile) != nil else {
      return index
    }
    let panicCall = try inferCallExpression(
      callee: .identifier("panic", span: span),
      arguments: [
        CallArg(expression: .stringLiteral(
          "Fixed array index out of bounds: length \(length)", span: span))
      ])
    let tmpSymbol = nextSynthSymbol(prefix: "arr_idx", type: index.type)
    let upperBoundViolated = TypedExpressionNode.comparisonExpression(
      left: .variable(identifier: tmpSymbol),
      op: .greaterEqual,
      right: .integerLiteral(value: String(length), type: index.type),
      type: .bool)
    // A signed index can also arrive below zero: the guard is
    // `tmp < 0 or tmp >= N` there, plain `tmp >= N` for the unsigned widths
    // (where the lower half is vacuous and would only earn a C "always
    // false" warning).
    let condition: TypedExpressionNode
    switch index.type {
    case .int, .int8, .int16, .int32, .int64,
         .wrappingInt, .wrappingInt8, .wrappingInt16, .wrappingInt32, .wrappingInt64:
      let belowZero = TypedExpressionNode.comparisonExpression(
        left: .variable(identifier: tmpSymbol),
        op: .less,
        right: .integerLiteral(value: "0", type: index.type),
        type: .bool)
      condition = .orExpression(left: belowZero, right: upperBoundViolated, type: .bool)
    default:
      condition = upperBoundViolated
    }
    let guardStatement = TypedStatementNode.ifStatement(
      condition: condition,
      thenBranch: .blockExpression(
        statements: [.expression(panicCall)], tailExpression: nil, type: .never),
      elseBranch: nil)
    return .blockExpression(
      statements: [
        .variableDeclaration(identifier: tmpSymbol, value: index, mutable: false),
        guardStatement,
      ],
      tailExpression: .variable(identifier: tmpSymbol),
      type: index.type)
  }

  /// The element slot of a built-in subscript: `xs.__index_slot(i)` wrapped in
  /// a deref place. Reads and writes go through the slot pointer --
  /// member-access semantics, no element copy in and out. The bounds/lookup
  /// panic lives inside the slot helper.
  func buildBuiltinSubscriptSlotPlace(
    base: TypedExpressionNode,
    args: [TypedExpressionNode]
  ) throws -> TypedExpressionNode {
    let slotPtr = try buildBuiltinSubscriptHelperCall(base: base, args: args, helperName: "__index_slot")
    let elementType: Type
    switch slotPtr.type {
    case .mutablePointer(let element), .pointer(let element):
      elementType = element
    default:
      elementType = .error
    }
    // The slot points INTO the base temporary. When the helper call bound an
    // rvalue base in a let-block, the block's scope exit drops that base --
    // so the load through the slot has to happen inside the block tail, before
    // the drops. (The block result assignment copies the element first.)
    if case .blockExpression(let statements, let tail, _) = slotPtr, let tailExpr = tail {
      return .blockExpression(
        statements: statements,
        tailExpression: .unsafeDerefExpression(expression: tailExpr, type: elementType),
        type: elementType)
    }
    return .unsafeDerefExpression(expression: slotPtr, type: elementType)
  }

  func buildBuiltinSubscriptHelperCall(
    base: TypedExpressionNode,
    args: [TypedExpressionNode],
    helperName: String
  ) throws -> TypedExpressionNode {
    let lookupType = builtinSubscriptBaseType(base.type)
    guard let method = try lookupDeclaredMethod(on: lookupType, name: helperName) else {
      throw SemanticError(.generic(
        "Missing builtin subscript helper '\(helperName)' for type '\(lookupType)'"
      ), span: currentSpan)
    }
    guard case .function(let params, let returns, _) = method.type else {
      fatalError("builtin subscript helper must be a function")
    }

    if args.count != params.count - 1 {
      throw SemanticError.invalidArgumentCount(
        function: helperName,
        expected: params.count - 1,
        got: args.count
      )
    }

    let baseIsRvalue = base.valueCategory == .rvalue
    let tempSym = baseIsRvalue ? nextSynthSymbol(prefix: "temp_sub", type: base.type) : nil
    let resolvedBase: TypedExpressionNode = {
      if let tempSym {
        return .variable(identifier: tempSym)
      }
      return base
    }()

    var finalBase = resolvedBase
    if let firstParam = params.first, firstParam.type != resolvedBase.type {
      if let flavorConversion = makeReferenceFlavorConversion(resolvedBase, expectedType: firstParam.type) {
        finalBase = flavorConversion
      } else if canWidenMutableReference(resolvedBase, expectedType: firstParam.type) {
        finalBase = resolvedBase
      } else if let implicitRef = try makeImplicitReference(resolvedBase, expectedType: firstParam.type) {
        finalBase = implicitRef
      } else if let implicitDeref = makeImplicitDereference(resolvedBase, expectedType: firstParam.type) {
        finalBase = implicitDeref
      } else if firstParam.type != .error && resolvedBase.type != .error {
        throw SemanticError.typeMismatch(
          expected: firstParam.type.description,
          got: resolvedBase.type.description
        )
      }
    }

    var coercedArgs = args
    for i in 0..<coercedArgs.count {
      let param = params[i + 1]
      coercedArgs[i] = try coerceLiteral(coercedArgs[i], to: param.type)
      if coercedArgs[i].type != .error && param.type != .error && coercedArgs[i].type != param.type {
        throw SemanticError.typeMismatch(
          expected: param.type.description,
          got: coercedArgs[i].type.description
        )
      }
    }

    let callee: TypedExpressionNode = .methodReference(
      base: finalBase,
      method: method,
      typeArgs: nil,
      methodTypeArgs: nil,
      type: method.type
    )
    let call: TypedExpressionNode = .call(
      callee: callee,
      arguments: coercedArgs,
      type: returns
    )

    if let tempSym {
      return .makeLetBlock(
        identifier: tempSym,
        value: base,
        body: call,
        type: returns
      )
    }

    return call
  }

  func resolveSubscript(base: TypedExpressionNode, args: [TypedExpressionNode], expectedType: Type? = nil, span: SourceSpan = .unknown) throws
    -> TypedExpressionNode
  {
    let type = base.type
    let structType = builtinSubscriptBaseType(type)

    if case .pointer(let element) = structType {
      guard args.count == 1 else {
        throw SemanticError.invalidArgumentCount(function: "pointer subscript", expected: 1, got: args.count)
      }
      var index = args[0]
      index = try coerceLiteral(index, to: .int)
      if index.type != .int && index.type != .error {
        throw SemanticError.typeMismatch(expected: "Int", got: index.type.description)
      }
      let ptrExpr: TypedExpressionNode
      switch type {
      case .reference, .mutableReference:
        ptrExpr = .derefExpression(expression: base, type: structType)
      default:
        ptrExpr = base
      }
      let offsetExpr: TypedExpressionNode = .arithmeticExpression(
        left: ptrExpr, op: .plus, right: index, type: structType, span: span)
      // §C A2: pointer indexing does not check bounds (unlike `[N]T`).
      try requireUnsafeOperation(at: span, UnsafeMessages.pointerSubscript)
      return .unsafeDerefExpression(expression: offsetExpr, type: element)
    }
    if case .mutablePointer(let element) = structType {
      guard args.count == 1 else {
        throw SemanticError.invalidArgumentCount(function: "pointer subscript", expected: 1, got: args.count)
      }
      var index = args[0]
      index = try coerceLiteral(index, to: .int)
      if index.type != .int && index.type != .error {
        throw SemanticError.typeMismatch(expected: "Int", got: index.type.description)
      }
      let ptrExpr: TypedExpressionNode
      switch type {
      case .reference, .mutableReference:
        ptrExpr = .derefExpression(expression: base, type: structType)
      default:
        ptrExpr = base
      }
      let offsetExpr: TypedExpressionNode = .arithmeticExpression(
        left: ptrExpr, op: .plus, right: index, type: structType, span: span)
      try requireUnsafeOperation(at: span, UnsafeMessages.pointerSubscript)
      return .unsafeDerefExpression(expression: offsetExpr, type: element)
    }

    guard let builtinKind = resolveBuiltinSubscriptKind(baseType: base.type) else {
      throw SemanticError(.generic(
        "subscript is only supported for String, List, Deque, Dict, FrozenList, FrozenDict, fixed arrays, and pointer types"
      ), span: span)
    }

    if let expectedType {
      switch expectedType {
      case .reference, .mutableReference:
        switch builtinKind {
        case .pointer, .list, .deque, .dict, .slice(_, true):
          // The element slot is addressable storage (the container's own), so
          // a reference to it is fine -- unlike a get result copy.
          break
        case .fixedArray:
          // The element place is addressable storage (the array's own), so a
          // reference to it is fine -- unlike collection get results.
          break
        case .string:
          throw SemanticError(.generic("Collection subscript results are values, not addressable references"), span: currentSpan)
        case .frozenList, .frozenDict, .slice(_, false):
          // A frozen subscript yields a value copy (the read-only
          // `__index_get` path) and is never an addressable place -- same
          // treatment as `String`, without the borrow.
          throw SemanticError(.generic("Frozen subscript is not addressable"), span: span)
        }
      default:
        break
      }
    }

    switch builtinKind {
    case .string:
      return try buildBuiltinSubscriptHelperCall(base: base, args: args, helperName: "__index_get")
    case .frozenList, .frozenDict:
      // Read-only subscript: the `__index_get` value path, same as `String`.
      return try buildBuiltinSubscriptHelperCall(base: base, args: args, helperName: "__index_get")
    case .slice(let element, _):
      // `s[i]` / `s[a..<b]` (slice-design): the key's type picks the helper.
      _ = element
      if args.count == 1,
         case .genericEnum(let rangeDef, _) = args[0].type,
         context.isStdNominal(rangeDef, context.stdRangeTemplateDefId) {
        return try buildBuiltinSubscriptHelperCall(base: base, args: args, helperName: "__index_range")
      }
      return try buildBuiltinSubscriptHelperCall(base: base, args: args, helperName: "__index_get")
    case .list, .deque, .dict:
      return try buildBuiltinSubscriptSlotPlace(base: base, args: args)
    case .fixedArray:
      guard args.count == 1 else {
        throw SemanticError.invalidArgumentCount(function: "subscript", expected: 1, got: args.count)
      }
      var index = args[0]
      index = try coerceLiteral(index, to: .int)
      return try buildFixedArrayElementPlace(base: base, index: index, span: span)
    case .pointer:
      fatalError("pointer subscript should have returned above")
    }
  }

  /// Infers a trait object method call (dynamic dispatch through vtable).
  /// The receiver is always the trait object reference; the vtable wrapper handles
  /// self by-value vs self-ref distinction at the C level.
  func inferTraitObjectMethodCall(
    base: TypedExpressionNode,
    traitName: String,
    methodName: String,
    params: [Parameter],
    returns: Type,
    arguments: [ExpressionNode]
  ) throws -> TypedExpressionNode {
    // Identity: the receiver's trait-object type carries the trait's
    // DECLARATION. Resolving the trait from its SPELLING
    // (`visibleTraitInfo(traitName)?.defId`) picks whichever trait of that
    // name is registered first -- with two `Tag` traits in two modules that is
    // the wrong one, and the MIR verifier rejects the call for its receiver
    // not matching its own trait metadata.
    guard let traitDefId = traitObjectDeclId(of: base.type) else {
      throw SemanticError(
        .generic("Trait method '\(methodName)' called on a non-trait-object receiver"),
        span: currentSpan
      )
    }
    let methodIndex = try vtableMethodIndex(traitDefId: traitDefId, methodName: methodName)

    // For trait object method calls, the receiver is passed as-is to the vtable dispatch.
    // The vtable wrapper handles the conversion from trait object to concrete type internally.
    // Do NOT coerce the receiver through the normal chain (which would create a deref expression
    // that breaks the trait object dispatch in codegen).
    let materializedReceiver: (symbol: Symbol, value: TypedExpressionNode)? = nil
    var finalBase = base

    // Type-check arguments (skip self parameter)
    var typedArguments: [TypedExpressionNode] = []
    for (arg, param) in zip(arguments, params.dropFirst()) {
      var typedArg = try inferTypedExpression(arg, expectedType: param.type)
      typedArg = try coerceLiteral(typedArg, to: param.type)
      if typedArg.type != param.type {
        if let flavorConversion = makeReferenceFlavorConversion(typedArg, expectedType: param.type) {
          typedArg = flavorConversion
        } else if canWidenMutableReference(typedArg, expectedType: param.type) {
          // ref mutable → ref widening: pass through unchanged
        } else {
          throw SemanticError.typeMismatch(
            expected: param.type.description,
            got: typedArg.type.description
          )
        }
      }
      typedArguments.append(typedArg)
    }

    let call: TypedExpressionNode = .traitMethodCall(
      receiver: finalBase,
      traitName: traitName,
      traitDefId: traitDefId,
      methodName: methodName,
      methodIndex: methodIndex,
      arguments: typedArguments,
      type: returns
    )
    return wrapReceiverMaterialization(materializedReceiver, body: call, type: returns)
  }

  // The intrinsics whose DECLARATIONS hide them from code outside the std
  // package (`spawn_parallel` is `protected`; `alloc_bytes` is module-internal
  // to `std/string`): raw-name dispatch must not hand them out where their
  // declarations would not resolve -- as if undeclared, the §3.3 rule the
  // access filter enforces for ordinary lookup. Falling through produces
  // exactly the undeclared-name diagnostic and still finds a caller's OWN
  // same-named declaration, which the dispatch must not hijack. Mirrored in
  // koralc's `nonpublic_intrinsic_names_contain`.
  private static let nonpublicIntrinsicNames: Set<String> = [
    "alloc_bytes", "spawn_parallel", "spawn_concurrent", "alloc_block", "empty_block",
  ]

  func checkIntrinsicCall(name: String, arguments: [ExpressionNode]) throws
    -> TypedExpressionNode?
  {
    // unsafe 契约准入（docs/design/unsafe-design.md §C1）：`let unsafe intrinsic`
    // 的调用需要 unsafe 上下文；派发按名，标记登记同键。
    if context.isUnsafeIntrinsicName(name) {
      try requireUnsafeOperation(at: currentSpan, UnsafeMessages.unsafeCall(name))
    }
    if !isStdPackageID(currentPackageID), Self.nonpublicIntrinsicNames.contains(name) {
      return nil
    }
    switch name {
    case "alloc_memory":
      guard arguments.count == 1 else {
        throw SemanticError.invalidArgumentCount(function: name, expected: 1, got: arguments.count)
      }
      // Handle generics? [T]alloc_memory
      // The parser doesn't pass generic args here directly in Call expression?
      // Wait, explicit generic call .generic(fn, args) is distinct from call?
      // In AST, Call is (callee, arguments). If callee is .generic(base, args), we catch it in generic instantiation.
      // But for intrinsic alloc_memory, we might need to know T.
      // Let's assume Koral's `[Int]alloc_memory(2)` resolves to `alloc_memory` with a generic instance.
      // If `alloc_memory` is defined as `intrinsic let [T]alloc_memory...`, standard resolution might find it.
      // But we want to bypass that.
      // Strategy: If `callee` is `identifier`, and `currentScope` has `alloc_memory`, it's the generic template.
      // We need to support `[Int]alloc_memory(...)`.
      // If so, `callee` is NOT `identifier`, it is `generic(base, args)`.
      // `inferTypedExpression` handles `.generic` by instantiating.
      // We should intercept `generic` too or let it instantiate and then check the name?
      // If we let it instantiate, we get a function. Then we call it.
      // So `callee` will be a `TypedExpressionNode`? No, `callee` in `checkIntrinsicCall` is `ExpressionNode` (identifier).
      return nil  // handled in generic inst for now or handled after resolution?

    case "compare_memory":
      guard arguments.count == 3 else {
        throw SemanticError.invalidArgumentCount(function: name, expected: 3, got: arguments.count)
      }
      let a = try inferTypedExpression(arguments[0])
      let b = try inferTypedExpression(arguments[1])
      let count = try inferTypedExpression(arguments[2])
      return .intrinsicCall(.compareMemory(a: a, b: b, count: count))

    case "alloc_bytes":
      guard arguments.count == 1 else {
        throw SemanticError.invalidArgumentCount(function: name, expected: 1, got: arguments.count)
      }
      let len = try inferTypedExpression(arguments[0])
      return .intrinsicCall(.allocString(len: len, resultType: builtinBytesType()))

    case "init_memory":
      guard arguments.count == 2 else {
        throw SemanticError.invalidArgumentCount(function: name, expected: 2, got: arguments.count)
      }
      let ptr = try inferTypedExpression(arguments[0])
      let elementType: Type
      switch ptr.type {
      case .pointer(let resolvedElement), .mutablePointer(let resolvedElement):
        elementType = resolvedElement
      default:
        throw SemanticError(.generic("cannot use * on non-pointer type"))
      }
      var val = try inferTypedExpression(arguments[1])
      val = try coerceLiteral(val, to: elementType)
      if val.type != elementType {
        throw SemanticError.typeMismatch(
          expected: elementType.description, got: val.type.description)
      }
      return .intrinsicCall(.initMemory(ptr: ptr, val: val))

    case "deinit_memory":
      guard arguments.count == 1 else {
        throw SemanticError.invalidArgumentCount(function: name, expected: 1, got: arguments.count)
      }
      let ptr = try inferTypedExpression(arguments[0])
      guard case .mutablePointer = ptr.type else {
        throw SemanticError(.generic("cannot use * on non-pointer type"))
      }
      return .intrinsicCall(.deinitMemory(ptr: ptr))

    case "take_memory":
      guard arguments.count == 1 else {
        throw SemanticError.invalidArgumentCount(function: name, expected: 1, got: arguments.count)
      }
      let ptr = try inferTypedExpression(arguments[0])
      guard case .mutablePointer(let elementType) = ptr.type else {
        throw SemanticError(.generic("cannot use * on non-pointer type"))
      }
      try requireDerefablePointee(elementType, operation: "take_memory", spelledType: "*mutable")
      return .intrinsicCall(.takeMemory(ptr: ptr))

    case "spawn_parallel", "spawn_concurrent":
      guard arguments.count == 4 else {
        throw SemanticError.invalidArgumentCount(function: name, expected: 4, got: arguments.count)
      }
      let outHandle = try inferTypedExpression(arguments[0])
      let outTid = try inferTypedExpression(arguments[1])
      let closure = try inferTypedExpression(arguments[2])
      let stackSize = try inferTypedExpression(arguments[3])
      // Validate types
      guard case .mutablePointer(.pointer(.uint8)) = outHandle.type else {
        throw SemanticError(.generic("\(name): first argument must be *mutable *UInt8"), span: arguments[0].span)
      }
      guard case .mutablePointer(.uint64) = outTid.type else {
        throw SemanticError(.generic("\(name): second argument must be *mutable UInt64"), span: arguments[1].span)
      }
      guard case .function(let params, let ret, _) = closure.type,
            params.isEmpty, ret == .void else {
        throw SemanticError(.generic("\(name): third argument must be () -> Void"))
      }
      guard stackSize.type == .uint64 else {
        throw SemanticError(.generic("\(name): fourth argument must be UInt64"))
      }
      if name == "spawn_concurrent" {
        return .intrinsicCall(.spawnConcurrent(outHandle: outHandle, outTid: outTid, closure: closure, stackSize: stackSize))
      }
      return .intrinsicCall(.spawnParallel(outHandle: outHandle, outTid: outTid, closure: closure, stackSize: stackSize))



    default: return nil
    }
  }

}
