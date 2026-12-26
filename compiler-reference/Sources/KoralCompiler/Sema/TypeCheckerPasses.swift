import Foundation

// MARK: - Multi-pass Type Checking Extension
// This extension contains Pass 1/2/3 logic and module symbol building.

extension TypeChecker {

  private func validateValueTypeFieldMutability(
    typeName: String,
    isMutableType: Bool,
    parameters: [(name: String, type: TypeNode, mutable: Bool, access: AccessModifier, named: Bool, defaultValue: ExpressionNode?)],
    span: SourceSpan
  ) throws {
    guard !isMutableType else {
      return
    }
    if let mutableField = parameters.first(where: { $0.mutable }) {
      throw SemanticError(
        .invalidMutableFieldInValueType(type: typeName, field: mutableField.name),
        span: span
      )
    }
  }

  private func containsNeverType(_ type: Type) -> Bool {
    switch type {
    case .never:
      return true
    case .function(let parameters, let returns, _):
      return parameters.contains { containsNeverType($0.type) } || containsNeverType(returns)
    case .reference(let inner),
         .mutableReference(let inner),
         .borrowedReference(let inner),
         .mutableBorrowedReference(let inner),
         .pointer(let inner),
         .mutablePointer(let inner),
         .weakReference(let inner),
         .mutableWeakReference(let inner):
      return containsNeverType(inner)
    case .genericStruct(_, let args), .genericEnum(_, let args), .traitObject(_, let args, _):
      return args.contains(where: containsNeverType)
    default:
      return false
    }
  }
  
  private func assertNoBorrowedReferenceType(
    _ type: Type,
    context description: String,
    span: SourceSpan
  ) throws {
    guard !type.containsBorrowedReference else {
      throw SemanticError(.generic("\(description) cannot contain borrowed `ref` / `ref mutable` types: '\(type)'"), span: span)
    }
  }

  private func assertNoNeverType(
    _ type: Type,
    context description: String,
    span: SourceSpan
  ) throws {
    guard !containsNeverType(type) else {
      throw SemanticError(.generic("\(description) cannot contain Never type: '\(type)'"), span: span)
    }
  }

  private func validateCompilerDropSignature(
    params: [Symbol],
    returnType: Type,
    selfType: Type
  ) throws {
    // A `type foreign` value is C's: codegen copies it with plain C assignment
    // and drops it as a no-op, so a `drop` here would silently never run.
    // Refuse it instead of lying. (Opaque foreign handles too.)
    switch selfType {
    case .structure(let selfDefId):
      if context.isForeignStruct(selfDefId) {
        throw SemanticError(.generic("Foreign type cannot implement Drop"), span: currentSpan)
      }
    case .opaque:
      throw SemanticError(.generic("Foreign type cannot implement Drop"), span: currentSpan)
    default:
      break
    }
    try validateDropTargetLayout(selfType)
    // Only accept: drop(self) — self is the receiver, type is SelfType.
    // Each part of that signature is a separate requirement, so each gets its
    // own sentence. Routing these through `invalidOperation` rendered them as
    // `... between types  and `: the template wants two type names and these
    // have none.
    guard params.count == 1 else {
      throw SemanticError(.generic("drop must have exactly one parameter"))
    }
    let paramType = params[0].type
    let paramName = context.getName(params[0].defId) ?? ""

    if paramName != "self" {
      throw SemanticError(
        .generic("drop parameter must be named 'self', got '\(paramName)'"))
    }
    guard paramType == selfType else {
      throw SemanticError(
        .generic(
          "drop parameter must have type '\(selfType)', got '\(paramType)'"))
    }
    if returnType != .void {
      throw SemanticError(.generic("drop must return Void"))
    }
  }

  /// `self` in a `drop` body may only be the receiver of a field access or a
  /// method call. Everything else would let a dying object outlive its own
  /// destructor. See `docs/guide/document.md` "Drop".
  private func validateDropBodyEscape(body: ExpressionNode) throws {
    if let span = dropSelfEscapeSpan(body) {
      throw SemanticError(
        .generic(
          "'self' cannot escape a drop body: it may only be the receiver of a field access or a method call"
        ), span: span)
    }
  }

  /// Drop 的清理动作只住 ARC 层（2026-11-08 定案）：`type`（值名义）承诺
  /// 无身份、同字段值可互换，用户 drop 体会让构造身份从析构计数里漏出来；
  /// 且真正的值语义（拷贝=字段 retain/release）下 drop 次数会绑定编译器
  /// 的共享/拷贝决策。清理由合成的字段 release 承担，析构只住
  /// `type mutable`。
  private func validateDropTargetLayout(_ selfType: Type) throws {
    // foreign / opaque 由 "Foreign type cannot implement Drop" 诊断负责，
    // 这里只管名义类型的布局规则。
    switch selfType {
    case .structure(let defId):
      if context.isForeignStruct(defId) { return }
    case .opaque:
      return
    default:
      break
    }
    var isNominalTarget = false
    var isMutableTarget = true
    switch selfType {
    case .structure(let defId), .`enum`(let defId):
      isNominalTarget = true
      isMutableTarget = context.isTypeMutable(defId)
    case .genericStruct(let tplDefId, _), .genericEnum(let tplDefId, _):
      if tplDefId.isValid {
        isNominalTarget = true
        isMutableTarget = context.isGenericStructTemplateMutable(tplDefId)
      }
    default:
      break
    }
    if isNominalTarget && !isMutableTarget {
      throw SemanticError(.generic("Only a 'type mutable' can implement Drop"), span: currentSpan)
    }
  }

  private func markExplicitDropConformanceTarget(_ type: Type) {
    switch type {
    case .structure(let defId), .`enum`(let defId), .opaque(let defId):
      context.setExplicitDrop(defId)
    case .genericStruct(let templateDefId, _):
      if templateDefId.isValid {
        context.setExplicitDrop(templateDefId)
      }
    case .genericEnum(let templateDefId, _):
      if templateDefId.isValid {
        context.setExplicitDrop(templateDefId)
      }
    default:
      break
    }
  }

  private func signatureVisibilityLevel(_ access: AccessModifier) -> Int {
    switch access {
    case .private:
      return 0
    case .internal:
      return 1
    case .protected:
      return 2
    case .public:
      return 3
    }
  }

  private func firstSignatureVisibilityViolation(
    in type: Type,
    requiredAccess: AccessModifier
  ) -> (name: String, access: AccessModifier)? {
    switch type {
    case .structure(let defId), .enum(let defId), .opaque(let defId):
      guard let typeAccess = context.getAccess(defId),
            signatureVisibilityLevel(typeAccess) < signatureVisibilityLevel(requiredAccess)
      else {
        return nil
      }
      return (context.getName(defId) ?? type.description, typeAccess)
    case .reference(let inner),
         .mutableReference(let inner),
         .borrowedReference(let inner),
         .mutableBorrowedReference(let inner),
         .pointer(let inner),
         .mutablePointer(let inner),
         .weakReference(let inner),
         .mutableWeakReference(let inner):
      return firstSignatureVisibilityViolation(in: inner, requiredAccess: requiredAccess)
    case .function(let parameters, let returns, _):
      for parameter in parameters {
        if let violation = firstSignatureVisibilityViolation(in: parameter.type, requiredAccess: requiredAccess) {
          return violation
        }
      }
      return firstSignatureVisibilityViolation(in: returns, requiredAccess: requiredAccess)
    case .genericStruct(_, let args), .genericEnum(_, let args), .traitObject(_, let args, _):
      for arg in args {
        if let violation = firstSignatureVisibilityViolation(in: arg, requiredAccess: requiredAccess) {
          return violation
        }
      }
      return nil
    default:
      return nil
    }
  }

  private func validateSignatureTypeVisibility(
    symbolName: String,
    symbolAccess: AccessModifier,
    signatureTypes: [Type],
    span: SourceSpan
  ) throws {
    guard symbolAccess != .private else {
      return
    }

    for type in signatureTypes {
      if let violation = firstSignatureVisibilityViolation(in: type, requiredAccess: symbolAccess) {
        throw SemanticError(
          .generic("\(symbolAccess) symbol '\(symbolName)' uses \(violation.access) type '\(violation.name)' in its signature"),
          span: span
        )
      }
    }
  }

  private func declaredDefIdForCurrentGlobal(name: String, access: AccessModifier) -> DefId? {
    let lookupSourceFile = access == .private ? currentSourceFile : nil
    return defIdMap.lookup(modulePath: currentModulePath, name: name, sourceFile: lookupSourceFile)
  }

  private func declaredGenericFunctionTemplateDefIdForCurrentGlobal(
    name: String,
    access: AccessModifier
  ) -> DefId? {
    let lookupSourceFile = access == .private ? currentSourceFile : nil
    return defIdMap.lookup(modulePath: currentModulePath, name: name, sourceFile: lookupSourceFile)
  }

  private func isFunctionDefConflictingInCurrentDecl(
    existingDefId: DefId,
    access: AccessModifier,
    sourceFile: String,
    expectedDefId: DefId?
  ) -> Bool {
    if let expectedDefId, existingDefId == expectedDefId {
      return false
    }

    guard let existingModulePath = defIdMap.getModulePath(existingDefId),
          existingModulePath == currentModulePath else {
      return false
    }

    if access == .private {
      return defIdMap.getSourceFile(existingDefId) == sourceFile
    }

    return true
  }

  private func hasConflictingGlobalDefinition(
    name: String,
    access: AccessModifier,
    sourceFile: String,
    ownDefId: DefId? = nil
  ) -> Bool {
    // A `let` pre-binds its own name at registration (the compile-time
    // accessor); that binding is the declaration's own name slot, never a
    // conflict. Two `let`s of one name are caught by the registration claim.
    if access == .private {
      guard let defId = currentScope.lookup(name, sourceFile: sourceFile) else {
        return false
      }
      return defId != ownDefId
    }

    guard let existing = currentScope.lookupWithInfo(name) else {
      return false
    }

    if existing.modulePath != currentModulePath {
      return false
    }

    return existing.defId != ownDefId
  }

  /// Performs type checking on the AST and returns the TypeCheckerOutput.
  /// The output contains:
  /// - The typed program with all declarations type-checked
  /// - The collected instantiation requests for deferred monomorphization
  /// - The registry of generic templates for the Monomorphizer
  public func check() throws -> TypeCheckerOutput {
    switch self.ast {
    case .program(let allNodes):
      // Enable diagnostic collection before parser-surface validation.
      instantiationRequests.removeAll()
      collectErrors = true
      clearDiagnostics()

      let normalized: [GlobalNode]
      var testDeclarations: [TestDeclarationRecord] = []
      do {
        normalized = try normalizeTestDeclarations(
          allNodes, records: &testDeclarations)
      } catch let error as SemanticError {
        try? handleError(error)
        throw diagnosticCollector
      }
      // 从 GlobalNode 中过滤出非 using 声明的节点
      let declarations = normalized.filter { node in
        if case .usingDeclaration = node { return false }
        return true
      }
      
      // === PASS 1: Collect all type definitions using NameCollector ===
      // NameCollector collects all types, traits, and function names,
      // allocates DefIds for each definition.
      
      // Run NameCollector
      var nameCollectorOutput: NameCollectorOutput?
      do {
        let output = try runNameCollector(allNodes: normalized, declarations: declarations)
        nameCollectorOutput = output
        // Store the NameCollector output for potential use by later passes
        self.nameCollectorOutput = output
        self.defIdMap = output.defIdMap
      } catch let error as SemanticError {
        try? handleError(error)
      }

      // A name-collection rejection stops the pipeline here. The declaration
      // it rejected does not exist for the later passes to look at, and every
      // downstream complaint would be about the consequences of that, not
      // about a second mistake. This is the same gate the bootstrap compiler
      // draws after its name pass.
      if hasCollectedErrors {
        throw diagnosticCollector
      }

      // TRAIT NAMES must be bound BEFORE TypeResolver: a signature like
      // `given[T Any] Stack[T] as Default` resolves its trait name while its
      // signature is collected. Binding afterwards is what made std's
      // `Default` unnameable from `std.container` once the unqualified
      // fallback went away.
      //
      // Only the trait-name binding moves up. The rest of import registration
      // -- collision reporting, type and symbol bindings -- needs the source
      // map and scope that the later passes build, and stays where it was.
      registerTraitNameBindings()

      // === PASS 2: Resolve type signatures using TypeResolver ===
      // TypeResolver resolves type members and function signatures,
      // builds complete type information, registers given method signatures,
      // and builds module symbols.
      
      // Run TypeResolver
      var typeResolverOutput: TypeResolverOutput?
      if let nameCollectorOutput {
        do {
          let output = try runTypeResolver(nameCollectorOutput: nameCollectorOutput)
          typeResolverOutput = output
          // Store the TypeResolver output for potential use by later passes
          self.typeResolverOutput = output
        } catch let error as SemanticError {
          try? handleError(error)
        }
      }
      
      // === PASS 3: Check function bodies using BodyChecker ===
      // BodyChecker checks function bodies and expressions,
      // performs type inference, generates typed AST,
      // and collects generic instantiation requests.
      
      // Run BodyChecker
      if let typeResolverOutput {
        do {
          try registerExplicitModuleImports()
        } catch let error as SemanticError {
          try? handleError(error)
        }
        try validateTestDeclarationSignatures(testDeclarations)
        do {
          let output = try runBodyChecker(typeResolverOutput: typeResolverOutput)
          // Store the BodyChecker output for potential use by later stages
          self.bodyCheckerOutput = output
        } catch let error as SemanticError {
          try? handleError(error)
        }
      }
      
      guard let bodyCheckerOutput = self.bodyCheckerOutput else {
        if hasCollectedErrors {
          throw diagnosticCollector
        }
        throw SemanticError(.generic("BodyChecker output missing"), span: currentSpan)
      }
      
      // Build the typed program
      let program = bodyCheckerOutput.typedAST
      
      // Build the generic template registry
      // Separate concrete types into structs and enums
      let allConcreteTypes = currentScope.getAllConcreteTypes()
      var concreteStructs: [String: Type] = [:]
      var concreteEnums: [String: Type] = [:]
      for (name, type) in allConcreteTypes {
        switch type {
        case .structure:
          concreteStructs[name] = type
        case .`enum`:
          concreteEnums[name] = type
        default:
          break
        }
      }
      
      let registry = GenericTemplateRegistry(
        structTemplates: currentScope.getAllGenericStructTemplates(),
        enumTemplates: currentScope.getAllGenericEnumTemplates(),
        functionTemplates: currentScope.getAllGenericFunctionTemplates(),
        extensionMethods: genericExtensionMethods,
        intrinsicExtensionMethods: genericIntrinsicExtensionMethods,
        traits: traits,
        traitDeclsByDefId: traitDeclsByDefId,
        concreteExtensionMethods: extensionMethods,
        intrinsicGenericTypes: intrinsicGenericTypes,
        intrinsicGenericFunctions: intrinsicGenericFunctions,
        concreteStructTypes: concreteStructs,
        concreteEnumTypes: concreteEnums,
        receiverMethodDispatch: receiverMethodDispatchByDefId
      )

      if hasCollectedErrors {
        throw diagnosticCollector
      }

      return TypeCheckerOutput(
        program: program,
        instantiationRequests: bodyCheckerOutput.instantiationRequests,
        genericTemplates: registry,
        conformanceWitnesses: conformanceWitnesses,
        context: context
      )
    }
  }

  /// Strip the parser-only marker after checking every declaration constraint
  /// that must be independent of the resolved `Test`/`Result` identities.
  private func normalizeTestDeclarations(
    _ nodes: [GlobalNode],
    records: inout [TestDeclarationRecord]
  ) throws -> [GlobalNode] {
    var normalized: [GlobalNode] = []
    for (index, node) in nodes.enumerated() {
      guard case .testDeclaration(
        let declaration, let explicitAccess, let forbiddenModifiers, _, let testSpan
      ) = node else {
        normalized.append(node)
        continue
      }

      normalized.append(declaration)
      if let modifier = forbiddenModifiers.first {
        throw SemanticError(
          .generic("'#test' function declaration cannot be '\(modifier)'"),
          span: testSpan)
      }
      guard case .globalFunctionDeclaration(
        let name, let typeParameters, let parameters, let returnType, _, _,
        let isUnsafe, let span, let nameSpan
      ) = declaration else {
        throw SemanticError(
          .generic("'#test' must be followed by a 'let' function declaration"),
          span: testSpan)
      }
      if name == "main" {
        throw SemanticError(
          .generic("'#test' function cannot be named 'main'"),
          span: nameSpan)
      }
      if let explicitAccess {
        throw SemanticError(
          .generic("'#test' function '\(name)' cannot have access modifier '\(explicitAccess)'"),
          span: span)
      }
      if !typeParameters.isEmpty {
        throw SemanticError(
          .generic("'#test' function '\(name)' cannot be generic"),
          span: nameSpan)
      }
      if isUnsafe {
        throw SemanticError(
          .generic("'#test' function '\(name)' cannot be 'unsafe'"),
          span: nameSpan)
      }
      guard parameters.count == 1 else {
        throw SemanticError(
          .generic("'#test' function '\(name)' must have exactly one parameter"),
          span: span)
      }
      records.append(TestDeclarationRecord(
        node: declaration,
        name: name,
        parameters: parameters,
        returnType: returnType,
        sourceInfo: nodeSourceInfoMap[index],
        span: span,
        nameSpan: nameSpan
      ))
    }
    return normalized
  }

  private func validateTestDeclarationSignatures(
    _ declarations: [TestDeclarationRecord]
  ) throws {
    for declaration in declarations {
      let info = declaration.sourceInfo
      let oldFileName = currentFileName
      let oldSourceFile = currentSourceFile
      let oldModulePath = currentModulePath
      let oldPackageID = currentPackageID
      let oldTestMode = currentTestMode
      currentFileName = info?.sourceFile ?? userFileName
      currentSourceFile = info?.sourceFile ?? userFileName
      currentModulePath = info?.modulePath ?? []
      currentPackageID = info?.packageID ?? ""
      currentTestMode = info?.testMode ?? false
      defer {
        currentFileName = oldFileName
        currentSourceFile = oldSourceFile
        currentModulePath = oldModulePath
        currentPackageID = oldPackageID
        currentTestMode = oldTestMode
      }

      let parameterType: Type
      let returnType: Type
      do {
        parameterType = try resolveTypeNode(declaration.parameters[0].type)
        returnType = try resolveTypeNode(declaration.returnType)
      } catch {
        continue
      }

      let isTestingType: Bool
      if case .structure(let defId) = parameterType {
        isTestingType = defIdMap.getModulePath(defId) == ["Std", "Testing"]
          && defIdMap.getName(defId) == "Test"
      } else {
        isTestingType = false
      }
      if !isTestingType {
        try handleError(SemanticError(
          .generic("'#test' function '\(declaration.name)' parameter type must be 'std/testing.Test'"),
          span: declaration.parameters[0].type.span))
      }

      if stdResultInner(returnType) != .void {
        try handleError(SemanticError(
          .generic("'#test' function '\(declaration.name)' return type must be exactly 'Result[Void]'"),
          span: declaration.returnType.span))
      }

      let defId = defIdMap.lookup(
        modulePath: currentModulePath,
        name: declaration.name,
        sourceFile: nil)
      if let defId, isTestingType, stdResultInner(returnType) == .void {
        context.markTestRoot(defId)
      }
    }
  }
  
  /// Everything a module can name as a trait without saying so, plus what its
  /// `using` brings in. Must run before TypeResolver. See the call site.
  private func registerTraitNameBindings() {
    registerPreludeTraitNames()
    guard let importGraph else {
      return
    }

    // A `using` that names a trait binds it under THIS module's spelling,
    // renamed or not. Resolved through the TARGET module's own key -- the
    // unqualified index cannot say which `Tag` the target exported.
    //
    // `moduleSymbols` is not built yet at this point (it is a later pass), so
    // the trait is reached from the trait registry rather than from the
    // module's public-symbol table.
    for symbolImport in importGraph.symbolImports {
      guard let decl = traitDeclared(in: symbolImport.target, named: symbolImport.originalSymbol) else { continue }
      // An explicit list is not a hole in the access rule (§3.3): only
      // `public` and `protected` traits travel, exactly like the batch
      // path below. A name that cannot be imported is not in the file's scope
      // to begin with, so its use is refused just like an un-imported one.
      guard let access = defIdMap.getAccess(decl.defId), access == .public || access == .protected else { continue }
      registerImportedTraitName(localName: symbolImport.symbol, defId: decl.defId, modulePath: symbolImport.module)
    }

    // A batch import (`using "std";`) has no symbol edges -- the spelling is
    // the target's own for every member. Bind every importable trait the
    // target declares, reached by DECLARATION so the table the batch edge is
    // indexed by cannot miss it.
    for edge in importGraph.edges where edge.kind == .batchImport {
      for decl in traitDeclsByDefId.values {
        guard decl.modulePath == edge.target else { continue }
        guard let access = defIdMap.getAccess(decl.defId), access == .public || access == .protected else { continue }
        // `{ not a, ... }` drops a name and `{ a as b, ... }` re-spells it (§3.3).
        guard let localName = batchFilterLocalName(edge.filter, name: decl.name) else { continue }
        registerImportedTraitName(localName: localName, defId: decl.defId, modulePath: edge.source)
      }
    }

  }

  private func registerExplicitModuleImports() throws {
    registerTraitNameBindings()
    guard let importGraph else {
      return
    }

    for edge in importGraph.edges where edge.kind == .batchImport {
      guard let sourceFile = edge.sourceFile else { continue }
      let targetKey = edge.target.joined(separator: ".")
      guard let moduleInfo = moduleSymbols[targetKey] else { continue }
      let sourcePackageID = packageID(forSourceFile: sourceFile)

      for name in moduleInfo.publicTypes.keys.sorted() {
        // `{ not a, ... }` drops a name and `{ a as b, ... }` re-spells it (§3.3).
        guard let localName = batchFilterLocalName(edge.filter, name: name) else { continue }
        guard let type = moduleInfo.publicTypes[name] else { continue }
        guard canImportType(type, intoPackageID: sourcePackageID) else { continue }
        try checkImportNameCollision(
          name: localName,
          bound: nominalTypeId(type),
          sourceFile: sourceFile,
          fromModule: edge.target,
          span: edge.span,
          isImportAll: true,
          isType: true
        )
        if currentScope.lookupType(localName, sourceFile: sourceFile) == nil {
          try currentScope.definePrivateType(localName, sourceFile: sourceFile, type: type)
        }
      }
      for name in moduleInfo.publicSymbols.keys.sorted() {
        // `{ not a, ... }` drops a name and `{ a as b, ... }` re-spells it (§3.3).
        guard let localName = batchFilterLocalName(edge.filter, name: name) else { continue }
        guard let symbol = moduleInfo.publicSymbols[name] else { continue }
        guard canImportSymbol(symbol, intoPackageID: sourcePackageID) else { continue }
        try checkImportNameCollision(
          name: localName,
          bound: symbol.defId,
          sourceFile: sourceFile,
          fromModule: edge.target,
          span: edge.span,
          isImportAll: true,
          isType: isTypeSymbol(symbol)
        )
        try registerImportedSymbol(
          name: localName,
          symbol: symbol,
          sourceModulePath: edge.source,
          sourceFile: sourceFile
        )
      }
    }

    for symbolImport in importGraph.symbolImports {
      guard let sourceFile = symbolImport.sourceFile else { continue }
      let targetKey = symbolImport.target.joined(separator: ".")
      guard let moduleInfo = moduleSymbols[targetKey] else { continue }

      let originalName = symbolImport.originalSymbol
      let localName = symbolImport.symbol
      let sourcePackageID = packageID(forSourceFile: sourceFile)

      if let importedType = moduleInfo.publicTypes[originalName],
         canImportType(importedType, intoPackageID: sourcePackageID) {
        // The identity of the imported NAME. A trait is not a nominal, so
        // `nominalTypeId` says nil for it and two nils read as "different
        // declarations" -- which made the type and symbol passes report a
        // collision with each other for the same import.
        try checkImportNameCollision(
          name: localName,
          bound: nominalTypeId(importedType) ?? importedTraitDefId(importedType),
          sourceFile: sourceFile,
          fromModule: symbolImport.target,
          span: symbolImport.span,
          isImportAll: false,
          isType: true
        )
        if currentScope.lookupType(localName, sourceFile: sourceFile) == nil {
          try currentScope.definePrivateType(localName, sourceFile: sourceFile, type: importedType)
        }
        // A TRAIT imported under any spelling is still a trait under that
        // spelling: the reader writes `Tag` or `Tag as AlphaTag` and then uses
        // it as a bound or a trait-object type. Binding only the TYPE left the
        // spelling invisible to trait lookup (`visibleTraitInfo("AlphaTag")`
        // found nothing), so an imported trait could not be named at all.
        // Register the same declaration under the local spelling -- the DefId
        // is unchanged, so a rename is a spelling and identity is unaffected.
        //
        // The access rule still applies (§3.3): only `public` and
        // `protected` declarations travel, exactly like the batch loop.
        let boundDefId = nominalTypeId(importedType) ?? importedTraitDefId(importedType)
        if let boundAccess = defIdMap.getAccess(boundDefId), boundAccess == .public || boundAccess == .protected {
          registerImportedTraitName(localName: localName, defId: boundDefId, modulePath: symbolImport.module)
        }
      }

      if let importedSymbol = moduleInfo.publicSymbols[originalName] {
        guard canImportSymbol(importedSymbol, intoPackageID: sourcePackageID) else { continue }
        try checkImportNameCollision(
          name: localName,
          bound: importedSymbol.defId,
          sourceFile: sourceFile,
          fromModule: symbolImport.target,
          span: symbolImport.span,
          isImportAll: false,
          isType: isTypeSymbol(importedSymbol)
        )
        try registerImportedSymbol(
          name: localName,
          symbol: importedSymbol,
          sourceModulePath: symbolImport.module,
          sourceFile: sourceFile
        )
      }
    }
  }

  private func isTypeSymbol(_ symbol: Symbol) -> Bool {
    if case .type = symbol.kind { return true }
    return false
  }

  private func nominalTypeId(_ t: Type) -> DefId? {
    switch t {
    case .structure(let id), .enum(let id), .opaque(let id): return id
    default: return nil
    }
  }

  /// The prelude is a real import -- one the language writes for you -- so it
  /// OWNS its names exactly like a written `using` does. Without this, an
  /// import could quietly take `List` or `Eq` away from the reader.
  ///
  /// Reaches the DECLARATION through `defIdMap`, not through `moduleSymbols`:
  /// generic templates and intrinsic types never land in the public-symbol
  /// table, and `List` is exactly the name worth protecting.
  private func preludeDeclaration(named name: String) -> DefId? {
    if let cached = preludeDeclarationCache[name] {
      return cached
    }
    if preludeDeclarationMisses.contains(name) {
      return nil
    }
    let resolved = resolvePreludeDeclaration(named: name)
    if let resolved {
      preludeDeclarationCache[name] = resolved
    } else {
      preludeDeclarationMisses.insert(name)
    }
    return resolved
  }

  private func resolvePreludeDeclaration(named name: String) -> DefId? {
    let root: [String]
    if let known = stdRootModulePath {
      root = known
    } else {
      var found: [String]? = nil
      for decl in traitDeclsByDefId.values where isStdRootModuleDecl(decl) {
        found = decl.modulePath
        break
      }
      if found == nil {
        for moduleInfo in moduleSymbols.values {
          guard moduleInfo.modulePath.count == 1 else { continue }
          for symbol in moduleInfo.publicSymbols.values {
            if let packageID = symbol.defId.packageID(in: defIdMap), isStdPackageID(packageID) {
              found = moduleInfo.modulePath
              break
            }
          }
          if found != nil { break }
        }
      }
      guard let resolved = found else {
        // No prelude at all (`--no-std`): nothing to protect.
        return nil
      }
      root = resolved
      stdRootModulePath = resolved
    }
    guard let defId = defIdMap.lookup(modulePath: root, name: name, sourceFile: nil) else {
      return nil
    }
    return defId
  }

  /// A name a `using` brings in cannot silently lose to a DIFFERENT
  /// declaration already under that spelling (§3.3).
  ///
  /// Read-only: this reports and then lets the existing registration decide
  /// what the name means. Wiring the decision into registration is what made
  /// earlier attempts destabilise -- the rule is about telling the reader,
  /// not about changing which binding wins.
  ///
  /// Two things are NOT a clash:
  /// - the same declaration arriving again. Several files of one module may
  ///   each `using "std";` (§3.3.4 scopes a `using` to a file, not to a
  ///   module), and those are all the same declarations;
  /// - the unqualified global index, which is last-wins across modules and is
  ///   not a binding any file can see. A declaration in THIS module, another
  ///   import in THIS FILE, or the prelude owns the spelling.
  private func checkImportNameCollision(
    name: String,
    bound: DefId?,
    sourceFile: String,
    fromModule: [String],
    span: SourceSpan,
    isImportAll: Bool,
    isType: Bool
  ) throws {
    let key = "\(name)@\(sourceFile)"

    if let prior = importedNameBindings[key] {
      if prior != bound {
        try reportImportCollision(name: name, fromModule: fromModule, sourceFile: sourceFile, span: span, isImportAll: isImportAll)
        importedNameBindings[key] = bound
      }
      return
    }

    // The prelude already answers to this spelling. Taking it for a DIFFERENT
    // declaration is the same clash as any other import -- the reader loses a
    // name they never wrote. Re-importing the prelude's own declaration is not.
    if let preludeDef = preludeDeclaration(named: name), preludeDef != bound {
      try reportImportCollision(name: name, fromModule: fromModule, sourceFile: sourceFile, span: span, isImportAll: isImportAll)
      importedNameBindings[key] = bound
      return
    }

    if let modulePath = sourceInfo(for: sourceFile)?.modulePath {
      let declaredHere = isType
        ? currentScope.lookupDeclaredType(inModule: modulePath, name: name)
        : currentScope.lookupDeclared(inModule: modulePath, name: name)
      if declaredHere != nil {
        try reportImportCollision(name: name, fromModule: fromModule, sourceFile: sourceFile, span: span, isImportAll: isImportAll)
      }
    }
    importedNameBindings[key] = bound
  }

  private func reportImportCollision(
    name: String,
    fromModule: [String],
    sourceFile: String,
    span: SourceSpan,
    isImportAll: Bool
  ) throws {
    let modulePath = modulePathToUsingSpecifier(fromModule)
    let message: String
    if isImportAll {
      message = "Import of '\(name)' from '\(modulePath)' collides with a name already in scope; an import-all cannot be renamed, so use an explicit list"
    } else {
      message = "Import of '\(name)' from '\(modulePath)' collides with a name already in scope; rename it with 'as'"
    }
    try handleError(SemanticError(.generic(message), fileName: sourceFile, span: span))
  }

  private func packageID(forSourceFile sourceFile: String) -> String {
    sourceInfo(for: sourceFile)?.packageID ?? ""
  }

  private func canImportSymbol(_ symbol: Symbol, intoPackageID packageID: String) -> Bool {
    let access = defIdMap.getAccess(symbol.defId) ?? .internal
    switch access {
    case .public:
      return true
    case .protected:
      guard !packageID.isEmpty else { return false }
      return defIdMap.getPackageID(symbol.defId) == packageID
    case .private, .internal:
      return false
    }
  }

  private func canImportType(_ type: Type, intoPackageID packageID: String) -> Bool {
    let defId: DefId
    switch type {
    case .structure(let id), .`enum`(let id), .opaque(let id):
      defId = id
    default:
      return true
    }
    let access = defIdMap.getAccess(defId) ?? .internal
    switch access {
    case .public:
      return true
    case .protected:
      guard !packageID.isEmpty else { return false }
      return defIdMap.getPackageID(defId) == packageID
    case .private, .internal:
      return false
    }
  }

  /// The trait declaration a trait-object type names. A trait is not a
  /// nominal, so `nominalTypeId` says nil for it.
  private func importedTraitDefId(_ t: Type) -> DefId {
    if case .traitObject(let id, _, _) = t { return id }
    return .invalid
  }

  /// std's root traits, bound into every module.
  ///
  /// The prelude is a real import -- just one the language writes for you. It
  /// used to happen by accident: the unqualified index answered for any name,
  /// which also let a trait from ANY module be named without importing it.
  /// Spelling the prelude out keeps the first and drops the second. A module's
  /// own declaration wins: `registerImportedTraitName` does not overwrite.
  private func registerPreludeTraitNames() {
    var seen = Set<String>()
    var modulePaths: [[String]] = []
    for info in nodeSourceInfoMap.values {
      let key = info.modulePath.joined(separator: ".")
      if seen.insert(key).inserted {
        modulePaths.append(info.modulePath)
      }
    }
    for decl in traitDeclsByDefId.values {
      guard isStdRootModuleDecl(decl) else { continue }
      for modulePath in modulePaths {
        registerImportedTraitName(localName: decl.name, defId: decl.defId, modulePath: modulePath)
      }
    }
  }

  /// The trait declared as `name` in exactly `modulePath`. Reaches the
  /// DECLARATION record rather than a spelling table, so two same-named traits
  /// in sibling modules cannot answer for each other.
  private func traitDeclared(in modulePath: [String], named name: String) -> TraitDeclInfo? {
    for decl in traitDeclsByDefId.values where decl.modulePath == modulePath && decl.name == name {
      return decl
    }
    return nil
  }

  /// Whether `decl` is declared in the root module of the std package.
  ///
  /// std-ness comes from the PACKAGE identity `Driver.packageID(for:packageName:)`
  /// mints, not from the module being spelled `Std` -- a package chooses its own
  /// names. Root-ness is the module's shape: std's root is the single-segment
  /// module in that package. Submodules (`std::io` and friends) are imported
  /// explicitly and are not prelude.
  private func isStdRootModuleDecl(_ decl: TraitDeclInfo) -> Bool {
    guard decl.modulePath.count == 1 else { return false }
    guard let packageID = decl.defId.packageID(in: defIdMap) else { return false }
    return isStdPackageID(packageID)
  }

  /// Registers `localName` as a spelling of the trait `defId` declares, in the
  /// module that IMPORTED it.
  ///
  /// The key is (importing module, local spelling), never the bare spelling and
  /// never an ambient `currentModulePath`. Two modules can each import a trait
  /// called `Tag`, and `traits[name]` is last-wins across modules, so it cannot
  /// say which one a bound written in either file means. `registerExplicitModuleImports`
  /// walks every file's imports in one pass, so the ambient path is whatever the
  /// last declaration left behind and is wrong for every file but that one.
  ///
  /// The declaration is unchanged -- a rename is a spelling and identity is
  /// unaffected. See the call sites in `registerExplicitModuleImports`.
  private func registerImportedTraitName(
    localName: String,
    defId: DefId,
    modulePath: [String]
  ) {
    guard defId.isValid, let decl = traitDeclsByDefId[defId] else { return }
    if traits[localName] == nil {
      traits[localName] = decl
    }
    let key = qualifiedTraitKey(localName, modulePath: modulePath)
    if qualifiedTraits[key] == nil {
      qualifiedTraits[key] = decl
    }
  }

  private func registerImportedSymbol(
    name: String,
    symbol: Symbol,
    sourceModulePath: [String],
    sourceFile: String
  ) throws {
    // Whether this spelling is already taken FOR THIS FILE: bound by an
    // earlier `using` here, or declared by the module this file belongs to.
    // The module question is asked of the module the import edge names --
    // never of the ambient `currentModulePath`, which this whole walk leaves
    // at the last declaration it saw and is wrong for every other file. And
    // never of the bare name index: that entry is last-wins across modules
    // and is not a binding any file can see (§27.1).
    if currentScope.importedBinding(name, sourceFile: sourceFile) != nil {
      return
    }
    if currentScope.lookupDeclared(inModule: sourceModulePath, name: name) != nil {
      return
    }

    switch symbol.kind {
    case .function:
      // Bind the local name (which may be an import alias) to the declaration's
      // own DefId so later codegen refers to the real symbol.
      currentScope.defineImportedFunction(name, sourceFile: sourceFile, defId: symbol.defId)
    case .variable:
      currentScope.defineImportedSymbol(name, sourceFile: sourceFile, defId: symbol.defId)
    case .type:
      // A TRAIT is not bound as a type here: its name lives in the trait
      // registry, and adding a second type binding for it made `Error` in
      // `Result[T].Error(...)` resolve to a synthetic trait object that no
      // longer accepted the `String` the case is written with. Bind the local
      // spelling as a trait name and leave the type table alone.
      if traitDeclsByDefId[symbol.defId] != nil {
        registerImportedTraitName(localName: name, defId: symbol.defId, modulePath: sourceModulePath)
        return
      }
      if currentScope.lookupType(name, sourceFile: sourceFile) == nil {
        try currentScope.definePrivateType(name, sourceFile: sourceFile, type: symbol.type)
      }
    case .module:
      return
    }
  }
  
  // MARK: - Pass 2.5: Build Module Public Symbol Tables
  
  /// Builds module public symbol tables from collected definitions.
  /// These tables back explicit `using module { symbol }` imports only; they
  /// must not create source-level module namespace values or `module.symbol`
  /// access.
  func buildModuleSymbols(from declarations: [GlobalNode]) throws {
    // Step 1: Collect all unique module paths
    var allModulePaths: Set<String> = []
    
    for (index, _) in declarations.enumerated() {
      guard let sourceInfo = nodeSourceInfoMap[index] else { continue }
      let modulePath = sourceInfo.modulePath
      
      // Skip root module (empty path) - we only care about submodules
      if modulePath.isEmpty { continue }
      
      let moduleKey = modulePath.joined(separator: ".")
      allModulePaths.insert(moduleKey)
    }
    
    // Step 2: Collect all symbols by module path
    var symbolsByModule: [String: [(name: String, symbol: Symbol, type: Type?)]] = [:]
    
    for (index, decl) in declarations.enumerated() {
      guard let sourceInfo = nodeSourceInfoMap[index] else { continue }
      let modulePath = sourceInfo.modulePath
      currentSourceFile = sourceInfo.sourceFile
      currentModulePath = sourceInfo.modulePath
      currentPackageID = sourceInfo.packageID
      currentSpan = decl.span
      
      // Skip root module (empty path) - we only care about submodules
      if modulePath.isEmpty { continue }
      
      let moduleKey = modulePath.joined(separator: ".")
      
      // Extract symbol info from declaration
      if let symbolInfo = extractSymbolInfo(from: decl, sourceInfo: sourceInfo) {
        if symbolsByModule[moduleKey] == nil {
          symbolsByModule[moduleKey] = []
        }
        symbolsByModule[moduleKey]?.append(symbolInfo)
      }
    }
    
    // Step 3: Build ModuleSymbolInfo for each module (including empty ones)
    for moduleKey in allModulePaths {
      var publicSymbols: [String: Symbol] = [:]
      var publicTypes: [String: Type] = [:]
      
      if let symbols = symbolsByModule[moduleKey] {
        for (name, symbol, type) in symbols {
          // Only include public symbols (for now, include all non-private)
          let access = defIdMap.getAccess(symbol.defId) ?? .internal
          if access != .private {
            publicSymbols[name] = symbol
            if let t = type {
              publicTypes[name] = t
            }
          }
        }
      }
      
      let modulePath = moduleKey.split(separator: ".").map(String.init)
      moduleSymbols[moduleKey] = ModuleSymbolInfo(
        modulePath: modulePath,
        publicSymbols: publicSymbols,
        publicTypes: publicTypes
      )
    }
    
  }
  
  /// Extracts symbol information from a global declaration.
  private func extractSymbolInfo(from decl: GlobalNode, sourceInfo: GlobalNodeSourceInfo) -> (name: String, symbol: Symbol, type: Type?)? {
    switch decl {
    case .globalFunctionDeclaration(let name, let typeParameters, let parameters, let returnType, _, _, _, _, _):
      // Skip generic functions for now
      if !typeParameters.isEmpty { return nil }
      
      // Build function type
      let paramTypes = parameters.map { param -> Parameter in
        // We can't fully resolve types here, but we can create a placeholder
        return Parameter(type: .void, kind: .byVal)
      }
      _ = paramTypes
      _ = returnType
      
      // Look up the declaring module's own symbol (same-named functions in
      // other modules are distinct declarations). Prefer the module-wide key:
      // the file-scoped key can still point at the pass-1 placeholder.
      let moduleScoped = defIdMap.lookup(
          modulePath: sourceInfo.modulePath, name: name, sourceFile: nil)
        ?? defIdMap.lookup(
          modulePath: sourceInfo.modulePath, name: name, sourceFile: sourceInfo.sourceFile)
      if let defId = moduleScoped,
         let funcType = defIdMap.getSymbolType(defId) {
        let symbol = Symbol(
          defId: defId,
          type: funcType,
          kind: .function
        )
        return (name, symbol, nil)
      }
      return nil

    case .foreignFunctionDeclaration(let name, _, _, _, _, _, _, _, _):
      if let defId = defIdMap.lookup(
          modulePath: sourceInfo.modulePath, name: name, sourceFile: sourceInfo.sourceFile),
         let funcType = defIdMap.getSymbolType(defId) {
        let symbol = Symbol(
          defId: defId,
          type: funcType,
          kind: .function
        )
        return (name, symbol, nil)
      }
      return nil
      
    case .traitDeclaration(let name, _, _, _, _, _, _, _):
      // A trait is a type symbol: `using "m" { Tag as AlphaTag }` has to bind
      // `AlphaTag` as a trait name. Without this case traits never reached
      // `publicTypes`, so an aliased trait import bound nothing at all and the
      // alias could not be used as a bound or a trait-object type. The
      // unaliased form only appeared to work because the declaration itself
      // had already registered `Tag`.
      if let defId = defIdMap.lookup(
          modulePath: sourceInfo.modulePath, name: name, sourceFile: nil)
        ?? defIdMap.lookup(
          modulePath: sourceInfo.modulePath, name: name, sourceFile: sourceInfo.sourceFile),
         defId.isValid, let decl = traitDeclsByDefId[defId] {
        let symbol = Symbol(
          defId: defId,
          type: .traitObject(traitDefId: defId, typeArgs: [], isSendable: false),
          kind: .type
        )
        return (name, symbol, nil)
      }
      return nil

    case .globalStructDeclaration(let name, let typeParameters, _, _, _, _, _, _):
      // Skip generic structs for now
      if !typeParameters.isEmpty { return nil }
      
      if let structType = currentScope.lookupType(name, sourceFile: sourceInfo.sourceFile) {
        let defId: DefId
        switch structType {
        case .structure(let typeDefId), .`enum`(let typeDefId):
          defId = typeDefId
        default:
          return nil
        }
        let symbol = Symbol(
          defId: defId,
          type: structType,
          kind: .type
        )
        return (name, symbol, structType)
      }
      return nil
      
    case .globalEnumDeclaration(let name, let typeParameters, _, _, _, _, _, _):
      // Skip generic enums for now
      if !typeParameters.isEmpty { return nil }
      
      if let enumType = currentScope.lookupType(name, sourceFile: sourceInfo.sourceFile) {
        let defId: DefId
        switch enumType {
        case .structure(let typeDefId), .`enum`(let typeDefId):
          defId = typeDefId
        default:
          return nil
        }
        let symbol = Symbol(
          defId: defId,
          type: enumType,
          kind: .type
        )
        return (name, symbol, enumType)
      }
      return nil

    case .foreignTypeDeclaration(let name, _, _, _, let access, _, _):
      let type = access == .private
        ? currentScope.lookupType(name, sourceFile: sourceInfo.sourceFile)
        : currentScope.lookupType(name)
      if let type {
        let defId: DefId
        switch type {
        case .structure(let typeDefId), .`enum`(let typeDefId), .opaque(let typeDefId):
          defId = typeDefId
        default:
          return nil
        }
        let symbol = Symbol(
          defId: defId,
          type: type,
          kind: .type
        )
        return (name, symbol, type)
      }
      return nil
      
    case .globalVariableDeclaration(let name, _, _, _, _, _, _):
      // Resolve the declaring MODULE's own binding, exactly like the function
      // case above. `currentScope.lookup` is the wrong question here: its
      // unqualified index is last-wins across modules and it lacks the
      // bare-key index entirely, so a submodule's `let` looked undeclared and
      // never entered `publicSymbols` -- no `using` could ever import a VALUE
      // (reads and writes both said `Undefined variable`), while functions,
      // traits and types kept working through their own registries.
      let moduleScoped = defIdMap.lookup(
          modulePath: sourceInfo.modulePath, name: name, sourceFile: nil)
        ?? defIdMap.lookup(
          modulePath: sourceInfo.modulePath, name: name, sourceFile: sourceInfo.sourceFile)
      // The type may not exist yet: a `let`'s type is settled at its
      // definition pass, after this table is built. The import machinery only
      // needs the DefId and the kind -- the type is read at use sites, once
      // the definition pass has filled it (same DefId: see
      // `defineWithModulePath`).
      if let defId = moduleScoped {
        let symbol = Symbol(
          defId: defId,
          type: defIdMap.getSymbolType(defId) ?? .error,
          kind: .variable(defIdMap.isSymbolMutable(defId) ?? false ? .MutableValue : .Value)
        )
        return (name, symbol, nil)
      }
      return nil
    case .foreignLetDeclaration(let name, _, _, _, _, _, _, _, _):
      // Same module-keyed resolution as the variable case above.
      let moduleScoped = defIdMap.lookup(
          modulePath: sourceInfo.modulePath, name: name, sourceFile: nil)
        ?? defIdMap.lookup(
          modulePath: sourceInfo.modulePath, name: name, sourceFile: sourceInfo.sourceFile)
      if let defId = moduleScoped {
        let symbol = Symbol(
          defId: defId,
          type: defIdMap.getSymbolType(defId) ?? .error,
          kind: .variable(defIdMap.isSymbolMutable(defId) ?? false ? .MutableValue : .Value)
        )
        return (name, symbol, nil)
      }
      return nil
      
    default:
      return nil
    }
  }
  
  // MARK: - Generic Method Type Parameter Conflict Detection
  
  /// Checks for conflicts between method-level type parameters and outer type parameters.
  /// - Parameters:
  ///   - methods: The trait method signatures to check
  ///   - outerTypeParams: The outer (trait-level or given-level) type parameters
  ///   - contextName: A description of the context for error messages (e.g., "trait 'Functor'")
  private func checkMethodTypeParameterConflicts(
    methods: [TraitMethodSignature],
    outerTypeParams: [TypeParameterDecl],
    contextName: String
  ) throws {
    let outerNames = Set(outerTypeParams.map { $0.name })
    for method in methods {
      for param in method.typeParameters {
        if outerNames.contains(param.name) {
          throw SemanticError(.generic(
            "Method '\(method.name)' type parameter '\(param.name)' conflicts with \(contextName) type parameter"
          ), span: currentSpan)
        }
      }
    }
  }
  
  /// Checks for conflicts between method-level type parameters and outer type parameters for MethodDeclaration.
  /// - Parameters:
  ///   - methods: The method declarations to check
  ///   - outerTypeParams: The outer (given-level) type parameters
  ///   - contextName: A description of the context for error messages
  private func checkMethodTypeParameterConflicts(
    methods: [MethodDeclaration],
    outerTypeParams: [TypeParameterDecl],
    contextName: String
  ) throws {
    let outerNames = Set(outerTypeParams.map { $0.name })
    for method in methods {
      for param in method.typeParameters {
        if outerNames.contains(param.name) {
          throw SemanticError(.generic(
            "Method '\(method.name)' type parameter '\(param.name)' conflicts with \(contextName) type parameter"
          ), span: currentSpan)
        }
      }
    }
  }

  /// Leaf identifiers of a type node in argument position (a generic base is
  /// a constructor name, not a leaf). Specialized-receiver validation uses it.
  private func collectTypeNodeLeafNames(_ node: TypeNode, into out: inout Set<String>) {
    switch node {
    case .identifier(let name, _):
      out.insert(name)
    case .generic(_, let args, _):
      for arg in args {
        collectTypeNodeLeafNames(arg, into: &out)
      }
    case .reference(let inner, _, _), .pointer(let inner, _, _), .weakReference(let inner, _, _):
      collectTypeNodeLeafNames(inner, into: &out)
    case .sendableQualified(let inner):
      collectTypeNodeLeafNames(inner, into: &out)
    default:
      break
    }
  }

  private func rejectBareGenericGivenTargetIfNeeded(
    _ typeNode: TypeNode,
    typeParams: [TypeParameterDecl]
  ) throws {
    guard typeParams.isEmpty, case .identifier(let name, let span) = typeNode else {
      return
    }
    let isGenericTemplate =
      currentScope.lookupGenericStructTemplate(name) != nil
      || currentScope.lookupGenericEnumTemplate(name) != nil
      || currentScope.lookupGenericAliasTemplate(name) != nil
    guard isGenericTemplate else {
      return
    }
    throw SemanticError(.generic(
      "Generic given target '\(name)' must be instantiated; use concrete type arguments or declare given-level type parameters"
    ), span: span)
  }

  private func decomposeGenericGivenTypeNode(_ typeNode: TypeNode) throws -> (baseName: String, args: [TypeNode]) {
    switch typeNode {
    case .generic(let base, let typeArgs, _):
      return (base, typeArgs)
    case .pointer(let inner, let mutable, _):
      return (mutable ? "MutPtr" : "Ptr", [inner])
    case .reference(let inner, let mutable, _):
      return (mutable ? "MutRef" : "Ref", [inner])
    case .weakReference(let inner, let mutable, _):
      return (mutable ? "MutWeakRef" : "WeakRef", [inner])
    default:
      throw SemanticError.invalidOperation(
        op: "generic given on non-generic type",
        type1: "",
        type2: ""
      )
    }
  }

  private func genericSelfTypeForGivenBaseName(_ baseName: String, genericArgs: [Type]) -> Type? {
    guard genericArgs.count == 1 else {
      return nil
    }

    switch baseName {
    case "Ptr":
      return .pointer(element: genericArgs[0])
    case "MutPtr":
      return .mutablePointer(element: genericArgs[0])
    case "Ref":
      return .reference(inner: genericArgs[0])
    case "MutRef":
      return .mutableReference(inner: genericArgs[0])
    case "WeakRef":
      return .weakReference(inner: genericArgs[0])
    case "MutWeakRef":
      return .mutableWeakReference(inner: genericArgs[0])
    default:
      return nil
    }
  }

  func isTypeModifierBaseName(_ baseName: String) -> Bool {
    switch baseName {
    case "Ref", "MutRef", "Ptr", "MutPtr", "WeakRef", "MutWeakRef":
      return true
    default:
      return false
    }
  }

  private func modifierBaseName(for typeNode: TypeNode) -> String? {
    switch typeNode {
    case .reference(_, let mutable, _):
      return mutable ? "MutRef" : "Ref"
    case .pointer(_, let mutable, _):
      return mutable ? "MutPtr" : "Ptr"
    case .weakReference(_, let mutable, _):
      return mutable ? "MutWeakRef" : "WeakRef"
    case .generic(let base, _, _):
      if let template = currentScope.lookupGenericStructTemplate(base),
         context.isStdNominal(template.defId, context.stdWeakTemplateDefId) {
        return "WeakRef"
      }
      return nil
    default:
      return nil
    }
  }

  // MARK: - Pass 1: Type Collection
  
  /// Collects type definitions without checking function bodies.
  /// This allows forward references to work correctly.
  /// - Parameter isStdLib: Whether this declaration is from the standard library
  func collectTypeDefinition(_ decl: GlobalNode, isStdLib: Bool = false) throws {
    switch decl {
    case .testDeclaration(let declaration, _, _, _, _):
      try collectTypeDefinition(declaration, isStdLib: isStdLib)
    case .usingDeclaration, .compileTimeLetDeclaration:
      // Using declarations are handled separately, skip here
      return
      
    case .traitDeclaration(let name, let isSendable, let typeParameters, let superTraits, let methods, let access, let span, let nameSpan):
      self.currentSpan = span
      if let existing = traits[name], existing.modulePath == currentModulePath {
        throw SemanticError.duplicateDefinition(name, span: nameSpan)
      }

      // Check for method-level type parameter conflicts with trait-level type parameters
      try checkMethodTypeParameterConflicts(
        methods: methods,
        outerTypeParams: typeParameters,
        contextName: "trait '\(name)'"
      )

      // Note: We don't validate superTraits here because they might be forward references
      // They will be validated in pass 2
      var resolvedSuperTraits: [TraitConstraint] = []
      for parent in superTraits {
        resolvedSuperTraits.append(try SemaUtils.resolveTraitConstraint(from: parent))
      }
      let traitInfo = TraitDeclInfo(
        defId: getOrAllocateTypeDefId(
          name: name,
          kind: .trait,
          access: access,
          modulePath: currentModulePath,
          sourceFile: currentSourceFile
        ),
        name: name,
        typeParameters: stampedTypeParameters(typeParameters),
        superTraits: resolvedSuperTraits,
        methods: methods,
        access: access,
        modulePath: currentModulePath
      )
      // `trait sendable` (concurrency-design.md): the trait's objects are
      // always sendable, so the declaration registers the same sendability
      // slot a nominal type would.
      if isSendable {
        context.setTypeSendability(traitInfo.defId, .sendable)
      }
      // Allocate DefIds for each trait method so that `given`/`impl` blocks
      // can link their implementation methods to the trait method's DefId
      // (rustc's `trait_item_def_id`). Without this, the trait method DefId
      // is never allocated and the link is always nil.
      for traitMethod in methods {
        let traitMethodId = methodSymbolDefId(ownerKey: name, name: traitMethod.name, access: traitMethod.access)
        // `unsafe` 标记登记（docs/design/unsafe-design.md §B）：需求的调用契约。
        if traitMethod.isUnsafe {
          context.recordUnsafeDef(traitMethodId)
        }
      }
      traits[name] = traitInfo
      qualifiedTraits[qualifiedTraitKey(name, modulePath: currentModulePath)] = traitInfo
      // By DECLARATION as well: the two name keys above both collide when two
      // modules declare the same trait name.
      traitDeclsByDefId[traitInfo.defId] = traitInfo
      // Track std library traits
      if isStdLib {
        stdLibTypes.insert(name)
      }
      
    case .globalEnumDeclaration(let name, let typeParameters, let cases, let sendability, let access, let isNonExhaustive, let span, let nameSpan):
      self.currentSpan = span
      // For private types, allow same name in different files
      let isPrivate = (access == .private)
      if !typeParameters.isEmpty {
        if !isPrivate,
           defIdMap.hasGenericEnumTemplate(name: name, modulePath: currentModulePath)
            || (!isStdLib && stdLibTypes.contains(name)) {
          throw SemanticError.duplicateDefinition(name, span: nameSpan)
        }
      } else if !isPrivate && currentScope.hasTypeDefinition(name) {
        throw SemanticError.duplicateDefinition(name, span: nameSpan)
      }

      if !typeParameters.isEmpty {
        // Register generic enum template
        let defId = defIdMap.allocate(
          modulePath: currentModulePath,
          name: name,
          kind: .genericTemplate(.`enum`),
          sourceFile: currentSourceFile,
          access: access,
          packageID: currentPackageID,
          span: currentSpan
        )
        let template = GenericEnumTemplate(
          defId: defId,
          typeParameters: stampedTypeParameters(typeParameters),
          cases: cases,
          isNonExhaustive: isNonExhaustive
        )
        currentScope.defineGenericEnumTemplate(name, template: template)
        // The template's DECLARATION identity is what `.genericEnum` carries,
        // so nominal sendability registers on it too (concurrency-design.md).
        context.setTypeSendability(defId, sendability)
      } else {
        // Register placeholder for non-generic enum (allows recursive references)
        let defId = getOrAllocateTypeDefId(
          name: name,
          kind: .`enum`,
          access: access,
          modulePath: currentModulePath,
          sourceFile: currentSourceFile
        )
        let placeholder = Type.`enum`(defId: defId)
        context.updateEnumInfo(
          defId: defId,
          cases: [],
          isNonExhaustive: isNonExhaustive,
          isGenericInstantiation: false,
          typeArguments: nil
        )
        if isPrivate {
          // For private types, use file-qualified storage
          try currentScope.definePrivateType(name, sourceFile: currentSourceFile, type: placeholder)
        } else {
          try currentScope.defineType(name, type: placeholder)
        }
      }
      // Track std library types
      if isStdLib {
        stdLibTypes.insert(name)
      }
      
    case .globalStructDeclaration(let name, let typeParameters, let parameters, let isMutable, let sendability, let access, let span, let nameSpan):
      self.currentSpan = span
      try validateValueTypeFieldMutability(
        typeName: name,
        isMutableType: isMutable,
        parameters: parameters,
        span: span
      )
      // For private types, allow same name in different files
      let isPrivate = (access == .private)
      if !typeParameters.isEmpty {
        // Generic templates are identified per module: the same name in a
        // different user module is a distinct declaration. Standard library
        // names stay reserved and cannot be redefined.
        if !isPrivate,
           defIdMap.hasGenericStructTemplate(name: name, modulePath: currentModulePath)
            || (!isStdLib && stdLibTypes.contains(name)) {
          throw SemanticError.duplicateDefinition(name, span: nameSpan)
        }
      } else if !isPrivate && currentScope.hasTypeDefinition(name) {
        throw SemanticError.duplicateDefinition(name, span: nameSpan)
      }
      
      if !typeParameters.isEmpty {
        // Register generic struct template
        let defId = defIdMap.allocate(
          modulePath: currentModulePath,
          name: name,
          kind: .genericTemplate(.structure),
          sourceFile: currentSourceFile,
          access: access,
          packageID: currentPackageID,
          span: currentSpan
        )
        let template = GenericStructTemplate(
          defId: defId, typeParameters: stampedTypeParameters(typeParameters), parameters: parameters, isMutable: isMutable)
        currentScope.defineGenericStructTemplate(name, template: template)
        // The template's DECLARATION identity is what `.genericStruct` carries,
        // so nominal sendability registers on it too (concurrency-design.md).
        context.setTypeSendability(defId, sendability)
      } else {
        // Register placeholder for non-generic struct (allows recursive references)
        let defId = getOrAllocateTypeDefId(
          name: name,
          kind: .structure,
          access: access,
          modulePath: currentModulePath,
          sourceFile: currentSourceFile
        )
        let placeholder = Type.structure(defId: defId)
        if isPrivate {
          // For private types, use file-qualified storage
          try currentScope.definePrivateType(name, sourceFile: currentSourceFile, type: placeholder)
        } else {
          try currentScope.defineType(name, type: placeholder)
        }
      }
      // Track std library types
      if isStdLib {
        stdLibTypes.insert(name)
      }
      
    case .foreignTypeDeclaration(let name, let fields, _, _, let access, let span, let nameSpan):
      self.currentSpan = span
      let isPrivate = (access == .private)
      if !isPrivate && currentScope.hasTypeDefinition(name) {
        throw SemanticError.duplicateDefinition(name, span: nameSpan)
      }
      let kind: TypeDefKind = fields == nil ? .opaque : .structure
      let defId = getOrAllocateTypeDefId(
        name: name,
        kind: kind,
        access: access,
        modulePath: currentModulePath,
        sourceFile: currentSourceFile
      )
      let placeholder: Type = fields == nil
        ? .opaque(defId: defId)
        : .structure(defId: defId)
      if fields != nil, case .structure(let selfDefId) = placeholder {
        // Mark the type as foreign NOW: pass 2 checks every field type for FFI
        // compatibility, and a foreign struct's own `*Self` fields (or mutual
        // `*Other` pointers between foreign structs) must see it as foreign.
        context.updateForeignStructFields(defId: selfDefId, fields: [])
      }
      if isPrivate {
        try currentScope.definePrivateType(name, sourceFile: currentSourceFile, type: placeholder)
      } else {
        try currentScope.defineType(name, type: placeholder)
      }
      if isStdLib {
        stdLibTypes.insert(name)
      }
      
    case .globalFunctionDeclaration(_, let typeParameters, _, _, _, _, _, let span, _):
      self.currentSpan = span
      // For generic functions, we just note that they exist
      // The full template will be registered in pass 2
      if !typeParameters.isEmpty {
        // Mark as generic function (will be fully registered in pass 2)
        // We don't need to do anything here since pass 2 handles it
      }
      // For non-generic functions, we also defer to pass 2
      // since we need to resolve parameter types which may reference forward types
      
    case .foreignFunctionDeclaration:
      // Foreign function signatures are handled in pass 2
      break
      
    case .globalVariableDeclaration:
      // Variables are handled in pass 2
      break
    case .foreignLetDeclaration:
      // Foreign global variables are handled in pass 3
      break
      
    case .givenDeclaration(let typeParams, let typeNode, _, let span):
      self.currentSpan = span
      // For generic given, we just note the base type exists
      // The methods will be registered in pass 2
      if !typeParams.isEmpty {
        // Generic given - base type should already be registered
        if case .generic(let baseName, _, _) = typeNode {
          // Verify the base type exists (struct or enum template)
          if currentScope.lookupGenericStructTemplate(baseName) == nil &&
             currentScope.lookupGenericEnumTemplate(baseName) == nil {
            // It might be an intrinsic type like Ptr, which is OK
          }
        }
      }
      // Non-generic given is handled in pass 2

    case .givenTraitDeclaration(let typeParams, let typeNode, _, _, let span):
      self.currentSpan = span
      // Trait-conformance given declaration does not define a new type;
      // type/method validation is performed in pass 2/3.
      if !typeParams.isEmpty {
        if case .generic(_, _, _) = typeNode {
          // validated later
        }
      }
      
    case .intrinsicTypeDeclaration(let name, let typeParameters, let access, let span, let nameSpan):
      self.currentSpan = span
      
      // Module rule check: intrinsic declarations are only allowed in standard library
      if !isStdLib {
        throw SemanticError(.generic("'intrinsic' declarations are only allowed in the standard library"), span: span)
      }
      
      if currentScope.hasTypeDefinition(name) {
        throw SemanticError.duplicateDefinition(name, span: nameSpan)
      }
      
      if !typeParameters.isEmpty {
        // Register as intrinsic generic type
        intrinsicGenericTypes.insert(name)
        let defId = defIdMap.allocate(
          modulePath: currentModulePath,
          name: name,
          kind: .genericTemplate(.structure),
          sourceFile: currentSourceFile,
          access: access,
          packageID: currentPackageID,
          span: currentSpan
        )
        let template = GenericStructTemplate(
          defId: defId, typeParameters: stampedTypeParameters(typeParameters), parameters: [], isMutable: false)
        currentScope.defineGenericStructTemplate(name, template: template)
      } else {
        // Non-generic intrinsic type - register the actual type
        let type: Type
        switch name {
        case "Int": type = .int
        case "Int8": type = .int8
        case "Int16": type = .int16
        case "Int32": type = .int32
        case "Int64": type = .int64
        case "UInt": type = .uint
        case "UInt8": type = .uint8
        case "UInt16": type = .uint16
        case "UInt32": type = .uint32
        case "UInt64": type = .uint64
        case "WrappingInt": type = .wrappingInt
        case "WrappingInt8": type = .wrappingInt8
        case "WrappingInt16": type = .wrappingInt16
        case "WrappingInt32": type = .wrappingInt32
        case "WrappingInt64": type = .wrappingInt64
        case "WrappingUInt": type = .wrappingUInt
        case "WrappingUInt8": type = .wrappingUInt8
        case "WrappingUInt16": type = .wrappingUInt16
        case "WrappingUInt32": type = .wrappingUInt32
        case "WrappingUInt64": type = .wrappingUInt64
        case "Float32": type = .float32
        case "Float64": type = .float64
        case "Bool": type = .bool
        case "Void": type = .void
        case "Never": type = .never
        default:
          let defId = getOrAllocateTypeDefId(
            name: name,
            kind: .structure,
            access: .internal,
            modulePath: currentModulePath,
            sourceFile: currentSourceFile
          )
          type = .structure(defId: defId)
        }
        try currentScope.defineType(name, type: type)
      }
      // Intrinsic types are always from std library
      if isStdLib {
        stdLibTypes.insert(name)
      }
      
    case .intrinsicFunctionDeclaration(let name, let typeParameters, _, _, _, _, let span, _):
      self.currentSpan = span
      
      // Module rule check: intrinsic declarations are only allowed in standard library
      if !isStdLib {
        throw SemanticError(.generic("'intrinsic' declarations are only allowed in the standard library"), span: span)
      }
      
      if !typeParameters.isEmpty {
        intrinsicGenericFunctions.insert(name)
      }
      // Function signature will be registered in pass 3
      
    case .intrinsicGivenDeclaration(_, _, _, let span):
      // Module rule check: intrinsic declarations are only allowed in standard library
      if !isStdLib {
        self.currentSpan = span
        throw SemanticError(.generic("'intrinsic' declarations are only allowed in the standard library"), span: span)
      }
      // Handled in pass 2 (signature) and pass 3 (body)
      break

    case .typeAliasDeclaration(let name, let typeParams, let targetType, let access, let span, _):
      self.currentSpan = span
      let isPrivate = (access == .private)

      if !typeParams.isEmpty {
        // Generic alias: the name keeps its collected placeholder type and the
        // template (registered during name collection) expands per use. The
        // target is validated here with the parameter bindings; a direct
        // self-reference is a spelling error, like the non-generic form.
        var selfReferentialSpan: SourceSpan? = nil
        switch targetType {
        case .identifier(let targetName, let targetSpan) where targetName == name:
          selfReferentialSpan = targetSpan
        case .generic(let base, _, let targetSpan) where base == name:
          selfReferentialSpan = targetSpan
        case .sendableQualified(let inner):
          // `sendable` qualifies the target: the same self-reference ruling.
          switch inner {
          case .identifier(let targetName, let targetSpan) where targetName == name:
            selfReferentialSpan = targetSpan
          case .generic(let base, _, let targetSpan) where base == name:
            selfReferentialSpan = targetSpan
          default:
            selfReferentialSpan = nil
          }
        default:
          selfReferentialSpan = nil
        }
        if let targetSpan = selfReferentialSpan {
          throw SemanticError(.generic("Undefined type: \(name)"), span: targetSpan)
        }
        var substitution: [String: Type] = [:]
        for tp in typeParams {
          substitution[tp.name] = .genericParameter(name: tp.name)
        }
        _ = try resolveTypeNodeWithSubstitution(targetType, substitution: substitution)
        return
      }

      // Circular type alias detection
      if resolvingTypeAliases.contains(name) {
        throw SemanticError(.generic("Circular type alias: \(name)"), span: span)
      }
      resolvingTypeAliases.insert(name)
      defer { resolvingTypeAliases.remove(name) }

      // Resolve the target type
      let resolvedType = try resolveTypeNode(targetType)

      // Register the resolved type in scope
      if isPrivate {
        try currentScope.definePrivateType(name, sourceFile: currentSourceFile, type: resolvedType)
      } else {
        try currentScope.defineType(name, type: resolvedType)
      }
    }
  }
  
  // MARK: - Pass 2: Given Signature Collection
  
  /// Collects given method signatures without checking bodies.
  /// This allows methods in one given block to call methods in another given block.
  /// Also resolves struct and enum types so function signatures can reference them.
  func collectGivenSignatures(
    _ decl: GlobalNode,
    enforceTypeDeclarationModuleLocality: Bool = true,
    providingTrait: DefId? = nil
  ) throws {
    switch decl {
    case .givenDeclaration(let typeParams, let typeNode, let methods, let span):
      self.currentSpan = span
      try rejectBareGenericGivenTargetIfNeeded(typeNode, typeParams: typeParams)

      // By-value signature rows: an opaque parameter or return has no
      // layout to pass -- the same gate plain function signatures get.
      // Only bare names are decided here: resolving a full type this early
      // (the namespace is still settling) registers bare names for later
      // phases to trip over. A bare name is a scope lookup -- no side
      // effects -- and wrapped forms are settled at their use sites.
      for method in methods {
        for param in method.parameters {
          if case .identifier(let typeName, _) = param.type,
             let resolved = currentScope.lookupType(typeName) {
            try assertNotOpaqueValueType(resolved, span: span)
          }
        }
        if case .identifier(let returnName, _) = method.returnType,
           let resolvedReturn = currentScope.lookupType(returnName) {
          try assertNotOpaqueValueType(resolvedReturn, span: span)
        }
      }

      // `given Trait { ... }` tool method declaration.
      // Generic `given[T] [T]Trait { ... }` must be treated as a generic type extension,
      // not as a trait tool block.
      if typeParams.isEmpty,
        let traitConstraint = try? SemaUtils.resolveTraitConstraint(from: typeNode),
        visibleTraitInfo(traitConstraint.baseName) != nil {
        let traitName = traitConstraint.baseName
        guard let traitInfo = visibleTraitInfo(traitName) else {
          throw SemanticError(.generic("Undefined trait: \(traitName)"), span: span)
        }

        let traitArgNodes: [TypeNode]
        switch traitConstraint {
        case .mutable, .foreign, .sendable:
          traitArgNodes = []
        case .trait(_, _, let args):
          traitArgNodes = args
        }

        if traitInfo.typeParameters.count != typeParams.count {
          throw SemanticError.typeMismatch(
            expected: "\(traitInfo.typeParameters.count) generic params",
            got: "\(typeParams.count)"
          )
        }

        if !typeParams.isEmpty {
          if traitArgNodes.count != typeParams.count {
            throw SemanticError.typeMismatch(
              expected: "\(typeParams.count) generic params",
              got: "\(traitArgNodes.count)"
            )
          }
          for (i, arg) in traitArgNodes.enumerated() {
            guard case .identifier(let argName, _) = arg, argName == typeParams[i].name else {
              throw SemanticError.invalidOperation(
                op: "generic given specialization not supported",
                type1: String(describing: arg),
                type2: ""
              )
            }
          }
        }

        if let owner = givenTraitOwner(named: traitName) {
          try enforceGivenOwnerLocality(owner, span: span)
        }

        // Requirements of the trait AND its parents: a tool named like any
        // inherited requirement is the same conflict as one named like the
        // trait's own.
        let requirementNames = Set(
          ((try? flattenedTraitMethods(forDefId: traitInfo.defId))?.keys).map { Array($0) }
            ?? traitInfo.methods.map { $0.name }
        )
        for method in methods {
          if requirementNames.contains(method.name) {
            throw SemanticError(.generic(
              "Ambiguous method '\(method.name)' for type '\(traitName)' via trait extensions"
            ), span: span)
          }
          // The tool member is part of the trait's interface (trait objects
          // dispatch through it), so its level follows the container's
          // (traits-and-givens.md): omitted inherits, a written modifier must
          // EQUAL the trait's level.
          try checkRequirementImplAccess(
            methodName: method.name, written: method.access, expected: traitInfo.access,
            span: span)
        }

        let storedMethods = methods.map {
          registeredMethodDeclaration(
            $0,
            access: registeredGivenMemberAccess(
              traitDefId: traitInfo.defId, methodName: $0.name, ownAccess: $0.access),
            ownerKey: traitName)
        }
        var existingBlocks = traitToolBlocks[traitName] ?? []
        for block in existingBlocks {
          for existingMethod in block.methods {
            if storedMethods.contains(where: { $0.name == existingMethod.name }) {
              throw SemanticError.duplicateDefinition(existingMethod.name, span: span)
            }
          }
        }
        let newToolBlock = TraitToolBlock(
          traitName: traitName,
          traitTypeParams: typeParams,
          methods: storedMethods
        )
        existingBlocks.append(newToolBlock)
        traitToolBlocks[traitName] = existingBlocks
        // Indexed by the trait DECLARATION too: the spelling bucket cannot
        // answer "which trait?" for a same-named or aliased trait, and the
        // identity walk reads this one.
        traitToolBlocksByDefId[traitInfo.defId, default: []].append(newToolBlock)

        // A non-generic tool block's methods are ALSO extension templates keyed
        // on the trait's declaration -- exactly like a generic
        // `given[T] Trait[T] { ... }` -- so a call site can instantiate the body
        // per receiver (a concrete clone for a bounded generic call, the shared
        // body for a trait object). Stopping at `traitToolBlocks` left the
        // method with a signature but no body to monomorphize whenever the
        // per-conformance materialization is skipped (an inherent method owning
        // the name on the receiver).
        let toolOwnerKey = methodOwnerForName(traitName) ?? .builtin(traitName)
        if genericExtensionMethods[toolOwnerKey] == nil {
          genericExtensionMethods[toolOwnerKey] = []
        }
        for method in methods {
          let (checkedParams, checkedReturnType) = try withNewScope {
            currentScope.defineGenericParameter("Self", type: .genericParameter(name: "Self"))
            genericTraitBounds["Self"] = [.trait(defId: traitInfo.defId, name: traitName, args: [])]

            for typeParam in method.typeParameters {
              currentScope.defineGenericParameter(
                typeParam.name, type: .genericParameter(name: typeParam.name))
            }
            try recordGenericTraitBounds(method.typeParameters)

            try currentScope.defineType("Self", type: .genericParameter(name: "Self"))
            let selfType: Type = .genericParameter(name: "Self")
            let receiverMutable = isMutableNominalReceiverType(selfType)
            let selfBindingType = adjustReceiverParameterType(
              paramName: "self",
              resolvedType: selfType,
              receiverMutable: receiverMutable
            )
            currentScope.define("self", selfBindingType, mutable: receiverMutable)

            let returnType = try resolveTypeNode(method.returnType)
            let params = try method.parameters.map { param -> Symbol in
              let resolvedParamType = try resolveTypeNode(param.type)
              let paramType = adjustReceiverParameterType(
                paramName: param.name,
                resolvedType: resolvedParamType,
                receiverMutable: receiverMutable
              )
              return makeLocalSymbol(
                name: param.name, type: paramType,
                kind: .variable(variableKindForResolvedParameter(
                  paramName: param.name,
                  mutable: param.mutable,
                  type: paramType,
                  receiverMutable: receiverMutable)))
            }
            return (params, returnType)
          }

          let registeredMethod = storedMethods.first(where: { $0.name == method.name }) ?? method
          genericExtensionMethods[toolOwnerKey]!.append(GenericExtensionMethodTemplate(
            typeParams: [],
            method: registeredMethod,
            conformanceTraitName: traitName,
            conformanceTraitDefId: traitInfo.defId,
            sourceFile: currentSourceFile,
            modulePath: currentModulePath,
            packageID: currentPackageID,
            checkedBody: nil,
            checkedParameters: checkedParams,
            checkedReturnType: checkedReturnType
          ))
        }
        return
      }

      if !typeParams.isEmpty {
        // Generic Given - register method signatures
        let (baseName, args) = try decomposeGenericGivenTypeNode(typeNode)

        // The receiver's arg count is its own arity; it no longer mirrors the
        // binder count (a specialized receiver like `LazyView[Pair[K, V], R]`
        // has fewer args than binders). Binder binding is validated below.

        // A weak self -- `given[T ...] ?T { ... }` -- needs its referent gate
        // before anything else weighs in on this given: the referent objection
        // is the one diagnostic, not a prelude to the locality one.
        try enforceGivenSelfTypeWeakReferent(typeNode, typeParams: typeParams)

        if let baseOwner = givenGenericBaseOwner(named: baseName), enforceTypeDeclarationModuleLocality {
          // Rule 1 is the INHERENT `given T { }` rule. A `given T as Trait`
          // re-enters this path through the recursion below to register its
          // methods, with `enforceTypeDeclarationModuleLocality: false`: its
          // locality was already decided by rule 2, and re-checking rule 1 here
          // is what rejected `given[T] *T as LocalTrait` for a local trait.
          try enforceGivenOwnerLocality(baseOwner, span: span)
        }
        // Specialized receivers (2026-11-29 ruling, same standing as
        // `given Box[Int]`): a receiver arg may be any PATTERN over the given's
        // own type parameters -- composite (`LazyView[Pair[K, V], R]`) or
        // concrete (`Box[Int]`) -- but every parameter must appear in the
        // pattern or instantiation has nothing to bind it to.
        do {
          var collected = Set<String>()
          for arg in args {
            collectTypeNodeLeafNames(arg, into: &collected)
          }
          for tp in typeParams where !collected.contains(tp.name) {
            throw SemanticError(.generic(
              "generic given target leaves type parameter '\(tp.name)' unbound: every parameter must appear in the target pattern"))
          }
        }

        // Check for method-level type parameter conflicts with given-level type parameters
        try checkMethodTypeParameterConflicts(
          methods: methods,
          outerTypeParams: typeParams,
          contextName: "given '\(baseName)'"
        )

        // Initialize extension methods dictionary for this base type.
        // `baseName` is a SPELLING; resolve it to the declaration once here.
        let genericOwnerKey = methodOwnerForName(baseName) ?? .builtin(baseName)
        if genericExtensionMethods[genericOwnerKey] == nil {
          genericExtensionMethods[genericOwnerKey] = []
        }

        // Create a generic Self type for declaration-time checking.
        // For trait-target generic given (e.g. `given[T] [T]Iterator`),
        // Self is a generic parameter constrained by that trait.
        // Self is the receiver PATTERN with each type parameter standing for
        // itself: `given[K, V, R] LazyView[Pair[K, V], R]` checks its members
        // with Self = LazyView[Pair[K, V], R] over generic parameters. The
        // identity form is the degenerate pattern.
        let genericSelfArgs: [Type] = try withNewScope {
          for tp in typeParams {
            try currentScope.defineType(tp.name, type: .genericParameter(name: tp.name))
          }
          return try args.map { try resolveTypeNode($0) }
        }
        let isTraitTarget = visibleTraitInfo(baseName) != nil
        let genericSelfType: Type
        if isTraitTarget {
          genericSelfType = .genericParameter(name: "Self")
        } else if let modifierSelfType = genericSelfTypeForGivenBaseName(baseName, genericArgs: genericSelfArgs) {
          genericSelfType = modifierSelfType
        } else if currentScope.lookupGenericStructTemplate(baseName) != nil {
          genericSelfType = genericStructType(template: baseName, args: genericSelfArgs)
        } else if currentScope.lookupGenericEnumTemplate(baseName) != nil {
          genericSelfType = genericEnumType(template: baseName, args: genericSelfArgs)
        } else {
          genericSelfType = genericStructType(template: baseName, args: genericSelfArgs)
        }

        // Register all method signatures (without checking bodies)
        for method in methods {
          // ONE declaration-time authority for name conflicts
          // (docs/design/method-namespace.md): the namespace's conflict
          // algebra replaces the per-site duplicate checks. Mirrors koralc
          // `collect_given_signatures`'s member loop.
          let verdict = declareMethod(MethodDeclRecord(
            owner: genericOwnerKey,
            name: method.name,
            scope: .family,
            kind: givenMemberDeclKind(providingTrait: providingTrait, methodName: method.name),
            sourceDefId: method.defId))
          switch verdict {
          case .some(.duplicate):
            throw SemanticError.duplicateDefinition(method.name, span: span)
          case .some(.ambiguous):
            try handleError(SemanticError(.generic(
              "Ambiguous method '\(method.name)' for type '\(genericSelfType.description)' via trait extensions"
            ), span: .unknown))
            continue
          case .none:
            break
          }
          // Generic conformances also expose the trait's tool methods. Register
          // those tools against the generic target owner so Tool/Inherent
          // conflicts are order-independent, not only discovered at concrete
          // receiver materialization.
          if let traitDefId = providingTrait {
            let toolEntries = try flattenedTraitToolMethodEntries(forDefId: traitDefId)
            for (toolName, toolEntry) in toolEntries.sorted(by: { $0.key < $1.key }) {
              let toolVerdict = declareMethod(MethodDeclRecord(
                owner: genericOwnerKey,
                name: toolName,
                scope: .family,
                kind: .tool(trait: traitDefId),
                sourceDefId: toolEntry.method.defId))
              switch toolVerdict {
              case .some(.duplicate):
                throw SemanticError.duplicateDefinition(toolName, span: span)
              case .some(.ambiguous):
                try handleError(SemanticError(.generic(
                  "Ambiguous method '\(toolName)' for type '\(genericSelfType.description)' via trait extensions"
                ), span: .unknown))
                continue
              case .none:
                break
              }
            }
          }
          // A generic trait-tool member (`given[T] Trait[T] { ... }`) joins the
          // trait's interface -- trait objects dispatch through it -- and its
          // level follows the container's (traits-and-givens.md): omitted
          // inherits, a written modifier must EQUAL the trait's level. A
          // conformance member's rule is checked in the given-trait handler.
          if isTraitTarget, providingTrait == nil, let toolTrait = visibleTraitInfo(baseName) {
            try checkRequirementImplAccess(
              methodName: method.name, written: method.access, expected: toolTrait.access,
              span: span)
          }
          let (checkedParams, checkedReturnType) = try withNewScope {
            for typeParam in typeParams {
              currentScope.defineGenericParameter(
                typeParam.name, type: .genericParameter(name: typeParam.name))
            }
            try recordGenericTraitBounds(typeParams)

            if isTraitTarget {
              currentScope.defineGenericParameter("Self", type: .genericParameter(name: "Self"))
              genericTraitBounds["Self"] = [.trait(defId: visibleTraitInfo(baseName)?.defId ?? .invalid, name: baseName, args: args)]
            }

            // Register method-level type parameters
            for typeParam in method.typeParameters {
              currentScope.defineGenericParameter(
                typeParam.name, type: .genericParameter(name: typeParam.name))
            }
            try recordGenericTraitBounds(method.typeParameters)

            try currentScope.defineType("Self", type: genericSelfType)
            let receiverMutable = isMutableNominalReceiverType(genericSelfType)
            let selfBindingType = adjustReceiverParameterType(
              paramName: "self",
              resolvedType: genericSelfType,
              receiverMutable: receiverMutable
            )
            currentScope.define("self", selfBindingType, mutable: receiverMutable)

            let returnType = try resolveTypeNode(method.returnType)
            let params = try method.parameters.map { param -> Symbol in
              let resolvedParamType = try resolveTypeNode(param.type)
              let paramType = adjustReceiverParameterType(
                paramName: param.name,
                resolvedType: resolvedParamType,
                receiverMutable: receiverMutable
              )
              return makeLocalSymbol(
                name: param.name, type: paramType,
                kind: .variable(variableKindForResolvedParameter(
                  paramName: param.name,
                  mutable: param.mutable,
                  type: paramType,
                  receiverMutable: receiverMutable)))
            }

            // Defaults validate at the DECLARATION (批 C item 9).
            for (param, sym) in zip(method.parameters, params) {
              if let d = param.defaultValue {
                checkDeclaredDefaultLiteral(d, against: sym.type, contextName: "\(method.name).\(param.name)")
              }
            }

            // Validate drop signature
            if method.name == "drop" {
              try validateCompilerDropSignature(params: params, returnType: returnType, selfType: genericSelfType)
              try validateDropBodyEscape(body: method.body)
            }

            return (params, returnType)
          }

          // Register the method template (without checked body).
          // The declaration must carry its own DefId: two modules' `stamp` on
          // same-named templates are two methods, and a template whose
          // `method.defId` is invalid cannot tell them apart at instantiation.
          // A trait-tool member is interface furniture of the trait and takes
          // its level; a conformance member takes its requirement's; an
          // inherent extension keeps its own annotation.
          let memberTraitDefId =
            providingTrait ?? (isTraitTarget ? visibleTraitInfo(baseName)?.defId : nil)
          let registeredMethod = registeredMethodDeclaration(
            method,
            access: registeredGivenMemberAccess(
              traitDefId: memberTraitDefId, methodName: method.name, ownAccess: method.access),
            ownerKey: genericOwnerKey.display)
          // A conformance `given[T] X: Trait` template IS the trait's method:
          // record the trait so the method face can refuse it where the trait
          // is out of scope. The per-conformance materialization records the
          // same identity later; a template left trait-less here was callable
          // with the trait never imported.
          // Identity receivers keep the legacy universal registration; only a
          // SPECIALIZED receiver (`given[K, V, R] LazyView[Pair[K, V], R]`)
          // carries its pattern, and only it takes the pattern-unified
          // resolution path.
          let ownerPatternArgs: [Type] = {
            let identity = genericSelfArgs.count == typeParams.count
              && zip(genericSelfArgs, typeParams).allSatisfy { arg, tp in
                if case .genericParameter(let name) = arg {
                  return name == tp.name
                }
                return false
              }
            return identity ? [] : genericSelfArgs
          }()
          genericExtensionMethods[genericOwnerKey]!.append(GenericExtensionMethodTemplate(
            typeParams: stampedTypeParameters(typeParams),
            selfTypeArgs: ownerPatternArgs,
            method: registeredMethod,
            conformanceTraitName: providingTrait.flatMap { context.getName($0) },
            conformanceTraitDefId: providingTrait,
            sourceFile: currentSourceFile,
            modulePath: currentModulePath,
            packageID: currentPackageID,
            checkedBody: nil,
            checkedParameters: checkedParams,
            checkedReturnType: checkedReturnType
          ))
          // An inherent generic-given member is marked for the method face.
          // It must still enter the namespace conflict algebra: a same-name
          // trait tool on the concrete target is an explicit ambiguity.
          if providingTrait == nil && !isTraitTarget {
            markInherentMethod(owner: genericOwnerKey, name: registeredMethod.name)
          }
        }
      } else {
        // Non-generic given - collect method signatures for forward reference support
        // Reject concrete type modifier given declarations before type resolution
        switch typeNode {
        case .reference, .pointer, .weakReference:
          throw SemanticError(.generic(
            "Concrete type modifier given declarations are not allowed. " +
            "Use generic form instead, e.g., 'given [T SomeTrait] *T as SomeTrait { ... }'"
          ), span: span)
        default:
          break
        }
        let type = try resolveTypeNode(typeNode)
        guard let typeInfo = givenConcreteTypeInfo(from: type) else {
          // Skip unsupported types, will be caught in pass 3
          return
        }
        let typeName = typeInfo.name
        // Registry keys are OWNER IDENTITIES. `typeName` stays for display and
        // for the std-lib locality check, which ask about the spelling.
        let methodOwnerKey = context.methodOwner(of: type)
        // A specialized target (`given List[Int] { … }`) scopes its methods to
        // that instantiation alone.
        let selfArgs = context.methodOwnerAndArgs(of: type).args
        let instanceScoped = typeParams.isEmpty && !selfArgs.isEmpty
            && !selfArgs.contains(where: { context.containsGenericParameter($0) })

        if enforceTypeDeclarationModuleLocality, let owner = typeInfo.owner {
          try enforceGivenOwnerLocality(owner, span: span)
        }

        if extensionMethods[methodOwnerKey] == nil {
          extensionMethods[methodOwnerKey] = [:]
        }
        if genericExtensionMethods[methodOwnerKey] == nil {
          genericExtensionMethods[methodOwnerKey] = []
        }

        // Pre-register method signatures (without checking bodies)
        for method in methods {
          // ONE declaration-time authority (docs/design/method-namespace.md) --
          // see the generic branch above. An instance member joins the
          // instance scope whatever shape it has; a plain `given Plain { … }`
          // is family-scoped like a generic given.
          let verdict = declareMethod(MethodDeclRecord(
            owner: methodOwnerKey,
            name: method.name,
            scope: instanceScoped ? .instance(args: selfArgs) : .family,
            kind: givenMemberDeclKind(providingTrait: providingTrait, methodName: method.name),
            sourceDefId: method.defId))
          switch verdict {
          case .some(.duplicate):
            throw SemanticError.duplicateDefinition(method.name, span: span)
          case .some(.ambiguous):
            try handleError(SemanticError(.generic(
              "Ambiguous method '\(method.name)' for type '\(type.description)' via trait extensions"
            ), span: span))
            continue
          case .none:
            break
          }
          let registeredMethod = registeredMethodDeclaration(
            method,
            access: registeredGivenMemberAccess(
              traitDefId: providingTrait, methodName: method.name, ownAccess: method.access),
            ownerKey: methodInstanceOwnerKey(type))
          let methodType = try withNewScope {
            for typeParam in registeredMethod.typeParameters {
              currentScope.defineGenericParameter(
                typeParam.name, type: .genericParameter(name: typeParam.name))
            }
            try recordGenericTraitBounds(registeredMethod.typeParameters)

            try currentScope.defineType("Self", type: type)
            let receiverMutable = isMutableNominalReceiverType(type)
            let selfBindingType = adjustReceiverParameterType(
              paramName: "self",
              resolvedType: type,
              receiverMutable: receiverMutable
            )
            currentScope.define("self", selfBindingType, mutable: receiverMutable)

            let returnType = try resolveTypeNode(registeredMethod.returnType)
            let params = try registeredMethod.parameters.map { param -> Parameter in
              let resolvedParamType = try resolveTypeNode(param.type)
              let paramType = adjustReceiverParameterType(
                paramName: param.name,
                resolvedType: resolvedParamType,
                receiverMutable: receiverMutable
              )
              let passKind = passKindForResolvedParameter(
                paramName: param.name,
                type: paramType,
                receiverMutable: receiverMutable)
              return Parameter(type: paramType, kind: passKind)
            }

            return Type.function(parameters: params, returns: returnType, isSendable: false)
          }

          let methodSymbol = makeMethodSymbol(
            name: registeredMethod.name,
            type: methodType,
            access: registeredMethod.access,
            ownerKey: methodInstanceOwnerKey(type),
            preferredDefId: registeredMethod.defId,
            typeParameters: registeredMethod.typeParameters
          )
          registerReceiverStyleMethod(
            methodSymbol,
            parameters: registeredMethod.parameters,
            declaredName: registeredMethod.name,
            owner: .extensionTemplate(ownerDefId: context.ownerDefId(of: type) ?? .invalid),
            traitMethodParameters: providingTrait.flatMap { traitDeclsByDefId[$0] }?
              .methods.first(where: { $0.name == registeredMethod.name })?.parameters
          )

          if registeredMethod.typeParameters.isEmpty {
            if instanceScoped {
              registerInstanceMethod(
                owner: methodOwnerKey, name: registeredMethod.name, selfArgs: selfArgs,
                symbol: methodSymbol, sourceDefId: methodSymbol.defId,
                inherent: providingTrait == nil, providingTrait: providingTrait)
            } else {
              extensionMethods[methodOwnerKey]![registeredMethod.name] = methodSymbol
              // METHOD FACE (§3.4): a conformance member travels with its trait;
              // an inherent member is always callable.
              if let providingTrait {
                markTraitProvidedMethod(
                  owner: methodOwnerKey, name: registeredMethod.name, traitDefId: providingTrait)
              } else {
                markInherentMethod(owner: methodOwnerKey, name: registeredMethod.name)
              }
            }
          } else {
            genericExtensionMethods[methodOwnerKey]!.append(GenericExtensionMethodTemplate(
              typeParams: [],
              selfTypeArgs: instanceScoped ? selfArgs : [],
              method: registeredMethod,
              conformanceTraitName: providingTrait.flatMap { context.getName($0) },
              conformanceTraitDefId: providingTrait,
              sourceFile: currentSourceFile,
              modulePath: currentModulePath,
              packageID: currentPackageID,
              checkedBody: nil,
              checkedParameters: nil,
              checkedReturnType: nil
            ))
          }
        }
      }

    case .givenTraitDeclaration(let typeParams, let typeNode, let traitNode, let methods, let span):
      self.currentSpan = span
      try rejectBareGenericGivenTargetIfNeeded(typeNode, typeParams: typeParams)
      let traitConstraint = try SemaUtils.resolveTraitConstraint(from: traitNode)
      let traitName = traitConstraint.baseName
      try validateTraitName(traitName)

      let selfType: Type
      let localityBaseName: String?
      if !typeParams.isEmpty {
        let (baseName, args) = try decomposeGenericGivenTypeNode(typeNode)
        localityBaseName = baseName
        if args.count != typeParams.count {
          throw SemanticError.typeMismatch(
            expected: "\(typeParams.count) generic params", got: "\(args.count)")
        }
        for (i, arg) in args.enumerated() {
          guard case .identifier(let argName, _) = arg, argName == typeParams[i].name else {
            throw SemanticError.invalidOperation(
              op: "generic given specialization not supported", type1: String(describing: arg), type2: "")
          }
        }
        // A weak self -- `given[T ...] ?T as Trait` -- needs its referent gate
        // before anything else weighs in on this given: the referent objection
        // is the one diagnostic, not a prelude to the locality one.
        try enforceGivenSelfTypeWeakReferent(typeNode, typeParams: typeParams)
        let genericSelfArgs = typeParams.map { Type.genericParameter(name: $0.name) }
        if let modifierSelfType = genericSelfTypeForGivenBaseName(baseName, genericArgs: genericSelfArgs) {
          selfType = modifierSelfType
        } else if currentScope.lookupGenericStructTemplate(baseName) != nil {
          selfType = genericStructType(template: baseName, args: genericSelfArgs)
        } else if currentScope.lookupGenericEnumTemplate(baseName) != nil {
          selfType = genericEnumType(template: baseName, args: genericSelfArgs)
        } else {
          throw SemanticError.invalidOperation(
            op: "generic given on non-generic type", type1: baseName, type2: "")
        }
      } else {
        localityBaseName = nil
        // Reject concrete type modifier given declarations before type resolution
        switch typeNode {
        case .reference, .pointer, .weakReference:
          throw SemanticError(.generic(
            "Concrete type modifier given declarations are not allowed. " +
            "Use generic form instead, e.g., 'given [T SomeTrait] *T as SomeTrait { ... }'"
          ), span: span)
        default:
          break
        }
        selfType = try resolveTypeNode(typeNode)
      }

      // Orphan rule (rule 2) for `given T as Trait`, EVERY self-type shape --
      // nominal, generic, pointer/ref/weak -- and before conflict detection: a
      // locality failure is one terminal diagnostic and must not cascade into
      // a conformance conflict on an already-illegal given.
      if let typeOwner = givenConformanceTypeOwner(baseName: localityBaseName, selfType: selfType) {
        if let traitOwner = givenTraitOwner(named: traitName) {
          try enforceGivenConformanceLocality(
            selfType: selfType, traitName: traitName,
            typeOwner: typeOwner, traitOwner: traitOwner, span: span)
        } else {
          // Trait not found or built-in — only std can declare this
          try enforceGivenOwnerLocality(typeOwner, span: span)
        }
      }

      let traitArgTypes: [Type] = try withNewScope {
        for typeParam in typeParams {
          currentScope.defineGenericParameter(
            typeParam.name,
            type: .genericParameter(name: typeParam.name)
          )
        }
        try recordGenericTraitBounds(typeParams)
        try currentScope.defineType("Self", type: selfType)
        switch traitConstraint {
        case .mutable, .foreign, .sendable:
          return []
        case .trait(_, _, let argNodes):
          return try argNodes.map { try resolveTypeNode($0) }
        }
      }

      let key = conformanceKey(
        selfType: selfType,
        traitName: traitName,
        traitTypeArgs: traitArgTypes
      )
      // One conformance per (self type, trait DECLARATION): a second `given`
      // conflicts whatever type arguments the trait carries, so `given Vec:
      // Add[Int]` and `given Vec: Add[Vec]` collide exactly like two
      // `given Point: T` do.
      if let origin = conformanceOwnerClash(in: declaredConformances, matching: key) {
        let originSuffix = " already declared at line \(origin.line)"
        throw SemanticError(.generic(
          "Conflicting conformance: 'given \(selfType) \(traitName)'\(originSuffix)"
        ), span: span)
      }
      declaredConformances.insert(key)
      conformanceDeclOrigins[key] = span
      recordedConformances.append(RecordedConformance(
        selfType: selfType,
        typeParamNames: typeParams.map { $0.name },
        ownerConstraints: Dictionary(typeParams.map { ($0.name, $0.constraints) }, uniquingKeysWith: { first, _ in first }),
        traitDefId: key.traitDefId,
        traitTypeArgs: traitArgTypes
      ))

      // sendable trait 的实现类型必须自身 sendable（safe / unsafe 形态都
      // 算），trait object 才能恒 sendable（concurrency-design.md §trait
      // sendability）。泛型实现必须**证明**每个实参 sendable——约束位收口
      // （`given[T: sendable] Box[T]: Ping`）；宽松读法会让「X: sendable
      // trait ⟹ X sendable」的约束转发为假（2026-11-09 裁定）。
      //
      // The verdict must run with the given's own bounds live: they are
      // registered per scope, so re-enter one for the check.
      if context.isSendableTrait(key.traitDefId) {
        try withNewScope {
          for typeParam in typeParams {
            currentScope.defineGenericParameter(
              typeParam.name, type: .genericParameter(name: typeParam.name))
          }
          try recordGenericTraitBounds(typeParams)
          if !satisfiesSendableConstraint(selfType) {
            if context.isSendableType(selfType) {
              recordError(
                "Type '\(selfType)' must be sendable to implement sendable trait '\(traitName)'; give its generic parameters 'sendable' bounds",
                at: typeNode.span)
            } else {
              recordError(
                "Type '\(selfType)' must be sendable to implement sendable trait '\(traitName)'",
                at: typeNode.span)
            }
          }
        }
      }

      // Populate blanketGivenConstraints cache for type modifier given declarations.
      // E.g., `given [T Eq] T ref Eq` → blanketGivenConstraints["Ref:<Eq's DefId>"] = [Eq]
      //
      // The key carries the trait's DECLARATION identity; `traitName` is
      // display-only and two same-named traits from different modules would
      // otherwise share one slot. The constraints are stored as BOUNDS, not
      // names: a consumer must dispatch on the kind (`mutable` is a shape on
      // the inner type, not a trait called "mutable"), and the name alone
      // cannot say which.
      if !typeParams.isEmpty {
        let modifierName = modifierBaseName(for: typeNode) ?? ""
        if !modifierName.isEmpty {
          let constraints = typeParams.flatMap { param in
            param.constraints
          }
          let traitDefId = visibleTraitInfo(traitName)?.defId ?? .invalid
          let blanketKey = "\(modifierName):\(traitDefId.id)"
          blanketGivenConstraints[blanketKey] = constraints
        }
      }

      if !methods.isEmpty {
        let preRegisteredMethods: [MethodDeclaration]
        if let traitInfo = visibleTraitInfo(traitName) {
          preRegisteredMethods = methods.map { method in
            // A requirement implementation is registered at the requirement's
            // level -- the level of the trait that declares it (接口件随容器).
            // A written modifier is checked at the declaration site to EQUAL
            // that level, so the stamp can take the level unconditionally
            // (mirror of bootstrap's `conformance_member_registration_access`).
            return registeredMethodDeclaration(
              method,
              access: registeredGivenMemberAccess(
                traitDefId: traitInfo.defId, methodName: method.name, ownAccess: method.access),
              ownerKey: traitName)
          }
        } else {
          preRegisteredMethods = methods.map { registeredMethodDeclaration($0, ownerKey: traitName) }
        }

        var hasExistingMethodSignature = false

        if !typeParams.isEmpty {
          let baseName: String
          if case .generic(let name, _, _) = typeNode {
            baseName = name
          } else {
            baseName = modifierBaseName(for: typeNode) ?? ""
          }
          if !baseName.isEmpty {
            // `baseName` is a SPELLING; resolve it to the declaration once here.
            let genericOwnerKey = methodOwnerForName(baseName) ?? .builtin(baseName)
            let existingGeneric = Set((genericExtensionMethods[genericOwnerKey] ?? []).map { $0.method.name })
            let existingIntrinsic = Set((genericIntrinsicExtensionMethods[genericOwnerKey] ?? []).map { $0.method.name })
            hasExistingMethodSignature = methods.contains {
              existingGeneric.contains($0.name) || existingIntrinsic.contains($0.name)
            }
          }
        } else {
          let methodOwnerKey = context.methodOwner(of: selfType)
          let typeName: String? = {
            switch selfType {
            case .structure(let defId), .`enum`(let defId):
              return context.getName(defId)
            case .int, .int8, .int16, .int32, .int64,
                 .uint, .uint8, .uint16, .uint32, .uint64,
                 .wrappingInt, .wrappingInt8, .wrappingInt16, .wrappingInt32, .wrappingInt64,
                 .wrappingUInt, .wrappingUInt8, .wrappingUInt16, .wrappingUInt32, .wrappingUInt64,
                 .float32, .float64, .bool:
              return selfType.description
            default:
              return nil
            }
          }()
          if let typeName {
            let existingConcrete = Set((extensionMethods[methodOwnerKey] ?? [:]).keys)
            hasExistingMethodSignature = preRegisteredMethods.contains { existingConcrete.contains($0.name) }
            // Track concrete extension slots by method declaration identity so one
            // declaration reaching the same type through multiple trait paths can
            // be reused without being reported as ambiguous. (The ambiguity
            // itself is reported by the namespace algebra above.)
            for method in preRegisteredMethods {
              if extensionMethodTraitSources[methodOwnerKey] == nil {
                extensionMethodTraitSources[methodOwnerKey] = [:]
              }
              if extensionMethodTraitSources[methodOwnerKey]![method.name] == nil {
                extensionMethodTraitSources[methodOwnerKey]![method.name] = []
              }
              let existingSources = extensionMethodTraitSources[methodOwnerKey]![method.name]!
              if !existingSources.contains(method.defId) {
                extensionMethodTraitSources[methodOwnerKey]![method.name]!.append(method.defId)
              }
            }
          }
        }

        if !hasExistingMethodSignature {
          try collectGivenSignatures(
            .givenDeclaration(typeParams: typeParams, type: typeNode, methods: preRegisteredMethods, span: span),
            enforceTypeDeclarationModuleLocality: false,
            providingTrait: visibleTraitInfo(traitName)?.defId
          )
        } else {
          // These members bypass `collectGivenSignatures`; run the namespace
          // algebra here (same keys and scope the collect branches derive) so
          // they still take part in name conflicts. A name already taken on
          // this type is settled by that algebra: requirement-vs-inherent is
          // its Duplicate row, in every declaration order.
          let skipOwnerKey: MethodOwner
          let skipScope: MethodScope
          if !typeParams.isEmpty {
            let skipBaseName: String
            if case .generic(let name, _, _) = typeNode {
              skipBaseName = name
            } else {
              skipBaseName = modifierBaseName(for: typeNode) ?? ""
            }
            skipOwnerKey = methodOwnerForName(skipBaseName) ?? .builtin(skipBaseName)
            skipScope = .family
          } else {
            skipOwnerKey = context.methodOwner(of: selfType)
            let skipArgs = context.methodOwnerAndArgs(of: selfType).args
            skipScope = (!skipArgs.isEmpty
              && !skipArgs.contains(where: { context.containsGenericParameter($0) }))
              ? .instance(args: skipArgs) : .family
          }
          let skipProvidingDefId = visibleTraitInfo(traitName)?.defId
          for method in preRegisteredMethods {
            let verdict = declareMethod(MethodDeclRecord(
              owner: skipOwnerKey,
              name: method.name,
              scope: skipScope,
              kind: givenMemberDeclKind(
                providingTrait: skipProvidingDefId, methodName: method.name),
              sourceDefId: method.defId))
            switch verdict {
            case .some(.duplicate):
              throw SemanticError.duplicateDefinition(method.name, span: span)
            case .some(.ambiguous):
              try handleError(SemanticError(.generic(
                "Ambiguous method '\(method.name)' for type '\(selfType.description)' via trait extensions"
              ), span: span))
            case .none:
              break
            }
          }
        }
      }

      if isStdDropTrait(resolveBound(traitConstraint).defId) {
        // 没有 drop 成员的 impl 走不到方法级校验，布局拒收也要在这里挡。
        try validateDropTargetLayout(selfType)
        markExplicitDropConformanceTarget(selfType)
      }
      
    case .intrinsicGivenDeclaration(let typeParams, let typeNode, let methods, let span):
      self.currentSpan = span
      try rejectBareGenericGivenTargetIfNeeded(typeNode, typeParams: typeParams)
      if !typeParams.isEmpty {
        // Generic intrinsic given - register method signatures
        let baseName: String
        switch typeNode {
        case .generic(let name, _, _):
          baseName = name
        case .pointer(_, let mutable, _):
          baseName = mutable ? "MutPtr" : "Ptr"
        case .reference(_, let mutable, _):
          baseName = mutable ? "MutRef" : "Ref"
        case .weakReference(_, let mutable, _):
          baseName = mutable ? "MutWeakRef" : "WeakRef"
        default:
          throw SemanticError.invalidOperation(
            op: "generic given on non-generic type", type1: "", type2: "")
        }

        let genericOwnerKey = methodOwnerForName(baseName) ?? .builtin(baseName)
        if genericIntrinsicExtensionMethods[genericOwnerKey] == nil {
          genericIntrinsicExtensionMethods[genericOwnerKey] = []
        }

        for m in methods {
          // ONE declaration-time authority (docs/design/method-namespace.md) --
          // the generic intrinsic path mirrors the generic ordinary one.
          let verdict = declareMethod(MethodDeclRecord(
            owner: genericOwnerKey,
            name: m.name,
            scope: .family,
            kind: MethodDeclKind.inherent,
            // `IntrinsicMethodDeclaration` carries no DefId; mint one so each
            // declaration keeps its own namespace identity.
            sourceDefId: context.allocateDefId(
              modulePath: currentModulePath, name: m.name, kind: .function,
              sourceFile: currentSourceFile)))
          switch verdict {
          case .some(.duplicate):
            throw SemanticError.duplicateDefinition(m.name, span: span)
          case .some(.ambiguous):
            try handleError(SemanticError(.generic(
              "Ambiguous method '\(m.name)' for type '\(baseName)' via trait extensions"
            ), span: span))
            continue
          case .none:
            break
          }

          genericIntrinsicExtensionMethods[genericOwnerKey]!.append((typeParams: typeParams, method: m))
        }
      } else {
        // Non-generic intrinsic given - collect method signatures for forward reference support
        let type = try resolveTypeNode(typeNode)
        
        let typeName: String
        switch type {
        case .structure(let defId):
          typeName = context.getName(defId) ?? ""
        case .`enum`(let defId):
          typeName = context.getName(defId) ?? ""
        case .int, .int8, .int16, .int32, .int64,
             .uint, .uint8, .uint16, .uint32, .uint64,
             .wrappingInt, .wrappingInt8, .wrappingInt16, .wrappingInt32, .wrappingInt64,
             .wrappingUInt, .wrappingUInt8, .wrappingUInt16, .wrappingUInt32, .wrappingUInt64,
             .float32, .float64,
             .bool:
          typeName = type.description
        default:
          // Skip unsupported types, will be caught in pass 3
          return
        }
        
        let methodOwnerKey = context.methodOwner(of: type)
        if extensionMethods[methodOwnerKey] == nil {
          extensionMethods[methodOwnerKey] = [:]
        }
        
        // Pre-register method signatures (without checking bodies)
        for method in methods {
          // ONE declaration-time authority (docs/design/method-namespace.md).
          let verdict = declareMethod(MethodDeclRecord(
            owner: methodOwnerKey,
            name: method.name,
            scope: .family,
            kind: MethodDeclKind.inherent,
            // `IntrinsicMethodDeclaration` carries no DefId; mint one so each
            // declaration keeps its own namespace identity.
            sourceDefId: context.allocateDefId(
              modulePath: currentModulePath, name: method.name, kind: .function,
              sourceFile: currentSourceFile)))
          switch verdict {
          case .some(.duplicate):
            throw SemanticError.duplicateDefinition(method.name, span: span)
          case .some(.ambiguous):
            try handleError(SemanticError(.generic(
              "Ambiguous method '\(method.name)' for type '\(type.description)' via trait extensions"
            ), span: span))
            continue
          case .none:
            break
          }
          let methodType = try withNewScope {
            try currentScope.defineType("Self", type: type)
            // Method-level type parameters are binders for the signature
            // itself: `f[T Any](self) T` spells its return type
            // through one. They shadow anything named alike (genericParameters
            // is consulted before typeNames in lookupTypeInternal).
            for typeParam in method.typeParameters {
              currentScope.defineGenericParameter(typeParam.name, type: .genericParameter(name: typeParam.name))
            }

            let returnType = try resolveTypeNode(method.returnType)
            let params = try method.parameters.map { param -> Parameter in
              let paramType = try resolveTypeNode(param.type)
              let passKind = passKindForParameterType(paramType)
              return Parameter(type: paramType, kind: passKind)
            }
            
            return Type.function(parameters: params, returns: returnType, isSendable: false)
          }
          
          let methodSymbol = makeMethodSymbol(
            name: method.name,
            type: methodType,
            access: method.access,
            ownerKey: methodLabelKey(type),
            typeParameters: method.typeParameters
          )
          registerReceiverStyleMethod(
            methodSymbol,
            parameters: method.parameters,
            declaredName: method.name,
            owner: .concreteType(ownerType: type)
          )

          // A method-generic method is a template, not a face-visible name: it
          // lands in `genericExtensionMethods`, the table
          // `resolveGenericMethodWithExplicitTypeArgs` consults. Same split the
          // ordinary `given` path makes.
          if method.typeParameters.isEmpty {
            extensionMethods[methodOwnerKey]![method.name] = methodSymbol
            // A given containing intrinsic members is inherent: no face gate (§3.4).
            markInherentMethod(owner: methodOwnerKey, name: method.name)
          } else {
            if genericExtensionMethods[methodOwnerKey] == nil {
              genericExtensionMethods[methodOwnerKey] = []
            }
            // An intrinsic method has no body; the placeholder never runs
            // because the call lowers to a scalar op before codegen.
            if method.isUnsafe {
              context.recordUnsafeDef(methodSymbol.defId)
            }
            let tmplMethod = MethodDeclaration(
              name: method.name,
              typeParameters: method.typeParameters,
              parameters: method.parameters,
              returnType: method.returnType,
              body: .integerLiteral("0", span: .unknown),
              access: method.access,
              isUnsafe: method.isUnsafe,
              defId: methodSymbol.defId
            )
            genericExtensionMethods[methodOwnerKey]!.append(GenericExtensionMethodTemplate(
              typeParams: [],
              selfTypeArgs: [],
              method: tmplMethod,
              conformanceTraitName: nil,
              sourceFile: currentSourceFile,
              modulePath: currentModulePath,
              packageID: currentPackageID,
              checkedBody: nil,
              checkedParameters: nil,
              checkedReturnType: nil
            ))
          }
        }
      }

    case .globalStructDeclaration(let name, let typeParameters, let parameters, let isMutable, let sendability, let access, let span, let nameSpan):
      self.currentSpan = span
      // Resolve non-generic struct types so function signatures can reference them
      if typeParameters.isEmpty {
        // Non-generic struct: resolve member types and finalize the type definition
        let isPrivate = (access == .private)
        let placeholder = isPrivate
          ? currentScope.lookupType(name, sourceFile: currentSourceFile)!
          : currentScope.lookupType(name)!

        let params = try parameters.map { param -> Symbol in
          let paramType = try resolveTypeNode(param.type)
          try assertNotOpaqueValueType(paramType, span: span)
          try assertNoBorrowedReferenceType(paramType, context: "struct field '\(param.name)'", span: span)
          try assertNoNeverType(paramType, context: "struct field '\(param.name)'", span: span)
          // Only the SAFE `sendable` form checks its fields (`unsafe sendable`
          // is the developer's promise); the check is recoverable like the
          // bootstrap's, so one bad field does not hide the next (concurrency-design.md).
          if sendability == .sendable, !context.isSendableType(paramType) {
            try handleError(SemanticError(
              .generic("sendable type '\(name)' cannot have non-sendable field '\(param.name)'"),
              span: span
            ))
          }
          // Allow direct recursion in structs — the compiler will
          // automatically insert hidden indirect layers for recursive types.
          return makeLocalSymbol(
            name: param.name, type: paramType,
            kind: param.mutable ? .variable(.MutableValue) : .variable(.Value))
        }

        // Update typed def info and overwrite the placeholder
        if case .structure(let defId) = placeholder {
          let members = zip(params, parameters).map { (sym, param) in
            let fieldAccess = param.access
            return (name: context.getName(sym.defId) ?? "<unknown>", type: sym.type, mutable: sym.isMutable(), access: fieldAccess, named: param.named, defaultValue: param.defaultValue)
          }
          context.updateStructInfo(
            defId: defId,
            members: members,
            isGenericInstantiation: false,
            typeArguments: nil,
            isMutable: isMutable
          )
          // Second-chance nominal sendability registration on the resolved
          // def id (mirrors the bootstrap's re-registration after resolution).
          context.setTypeSendability(defId, sendability)
          let resolvedType = Type.structure(defId: defId)
          if isPrivate {
            currentScope.overwritePrivateType(name, sourceFile: currentSourceFile, type: resolvedType)
          } else {
            currentScope.overwriteType(name, type: resolvedType)
          }
        }
      }
      // Generic structs are handled in pass 3

    case .foreignTypeDeclaration(let name, let fields, _, let sendability, let access, let span, _):
      self.currentSpan = span
      let isPrivate = (access == .private)
      let placeholder = isPrivate
        ? currentScope.lookupType(name, sourceFile: currentSourceFile)!
        : currentScope.lookupType(name)!
      // Second-chance nominal sendability registration on the resolved def id
      // for BOTH forms -- the opaque one registers too (mirrors the bootstrap's
      // `.StructureType(def_id) or .OpaqueType(def_id)` re-registration).
      switch placeholder {
      case .structure(let defId), .opaque(let defId):
        context.setTypeSendability(defId, sendability)
      default:
        break
      }
      guard let fields else {
        break
      }

      var resolvedFields: [(name: String, type: Type)] = []
      for field in fields {
        let fieldType = try resolveTypeNode(field.type)
        try assertNotOpaqueValueType(fieldType, span: span)
        try assertNoBorrowedReferenceType(fieldType, context: "foreign struct field '\(field.name)'", span: span)
        try assertNoNeverType(fieldType, context: "foreign struct field '\(field.name)'", span: span)
        // An opaque field has no layout; only `*FILE` can hold one.
        try enforceForeignConstraint(fieldType, context: "foreign struct field '\(field.name)'")
        if fieldType == placeholder {
          throw SemanticError.invalidOperation(
            op: "Direct recursion in foreign struct \(name) not allowed (use ptr)",
            type1: field.name,
            type2: ""
          )
        }
        // Only the SAFE `sendable` form checks its fields (`unsafe sendable`
        // is the developer's promise); recoverable like the bootstrap's
        // (concurrency-design.md).
        if sendability == .sendable, !context.isSendableType(fieldType) {
          try handleError(SemanticError(
            .generic("sendable type '\(name)' cannot have non-sendable field '\(field.name)'"),
            span: span
          ))
        }
        resolvedFields.append((name: field.name, type: fieldType))
      }

      if case .structure(let defId) = placeholder {
        let members = resolvedFields.map { (name: $0.name, type: $0.type, mutable: true, access: AccessModifier.public, named: false, defaultValue: nil as ExpressionNode?) }
        context.updateStructInfo(
          defId: defId,
          members: members,
          isGenericInstantiation: false,
          typeArguments: nil
        )
        context.updateForeignStructFields(defId: defId, fields: resolvedFields)
        let resolvedType = Type.structure(defId: defId)
        if isPrivate {
          currentScope.overwritePrivateType(name, sourceFile: currentSourceFile, type: resolvedType)
        } else {
          currentScope.overwriteType(name, type: resolvedType)
        }
      }
      
    case .globalEnumDeclaration(let name, let typeParameters, let cases, let sendability, let access, let isNonExhaustive, let span, let nameSpan):
      self.currentSpan = span
      // Resolve non-generic enum types so function signatures can reference them
      if typeParameters.isEmpty {
        // Non-generic enum: resolve case types and finalize the type definition
        let isPrivate = (access == .private)
        let placeholder = isPrivate
          ? currentScope.lookupType(name, sourceFile: currentSourceFile)!
          : currentScope.lookupType(name)!

        var enumCases: [EnumCase] = []
        for c in cases {
          var params: [(name: String, type: Type, access: AccessModifier, named: Bool, defaultValue: ExpressionNode?)] = []
          for p in c.parameters {
            let resolved = try resolveTypeNode(p.type)
            try assertNotOpaqueValueType(resolved, span: span)
            try assertNoBorrowedReferenceType(resolved, context: "enum payload '\(name).\(c.name).\(p.name)'", span: span)
            try assertNoNeverType(resolved, context: "enum payload '\(name).\(c.name).\(p.name)'", span: span)
            // Only the SAFE `sendable` form checks its payloads (`unsafe sendable`
            // is the developer's promise); recoverable like the bootstrap's
            // (concurrency-design.md).
            if sendability == .sendable, !context.isSendableType(resolved) {
              try handleError(SemanticError(
                .generic("sendable type '\(name)' cannot have non-sendable payload '\(c.name).\(p.name)'"),
                span: span
              ))
            }
            // Allow direct recursion in enums — the compiler will automatically
            // insert hidden indirect layers for recursive types per the simplified type system RFC.
            if let d = p.defaultValue {
              checkDeclaredDefaultLiteral(d, against: resolved, contextName: "\(name).\(c.name).\(p.name)")
            }
            params.append((name: p.name, type: resolved, access: .public, named: p.named, defaultValue: p.defaultValue))
          }
          enumCases.append(EnumCase(name: c.name, parameters: params))
        }

        // Update typed def info and overwrite the placeholder
        if case .`enum`(let defId) = placeholder {
          context.updateEnumInfo(
            defId: defId,
            cases: enumCases,
            isNonExhaustive: isNonExhaustive,
            isGenericInstantiation: false,
            typeArguments: nil
          )
          // Second-chance nominal sendability registration on the resolved
          // def id (mirrors the bootstrap's re-registration after resolution).
          context.setTypeSendability(defId, sendability)
          let resolvedType = Type.`enum`(defId: defId)
          if isPrivate {
            currentScope.overwritePrivateType(name, sourceFile: currentSourceFile, type: resolvedType)
          } else {
            currentScope.overwriteType(name, type: resolvedType)
          }
        }
      }
      // Generic enums are handled in pass 3
      
    case .globalFunctionDeclaration(let name, let typeParameters, let parameters, let returnTypeNode, _, let access, _, let span, _):
      self.currentSpan = span
      let genericTypeParameters = typeParameters
      // Register function signature so it can be called from methods defined earlier
      if genericTypeParameters.isEmpty {
        // Non-generic function: register signature now. A signature that fails
        // to resolve is still REGISTERED, at error type, so the declarations
        // after this one see the function they wrote instead of an undefined
        // name. The complaint stays about the signature; it does not become a
        // second one at every call site.
        let resolvedSignature: (params: [Parameter], returnType: Type)?
        do {
          let returnType = try resolveTypeNode(returnTypeNode)
          try assertNotOpaqueValueType(returnType, span: span)
          try assertNoBorrowedReferenceType(returnType, context: "function return type", span: span)
          let params = try parameters.map { param -> Parameter in
            let paramType = try resolveTypeNode(param.type)
            try assertNotOpaqueValueType(paramType, span: span)
            try assertNoNeverType(paramType, context: "function parameter '\(param.name)'", span: span)
            // In Koral, 'mutable' in parameter means it's a mutable reference (ref)
            let passKind = passKindForParameterType(paramType)
            return Parameter(type: paramType, kind: passKind)
          }
          // Defaults validate at the DECLARATION (批 C item 9): a wrong
          // default errors here, with zero callers.
          for (param, resolved) in zip(parameters, params) {
            if let d = param.defaultValue {
              checkDeclaredDefaultLiteral(d, against: resolved.type, contextName: "\(name).\(param.name)")
            }
          }
          resolvedSignature = (params, returnType)
        } catch let error as SemanticError {
          try? handleError(error)
          resolvedSignature = nil
        }
        let functionType: Type
        // Top-level function values capture no environment: naturally
        // `sendable` (koralc derivation rule 5).
        if let resolvedSignature {
          functionType = Type.function(parameters: resolvedSignature.params, returns: resolvedSignature.returnType, isSendable: true)
        } else {
          functionType = Type.function(
            parameters: parameters.map { _ in Parameter(type: .error, kind: .byVal) },
            returns: .error,
            isSendable: true
          )
        }

        // Store named parameter info for call-site validation
        let namedParamInfo = parameters.map { (name: $0.name, named: $0.named, defaultValue: $0.defaultValue) }

        // For private functions, use file-isolated registration
        let isPrivate = (access == .private)
        if isPrivate {
          currentScope.definePrivateFunction(name, sourceFile: currentSourceFile, type: functionType, modulePath: currentModulePath)
        } else {
          currentScope.defineFunctionWithModulePath(name, functionType, modulePath: currentModulePath, access: access)
        }

        // Register named parameter info by DefId
        if let funcDefId = currentScope.lookup(name, sourceFile: isPrivate ? currentSourceFile : nil) {
          functionNamedParams[funcDefId] = namedParamInfo
        }
      } else {
        // Generic function: register placeholder template in pass 2 so
        // submodule code processed earlier in pass 3 can resolve it.
        let defId = declaredGenericFunctionTemplateDefIdForCurrentGlobal(name: name, access: access)
          ?? defIdMap.allocate(
            modulePath: currentModulePath,
            name: name,
            kind: .genericTemplate(.function),
            sourceFile: currentSourceFile,
            access: access,
            packageID: currentPackageID,
            span: span
          )

        let dummyBody = ExpressionNode.booleanLiteral(false, span: .unknown)
        let template = GenericFunctionTemplate(
          defId: defId,
          typeParameters: stampedTypeParameters(genericTypeParameters),
          parameters: parameters,
          returnType: returnTypeNode,
          body: dummyBody
        )
        currentScope.defineGenericFunctionTemplate(name, template: template)
        
        // Store named parameter info for call-site validation
        functionNamedParams[defId] = parameters.map { (name: $0.name, named: $0.named, defaultValue: $0.defaultValue) }
      }
      // Generic functions are fully checked in pass 3

    case .foreignFunctionDeclaration(let name, let parameters, let returnTypeNode, _, _, let access, _, let span, let nameSpan):
      self.currentSpan = span
      let isPrivate = (access == .private)
      if hasConflictingGlobalDefinition(name: name, access: access, sourceFile: currentSourceFile) {
        throw SemanticError.duplicateDefinition(name, span: nameSpan)
      }

      let returnType = try resolveTypeNode(returnTypeNode)
      try assertNotOpaqueValueType(returnType, span: span)
      let params = try parameters.map { param -> Parameter in
        let paramType = try resolveTypeNode(param.type)
        try assertNotOpaqueValueType(paramType, span: span)
        try assertNoNeverType(paramType, context: "foreign function parameter '\(param.name)'", span: span)
        let passKind = passKindForParameterType(paramType)
        return Parameter(type: paramType, kind: passKind)
      }
      try validateSignatureTypeVisibility(
        symbolName: name,
        symbolAccess: access,
        signatureTypes: params.map { $0.type } + [returnType],
        span: nameSpan
      )
      // A `let foreign` function IS a bare C function pointer: its value type
      // is `foreign (..) -> ..`, not a Koral closure.
      let functionType = Type.foreignFunction(parameters: params, returns: returnType)
      if isPrivate {
        currentScope.definePrivateFunction(name, sourceFile: currentSourceFile, type: functionType, modulePath: currentModulePath)
      } else {
        currentScope.defineFunctionWithModulePath(name, functionType, modulePath: currentModulePath, access: access)
      }
      
    case .intrinsicFunctionDeclaration(let name, let typeParameters, let parameters, let returnTypeNode, let access, _, let span, _):
      self.currentSpan = span
      let genericTypeParameters = typeParameters
      // Register intrinsic function signature so it can be called from methods defined earlier
      if genericTypeParameters.isEmpty {
        let returnType = try resolveTypeNode(returnTypeNode)
        let params = try parameters.map { param -> Parameter in
          let paramType = try resolveTypeNode(param.type)
          try assertNotOpaqueValueType(paramType, span: span)
          try assertNoNeverType(paramType, context: "intrinsic function parameter '\(param.name)'", span: span)
          let passKind = passKindForParameterType(paramType)
          return Parameter(type: paramType, kind: passKind)
        }
        let functionType = Type.function(parameters: params, returns: returnType, isSendable: true)
        currentScope.defineFunctionWithModulePath(name, functionType, modulePath: currentModulePath, access: access)
      } else {
        // Register generic intrinsic function template in pass 2 so that
        // submodule code processed in pass 3 can find it (submodule nodes
        // are collected before parent module nodes).
        let defId = declaredGenericFunctionTemplateDefIdForCurrentGlobal(name: name, access: access)
          ?? defIdMap.allocate(
            modulePath: currentModulePath,
            name: name,
            kind: .genericTemplate(.function),
            sourceFile: currentSourceFile,
            access: access,
            packageID: currentPackageID,
            span: span
          )
        let dummyBody = ExpressionNode.booleanLiteral(false, span: .unknown)
        let template = GenericFunctionTemplate(
          defId: defId,
          typeParameters: stampedTypeParameters(genericTypeParameters),
          parameters: parameters,
          returnType: returnTypeNode,
          body: dummyBody
        )
        currentScope.defineGenericFunctionTemplate(name, template: template)
      }
      
    default:
      // Other declarations are handled in pass 3
      break
    }
  }

  // MARK: - Pending Global Initializers

  /// Register a top-level `let` initializer before any body is checked, so a
  /// reference can force the check of the global it names -- declared before
  /// or after. The compile-time mirror of the runtime accessor guarantee.
  /// An annotated global's type is settled here (resolved exactly once), so
  /// only an inferred type can ever need the force.
  func registerPendingGlobalInit(_ decl: GlobalNode, isStdLib: Bool) throws {
    guard case .globalVariableDeclaration(let name, let typeNode, _, let isMut, let access, let span, let nameSpan) = decl else {
      return
    }

    // The collection-time DefId, resolved exactly the way makeGlobalSymbol
    // would: a declaration has one DefId from collection to definition, and
    // an import binding may already hold it.
    let myDefId: DefId
    if access == .private {
      myDefId = defIdMap.lookupExact(
        modulePath: currentModulePath, name: name, sourceFile: currentSourceFile)
        ?? defIdMap.allocate(
          modulePath: currentModulePath, name: name, kind: .variable,
          sourceFile: currentSourceFile, access: access, packageID: currentPackageID, span: span)
    } else {
      myDefId = defIdMap.lookup(modulePath: currentModulePath, name: name)
        ?? defIdMap.allocate(
          modulePath: currentModulePath, name: name, kind: .variable,
          sourceFile: currentSourceFile, access: access, packageID: currentPackageID, span: span)
    }

    // Two top-level `let`s of one name are one mistake, reported once at the
    // second. The first claim keeps the spelling -- references resolve to it,
    // and the second declaration is poisoned to silent.
    let claimKey = access == .private
      ? "\(name)@\(currentSourceFile)"
      : defIdMap.symbolKey(modulePath: currentModulePath, name: name)
    let isDuplicate = !globalInitNameClaims.insert(claimKey).inserted

    // An annotated type is resolved exactly once, here: the check must not
    // resolve it again, or the same mistake prints twice.
    var annotatedType: Type? = nil
    if let typeNode {
      do {
        annotatedType = try resolveTypeNode(typeNode)
      } catch let error as SemanticError {
        try? handleError(error)
        annotatedType = .error
      }
    }

    let kind: SymbolKind = .variable(isMut ? .MutableValue : .Value)
    let entry = PendingGlobalInit(
      decl: decl,
      defId: myDefId,
      name: name,
      isMutable: isMut,
      annotatedType: annotatedType,
      sourceFile: currentSourceFile,
      modulePath: currentModulePath,
      packageID: currentPackageID,
      isStdLib: isStdLib
    )
    if isDuplicate {
      // The first claim owns the name and the identity; this one is silent.
      try? handleError(SemanticError.duplicateDefinition(name, span: nameSpan))
      poisonPendingGlobalInit(entry)
      pendingGlobalInits[myDefId.id] = entry
      return
    }

    // Pre-bind the name with the annotated type (or the error placeholder an
    // inferred global carries until its check settles the real one), so a
    // forward reference resolves instead of failing as undefined. The define
    // completes the collection-time placeholder -- it must run while the
    // DefId still carries no symbol info, or it mints a second identity for
    // one declaration.
    if access == .private {
      currentScope.definePrivateSymbol(
        name, sourceFile: currentSourceFile, type: annotatedType ?? .error,
        mutable: isMut, modulePath: currentModulePath)
    } else {
      currentScope.defineWithModulePath(
        name, annotatedType ?? .error, mutable: isMut,
        modulePath: currentModulePath, access: access)
    }

    if let annotatedType {
      // Annotated: settled from registration, so a reference never forces.
      entry.settledSymbol = Symbol(defId: myDefId, type: annotatedType, kind: kind)
    }
    pendingGlobalInits[myDefId.id] = entry
  }

  /// A reference to a global whose initializer is still pending forces its
  /// check now; the refreshed symbol (with the settled type) comes back for
  /// the reference to use. A `Checking` entry is re-entrance: an inference
  /// cycle, reported once and poisoned to silence.
  func forcePendingGlobalInit(defId: DefId, referenceSpan: SourceSpan) throws -> Symbol? {
    guard let entry = pendingGlobalInits[defId.id], entry.settledSymbol == nil else {
      return nil
    }
    switch entry.state {
    case .done:
      return entry.settledSymbol
    case .checking:
      reportGlobalInitCycle(reentered: entry, referenceSpan: referenceSpan)
      return nil
    case .unchecked:
      break
    }

    // Run the same code path that checks it in the in-order pass, under the
    // declaration's own ambient context.
    let savedName = currentFileName
    let savedSourceFile = currentSourceFile
    let savedModulePath = currentModulePath
    let savedPackageID = currentPackageID
    let savedSpan = currentSpan
    let savedStdLib = isCurrentDeclStdLib
    currentFileName = entry.sourceFile
    currentSourceFile = entry.sourceFile
    currentModulePath = entry.modulePath
    currentPackageID = entry.packageID
    currentSpan = entry.decl.span
    isCurrentDeclStdLib = entry.isStdLib
    defer {
      currentFileName = savedName
      currentSourceFile = savedSourceFile
      currentModulePath = savedModulePath
      currentPackageID = savedPackageID
      currentSpan = savedSpan
      isCurrentDeclStdLib = savedStdLib
    }
    do {
      _ = try checkGlobalDeclaration(entry.decl)
    } catch {
      // The check aborted before it could settle: bind the name at error type
      // so later references neither re-force nor cascade.
      poisonPendingGlobalInit(entry)
      throw error
    }
    return entry.settledSymbol
  }

  /// The initializer of the re-entered global reached itself through its
  /// references and no type annotation breaks the knot: the types are
  /// uninferrable. Report the cycle path once and poison its members so the
  /// silence holds.
  func reportGlobalInitCycle(reentered: PendingGlobalInit, referenceSpan: SourceSpan) {
    let stack = globalInitForceStack
    let start = stack.firstIndex { $0 === reentered } ?? 0
    var path = ""
    for frame in stack[start...] {
      path += frame.name + " -> "
    }
    path += reentered.name
    let error = SemanticError(
      .generic(
        "cannot infer type of global '\(reentered.name)': initialization cycle \(path) (add a type annotation)"),
      span: referenceSpan
    )
    // The name is already bound at the error placeholder; settle the members
    // so the cycle is reported exactly once and later uses are silent.
    for frame in stack[start...] {
      poisonPendingGlobalInit(frame)
    }
    try? handleError(error)
  }

  /// Settle a global at error type: no check will run for it, and references
  /// see the error type instead of re-forcing or complaining about a name.
  func poisonPendingGlobalInit(_ entry: PendingGlobalInit) {
    entry.state = .done
    entry.cachedTypedNode = nil
    entry.settledSymbol = Symbol(defId: entry.defId, type: .error, kind: entry.variableKind)
    defIdMap.addSymbolInfo(
      defId: entry.defId, type: .error, kind: entry.variableKind, isMutable: entry.isMutable)
  }

  private func checkCompileTimeLetDeclaration(
    name: String,
    typeNode: TypeNode,
    value: ExpressionNode,
    access: AccessModifier,
    span: SourceSpan,
    nameSpan: SourceSpan
  ) throws {
    self.currentSpan = span
    let type = try resolveTypeNode(typeNode)
    try assertNotOpaqueValueType(type, span: span)
    try assertNoBorrowedReferenceType(type, context: "#let type", span: span)
    try validateSignatureTypeVisibility(
      symbolName: name, symbolAccess: access,
      signatureTypes: [type], span: nameSpan)

    var typedValue = try inferTypedExpression(value, expectedType: type)
    typedValue = try coerceLiteral(typedValue, to: type, span: value.span)
    if typedValue.type != .never && typedValue.type != .error && type != .error
      && typedValue.type != type {
      throw SemanticError.typeMismatch(
        expected: type.description, got: typedValue.type.description)
    }
    guard let literal = compileTimeLiteral(from: value, typed: typedValue) else {
      throw SemanticError(
        .generic("#let initializer must be a single closed literal"),
        span: value.span)
    }

    if hasConflictingGlobalDefinition(
      name: name, access: access, sourceFile: currentSourceFile) {
      throw SemanticError.duplicateDefinition(name, span: nameSpan)
    }
    if access == .private {
      currentScope.definePrivateSymbol(
        name, sourceFile: currentSourceFile, type: type,
        mutable: false, modulePath: currentModulePath)
    } else {
      currentScope.defineWithModulePath(
        name, type, mutable: false,
        modulePath: currentModulePath, access: access)
    }

    guard let defId = declaredDefIdForCurrentGlobal(name: name, access: access) else {
      throw SemanticError(
        .generic("Missing declaration identity for #let '\(name)'"),
        span: nameSpan)
    }
    context.setCompileTimeLiteral(defId, literal)
  }

  func compileTimeLiteral(
    from source: ExpressionNode,
    typed: TypedExpressionNode
  ) -> CompileTimeLiteral? {
    switch source {
    case .integerLiteral(let value, _):
      return .integer(value: value, type: typed.type)
    case .floatLiteral(let value, _):
      return .float(value: value, type: typed.type)
    case .booleanLiteral(let value, _):
      return .boolean(value)
    case .stringLiteral(let value, _):
      return .string(value: value, type: typed.type)
    case .runeLiteral(let value, _):
      guard let scalar = singleRuneCodePoint(from: value) else {
        return nil
      }
      if typed.type == .uint8 {
        return .integer(value: String(scalar), type: typed.type)
      }
      return .rune(value: String(scalar), type: typed.type)
    case .nullLiteral:
      return .nullPointer(type: typed.type)
    default:
      return nil
    }
  }

  func typedExpression(
    for literal: CompileTimeLiteral,
    span: SourceSpan
  ) -> TypedExpressionNode {
    switch literal {
    case .integer(let value, let type):
      return .integerLiteral(value: value, type: type)
    case .float(let value, let type):
      return .floatLiteral(value: value, type: type)
    case .boolean(let value):
      return .booleanLiteral(value: value, type: .bool)
    case .string(let value, let type):
      return .stringLiteral(value: value, type: type)
    case .rune(let scalar, let type):
      guard case .structure(let runeDefId) = type else {
        fatalError("#let rune literal carried a non-nominal type")
      }
      let name = context.getName(runeDefId) ?? "Rune"
      let runeSymbol = makeLocalSymbol(name: name, type: type, kind: .type)
      return .typeConstruction(
        identifier: runeSymbol,
        typeArgs: nil,
        arguments: [.integerLiteral(value: scalar, type: .uint32)],
        type: type)
    case .nullPointer(let type):
      return .intrinsicCall(.nullPtr(resultType: type))
    }
  }

  func checkGlobalDeclaration(_ decl: GlobalNode) throws -> TypedGlobalNode? {
    // A declaration body is a fresh function scope: `break` / `continue` must not
    // see a loop (or a defer) left behind by a previously checked declaration.
    // Mirrors the reset bootstrap does at every decl / member body boundary.
    let savedInLoop = inLoop
    let savedInsideDefer = insideDefer
    inLoop = false
    insideDefer = false
    defer {
      inLoop = savedInLoop
      insideDefer = savedInsideDefer
    }

    switch decl {
    case .testDeclaration(let declaration, _, _, _, _):
      return try checkGlobalDeclaration(declaration)
    case .usingDeclaration:
      // Using declarations are handled separately, skip here
      return nil

      return nil
      
    case .traitDeclaration(let name, let isSendable, let typeParameters, let superTraits, _, _, let span, let nameSpan):
      self.currentSpan = span
      // Trait was registered in pass 1, now validate superTraits
      try withNewScope {
        // Self is available in trait context for parent trait generic arguments
        currentScope.defineGenericParameter("Self", type: .genericParameter(name: "Self"))
        for param in typeParameters {
          currentScope.defineGenericParameter(
            param.name, type: .genericParameter(name: param.name))
        }
        try recordGenericTraitBounds(typeParameters)

        var seenParentTraits: Set<String> = []

        for parent in superTraits {
          let constraint = try SemaUtils.resolveTraitConstraint(from: parent)
          // An unresolved parent is blamed on the trait declaration -- the
          // `trait` keyword its span starts at -- the same anchor koralc's
          // `validate_trait_parent_existence` pushes.
          try validateTraitName(constraint.baseName, span: span)
          // Arity is checked only when type arguments were WRITTEN. A bare
          // parent name (`trait Child Mul`, where `Mul` takes one argument) is
          // accepted without them -- bootstrap's `validate_trait_parent_arity`
          // returns early on `actual_count == 0` for the same spelling, and the
          // two compilers must agree.
          if case .generic(_, let args, _) = parent {
            // The same decl `validateTraitName` just validated -- read its
            // arity through the visible (module-scoped) lookup, never the bare
            // index, whose last-wins entry may name another module's trait.
            let traitInfo = visibleTraitInfo(constraint.baseName)
            let expectedCount = traitInfo?.typeParameters.count ?? 0
            if expectedCount != args.count {
              throw SemanticError.typeMismatch(
                expected: "\(expectedCount) generic arguments",
                got: "\(args.count)"
              )
            }
            // Validate each trait type argument resolves
            for arg in args {
              _ = try resolveTypeNode(arg)
            }
          }
          let resolvedParent = try resolveCanonicalTraitRef(from: constraint)
          if !seenParentTraits.insert(resolvedParent.cacheKey).inserted {
            throw SemanticError(
              .generic("Duplicate parent trait '\(resolvedParent)' in trait '\(name)'"),
              span: span
            )
          }
        }
        // `trait A: B` where B is `trait sendable` forces A to declare
        // `sendable` as well (concurrency-design.md): an always-sendable trait
        // object family must not grow a non-sendable branch. Explicit, no
        // inference. Only the first offending parent is named -- the fix is
        // the same for every parent, and one declaration reports one error.
        // The diagnostic points at the trait's NAME: the fix (adding
        // `sendable`) belongs at the declaration's head.
        if !isSendable {
          for parent in superTraits {
            let constraint = try SemaUtils.resolveTraitConstraint(from: parent)
            if let parentInfo = visibleTraitInfo(constraint.baseName),
              context.isSendableTrait(parentInfo.defId)
            {
              recordError(
                "Trait '\(name)' extends sendable trait '\(constraint.baseName)' and must be declared sendable",
                at: nameSpan)
              break
            }
          }
        }
        try validateTraitInheritanceGraph(name)
      }
      return nil

    case .globalEnumDeclaration(
      let name, let typeParameters, let cases, let sendability, let access, let isNonExhaustive, let span, _):
      self.currentSpan = span

      if !typeParameters.isEmpty {
        // Generic enum template was registered in pass 1
        // Now validate case parameter types
        try withNewScope {
          for param in typeParameters {
            currentScope.defineGenericParameter(param.name, type: .genericParameter(name: param.name))
          }
          try recordGenericTraitBounds(typeParameters)

          for c in cases {
            for p in c.parameters {
              let payloadType = try resolveTypeNode(p.type)
              try assertNotOpaqueValueType(payloadType, span: span)
              try assertNoBorrowedReferenceType(payloadType, context: "enum payload '\(name).\(c.name).\(p.name)'", span: span)
              try assertNoNeverType(payloadType, context: "enum payload '\(name).\(c.name).\(p.name)'", span: span)
              // Only the SAFE `sendable` form checks its payloads (`unsafe sendable`
              // is the developer's promise); recoverable like the bootstrap's
              // (concurrency-design.md).
              if sendability == .sendable, !context.isSendableType(payloadType) {
                try handleError(SemanticError(
                  .generic("sendable type '\(name)' cannot have non-sendable payload '\(c.name).\(p.name)'"),
                  span: span
                ))
              }
            }
          }
        }

        return .genericTypeTemplate(name: name)
      }

      // Non-generic enum: already resolved in Pass 2
      // Just return the typed declaration
      let isPrivate = (access == .private)
      let type = isPrivate
        ? currentScope.lookupType(name, sourceFile: currentSourceFile)!
        : currentScope.lookupType(name)!
      
      var enumCases: [EnumCase] = []
      if case .`enum`(let defId) = type {
        enumCases = context.getEnumCases(defId) ?? []
      }
      
      return .globalEnumDeclaration(
        identifier: makeGlobalSymbol(name: name, type: type, kind: .type, access: access),
        cases: enumCases,
        isNonExhaustive: isNonExhaustive
      )

    case .compileTimeLetDeclaration(let name, let typeNode, let value, let access, let span, let nameSpan):
      try checkCompileTimeLetDeclaration(
        name: name, typeNode: typeNode, value: value,
        access: access, span: span, nameSpan: nameSpan)
      return nil

    case .globalVariableDeclaration(let name, let typeNode, let value, let isMut, let access, let span, let nameSpan):
      self.currentSpan = span
      // For private variables, allow same name in different files
      let isPrivate = (access == .private)

      // The pending-init state machine: a global is checked exactly once --
      // in order or forced by a reference -- and a `Checking` re-entrance has
      // already been reported as an inference cycle (poisoned silence here).
      let myDefId: DefId
      if isPrivate {
        myDefId = defIdMap.lookupExact(
          modulePath: currentModulePath, name: name, sourceFile: currentSourceFile)
          ?? defIdMap.allocate(
            modulePath: currentModulePath, name: name, kind: .variable,
            sourceFile: currentSourceFile, access: access, packageID: currentPackageID, span: span)
      } else {
        myDefId = defIdMap.lookup(modulePath: currentModulePath, name: name)
          ?? defIdMap.allocate(
            modulePath: currentModulePath, name: name, kind: .variable,
            sourceFile: currentSourceFile, access: access, packageID: currentPackageID, span: span)
      }
      let entry = pendingGlobalInits[myDefId.id]
      if let entry {
        switch entry.state {
        case .done, .checking:
          // Already checked on demand (or poisoned): hand back the cached
          // result -- a poisoned entry's cache is empty and stays silent.
          return entry.cachedTypedNode
        case .unchecked:
          break
        }
        entry.state = .checking
        globalInitForceStack.append(entry)
      }

      do {
        if hasConflictingGlobalDefinition(
          name: name, access: access, sourceFile: currentSourceFile, ownDefId: myDefId)
        {
          throw SemanticError.duplicateDefinition(name, span: nameSpan)
        }

        // Resolve expected type: explicit annotation or nil for inference. A
        // type that fails to resolve still becomes the variable's own type --
        // at error type -- so later uses of the name see the variable they
        // wrote instead of an undefined name.
        var expectedType: Type? = nil
        if typeNode != nil {
          if let annotated = entry?.annotatedType {
            // The annotation was resolved exactly once, at registration. Only
            // its assertions remain; a failed resolution already settled the
            // type at error.
            if annotated != .error {
              do {
                try assertNotOpaqueValueType(annotated, span: span)
                try assertNoBorrowedReferenceType(annotated, context: "global variable type", span: span)
                try validateSignatureTypeVisibility(symbolName: name, symbolAccess: access, signatureTypes: [annotated], span: nameSpan)
                expectedType = annotated
              } catch let error as SemanticError {
                try? handleError(error)
                expectedType = .error
              }
            } else {
              expectedType = .error
            }
          } else {
            do {
              let resolvedType = try resolveTypeNode(typeNode!)
              try assertNotOpaqueValueType(resolvedType, span: span)
              try assertNoBorrowedReferenceType(resolvedType, context: "global variable type", span: span)
              try validateSignatureTypeVisibility(symbolName: name, symbolAccess: access, signatureTypes: [resolvedType], span: nameSpan)
              expectedType = resolvedType
            } catch let error as SemanticError {
              try? handleError(error)
              expectedType = .error
            }
          }

        }

        // Type-check the initializer, passing expected type for inference/coercion.
        // A global initializer may reference any global, declared before or
        // after: the accessor model initializes on first access at run time,
        // and the reference forces the referenced global's check here first
        // when its type is still pending.
        var typedValue: TypedExpressionNode
        if case .lambdaExpression(let parameters, let returnType, let body, _) = value {
          typedValue = try inferLambdaExpression(
            parameters: parameters,
            returnType: returnType,
            body: body,
            expectedType: expectedType
          )
        } else {
          typedValue = try inferTypedExpression(value, expectedType: expectedType)
        }

        // Determine the final type: explicit annotation takes precedence, otherwise infer from value
        let type: Type
        if let expectedType = expectedType {
          type = expectedType
          typedValue = try coerceLiteral(
            typedValue, to: type, span: value.span)
          if typedValue.type != .never && typedValue.type != .error && type != .error && typedValue.type != type {
            throw SemanticError.typeMismatch(
              expected: type.description, got: typedValue.type.description)
          }
        } else {
          type = typedValue.type
          try assertNotOpaqueValueType(type, span: span)
          try assertNoBorrowedReferenceType(type, context: "global variable type", span: span)
          try validateSignatureTypeVisibility(symbolName: name, symbolAccess: access, signatureTypes: [type], span: nameSpan)
        }

        // A global's type must be sendable (concurrency-design.md §crossing
        // check (c)). The signature assertions above degrade a failing
        // annotated binding to the error placeholder (and an inferred one
        // aborts), so this reports only on an otherwise-clean binding --
        // mirroring the bootstrap's quiet-when-already-reported gate.
        if !context.isSendableType(type) {
          try handleError(SemanticError(
            .generic("Global variable '\(name)' must have a sendable type"),
            span: nameSpan
          ))
        }

        let symbol = makeGlobalSymbol(
          name: name, type: type, kind: .variable(isMut ? .MutableValue : .Value),
          access: access, preferredDefId: myDefId)

        // Settle the name's type. The name itself was bound at registration;
        // re-binding here would mint a second identity for one declaration.
        if entry != nil {
          defIdMap.addSymbolInfo(
            defId: myDefId, type: type,
            kind: .variable(isMut ? .MutableValue : .Value), isMutable: isMut)
        } else if isPrivate {
          currentScope.definePrivateSymbol(name, sourceFile: currentSourceFile, type: type, mutable: isMut, modulePath: currentModulePath)
        } else {
          currentScope.defineWithModulePath(name, type, mutable: isMut, modulePath: currentModulePath, access: access)
        }

        let node = TypedGlobalNode.globalVariable(
          identifier: symbol,
          value: typedValue,
          kind: isMut ? .MutableValue : .Value
        )
        if let entry {
          entry.state = .done
          entry.settledSymbol = symbol
          entry.cachedTypedNode = node
          if globalInitForceStack.last === entry {
            globalInitForceStack.removeLast()
          }
        }
        return node
      } catch {
        // The check aborted before it could settle: bind the name at error
        // type so later references neither re-force nor cascade.
        if let entry {
          poisonPendingGlobalInit(entry)
          if globalInitForceStack.last === entry {
            globalInitForceStack.removeLast()
          }
        }
        throw error
      }

    case .foreignTypeDeclaration(let name, let fields, _, _, let access, let span, let nameSpan):
      self.currentSpan = span
      let isPrivate = (access == .private)
      let type: Type
      if let existing = isPrivate
        ? currentScope.lookupType(name, sourceFile: currentSourceFile)
        : currentScope.lookupType(name) {
        type = existing
      } else {
        let kind: TypeDefKind = fields == nil ? .opaque : .structure
        let defId = getOrAllocateTypeDefId(
          name: name,
          kind: kind,
          access: access,
          modulePath: currentModulePath,
          sourceFile: currentSourceFile
        )
        type = fields == nil ? .opaque(defId: defId) : .structure(defId: defId)
        if isPrivate {
          try currentScope.definePrivateType(name, sourceFile: currentSourceFile, type: type)
        } else {
          try currentScope.defineType(name, type: type)
        }
      }
      // One declaration carries two DefIds (the collected type and the global
      // symbol). A written C name is the declaration's name in the C world --
      // it must land on both, or the two spell the type differently.
      func foreignTypeSymbol() -> Symbol {
        let symbol = makeGlobalSymbol(name: name, type: type, kind: .type, access: access)
        switch type {
        case .opaque(let defId), .structure(let defId):
          if let cname = context.getCname(defId) {
            context.setDeclaredCname(symbol.defId, cname)
          }
        default:
          break
        }
        return symbol
      }
      if fields != nil, case .structure(let defId) = type {
        let resolvedFields = context.getForeignStructFields(defId) ?? []
        return .foreignStruct(
          identifier: foreignTypeSymbol(),
          fields: resolvedFields
        )
      }
      return .foreignType(identifier: foreignTypeSymbol())

    case .foreignLetDeclaration(let name, let typeNode, let mutable, let initializer, _, let access, _, let span, let nameSpan):
      self.currentSpan = span
      let type = try resolveTypeNode(typeNode)
      try assertNotOpaqueValueType(type, span: span)
      try assertNoBorrowedReferenceType(type, context: "foreign global type", span: span)
      // Both messages name the SYMBOL, so both point at its name.
      try validateSignatureTypeVisibility(symbolName: name, symbolAccess: access, signatureTypes: [type], span: nameSpan)
      // A foreign global is a layout object C reads directly (by-value
      // foreign structs/arrays included), so its TYPE must be in the closed
      // 'foreign' set -- not merely FFI-shaped like a function parameter.
      try enforceForeignConstraint(type, context: "foreign global type", span: typeNode.span)

      let isPrivate = (access == .private)
      if hasConflictingGlobalDefinition(name: name, access: access, sourceFile: currentSourceFile) {
        throw SemanticError.duplicateDefinition(name, span: nameSpan)
      }

      if isPrivate {
        currentScope.definePrivateSymbol(
          name,
          sourceFile: currentSourceFile,
          type: type,
          mutable: mutable,
          modulePath: currentModulePath
        )
      } else {
        currentScope.defineWithModulePath(name, type, mutable: mutable, modulePath: currentModulePath, access: access)
      }

      // Initializer presence defines the linkage direction: no initializer is
      // an extern reference; an initializer is a C definition regardless of
      // Koral mutability. The parser has already limited it to a C constant.
      var typedInit: TypedExpressionNode? = nil
      if let initializer {
        if case .identifier(let name, _) = initializer,
           compileTimeLiteralReference(named: name) == nil {
          throw SemanticError(
            .generic(
              "Foreign variable initializer '\(name)' must name a #let literal (foreign variable initializer must be a constant literal for C static initialization)"),
            span: initializer.span)
        }
        let checked = try coerceLiteral(
          inferTypedExpression(initializer, expectedType: type), to: type)
        if checked.type != .never && checked.type != .error && type != .error && checked.type != type {
          throw SemanticError.typeMismatch(
            expected: type.description, got: checked.type.description)
        }
        typedInit = checked
      }

      let symbol = makeGlobalSymbol(
        name: name,
        type: type,
        kind: .variable(mutable ? .MutableValue : .Value),
        access: access
      )
      return .foreignGlobalVariable(identifier: symbol, mutable: mutable, initializer: typedInit)

    case .globalFunctionDeclaration(
      let name, let typeParameters, let parameters, let returnTypeNode, let body, let access,
      let isUnsafe, let span, let nameSpan):
      self.currentSpan = span
      let genericTypeParameters = typeParameters
      let declaredDefId = declaredDefIdForCurrentGlobal(name: name, access: access)

      // For non-generic functions, allow the same declaration pre-registered in Pass 2.
      // Only report duplicates when the conflicting definition is also in current module/file.
      let isPrivate = (access == .private)
      let existingLookup = isPrivate 
        ? currentScope.lookup(name, sourceFile: currentSourceFile) 
        : currentScope.lookup(name)

      if genericTypeParameters.isEmpty {
        if let existingLookup,
           isFunctionDefConflictingInCurrentDecl(
             existingDefId: existingLookup,
             access: access,
             sourceFile: currentSourceFile,
             expectedDefId: declaredDefId
           ) {
          throw SemanticError.duplicateDefinition(name, span: nameSpan)
        }
      } else if let existingTemplateDefId = declaredGenericFunctionTemplateDefIdForCurrentGlobal(name: name, access: access),
                isFunctionDefConflictingInCurrentDecl(
                  existingDefId: existingTemplateDefId,
                  access: access,
                  sourceFile: currentSourceFile,
                  expectedDefId: declaredDefId
                ) {
        throw SemanticError.duplicateDefinition(name, span: nameSpan)
      }

      if !genericTypeParameters.isEmpty {
        let defId = declaredGenericFunctionTemplateDefIdForCurrentGlobal(name: name, access: access)
          ?? defIdMap.allocate(
            modulePath: currentModulePath,
            name: name,
            kind: .genericTemplate(.function),
            sourceFile: currentSourceFile,
            access: access,
            packageID: currentPackageID,
            span: currentSpan
          )

        // Define placeholder template for recursion
        let placeholderTemplate = GenericFunctionTemplate(
          defId: defId,
          typeParameters: stampedTypeParameters(genericTypeParameters),
          parameters: parameters,
          returnType: returnTypeNode,
          body: ExpressionNode.call(
            callee: .identifier("panic", span: .unknown), arguments: [CallArg(expression: .stringLiteral("recursion", span: .unknown))], span: .unknown)
        )
        currentScope.defineGenericFunctionTemplate(name, template: placeholderTemplate)

        // Perform declaration-site checking and store results
        let (checkedBody, checkedParams, checkedReturnType) = try withNewScope {
          for param in genericTypeParameters {
            currentScope.defineGenericParameter(param.name, type: .genericParameter(name: param.name))
          }
          try recordGenericTraitBounds(genericTypeParameters)

          let returnType = try resolveTypeNode(returnTypeNode)
          try assertNotOpaqueValueType(returnType, span: span)
          try assertNoBorrowedReferenceType(returnType, context: "function return type", span: span)
          let params = try parameters.map { param -> Symbol in
            let paramType = try resolveTypeNode(param.type)
            try assertNotOpaqueValueType(paramType, span: span)
            try assertNoNeverType(paramType, context: "function parameter '\(param.name)'", span: span)
            return makeLocalSymbol(
              name: param.name, type: paramType,
              kind: .variable(param.mutable ? .MutableValue : .Value))
          }
          // Defaults validate at the DECLARATION (批 C item 9).
          for (param, sym) in zip(parameters, params) {
            if let d = param.defaultValue {
              checkDeclaredDefaultLiteral(d, against: sym.type, contextName: "\(name).\(param.name)")
            }
          }
          try validateSignatureTypeVisibility(
            symbolName: name,
            symbolAccess: access,
            signatureTypes: params.map { $0.type } + [returnType],
            span: nameSpan
          )

          // Perform declaration-site checking
          let (typedBody, _) = try checkFunctionBody(params, returnType, body)
          return (typedBody, params, returnType)
        }

        // Create template with checked results
        let template = GenericFunctionTemplate(
          defId: defId,
          typeParameters: stampedTypeParameters(genericTypeParameters),
          parameters: parameters,
          returnType: returnTypeNode,
          body: body,
          checkedBody: checkedBody,
          checkedParameters: checkedParams,
          checkedReturnType: checkedReturnType
        )
        currentScope.defineGenericFunctionTemplate(name, template: template)
        return .genericFunctionTemplate(name: name)
      }

      // Pre-calculate function type to allow recursion
      let returnType = try resolveTypeNode(returnTypeNode)
      let params = try parameters.map { param -> Symbol in
        let paramType = try resolveTypeNode(param.type)
        try assertNotOpaqueValueType(paramType, span: span)
        try assertNoNeverType(paramType, context: "function parameter '\(param.name)'", span: span)
        return makeLocalSymbol(
          name: param.name, type: paramType,
          kind: .variable(param.mutable ? .MutableValue : .Value))
      }
      try validateSignatureTypeVisibility(
        symbolName: name,
        symbolAccess: access,
        signatureTypes: params.map { $0.type } + [returnType],
        span: nameSpan
      )

      // Top-level function values capture no environment: naturally
      // `sendable` (koralc derivation rule 5).
      let functionType = Type.function(
        parameters: params.map {
          Parameter(type: $0.type, kind: passKindForParameterType($0.type))
        },
        returns: returnType,
        isSendable: true
      )

      // Define placeholder for recursion (skip if already defined in Pass 2)
      let existingForRecursion = isPrivate 
        ? currentScope.lookup(name, sourceFile: currentSourceFile) 
        : currentScope.lookup(name)
      if existingForRecursion == nil {
        if isPrivate {
          currentScope.definePrivateFunction(name, sourceFile: currentSourceFile, type: functionType, modulePath: currentModulePath)
        } else {
          currentScope.defineFunctionWithModulePath(name, functionType, modulePath: currentModulePath, access: access)
        }
      }

      let (typedBody, _) = try checkFunctionBody(params, returnType, body)

      // The entry point's signature (mirrors koralc's entry check, non-generic
      // functions only): the generated C `main` calls this, so it takes no
      // parameters and returns Int (the process exit code) or Void. Recoverable
      // -- the body's own diagnostics come first and the declaration check
      // continues.
      if name == "main" {
        if !params.isEmpty {
          try handleError(SemanticError(
            .generic("entry function 'main' must not take parameters"), span: span))
        }
        if returnType != .int && returnType != .void {
          try handleError(SemanticError(
            .generic("entry function 'main' must return Int or Void"), span: span))
        }
      }

      return .globalFunction(
        identifier: makeGlobalSymbol(name: name, type: functionType, kind: .function, access: access),
        parameters: params,
        body: typedBody
      )

    case .foreignFunctionDeclaration(
      let name, let parameters, let returnTypeNode, let bodyNode, _, let access, _, let span, let nameSpan):
      self.currentSpan = span

      let returnType = try resolveTypeNode(returnTypeNode)
      try assertNotOpaqueValueType(returnType, span: span)
      try assertNoBorrowedReferenceType(returnType, context: "foreign function return type", span: span)
      if !isFfiCompatibleType(returnType) {
        // The message names the TYPE, so it points at the type's spelling --
        // `foreign let bad(x Bad) Int32;` blames `Bad`, not the declaration.
        throw SemanticError(
          .ffiIncompatibleType(type: returnType.description, reason: ffiTypeError(returnType)),
          span: returnTypeNode.span
        )
      }

      let params = try parameters.map { param -> Symbol in
        let paramType = try resolveTypeNode(param.type)
        try assertNotOpaqueValueType(paramType, span: span)
        try assertNoNeverType(paramType, context: "foreign function parameter '\(param.name)'", span: span)
        // `Void` in a parameter slot would generate `f(void x)` -- C has no
        // void values. `Never` is owned by assertNoNeverType above.
        if paramType == .void || !isFfiCompatibleType(paramType) {
          throw SemanticError(
            .ffiIncompatibleType(type: paramType.description, reason: ffiTypeError(paramType)),
            span: param.type.span
          )
        }
        return makeLocalSymbol(
          name: param.name, type: paramType,
          kind: .variable(param.mutable ? .MutableValue : .Value))
      }

      // A `let foreign` function IS a bare C function pointer: its value type
      // is `foreign (..) -> ..`, not a Koral closure.
      let functionType = Type.foreignFunction(
        parameters: params.map {
          Parameter(type: $0.type, kind: passKindForParameterType($0.type))
        },
        returns: returnType
      )

      let symbol = makeGlobalSymbol(name: name, type: functionType, kind: .function, access: access)
      // 有体 = C ABI 导出定义（docs/design/cffi-design.md §B）：按普通函数查体。
      var typedBody: TypedExpressionNode? = nil
      if let bodyNode {
        typedBody = try checkFunctionBody(params, returnType, bodyNode).0
      }
      return .foreignFunction(identifier: symbol, parameters: params, body: typedBody)

    case .intrinsicFunctionDeclaration(
      let name, let typeParameters, let parameters, let returnTypeNode, let access, let isUnsafe, let span, let nameSpan):
      self.currentSpan = span
      
      // Skip duplicate check for non-generic functions (already defined in Pass 2)
      if typeParameters.isEmpty && currentScope.lookup(name) != nil {
        // Already defined in Pass 2, just return nil
        return nil
      }
      
      if hasConflictingGlobalDefinition(name: name, access: access, sourceFile: currentSourceFile) {
        throw SemanticError.duplicateDefinition(name, span: nameSpan)
      }

      // Create a dummy body for intrinsic representation
      let dummyBody = ExpressionNode.booleanLiteral(false, span: .unknown)

      if !typeParameters.isEmpty {
        try withNewScope {
          for param in typeParameters {
            currentScope.defineGenericParameter(param.name, type: .genericParameter(name: param.name))
          }
          try recordGenericTraitBounds(typeParameters)
          let returnType = try resolveTypeNode(returnTypeNode)
          try assertNotOpaqueValueType(returnType, span: span)
          try assertNoBorrowedReferenceType(returnType, context: "intrinsic function return type", span: span)
          _ = try parameters.map { param -> Symbol in
            let paramType = try resolveTypeNode(param.type)
            return makeLocalSymbol(
              name: param.name, type: paramType,
              kind: .variable(param.mutable ? .MutableValue : .Value))
          }
        }

        let defId = declaredGenericFunctionTemplateDefIdForCurrentGlobal(name: name, access: access)
          ?? defIdMap.allocate(
            modulePath: currentModulePath,
            name: name,
            kind: .genericTemplate(.function),
            sourceFile: currentSourceFile,
            access: access,
            packageID: currentPackageID,
            span: currentSpan
          )
        let template = GenericFunctionTemplate(
          defId: defId,
          typeParameters: stampedTypeParameters(typeParameters),
          parameters: parameters,
          returnType: returnTypeNode,
          body: dummyBody
        )
        currentScope.defineGenericFunctionTemplate(name, template: template)
        
        // Mark as intrinsic generic function for special handling during monomorphization
        intrinsicGenericFunctions.insert(name)
        
        return .genericFunctionTemplate(name: name)
      }

      let (functionType, _, _) = try withNewScope {
        let returnType = try resolveTypeNode(returnTypeNode)
        try assertNotOpaqueValueType(returnType, span: span)
        try assertNoBorrowedReferenceType(returnType, context: "intrinsic function return type", span: span)
        let params = try parameters.map { param -> Symbol in
          let paramType = try resolveTypeNode(param.type)
          return makeLocalSymbol(
            name: param.name, type: paramType,
            kind: .variable(param.mutable ? .MutableValue : .Value))
        }
        let funcType = Type.function(
          parameters: params.map { Parameter(type: $0.type, kind: passKindForParameterType($0.type)) }, returns: returnType,
          isSendable: true)
        // Dummy typed body
        let typedBody = TypedExpressionNode.integerLiteral(value: "0", type: .int)
        return (funcType, typedBody, params)
      }
      currentScope.defineFunctionWithModulePath(name, functionType, modulePath: currentModulePath, access: access)
      return nil

    case .givenDeclaration(let typeParams, let typeNode, let methods, let span):
      self.currentSpan = span
      try rejectBareGenericGivenTargetIfNeeded(typeNode, typeParams: typeParams)

      // `given Trait { ... }` entity method declaration.
      // Keep generic `given[T] [T]Trait { ... }` on the generic given path.
      if typeParams.isEmpty,
        let traitConstraint = try? SemaUtils.resolveTraitConstraint(from: typeNode),
        // The trait this module's spelling denotes -- never the bare name
        // index, whose last-wins entry would route a `given` for a local TYPE
        // through the tool path whenever any module in the compilation
        // declares a trait of the same name.
        let traitInfo = visibleTraitInfo(traitConstraint.baseName),
        traitInfo.typeParameters.count == typeParams.count {
        // The templates were registered in Pass 2 (collectGivenSignatures);
        // check their bodies the way a generic trait-target given's are: `Self`
        // is a generic parameter constrained by the trait, so the body is
        // written against -- and only sees -- the trait's face.
        let baseName = traitConstraint.baseName
        let toolOwnerKey = methodOwnerForName(baseName) ?? .builtin(baseName)
        guard let templates = genericExtensionMethods[toolOwnerKey] else {
          return nil
        }
        for method in methods {
          guard let templateIndex = templates.firstIndex(where: {
            $0.method.name == method.name &&
              $0.typeParams.isEmpty &&
              $0.checkedBody == nil
          }) else {
            continue
          }
          let template = templates[templateIndex]
          let checkedBody = try withNewScope {
            currentScope.defineGenericParameter("Self", type: .genericParameter(name: "Self"))
            genericTraitBounds["Self"] = [.trait(defId: traitInfo.defId, name: baseName, args: [])]

            for typeParam in method.typeParameters {
              currentScope.defineGenericParameter(
                typeParam.name, type: .genericParameter(name: typeParam.name))
            }
            try recordGenericTraitBounds(method.typeParameters)

            try currentScope.defineType("Self", type: .genericParameter(name: "Self"))
            let (typedBody, _) = try checkFunctionBody(
              template.checkedParameters ?? [],
              template.checkedReturnType ?? .void,
              method.body
            )
            return typedBody
          }
          genericExtensionMethods[toolOwnerKey]![templateIndex] = GenericExtensionMethodTemplate(
            typeParams: template.typeParams,
            selfTypeArgs: template.selfTypeArgs,
            method: template.method,
            conformanceTraitName: template.conformanceTraitName,
            conformanceTraitDefId: template.conformanceTraitDefId,
            sourceFile: template.sourceFile,
            modulePath: template.modulePath,
            packageID: template.packageID,
            checkedBody: checkedBody,
            checkedParameters: template.checkedParameters,
            checkedReturnType: template.checkedReturnType
          )
        }
        return nil
      }

      if !typeParams.isEmpty {
        // Generic Given - signatures were registered in Pass 2 (collectGivenSignatures)
        // Now we only need to check method bodies
        let (baseName, _) = try decomposeGenericGivenTypeNode(typeNode)

        // If the receiver shape is invalid, the referent gate is terminal for
        // both passes; locality is a consequence of a type that was never
        // admitted and must not add a second complaint.
        try enforceGivenSelfTypeWeakReferent(typeNode, typeParams: typeParams)
        
        // Module rule check: Cannot add given declaration for types defined in external modules (std library)
        if stdLibTypes.contains(baseName) && !isCurrentDeclStdLib {
          throw SemanticError(.generic("Cannot add 'given' declaration for type '\(baseName)' defined in standard library"), span: span)
        }
        
        // Create a generic Self type for body checking.
        // For trait-target generic given (e.g. `given[T] [T]Iterator`),
        // Self is a generic parameter constrained by that trait.
        let genericSelfArgs = typeParams.map { Type.genericParameter(name: $0.name) }
        let isTraitTarget = visibleTraitInfo(baseName) != nil
        let genericSelfType: Type
        if isTraitTarget {
          genericSelfType = .genericParameter(name: "Self")
        } else if let modifierSelfType = genericSelfTypeForGivenBaseName(baseName, genericArgs: genericSelfArgs) {
          genericSelfType = modifierSelfType
        } else if currentScope.lookupGenericStructTemplate(baseName) != nil {
          genericSelfType = genericStructType(template: baseName, args: genericSelfArgs)
        } else if currentScope.lookupGenericEnumTemplate(baseName) != nil {
          genericSelfType = genericEnumType(template: baseName, args: genericSelfArgs)
        } else {
          genericSelfType = genericStructType(template: baseName, args: genericSelfArgs)
        }
        
        // Find the templates registered in Pass 2 and check their bodies
        let genericOwnerKey = methodOwnerForName(baseName) ?? .builtin(baseName)
        guard let templates = genericExtensionMethods[genericOwnerKey] else {
          return nil
        }
        
        // Find the templates for this given block (they were added in order)
        // We need to find templates that match our methods
        for (_, method) in methods.enumerated() {
          // Find the template for this method
          guard let templateIndex = templates.firstIndex(where: { 
            $0.method.name == method.name && 
            $0.typeParams.count == typeParams.count &&
            $0.checkedBody == nil  // Not yet checked
          }) else {
            continue
          }
          
          let template = templates[templateIndex]
          
          // Check method body
          let checkedBody = try withNewScope {
            for typeParam in typeParams {
              currentScope.defineGenericParameter(
                typeParam.name, type: .genericParameter(name: typeParam.name))
            }
            try recordGenericTraitBounds(typeParams)

            if isTraitTarget {
              currentScope.defineGenericParameter("Self", type: .genericParameter(name: "Self"))
              if case .generic(_, let traitArgs, _) = typeNode {
                genericTraitBounds["Self"] = [.trait(defId: visibleTraitInfo(baseName)?.defId ?? .invalid, name: baseName, args: traitArgs)]
              }
            }
            
            // Register method-level type parameters
            for typeParam in method.typeParameters {
              currentScope.defineGenericParameter(
                typeParam.name, type: .genericParameter(name: typeParam.name))
            }
            try recordGenericTraitBounds(method.typeParameters)
            
            try currentScope.defineType("Self", type: genericSelfType)
            let (typedBody, _) = try checkFunctionBody(
              template.checkedParameters ?? [],
              template.checkedReturnType ?? .void,
              method.body
            )
            return typedBody
          }
          
          // Update the template with the checked body
          genericExtensionMethods[genericOwnerKey]![templateIndex] = GenericExtensionMethodTemplate(
            typeParams: template.typeParams,
            selfTypeArgs: template.selfTypeArgs,
            method: template.method,
            conformanceTraitName: template.conformanceTraitName,
            conformanceTraitDefId: template.conformanceTraitDefId,
            sourceFile: template.sourceFile,
            modulePath: template.modulePath,
            packageID: template.packageID,
            checkedBody: checkedBody,
            checkedParameters: template.checkedParameters,
            checkedReturnType: template.checkedReturnType
          )
        }

        // Return nil as we process these lazily upon instantiation
        return nil
      }

      let type = try resolveTypeNode(typeNode)
      guard let typeInfo = givenConcreteTypeInfo(from: type) else {
        throw SemanticError.invalidOperation(
          op: "given extends only struct or enum", type1: type.description, type2: "")
      }
      let typeName = typeInfo.name
      let methodOwnerKey = context.methodOwner(of: type)
      // A specialized target (`given List[Int] { … }`) scopes its methods to
      // that instantiation alone.
      let selfArgs = context.methodOwnerAndArgs(of: type).args
      let instanceScoped = !selfArgs.isEmpty
        && !selfArgs.contains(where: { context.containsGenericParameter($0) })

      if let owner = typeInfo.owner {
        try enforceGivenOwnerLocality(owner, span: span)
      }

      // Module rule check: Cannot add given declaration for types defined in external modules (std library)
      // This check ensures that users cannot extend types from the standard library
      if stdLibTypes.contains(typeName) && !isCurrentDeclStdLib {
        throw SemanticError(.generic("Cannot add 'given' declaration for type '\(typeName)' defined in standard library"), span: span)
      }

      var typedMethods: [TypedMethodDeclaration] = []

      if extensionMethods[methodOwnerKey] == nil {
        extensionMethods[methodOwnerKey] = [:]
      }

      // Pass 1: pre-register all method symbols so methods can call each other regardless
      // of declaration order within the `given` block.
      struct GivenMethodInfo {
        let method: MethodDeclaration
        let symbol: Symbol
        let params: [Symbol]
        let returnType: Type
      }

      var methodInfos: [GivenMethodInfo] = []
      methodInfos.reserveCapacity(methods.count)

      for method in methods {
        let (methodType, params, returnType) = try withNewScope {
          for typeParam in method.typeParameters {
            currentScope.defineGenericParameter(
              typeParam.name, type: .genericParameter(name: typeParam.name))
          }
          try recordGenericTraitBounds(method.typeParameters)

          try currentScope.defineType("Self", type: type)
          let receiverMutable = isMutableNominalReceiverType(type)
          let selfBindingType = adjustReceiverParameterType(
            paramName: "self",
            resolvedType: type,
            receiverMutable: receiverMutable
          )
          currentScope.define("self", selfBindingType, mutable: receiverMutable)

          let returnType = try resolveTypeNode(method.returnType)
          let params = try method.parameters.map { param -> Symbol in
            let resolvedParamType = try resolveTypeNode(param.type)
            let paramType = adjustReceiverParameterType(
              paramName: param.name,
              resolvedType: resolvedParamType,
              receiverMutable: receiverMutable
            )
            return makeLocalSymbol(
              name: param.name, type: paramType,
              kind: .variable(variableKindForResolvedParameter(
                paramName: param.name,
                mutable: param.mutable,
                type: paramType,
                receiverMutable: receiverMutable)))
          }

          // Defaults validate at the DECLARATION (批 C item 9).
          for (param, sym) in zip(method.parameters, params) {
            if let d = param.defaultValue {
              checkDeclaredDefaultLiteral(d, against: sym.type, contextName: "\(method.name).\(param.name)")
            }
          }

          if method.name == "drop" {
            try validateCompilerDropSignature(params: params, returnType: returnType, selfType: type)
            try validateDropBodyEscape(body: method.body)
          }

          let functionType = Type.function(
            parameters: params.map {
              Parameter(
                type: $0.type,
                kind: passKindForResolvedParameter(
                  paramName: context.getName($0.defId) ?? "",
                  type: $0.type,
                  receiverMutable: receiverMutable))
            },
            returns: returnType,
            isSendable: false
          )
          return (functionType, params, returnType)
        }

        let methodSymbol = makeMethodSymbol(
          name: method.name,  // Use original method name, Monomorphizer will mangle it
          type: methodType,
          access: method.access,
          ownerKey: methodInstanceOwnerKey(type),
          typeParameters: method.typeParameters
        )
        registerReceiverStyleMethod(
          methodSymbol,
          parameters: method.parameters,
          declaredName: method.name,
          owner: .concreteType(ownerType: type)
        )

        if instanceScoped {
          // A method carrying its OWN type parameters is instantiated per call
          // and lives in the template registry (instance-scoped through
          // `selfTypeArgs`); a concrete slot would type a call that no body
          // ever answers for.
          if !context.containsGenericParameter(methodSymbol.type) {
            registerInstanceMethod(
              owner: methodOwnerKey, name: method.name, selfArgs: selfArgs,
              symbol: methodSymbol, sourceDefId: methodSymbol.defId,
              inherent: true, providingTrait: nil)
          }
        } else {
          extensionMethods[methodOwnerKey]![method.name] = methodSymbol
        }
        methodInfos.append(
          GivenMethodInfo(
            method: method, symbol: methodSymbol, params: params, returnType: returnType)
        )
      }

      // Pass 2: typecheck bodies with full method set available.
      for info in methodInfos {
        let typedBody = try withNewScope {
          for typeParam in info.method.typeParameters {
            currentScope.defineGenericParameter(
              typeParam.name, type: .genericParameter(name: typeParam.name))
          }
          try recordGenericTraitBounds(info.method.typeParameters)

          try currentScope.defineType("Self", type: type)
          // 体随声明的文件（书面位置则）：体里的名字按写体的那张导入表
          // 管，不问正在检查的实例化单位（conformance 物化位会把被调方
          // 内部的名字变成调用方的导入义务）。
          let (typedBody, _) = try withConstructionSourceFile(info.method.body.span) {
            try checkFunctionBody(info.params, info.returnType, info.method.body)
          }
          return typedBody
        }

        typedMethods.append(
          TypedMethodDeclaration(
            identifier: info.symbol,
            parameters: info.params,
            body: typedBody,
            returnType: info.returnType
          ))

        if !info.method.typeParameters.isEmpty {
          if genericExtensionMethods[methodOwnerKey] == nil {
            genericExtensionMethods[methodOwnerKey] = []
          }
          // Use the SYMBOL's DefId (from `makeMethodSymbol`) as the template's
          // `method.defId` — that's the identity call sites resolve to. The AST
          // `info.method.defId` may be a different (parser-allocated) DefId.
          if info.method.isUnsafe {
            context.recordUnsafeDef(info.symbol.defId)
          }
          let tmplMethod = MethodDeclaration(
            name: info.method.name,
            typeParameters: info.method.typeParameters,
            parameters: info.method.parameters,
            returnType: info.method.returnType,
            body: info.method.body,
            access: info.method.access,
            isUnsafe: info.method.isUnsafe,
            defId: info.symbol.defId
          )
          if let existingIndex = genericExtensionMethods[methodOwnerKey]!.firstIndex(where: {
            $0.method.defId == info.symbol.defId || ($0.method.name == info.method.name && $0.typeParams.isEmpty && $0.selfTypeArgs == (instanceScoped ? selfArgs : []))
          }) {
            genericExtensionMethods[methodOwnerKey]![existingIndex] = GenericExtensionMethodTemplate(
              typeParams: [],
              selfTypeArgs: instanceScoped ? selfArgs : [],
              method: tmplMethod,
              conformanceTraitName: nil,
              sourceFile: currentSourceFile,
              modulePath: currentModulePath,
              packageID: currentPackageID,
              checkedBody: typedBody,
              checkedParameters: info.params,
              checkedReturnType: info.returnType
            )
          } else {
            genericExtensionMethods[methodOwnerKey]!.append(GenericExtensionMethodTemplate(
              typeParams: [],
              selfTypeArgs: instanceScoped ? selfArgs : [],
              method: tmplMethod,
              conformanceTraitName: nil,
              sourceFile: currentSourceFile,
              modulePath: currentModulePath,
              packageID: currentPackageID,
              checkedBody: typedBody,
              checkedParameters: info.params,
              checkedReturnType: info.returnType
            ))
          }
        }
      }

      return .givenDeclaration(type: type, trait: nil, methods: typedMethods)

    case .givenTraitDeclaration(let typeParams, let typeNode, let traitNode, let methods, let span):
      self.currentSpan = span
      try rejectBareGenericGivenTargetIfNeeded(typeNode, typeParams: typeParams)

      let traitConstraint = try SemaUtils.resolveTraitConstraint(from: traitNode)
      let traitName = traitConstraint.baseName
      try validateTraitName(traitName)

      guard let traitInfo = visibleTraitInfo(traitName) else {
        throw SemanticError(.generic("Undefined trait: \(traitName)"), span: span)
      }
      let traitDefId = traitInfo.defId

      let traitArgNodes: [TypeNode] = {
        switch traitConstraint {
        case .mutable, .foreign, .sendable:
          return []
        case .trait(_, _, let args):
          return args
        }
      }()
      if traitInfo.typeParameters.count != traitArgNodes.count {
        throw SemanticError.typeMismatch(
          expected: "\(traitInfo.typeParameters.count) generic params",
          got: "\(traitArgNodes.count)"
        )
      }

      let selfType: Type
      let baseNameForGenericStorage: String?
      let typeModulePath: [String]

      if !typeParams.isEmpty {
        let (baseName, args) = try decomposeGenericGivenTypeNode(typeNode)
        if args.count != typeParams.count {
          throw SemanticError.typeMismatch(
            expected: "\(typeParams.count) generic params", got: "\(args.count)")
        }
        for (i, arg) in args.enumerated() {
          guard case .identifier(let argName, _) = arg, argName == typeParams[i].name else {
            throw SemanticError.invalidOperation(
              op: "generic given specialization not supported", type1: String(describing: arg), type2: "")
          }
        }

        let genericSelfArgs = typeParams.map { Type.genericParameter(name: $0.name) }
        if let modifierSelfType = genericSelfTypeForGivenBaseName(baseName, genericArgs: genericSelfArgs) {
          selfType = modifierSelfType
          // A type modifier's owner is Std whatever it points at. Without this
          // the locality check below saw `currentModulePath` as the type module
          // and every `given[T] *T as ...` looked local.
          typeModulePath = ["Std"]
        } else if currentScope.lookupGenericStructTemplate(baseName) != nil {
          selfType = genericStructType(template: baseName, args: genericSelfArgs)
          typeModulePath = currentScope.lookupGenericStructTemplate(baseName).flatMap {
            context.getModulePath($0.defId)
          } ?? []
        } else if currentScope.lookupGenericEnumTemplate(baseName) != nil {
          selfType = genericEnumType(template: baseName, args: genericSelfArgs)
          typeModulePath = currentScope.lookupGenericEnumTemplate(baseName).flatMap {
            context.getModulePath($0.defId)
          } ?? []
        } else {
          throw SemanticError.invalidOperation(
            op: "generic given on non-generic type", type1: baseName, type2: "")
        }
        baseNameForGenericStorage = baseName
      } else {
        selfType = try resolveTypeNode(typeNode)
        switch selfType {
        case .structure(let defId), .`enum`(let defId):
          typeModulePath = context.getModulePath(defId) ?? []
        default:
          typeModulePath = currentModulePath
        }
        baseNameForGenericStorage = nil
      }

      let traitArgTypes = try withNewScope {
        for typeParam in typeParams {
          currentScope.defineGenericParameter(
            typeParam.name, type: .genericParameter(name: typeParam.name))
        }
        try recordGenericTraitBounds(typeParams)
        try currentScope.defineType("Self", type: selfType)
        return try traitArgNodes.map { try resolveTypeNode($0) }
      }

      let makeConformanceKey = { (targetType: Type, targetTrait: String, targetTraitArgs: [Type]) -> ConformanceKey in
        self.conformanceKey(
          selfType: targetType,
          traitName: targetTrait,
          traitTypeArgs: targetTraitArgs
        )
      }

      let conformanceKey = makeConformanceKey(selfType, traitName, traitArgTypes)

      // Locality before conflict: a locality failure is one terminal
      // diagnostic. Reporting the conflict first is what let `given[T] *T as
      // Eq` print the orphan rule and then a follow-on "Conflicting
      // conformance" on the same already-illegal given.
      let typeOwner = GivenOwner(
        kind: .type,
        displayName: selfType.description,
        modulePath: typeModulePath
      )
      let traitOwner = GivenOwner(
        kind: .trait,
        displayName: traitName,
        modulePath: traitInfo.modulePath
      )
      try enforceGivenConformanceLocality(
        selfType: selfType,
        traitName: traitName,
        typeOwner: typeOwner,
        traitOwner: traitOwner,
        span: span
      )

      // One conformance per (self type, trait DECLARATION) -- the same rule the
      // signature pass enforces above, kept here for declarations that arrive
      // with their type arguments resolved differently per pass.
      if let origin = conformanceOwnerClash(in: explicitConformances, matching: conformanceKey) {
        let originSuffix = " already declared at line \(origin.line)"
        throw SemanticError(.generic(
          "Conflicting conformance: 'given \(selfType) \(traitName)'\(originSuffix)"
        ), span: span)
      }

      // Require explicit conformance for direct parent traits.
      // Parent conformance can be declared in any file/module/order as long as
      // it exists in the collected environment.
      var traitTypeSubstitution: [String: Type] = [:]
      traitTypeSubstitution["Self"] = selfType
      for (index, traitParam) in traitInfo.typeParameters.enumerated() {
        if index < traitArgTypes.count {
          traitTypeSubstitution[traitParam.name] = traitArgTypes[index]
        }
      }

      for parentConstraint in traitInfo.superTraits {
        let parentTraitName = parentConstraint.baseName
        let parentTraitArgTypes: [Type]
        switch parentConstraint {
        case .mutable, .foreign, .sendable:
          parentTraitArgTypes = []
        case .trait(_, _, let parentArgNodes):
          parentTraitArgTypes = try parentArgNodes.map {
            try resolveTypeNodeWithSubstitution($0, substitution: traitTypeSubstitution)
          }
        }

        // The parent's DECLARATION identity travels on the constraint (stamped
        // where the child trait was declared); the spelling is display-only and
        // may not even be writable in THIS module (an aliased import). Look the
        // conformance up by identity -- never by re-resolving the name here.
        let parentConformanceKey = self.conformanceKey(
          selfType: selfType,
          traitName: parentTraitName,
          traitDefId: resolveBound(parentConstraint).defId ?? .invalid,
          traitTypeArgs: parentTraitArgTypes
        )
        let hasDeclaredParentConformance = declaredConformances.contains(parentConformanceKey)
        if !hasDeclaredParentConformance {
          throw SemanticError(.generic(
            "Parent trait '\(parentTraitName)' must be explicitly implemented for child trait '\(traitName)'"
          ), span: span)
        }
      }

      // Requirement completeness on this trait's own methods only.
      let ownRequirements = Dictionary(uniqueKeysWithValues: traitInfo.methods.map { ($0.name, $0) })

      // Visibility rule (traits-and-givens.md): a member implementing a trait
      // requirement takes the requirement's level -- the level of the trait
      // that DECLARES it (requirements have no visibility slot of their own).
      // Omitted inherits; a written modifier must EQUAL that level, narrower
      // or wider alike. Declaration order decides which mismatch reports
      // first. A member matching no requirement is left to the completeness
      // complaint below.
      let flattenedRequirements = (try? flattenedTraitMethods(forDefId: traitInfo.defId)) ?? [:]
      for method in methods {
        guard let requirement = flattenedRequirements[method.name] else { continue }
        try checkRequirementImplAccess(
          methodName: method.name, written: method.access, expected: requirement.access,
          span: span)
      }

      for method in methods where ownRequirements[method.name] == nil {
        throw SemanticError(.generic(
          "Implementation 'given \(selfType) \(traitName)' is invalid: extra method \(method.name) is not a requirement"
        ), span: span)
      }
      for (name, requirement) in ownRequirements where !methods.contains(where: { $0.name == name }) {
        let expected = try formatTraitMethodSignature(
          requirement,
          selfType: selfType,
          traitInfo: traitInfo,
          traitTypeArgs: traitArgTypes
        )
        throw SemanticError(.generic(
          "Implementation 'given \(selfType) \(traitName)' is invalid: missing method \(expected)"
        ), span: span)
      }

      // unsafe 标记一致性（docs/design/unsafe-design.md §B/R3）：需求与实现必须
      // 同标，双向。身份在 DefId 上判——需求记于 trait 方法登记，实现记于
      // 方法登记；报点与「missing method」同锚（conformance 声明）。
      for method in methods {
        guard let requirement = ownRequirements[method.name] else {
          continue
        }
        if requirement.isUnsafe && !method.isUnsafe {
          try handleError(SemanticError(
            .generic(UnsafeMessages.unsafeRequirement(method.name)), span: span))
        } else if !requirement.isUnsafe && method.isUnsafe {
          try handleError(SemanticError(
            .generic(UnsafeMessages.safeRequirement(method.name)), span: span))
        }
      }

      struct ImplMethodInfo {
        let method: MethodDeclaration
        let symbol: Symbol
        let parameters: [Symbol]
        let returnType: Type
      }
      var methodInfos: [ImplMethodInfo] = []

      func buildImplMethodInfo(_ method: MethodDeclaration) throws -> (functionType: Type, params: [Symbol], returnType: Type) {
        try withNewScope {
          for outerTypeParam in typeParams {
            currentScope.defineGenericParameter(
              outerTypeParam.name,
              type: .genericParameter(name: outerTypeParam.name)
            )
          }
          try recordGenericTraitBounds(typeParams)

          for (index, traitParam) in traitInfo.typeParameters.enumerated() {
            if index < traitArgTypes.count {
              try currentScope.defineType(traitParam.name, type: traitArgTypes[index])
            }
          }

          for methodTypeParam in method.typeParameters {
            currentScope.defineGenericParameter(
              methodTypeParam.name,
              type: .genericParameter(name: methodTypeParam.name)
            )
          }
          try recordGenericTraitBounds(method.typeParameters)

          try currentScope.defineType("Self", type: selfType)
          let receiverMutable = isMutableNominalReceiverType(selfType)
          let selfBindingType = adjustReceiverParameterType(
            paramName: "self",
            resolvedType: selfType,
            receiverMutable: receiverMutable
          )
          currentScope.define("self", selfBindingType, mutable: receiverMutable)

          let resolvedReturn = try resolveTypeNode(method.returnType)
          let resolvedParams = try method.parameters.map { param -> Symbol in
            let resolvedParamType = try resolveTypeNode(param.type)
            let paramType = adjustReceiverParameterType(
              paramName: param.name,
              resolvedType: resolvedParamType,
              receiverMutable: receiverMutable
            )
            return makeLocalSymbol(
              name: param.name,
              type: paramType,
              kind: .variable(variableKindForResolvedParameter(
                paramName: param.name,
                mutable: param.mutable,
                type: paramType,
                receiverMutable: receiverMutable))
            )
          }

          if isStdDropTrait(traitDefId) && method.name == "drop" {
            try validateCompilerDropSignature(params: resolvedParams, returnType: resolvedReturn, selfType: selfType)
            try validateDropBodyEscape(body: method.body)
          }

          let resolvedFunctionType = Type.function(
            parameters: resolvedParams.map {
              Parameter(
                type: $0.type,
                kind: passKindForResolvedParameter(
                  paramName: context.getName($0.defId) ?? "",
                  type: $0.type,
                  receiverMutable: receiverMutable))
            },
            returns: resolvedReturn,
            isSendable: false
          )
          return (resolvedFunctionType, resolvedParams, resolvedReturn)
        }
      }

      func buildTraitToolMethodInfo(
        _ method: MethodDeclaration,
        toolTypeParams: [TypeParameterDecl]
      ) throws -> (functionType: Type, params: [Symbol], returnType: Type) {
        try withNewScope {
          for outerTypeParam in typeParams {
            currentScope.defineGenericParameter(
              outerTypeParam.name,
              type: .genericParameter(name: outerTypeParam.name)
            )
          }
          try recordGenericTraitBounds(typeParams)

          for toolParam in toolTypeParams {
            guard let traitParamIndex = traitInfo.typeParameters.firstIndex(where: { $0.name == toolParam.name }),
                  traitParamIndex < traitArgTypes.count else {
              continue
            }
            let mappedType = traitArgTypes[traitParamIndex]
            guard case .genericParameter(let mappedParamName) = mappedType else {
              continue
            }
            var mergedBounds = genericTraitBounds[mappedParamName] ?? []
            for constraint in toolParam.constraints {
              if !mergedBounds.contains(where: { boundIdentity($0) == boundIdentity(constraint) }) {
                mergedBounds.append(constraint)
              }
            }
            genericTraitBounds[mappedParamName] = mergedBounds
          }

          for methodTypeParam in method.typeParameters {
            currentScope.defineGenericParameter(
              methodTypeParam.name,
              type: .genericParameter(name: methodTypeParam.name)
            )
          }
          try recordGenericTraitBounds(method.typeParameters)

          try currentScope.defineType("Self", type: selfType)
          let receiverMutable = isMutableNominalReceiverType(selfType)
          let selfBindingType = adjustReceiverParameterType(
            paramName: "self",
            resolvedType: selfType,
            receiverMutable: receiverMutable
          )
          currentScope.define("self", selfBindingType, mutable: receiverMutable)

          var traitTypeSubstitution: [String: Type] = [:]
          for (index, traitParam) in traitInfo.typeParameters.enumerated() {
            if index < traitArgTypes.count {
              traitTypeSubstitution[traitParam.name] = traitArgTypes[index]
            }
          }

          let resolvedReturn = try resolveTypeNodeWithSubstitution(
            method.returnType,
            substitution: traitTypeSubstitution
          )
          let resolvedParams = try method.parameters.map { param -> Symbol in
            let resolvedParamType = try resolveTypeNodeWithSubstitution(
              param.type,
              substitution: traitTypeSubstitution
            )
            let paramType = adjustReceiverParameterType(
              paramName: param.name,
              resolvedType: resolvedParamType,
              receiverMutable: receiverMutable
            )
            return makeLocalSymbol(
              name: param.name,
              type: paramType,
              kind: .variable(variableKindForResolvedParameter(
                paramName: param.name,
                mutable: param.mutable,
                type: paramType,
                receiverMutable: receiverMutable))
            )
          }
          let resolvedFunctionType = Type.function(
            parameters: resolvedParams.map {
              Parameter(
                type: $0.type,
                kind: passKindForResolvedParameter(
                  paramName: context.getName($0.defId) ?? "",
                  type: $0.type,
                  receiverMutable: receiverMutable))
            },
            returns: resolvedReturn,
            isSendable: false
          )
          return (resolvedFunctionType, resolvedParams, resolvedReturn)
        }
      }

      for method in methods {
        guard let requirement = ownRequirements[method.name] else {
          continue
        }

        // Use the REGISTERED DefId (from `methodDefIdsByOwner`), not the raw AST
        // DefId — the AST node's `defId` is often invalid (id=0) and the template
        // must carry the same identity the call site resolves to.
        let registeredVisibleDefId = methodSymbolDefId(
          ownerKey: methodOwnerKey(nil, traitName: traitName),
          name: method.name,
          access: {
            var a: AccessModifier = method.access
            if case .internal = a { a = requirement.access }
            return a
          }()
        )
        if method.isUnsafe {
          context.recordUnsafeDef(registeredVisibleDefId)
        }
        let visibleMethod = MethodDeclaration(
          name: method.name,
          typeParameters: method.typeParameters,
          parameters: method.parameters,
          returnType: method.returnType,
          body: method.body,
          access: {
            // An explicitly written modifier on the impl (anything but the
            // implicit internal default) marks a deviation and WINS over the
            // requirement's level; the default follows the requirement.
            if case .internal = method.access { return requirement.access }
            return method.access
          }(),
          isUnsafe: method.isUnsafe,
          defId: registeredVisibleDefId
        )

        let (functionType, params, returnType) = try buildImplMethodInfo(method)

        let mirParams = params

        var substitution: [String: Type] = [:]
        for (index, traitParam) in traitInfo.typeParameters.enumerated() {
          if index < traitArgTypes.count {
            substitution[traitParam.name] = traitArgTypes[index]
          }
        }
        let expectedType = try expectedFunctionTypeForGenericTraitMethod(
          requirement,
          selfType: selfType,
          substitution: substitution
        )
        if functionType != expectedType {
          throw SemanticError(.generic(
            "Implementation 'given \(selfType) \(traitName)' is invalid: method \(method.name) has type \(functionType), expected \(expectedType)"
          ), span: span)
        }

        // Check named parameter consistency between trait method and implementation
        let traitParams = requirement.parameters
        let implParams = method.parameters
        // Skip self parameter (index 0) for both; guard against empty parameter lists (static methods)
        let namedCheckEnd = min(traitParams.count, implParams.count)
        if namedCheckEnd > 1 {
          for i in 1..<namedCheckEnd {
            let traitParam = traitParams[i]
            let implParam = implParams[i]
            if traitParam.named != implParam.named {
              if traitParam.named {
                throw SemanticError(.generic(
                  "Trait method '\(method.name)' requires named parameter '\(traitParam.name)' at position \(i), but implementation uses positional parameter"
                ), span: span)
              } else {
                throw SemanticError(.generic(
                  "Trait method '\(method.name)' requires positional parameter at position \(i), but implementation uses named parameter"
                ), span: span)
              }
            }
            if traitParam.named && implParam.named && traitParam.name != implParam.name {
              throw SemanticError(.generic(
                "Trait method '\(method.name)' requires named parameter '\(traitParam.name)' at position \(i), but implementation uses '\(implParam.name)'"
              ), span: span)
            }
          }
        }

        // Check default value consistency between trait and implementation
        // Rule: if trait has defaults, implementation must NOT have defaults
        // Rule: if trait has no defaults, implementation cannot add defaults
        if namedCheckEnd > 1 {
          for i in 1..<namedCheckEnd {
            let traitParam = traitParams[i]
            let implParam = implParams[i]
            let traitOriginKey = "\(traitName)#\(method.name)#\(traitParam.name)"
            let implOriginKey = "\(method.name)#\(implParam.name)"
            let traitHasDefault = traitDeclaredParameterDefaults.contains(traitOriginKey)
            let implHasDefault = implDeclaredParameterDefaults.contains(implOriginKey)
            if traitHasDefault && implHasDefault {
              throw SemanticError(.generic(
                "Trait method '\(method.name)' has default value for parameter '\(traitParam.name)', implementation must not also declare a default value"
              ), span: span)
            }
            if !traitHasDefault && implHasDefault {
              throw SemanticError(.generic(
                "Trait method '\(method.name)' has no default value for parameter '\(traitParam.name)', implementation cannot add a default value"
              ), span: span)
            }
          }
        }

        let methodSymbol = makeMethodSymbol(
          name: method.name,
          type: functionType,
          access: {
            // An explicitly written modifier on the impl (anything but the
            // implicit internal default) marks a deviation and WINS over the
            // requirement's level; the default follows the requirement.
            if case .internal = method.access { return requirement.access }
            return method.access
          }(),
          ownerKey: methodOwnerKey(nil, traitName: traitName),
          typeParameters: method.typeParameters
        )
        // Record which trait METHOD this implementation provides (rustc's
        // `trait_item_def_id`). The trait method's DefId is keyed by
        // `(traitName, methodName)` in `methodDefIdsByOwner`.
        let traitMethodDefId = methodDefIdsByOwner[traitName]?[method.name]
        registerReceiverStyleMethod(
          methodSymbol,
          parameters: method.parameters,
          declaredName: method.name,
          owner: nil,
          conformanceTraitName: traitName,
          conformanceTraitDefId: traitDefId,
          traitMethodDefId: traitMethodDefId
        )
        // Also link the TEMPLATE method DefId (from the MethodDeclaration) to
        // the trait method DefId, so that methodReference nodes carrying the
        // template DefId can find the link.
        if let traitMethodDefId, method.defId.isValid {
            receiverMethodDispatchByDefId[method.defId] = ReceiverMethodDispatchInfo(
                methodDefId: method.defId,
                methodName: method.name,
                owner: nil,
                conformanceTraitName: traitName,
                conformanceTraitDefId: traitDefId,
                traitMethodDefId: traitMethodDefId
            )
        }

        methodInfos.append(
          ImplMethodInfo(
            method: visibleMethod,
            symbol: methodSymbol,
            parameters: mirParams,
            returnType: returnType
          )
        )
      }

      // Materialize trait tool methods for this explicit conformance.
      let traitToolMethods = try flattenedTraitToolMethodEntries(traitName)
      for (toolName, toolEntry) in traitToolMethods.sorted(by: { $0.key < $1.key }) {
        let toolMethod = toolEntry.method
        let toolTypeParams = toolEntry.typeParams
        // Requirement methods are already handled by implementation methods above.
        if ownRequirements[toolName] != nil {
          continue
        }
        let (functionType, params, returnType) = try buildTraitToolMethodInfo(
          toolMethod,
          toolTypeParams: toolTypeParams
        )

        let toolSymbol = makeMethodSymbol(
          name: toolMethod.name,
          type: functionType,
          access: toolMethod.access,
          ownerKey: methodOwnerKey(nil, traitName: traitName),
          preferredDefId: toolMethod.defId,
          typeParameters: toolMethod.typeParameters
        )
        let toolTraitMethodDefId = methodDefIdsByOwner[traitName]?[toolMethod.name]
        registerReceiverStyleMethod(
          toolSymbol,
          parameters: toolMethod.parameters,
          declaredName: toolMethod.name,
          owner: nil,
          conformanceTraitName: traitName,
          conformanceTraitDefId: traitDefId,
          traitMethodDefId: toolTraitMethodDefId
        )
        // Namespace funnel (method-namespace.md): tool materialization
        // records its (owner, name) declaration -- the call-site ambiguity
        // gate (`checkToolMethodAmbiguity`) reads these records. Mirrors
        // koralc's materialization-time `declare_method` (idempotent by the
        // declaration DefId, so revisits do not double-register). The VERDICT
        // is binding: a tool copy that lost its name to an inherent or
        // requirement occupant must not register -- the discarded verdict is
        // what let the copy clobber the inherent's template slot and turn the
        // instantiated-receiver dispatch into a registration-order accident.
        let toolOwnerKey = context.methodOwner(of: selfType)
        let toolOwnerArgs = context.methodOwnerAndArgs(of: selfType).args
        let toolScope: MethodScope = (!toolOwnerArgs.isEmpty
          && !toolOwnerArgs.contains(where: { context.containsGenericParameter($0) }))
          ? .instance(args: toolOwnerArgs) : .family
        let toolDeclVerdict = declareMethod(MethodDeclRecord(
          owner: toolOwnerKey,
          name: toolName,
          scope: toolScope,
          kind: givenMemberDeclKind(providingTrait: traitDefId, methodName: toolName),
          sourceDefId: toolMethod.defId))
        if case .some(.ambiguous) = toolDeclVerdict {
          try handleError(SemanticError(.generic(
            "Ambiguous method '\(toolName)' for type '\(selfType.description)' via trait extensions"
          ), span: context.containsGenericParameter(selfType) ? .unknown : span))
          continue
        }
        // METHOD FACE (§3.4): a materialized tool is the TRAIT's method -- stamp
        // its provider so the face gate enforces "the trait must be in scope at
        // the call site" exactly as it does for the un-materialized template
        // path. Without the stamp the gate saw no trait and the call slipped
        // past the scope rule.
        markTraitProvidedMethod(owner: toolOwnerKey, name: toolName, traitDefId: traitDefId)

        methodInfos.append(
          ImplMethodInfo(
            method: toolMethod,
            symbol: toolSymbol,
            parameters: params,
            returnType: returnType
          )
        )
      }

      struct TypedMethodEntry {
        let typedMethod: TypedMethodDeclaration
      }

      var typedMethodEntries: [TypedMethodEntry] = []
      for info in methodInfos {
        let toolTypeParams = traitToolMethods[info.method.name]?.typeParams

        let typedBody = try withNewScope {
          let previousFunctionSelfType = currentFunctionSelfType
          currentFunctionSelfType = selfType
          defer { currentFunctionSelfType = previousFunctionSelfType }
          for outerTypeParam in typeParams {
            currentScope.defineGenericParameter(
              outerTypeParam.name,
              type: .genericParameter(name: outerTypeParam.name)
            )
          }
          try recordGenericTraitBounds(typeParams)

          if let toolTypeParams {
            for toolParam in toolTypeParams {
              guard let traitParamIndex = traitInfo.typeParameters.firstIndex(where: { $0.name == toolParam.name }),
                    traitParamIndex < traitArgTypes.count else {
                continue
              }
              let mappedType = traitArgTypes[traitParamIndex]
              guard case .genericParameter(let mappedParamName) = mappedType else {
                continue
              }
              var mergedBounds = genericTraitBounds[mappedParamName] ?? []
              for constraint in toolParam.constraints {
                if !mergedBounds.contains(where: { boundIdentity($0) == boundIdentity(constraint) }) {
                  mergedBounds.append(constraint)
                }
              }
              genericTraitBounds[mappedParamName] = mergedBounds
            }
          }

          for (index, traitParam) in traitInfo.typeParameters.enumerated() {
            if index < traitArgTypes.count {
              try currentScope.defineType(traitParam.name, type: traitArgTypes[index])
            }
          }
          try currentScope.defineType("Self", type: selfType)

          for methodTypeParam in info.method.typeParameters {
            currentScope.defineGenericParameter(
              methodTypeParam.name,
              type: .genericParameter(name: methodTypeParam.name)
            )
          }
          try recordGenericTraitBounds(info.method.typeParameters)

          for parameter in info.parameters {
            let parameterName = context.getName(parameter.defId) ?? ""
            let mutable: Bool
            switch parameter.kind {
            case .variable(let variableKind):
              mutable = variableKind == .MutableValue
            default:
              mutable = false
            }
            currentScope.define(parameterName, parameter.type, mutable: mutable)
          }

          // 体随声明的文件（同上）：工具体在接收者物化位重查，名字义务
          // 归体自己的文件。
          let (body, _) = try withConstructionSourceFile(info.method.body.span) {
            try checkFunctionBody(info.parameters, info.returnType, info.method.body)
          }
          return body
        }

        typedMethodEntries.append(
          TypedMethodEntry(
            typedMethod: TypedMethodDeclaration(
            identifier: info.symbol,
            parameters: info.parameters,
            body: typedBody,
            returnType: info.returnType
            )
          )
        )
      }

      explicitConformances.insert(conformanceKey)
      conformanceDeclOrigins[conformanceKey] = span
      recordedConformances.append(RecordedConformance(
        selfType: selfType,
        typeParamNames: typeParams.map { $0.name },
        ownerConstraints: Dictionary(typeParams.map { ($0.name, $0.constraints) }, uniquingKeysWith: { first, _ in first }),
        traitDefId: conformanceKey.traitDefId,
        traitTypeArgs: traitArgTypes
      ))

      let typedConformance = TypedTraitConformance(
        traitDefId: traitDefId,
        traitName: traitName,
        traitTypeArgs: traitArgTypes
      )
      for entry in typedMethodEntries {
        methodTraitConformanceByDefId[entry.typedMethod.identifier.defId] = typedConformance
      }

      // Record a witness for EVERY conformance, generic ones included.
      //
      // A generic conformance's witness is keyed on its DECLARED shape
      // (`given[T] Box[T] as Show` is filed under `Box[T]`), so nothing
      // downstream mistakes it for an instance -- consumers ask for `Box[Int]`
      // and do not find it. It is the SOURCE the monomorphizer specializes
      // from: see `materializeConformanceWitnessForInstance`, which re-keys it
      // onto the concrete receiver with the type parameters substituted. rustc
      // keeps the same split: the `impl` is a declaration, the witness belongs
      // to `Instance { def, args }`.
      let traitRef = canonicalTraitRef(traitName: traitName, traitTypeArgs: traitArgTypes)
      let parentTraitRefs = try directParentTraitRefs(for: traitRef, selfType: selfType)
      let slots = try requirementSlots(for: traitRef, selfType: selfType)
      var implDefIdsByName: [String: DefId] = [:]
      for info in methodInfos {
        implDefIdsByName[info.method.name] = info.symbol.defId
      }
      var localImplementationDefIdsByTraitMethodDefId: [DefId: DefId] = [:]
      for slot in slots {
        guard slot.traitMethodDefId.isValid,
              let implDefId = implDefIdsByName[slot.methodName] else {
          continue
        }
        localImplementationDefIdsByTraitMethodDefId[slot.traitMethodDefId] = implDefId
      }
      let witness = ConformanceWitness(
        selfType: selfType,
        traitRef: traitRef,
        directParentTraitRefs: parentTraitRefs,
        requirementSlots: slots,
        localImplementationDefIdsByTraitMethodDefId: localImplementationDefIdsByTraitMethodDefId
      )
      conformanceWitnesses[witness.key] = witness

      if !typeParams.isEmpty {
        guard let baseName = baseNameForGenericStorage else {
          return nil
        }
        let genericOwnerKey = methodOwnerForName(baseName) ?? .builtin(baseName)
        if genericExtensionMethods[genericOwnerKey] == nil {
          genericExtensionMethods[genericOwnerKey] = []
        }
        for (index, info) in methodInfos.enumerated() {
          let entry = typedMethodEntries[index]
            if let existingIndex = genericExtensionMethods[genericOwnerKey]!.firstIndex(where: {
              $0.method.name == info.method.name && $0.typeParams.count == typeParams.count
            }) {
              genericExtensionMethods[genericOwnerKey]![existingIndex] = GenericExtensionMethodTemplate(
                typeParams: stampedTypeParameters(typeParams),
                selfTypeArgs: [],
                method: info.method,
                conformanceTraitName: traitName,
                conformanceTraitDefId: traitDefId,
                sourceFile: currentSourceFile,
                modulePath: currentModulePath,
                packageID: currentPackageID,
                checkedBody: entry.typedMethod.body,
                checkedParameters: info.parameters,
                checkedReturnType: info.returnType
              )
            } else {
              genericExtensionMethods[genericOwnerKey]!.append(
                GenericExtensionMethodTemplate(
                  typeParams: stampedTypeParameters(typeParams),
                  selfTypeArgs: [],
                  method: info.method,
                  conformanceTraitName: traitName,
                  conformanceTraitDefId: traitDefId,
                  sourceFile: currentSourceFile,
                  modulePath: currentModulePath,
                  packageID: currentPackageID,
                  checkedBody: entry.typedMethod.body,
                  checkedParameters: info.parameters,
                  checkedReturnType: info.returnType
                )
              )
            }
        }
        return nil
      }

      let concreteTypeName: String
      switch selfType {
      case .structure(let defId), .`enum`(let defId):
        concreteTypeName = context.getName(defId) ?? ""
      case .genericStruct(let templateDefId, _), .genericEnum(let templateDefId, _):
        // A specialized target (`given List[Int] as T { … }`) is as concrete as
        // a nominal: it names one instantiation of one template.
        concreteTypeName = context.getName(templateDefId) ?? selfType.description
      case .int, .int8, .int16, .int32, .int64,
           .uint, .uint8, .uint16, .uint32, .uint64,
           .wrappingInt, .wrappingInt8, .wrappingInt16, .wrappingInt32, .wrappingInt64,
           .wrappingUInt, .wrappingUInt8, .wrappingUInt16, .wrappingUInt32, .wrappingUInt64,
           .float32, .float64, .bool:
        concreteTypeName = selfType.description
      default:
        throw SemanticError.invalidOperation(
          op: "given Type Trait extends only concrete type",
          type1: selfType.description,
          type2: ""
        )
      }
      _ = concreteTypeName

      let methodOwnerKey = context.methodOwner(of: selfType)
      // A specialized target (`given List[Int] as T { … }`) scopes its methods
      // to that instantiation alone.
      let selfArgs = context.methodOwnerAndArgs(of: selfType).args
      let instanceScoped = !selfArgs.isEmpty
        && !selfArgs.contains(where: { context.containsGenericParameter($0) })
      if extensionMethods[methodOwnerKey] == nil {
        extensionMethods[methodOwnerKey] = [:]
      }
      if genericExtensionMethods[methodOwnerKey] == nil {
        genericExtensionMethods[methodOwnerKey] = []
      }
      for info in methodInfos {
        if !info.method.typeParameters.isEmpty {
          guard let typedEntry = typedMethodEntries.first(where: {
            $0.typedMethod.identifier.defId == info.symbol.defId
          }) else {
            continue
          }

          if let existingIndex = genericExtensionMethods[methodOwnerKey]!.firstIndex(where: {
            $0.method.name == info.method.name && $0.typeParams.isEmpty
              && $0.selfTypeArgs == (instanceScoped ? selfArgs : [])
          }) {
            genericExtensionMethods[methodOwnerKey]![existingIndex] = GenericExtensionMethodTemplate(
              typeParams: [],
              selfTypeArgs: instanceScoped ? selfArgs : [],
              method: info.method,
              conformanceTraitName: traitName,
              conformanceTraitDefId: traitDefId,
              sourceFile: currentSourceFile,
              modulePath: currentModulePath,
              packageID: currentPackageID,
              checkedBody: typedEntry.typedMethod.body,
              checkedParameters: info.parameters,
              checkedReturnType: info.returnType
            )
          } else {
            genericExtensionMethods[methodOwnerKey]!.append(
              GenericExtensionMethodTemplate(
                typeParams: [],
                selfTypeArgs: instanceScoped ? selfArgs : [],
                method: info.method,
                conformanceTraitName: traitName,
                conformanceTraitDefId: traitDefId,
                sourceFile: currentSourceFile,
                modulePath: currentModulePath,
                packageID: currentPackageID,
                checkedBody: typedEntry.typedMethod.body,
                checkedParameters: info.parameters,
                checkedReturnType: info.returnType
              )
            )
          }
          continue
        }

        if instanceScoped {
          if let existing = instanceMethodSlot(owner: methodOwnerKey, name: info.method.name, selfArgs: selfArgs) {
            if existing.symbol.type == info.symbol.type {
              registerInstanceMethod(
                owner: methodOwnerKey, name: info.method.name, selfArgs: selfArgs,
                symbol: info.symbol, sourceDefId: info.symbol.defId,
                inherent: false, providingTrait: traitDefId)
              continue
            }
            throw SemanticError(.generic(
              "Duplicate method '\(info.method.name)' in implementation 'given \(selfType) \(traitName)'"
            ), span: span)
          }
          registerInstanceMethod(
            owner: methodOwnerKey, name: info.method.name, selfArgs: selfArgs,
            symbol: info.symbol, sourceDefId: info.symbol.defId,
            inherent: false, providingTrait: traitDefId)
          continue
        }
        if let existing = extensionMethods[methodOwnerKey]?[info.method.name] {
          if existing.type == info.symbol.type {
            extensionMethods[methodOwnerKey]?[info.method.name] = info.symbol
            continue
          }
          throw SemanticError(.generic(
            "Duplicate method '\(info.method.name)' in implementation 'given \(selfType) \(traitName)'"
          ), span: span)
        }
        extensionMethods[methodOwnerKey]?[info.method.name] = info.symbol
      }

      return .givenDeclaration(
        type: selfType,
        trait: typedConformance,
        methods: typedMethodEntries.map { $0.typedMethod }
      )

    case .intrinsicGivenDeclaration(let typeParams, let typeNode, let methods, let span):
      self.currentSpan = span
      try rejectBareGenericGivenTargetIfNeeded(typeNode, typeParams: typeParams)
      if !typeParams.isEmpty {
        // Generic Given (Intrinsic)
        let (baseName, args) = try decomposeGenericGivenTypeNode(typeNode)
        if args.count != typeParams.count {
          throw SemanticError.typeMismatch(
            expected: "\(typeParams.count) generic params", got: "\(args.count)")
        }
        for (i, arg) in args.enumerated() {
          guard case .identifier(let argName, _) = arg, argName == typeParams[i].name else {
            throw SemanticError.invalidOperation(
              op: "generic given specialization not supported", type1: String(describing: arg),
              type2: "")
          }
        }

        let genericOwnerKey = methodOwnerForName(baseName) ?? .builtin(baseName)
        if genericIntrinsicExtensionMethods[genericOwnerKey] == nil {
          genericIntrinsicExtensionMethods[genericOwnerKey] = []
        }

        for m in methods {
          genericIntrinsicExtensionMethods[genericOwnerKey]!.append((typeParams: typeParams, method: m))
        }
        return nil
      }

      let type = try resolveTypeNode(typeNode)
      let methodOwnerKey = context.methodOwner(of: type)

      let typeName: String
      let shouldEmitGiven: Bool
      switch type {
      case .structure(let defId):
        typeName = context.getName(defId) ?? ""
        shouldEmitGiven = true
      case .`enum`(let defId):
        typeName = context.getName(defId) ?? ""
        shouldEmitGiven = true
      case .int, .int8, .int16, .int32, .int64,
        .uint, .uint8, .uint16, .uint32, .uint64,
        .wrappingInt, .wrappingInt8, .wrappingInt16, .wrappingInt32, .wrappingInt64,
        .wrappingUInt, .wrappingUInt8, .wrappingUInt16, .wrappingUInt32, .wrappingUInt64,
        .float32, .float64,
        .bool:
        typeName = type.description
        shouldEmitGiven = false
      default:
        throw SemanticError.invalidOperation(
          op: "intrinsic given target not supported", type1: type.description, type2: "")
      }

      var typedMethods: [TypedMethodDeclaration] = []

      for method in methods {
        let (methodType, typedBody, params, returnType) = try withNewScope {
          try currentScope.defineType("Self", type: type)
          // Method-level type parameters are binders for the signature
          // itself: `f[T Any](self) T` spells its return type
          // through one.
          for typeParam in method.typeParameters {
            currentScope.defineGenericParameter(typeParam.name, type: .genericParameter(name: typeParam.name))
          }
          let receiverMutable = isMutableNominalReceiverType(type)
          let selfBindingType = adjustReceiverParameterType(
            paramName: "self",
            resolvedType: type,
            receiverMutable: receiverMutable
          )
          currentScope.define("self", selfBindingType, mutable: receiverMutable)
          let returnType = try resolveTypeNode(method.returnType)
          let params = try method.parameters.map { param -> Symbol in
            let resolvedParamType = try resolveTypeNode(param.type)
            let paramType = adjustReceiverParameterType(
              paramName: param.name,
              resolvedType: resolvedParamType,
              receiverMutable: receiverMutable
            )
            return makeLocalSymbol(
              name: param.name, type: paramType,
              kind: .variable(variableKindForResolvedParameter(
                paramName: param.name,
                mutable: param.mutable,
                type: paramType,
                receiverMutable: receiverMutable)))
          }

          let functionType = Type.function(
            parameters: params.map {
              Parameter(
                type: $0.type,
                kind: passKindForResolvedParameter(
                  paramName: context.getName($0.defId) ?? "",
                  type: $0.type,
                  receiverMutable: receiverMutable))
            },
            returns: returnType,
            isSendable: false
          )
          // Dummy body for intrinsic
          let typedBody = TypedExpressionNode.integerLiteral(value: "0", type: .int)
          return (functionType, typedBody, params, returnType)
        }

        let methodSymbol = makeMethodSymbol(
          name: method.name,  // Use original method name, Monomorphizer will mangle it
          type: methodType,
          access: method.access,
          ownerKey: methodLabelKey(type),
          typeParameters: method.typeParameters
        )
        registerReceiverStyleMethod(
          methodSymbol,
          parameters: method.parameters,
          declaredName: method.name,
          owner: .concreteType(ownerType: type)
        )

        if shouldEmitGiven {
          typedMethods.append(
            TypedMethodDeclaration(
              identifier: methodSymbol,
              parameters: params,
              body: typedBody,
              returnType: returnType
            ))
        }
        if method.typeParameters.isEmpty {
          if extensionMethods[methodOwnerKey] == nil {
            extensionMethods[methodOwnerKey] = [:]
          }
          extensionMethods[methodOwnerKey]![method.name] = methodSymbol
        } else {
          // A method-generic intrinsic method is a template: upsert it into
          // `genericExtensionMethods` with the SYMBOL's DefId, which is the
          // identity call sites resolve to.
          if genericExtensionMethods[methodOwnerKey] == nil {
            genericExtensionMethods[methodOwnerKey] = []
          }
          // An intrinsic method has no body; the placeholder never runs
          // because the call lowers to a scalar op before codegen.
          if method.isUnsafe {
            context.recordUnsafeDef(methodSymbol.defId)
          }
          let tmplMethod = MethodDeclaration(
            name: method.name,
            typeParameters: method.typeParameters,
            parameters: method.parameters,
            returnType: method.returnType,
            body: .integerLiteral("0", span: .unknown),
            access: method.access,
            isUnsafe: method.isUnsafe,
            defId: methodSymbol.defId
          )
          if let existingIndex = genericExtensionMethods[methodOwnerKey]!.firstIndex(where: {
            $0.method.defId == methodSymbol.defId || ($0.method.name == method.name && $0.typeParams.isEmpty)
          }) {
            genericExtensionMethods[methodOwnerKey]![existingIndex] = GenericExtensionMethodTemplate(
              typeParams: [],
              method: tmplMethod,
              conformanceTraitName: nil,
              sourceFile: currentSourceFile,
              modulePath: currentModulePath,
              packageID: currentPackageID,
              checkedBody: typedBody,
              checkedParameters: params,
              checkedReturnType: returnType
            )
          } else {
            genericExtensionMethods[methodOwnerKey]!.append(GenericExtensionMethodTemplate(
              typeParams: [],
              method: tmplMethod,
              conformanceTraitName: nil,
              sourceFile: currentSourceFile,
              modulePath: currentModulePath,
              packageID: currentPackageID,
              checkedBody: typedBody,
              checkedParameters: params,
              checkedReturnType: returnType
            ))
          }
        }
      }

      return shouldEmitGiven ? .givenDeclaration(type: type, trait: nil, methods: typedMethods) : nil

    case .globalStructDeclaration(
      let name, let typeParameters, let parameters, _, let sendability, let access, let span, _):
      self.currentSpan = span
      // Note: Type was already registered in Pass 1 (collectTypeDefinition)
      // Non-generic types are resolved in Pass 2 (collectGivenSignatures)

      if !typeParameters.isEmpty {
        // Generic struct template was already registered in Pass 1
        // Now validate field types with type parameters in scope
        try withNewScope {
          // Define type parameters as generic parameter types
          for param in typeParameters {
            currentScope.defineGenericParameter(param.name, type: .genericParameter(name: param.name))
          }
          try recordGenericTraitBounds(typeParameters)

          // Validate all field types are valid under the type parameters
          for param in parameters {
            let fieldType = try resolveTypeNode(param.type)
            try assertNotOpaqueValueType(fieldType, span: span)
            try assertNoBorrowedReferenceType(fieldType, context: "struct field '\(param.name)'", span: span)
            // Only the SAFE `sendable` form checks its fields (`unsafe sendable`
            // is the developer's promise); recoverable like the bootstrap's
            // (concurrency-design.md).
            if sendability == .sendable, !context.isSendableType(fieldType) {
              try handleError(SemanticError(
                .generic("sendable type '\(name)' cannot have non-sendable field '\(param.name)'"),
                span: span
              ))
            }
          }
        }

        return .genericTypeTemplate(name: name)
      }

      // Non-generic struct: already resolved in Pass 2
      // Just return the typed declaration
      let isPrivate = (access == .private)
      let typeType = isPrivate 
        ? currentScope.lookupType(name, sourceFile: currentSourceFile)!
        : currentScope.lookupType(name)!

      let params = try parameters.map { param -> Symbol in
        let paramType = try resolveTypeNode(param.type)
        return makeLocalSymbol(
          name: param.name, type: paramType,
          kind: param.mutable ? .variable(.MutableValue) : .variable(.Value))
      }

      let symbol = makeGlobalSymbol(name: name, type: typeType, kind: .type, access: access)

      return .globalStructDeclaration(
        identifier: symbol,
        parameters: params
      )

    case .intrinsicTypeDeclaration(let name, let typeParameters, let access, let span, _):
      self.currentSpan = span
      // Note: Type was already registered in Pass 1 (collectTypeDefinition)
      // Pass 2 just returns the appropriate node

      if typeParameters.isEmpty {
        // Non-generic intrinsic type was already registered in Pass 1
        let type: Type
        if let existingType = currentScope.lookupType(name) {
          type = existingType
        } else {
          let defId = getOrAllocateTypeDefId(
            name: name,
            kind: .structure,
            access: access,
            modulePath: currentModulePath,
            sourceFile: currentSourceFile
          )
          type = .structure(defId: defId)
        }
        let dummySymbol = makeGlobalSymbol(name: name, type: type, kind: .variable(.Value), access: access)
        return .globalStructDeclaration(identifier: dummySymbol, parameters: [])
      } else {
        // Generic intrinsic template was already registered in Pass 1
        // intrinsicGenericTypes was also already populated in Pass 1
        return .genericTypeTemplate(name: name)
      }

    case .typeAliasDeclaration:
      // Type aliases are fully resolved in pass 2 (collectTypeDefinition)
      // No TypedGlobalNode is generated for them
      return nil
    }
  }
  
  // MARK: - NameCollector Integration
  
  /// Runs the NameCollector (Pass 1) to collect all type and function definitions.
  ///
  /// This method creates the necessary input for NameCollector from the TypeChecker's
  /// current state and runs the pass. The output contains:
  /// - DefIdMap: Unique identifiers for all definitions
  /// - ModuleResolverOutput: Preserved from input
  ///
  /// **Validates: Requirements 2.1, 2.2**
  ///
  /// - Parameters:
  ///   - allNodes: All global nodes including using declarations
  ///   - declarations: Filtered global nodes (excluding using declarations)
  /// - Returns: The NameCollector output
  /// - Throws: SemanticError if duplicate definitions are found
  private func runNameCollector(allNodes: [GlobalNode], declarations: [GlobalNode]) throws -> NameCollectorOutput {
    // Create ModuleResolverOutput from current state
    let moduleResolverOutput = createModuleResolverOutput(allNodes: allNodes)
    
    // Create NameCollector input
    let input = NameCollectorInput(moduleResolverOutput: moduleResolverOutput)
    
    // Create and run NameCollector
    let nameCollector = NameCollector(coreGlobalCount: coreGlobalCount, checker: self)
    let output = try nameCollector.run(input: input)
    
    return output
  }
  
  /// Creates a ModuleResolverOutput from the TypeChecker's current state.
  ///
  /// This method bridges the gap between the existing TypeChecker state and
  /// the new Pass architecture by creating the expected input format for NameCollector.
  ///
  /// - Parameter allNodes: All global nodes
  /// - Returns: A ModuleResolverOutput suitable for NameCollector
  private func createModuleResolverOutput(allNodes: [GlobalNode]) -> ModuleResolverOutput {
    // Create a basic ModuleTree from the nodeSourceInfoMap
    let rootModulePath: [String]
    if let firstUserSourceInfo = nodeSourceInfoMap.values.first(where: { info in
      // Find the first non-stdlib source info
      let index = nodeSourceInfoMap.first(where: { $0.value.sourceFile == info.sourceFile })?.key ?? 0
      return index >= coreGlobalCount
    }) {
      rootModulePath = firstUserSourceInfo.modulePath.isEmpty ? [] : [firstUserSourceInfo.modulePath[0]]
    } else {
      rootModulePath = []
    }
    
    // Create root module info
    let rootModule = ModuleInfo(
      path: rootModulePath,
      entryFile: userFileName
    )
    
    // Collect all loaded modules
    var loadedModules: [String: ModuleInfo] = [:]
    for (_, sourceInfo) in nodeSourceInfoMap {
      let moduleKey = sourceInfo.modulePath.joined(separator: ".")
      if !moduleKey.isEmpty && loadedModules[moduleKey] == nil {
        loadedModules[moduleKey] = ModuleInfo(
          path: sourceInfo.modulePath,
          entryFile: sourceInfo.sourceFile
        )
      }
    }
    
    let moduleTree = ModuleTree(
      rootModule: rootModule,
      loadedModules: loadedModules
    )
    
    // Create node source info list from the map
    var nodeSourceInfoList: [GlobalNodeSourceInfo] = []
    for (index, node) in allNodes.enumerated() {
      if let sourceInfo = nodeSourceInfoMap[index] {
        nodeSourceInfoList.append(sourceInfo)
      } else {
        // Create a default source info for nodes without explicit mapping
        let isStdLib = index < coreGlobalCount
        nodeSourceInfoList.append(GlobalNodeSourceInfo(
          sourceFile: isStdLib ? coreFileName : userFileName,
          modulePath: [],
          packageID: isStdLib ? "std:std" : "",
          node: node
        ))
      }
    }
    
    return ModuleResolverOutput(
      moduleTree: moduleTree,
      importGraph: importGraph ?? ImportGraph(),
      astNodes: allNodes,
      nodeSourceInfoList: nodeSourceInfoList
    )
  }
  
  // MARK: - Pass 2: TypeResolver Integration
  
  /// Runs the TypeResolver pass to resolve type signatures.
  ///
  /// TypeResolver is the new Pass 2 implementation that:
  /// - Resolves type members and function signatures
  /// - Builds complete type information
  /// - Registers given method signatures
  /// - Builds module symbols (merged Pass 2.5 functionality)
  ///
  /// The output contains:
  /// - DefIdMap: DefId to type information mappings
  /// - NameCollectorOutput: Preserved from input
  ///
  /// **Validates: Requirements 2.1, 2.2**
  ///
  /// - Parameter nameCollectorOutput: The output from NameCollector (Pass 1)
  /// - Returns: The TypeResolver output
  /// - Throws: SemanticError if type resolution fails
  private func runTypeResolver(nameCollectorOutput: NameCollectorOutput) throws -> TypeResolverOutput {
    // Create TypeResolver input
    let input = TypeResolverInput(nameCollectorOutput: nameCollectorOutput)
    
    // Create and run TypeResolver
    let typeResolver = TypeResolver(coreGlobalCount: coreGlobalCount, checker: self, context: context)
    let output = try typeResolver.run(input: input)
    
    // === Recursive Type Check ===
    // After type resolution, check for indirect recursion in struct/enum types
    // Under the simplified type system, recursive types are allowed.
    // The compiler automatically inserts hidden indirect layers for recursive types.
    // Skip the recursive type checker — recursion is handled by the layout analysis.
    
    return output
  }
  
  // MARK: - Pass 3: BodyChecker Integration
  
  /// Runs the BodyChecker pass to check function bodies and expressions.
  ///
  /// BodyChecker is the new Pass 3 implementation that:
  /// - Checks function bodies and expressions
  /// - Performs type inference
  /// - Generates typed AST
  /// - Collects generic instantiation requests
  ///
  /// The output contains:
  /// - TypedAST: The type-checked AST
  /// - InstantiationRequests: Generic instantiation requests
  /// - TypeResolverOutput: Preserved from input
  ///
  /// **Validates: Requirements 2.1, 2.2**
  ///
  /// - Parameter typeResolverOutput: The output from TypeResolver (Pass 2)
  /// - Returns: The BodyChecker output
  /// - Throws: SemanticError if type checking fails
  private func runBodyChecker(typeResolverOutput: TypeResolverOutput) throws -> BodyCheckerOutput {
    // Create BodyChecker input
    let input = BodyCheckerInput(typeResolverOutput: typeResolverOutput)
    
    // Create and run BodyChecker
    let bodyChecker = BodyChecker(checker: self, coreGlobalCount: coreGlobalCount)
    let output = try bodyChecker.run(input: input)
    
    return output
  }
}
