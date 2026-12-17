import Foundation

// MARK: - Type Resolution Extension
// This extension contains methods for resolving TypeNode to Type,
// type coercion, and type checking utilities.

extension TypeChecker {

  func explicitImportErrorForUnresolvedType(_ name: String) -> SemanticError? {
    for moduleInfo in moduleSymbols.values {
      guard let type = moduleInfo.publicTypes[name] else {
        continue
      }

      let modulePath = moduleInfo.modulePath
      guard !modulePath.isEmpty else {
        continue
      }

      let access: AccessModifier
      switch type {
      case .structure(let defId), .enum(let defId), .opaque(let defId):
        access = defIdMap.getAccess(defId) ?? .internal
      default:
        access = .public
      }

      switch access {
      case .private, .internal:
        continue
      case .protected:
        let packageMatches: Bool = {
          switch type {
          case .structure(let defId), .enum(let defId), .opaque(let defId):
            return !currentPackageID.isEmpty && defIdMap.getPackageID(defId) == currentPackageID
          default:
            return false
          }
        }()
        guard packageMatches else {
          continue
        }
      case .public:
        break
      }

      return SemanticError(
        .generic(
          visibilityChecker.generateErrorMessage(
            symbolName: name,
            symbolModulePath: modulePath,
            currentModulePath: currentModulePath
          )
        ),
        span: currentSpan
      )
    }

    for defId in defIdMap.allDefIds {
      guard defIdMap.getName(defId) == name,
            let kind = defIdMap.getKind(defId) else {
        continue
      }

      switch kind {
      case .type(let typeKind):
        if typeKind == .trait {
          continue
        }
      case .genericTemplate(let templateKind):
        switch templateKind {
        case .structure, .enum:
          break
        case .function:
          continue
        }
      default:
        continue
      }

      let modulePath = defIdMap.getModulePath(defId) ?? []
      guard !modulePath.isEmpty else {
        continue
      }

      let access = defIdMap.getAccess(defId) ?? .internal
      switch access {
      case .private, .internal:
        continue
      case .protected:
        guard !currentPackageID.isEmpty,
              defIdMap.getPackageID(defId) == currentPackageID else {
          continue
        }
      case .public:
        break
      }

      if !visibilityChecker.canAccessDirectly(
        symbolModulePath: modulePath,
        currentModulePath: currentModulePath,
        currentSourceFile: currentSourceFile,
        symbolName: name,
        importGraph: importGraph
      ) {
        return SemanticError(
          .generic(
            visibilityChecker.generateErrorMessage(
              symbolName: name,
              symbolModulePath: modulePath,
              currentModulePath: currentModulePath
            )
          ),
          span: currentSpan
        )
      }
    }

    return nil
  }

  private func wrapManagedReference(inner: Type, mutable: Bool) -> Type {
    return mutable ? .mutableReference(inner: inner) : .reference(inner: inner)
  }

  private func wrapWeakReference(inner: Type, mutable: Bool) -> Type {
    mutable ? .mutableWeakReference(inner: inner) : .weakReference(inner: inner)
  }

  private func resolveIndirectionTypeNode(
    inner: TypeNode,
    mutable: Bool,
    substitution: [String: Type]? = nil,
    wrap: (Type, Bool) -> Type
  ) throws -> Type {
    let resolveChild: (TypeNode) throws -> Type = { node in
      if let substitution {
        return try self.resolveTypeNodeWithSubstitution(node, substitution: substitution)
      }
      return try self.resolveTypeNode(node)
    }

    if case .identifier(let name, _) = inner, visibleTraitInfo(name) != nil {
      let (safe, reasons) = try checkObjectSafety(name)
      if !safe {
        // A trait that cannot be an object is a problem at every place one is
        // written, and the reader has to look at all of them. Recording it and
        // carrying on leaves the rest of the file in view -- an implementation
        // that stops here never sees what comes after.
        try handleError(SemanticError(.generic(
          "Trait '\(name)' is not object-safe: \(reasons.joined(separator: "; "))"
        ), span: currentSpan))
      }
      return wrap(.traitObject(traitDefId: visibleTraitInfo(name)?.defId ?? .invalid, typeArgs: [], isSendable: false), mutable)
    }

    if case .generic(let base, let args, _) = inner, visibleTraitInfo(base) != nil {
      let (safe, reasons) = try checkObjectSafety(base)
      if !safe {
        try handleError(SemanticError(.generic(
          "Trait '\(base)' is not object-safe: \(reasons.joined(separator: "; "))"
        ), span: currentSpan))
      }
      let resolvedArgs = try args.map { try resolveChild($0) }
      return wrap(.traitObject(traitDefId: visibleTraitInfo(base)?.defId ?? .invalid, typeArgs: resolvedArgs, isSendable: false), mutable)
    }

    let base = try resolveChild(inner)
    return wrap(base, mutable)
  }


  // MARK: - Identity-carrying type construction

  /// Builds a generic struct type with the template's declaration identity.
  func genericStructType(template name: String, args: [Type]) -> Type {
    let templateDefId = currentScope.lookupGenericStructTemplate(name)?.defId ?? .invalid
    if context.isStdNominal(templateDefId, context.stdWeakTemplateDefId),
       let inner = args.first {
      return .weakReference(inner: inner)
    }
    // `name` is a SOURCE SPELLING, resolved to its declaration once here.
    return .genericStruct(templateDefId: templateDefId, args: args)
  }

  /// Builds a generic enum type with the template's declaration identity.
  func genericEnumType(template name: String, args: [Type]) -> Type {
    .genericEnum(
      templateDefId: currentScope.lookupGenericEnumTemplate(name)?.defId ?? .invalid,
      args: args)
  }

  /// Builds a generic enum type from a known declaration, bypassing name lookup.
  /// Used for std lang items, where a user template with the same spelling must
  /// not win.
  func genericEnumType(template name: String, templateDefId: DefId, args: [Type]) -> Type {
    .genericEnum(templateDefId: templateDefId, args: args)
  }

  /// Builds a trait-object type with the trait's declaration identity.
  func traitObjectType(traitName name: String, typeArgs: [Type], isSendable: Bool = false) -> Type {
    .traitObject(
      traitDefId: visibleTraitInfo(name)?.defId ?? .invalid,
      typeArgs: typeArgs,
      isSendable: isSendable)
  }

  private func modulePath(of type: Type) -> [String]? {
    switch type {
    case .structure(let defId), .`enum`(let defId), .opaque(let defId):
      return context.getModulePath(defId)
    default:
      return nil
    }
  }

  private func ensureTypeBelongsToModule(
    _ typeName: String,
    moduleName: String,
    expectedModulePath: [String],
    resolvedType: Type
  ) throws {
    guard let ownerPath = modulePath(of: resolvedType), ownerPath == expectedModulePath else {
      throw SemanticError(
        .generic("Type '\(typeName)' does not belong to module '\(moduleName)'"),
        span: currentSpan
      )
    }
  }

  private func ensureTemplateBelongsToModule(
    _ templateName: String,
    moduleName: String,
    expectedModulePath: [String],
    templateDefId: DefId
  ) throws {
    let ownerPath = defIdMap.getModulePath(templateDefId) ?? []
    guard ownerPath == expectedModulePath else {
      throw SemanticError(
        .generic("Type '\(templateName)' does not belong to module '\(moduleName)'"),
        span: currentSpan
      )
    }

    let access = defIdMap.getAccess(templateDefId) ?? .internal
    if access == .private {
      throw SemanticError(
        .generic("Type '\(templateName)' is not a public type of module '\(moduleName)'"),
        span: currentSpan
      )
    }
  }

  private func ensureGenericTemplateVisible(
    _ templateName: String,
    templateDefId: DefId,
    span: SourceSpan = .unknown
  ) throws {
    // Blame the type name, not the enclosing statement -- the reader has to
    // find the name that is not theirs to use.
    func invisible() -> SemanticError {
      SemanticError(.undefinedType(templateName), span: span.isKnown ? span : currentSpan)
    }
    let modulePath = context.getModulePath(templateDefId) ?? []
    let access = context.getAccess(templateDefId) ?? .internal

    switch access {
    case .private:
      let defSourceFile = context.getSourceFile(templateDefId) ?? ""
      guard isSameSourceFile(defSourceFile, currentSourceFile) else {
        throw invisible()
      }
    case .internal:
      guard modulePath == currentModulePath else {
        throw invisible()
      }
    case .protected:
      guard !currentPackageID.isEmpty,
            context.getPackageID(templateDefId) == currentPackageID else {
        throw invisible()
      }
    case .public:
      break
    }

    guard !modulePath.isEmpty, modulePath != currentModulePath else {
      return
    }

    if skipImportVisibility {
      return
    }

    do {
      try visibilityChecker.checkSymbolVisibility(
        symbolModulePath: modulePath,
        symbolName: templateName,
        currentModulePath: currentModulePath,
        currentSourceFile: currentSourceFile,
        importGraph: importGraph
      )
    } catch let error as VisibilityError {
      // Blame the type name, not the enclosing statement -- the reader has to
      // find the name they must add a `using` for.
      throw SemanticError(.generic(error.description), span: span.isKnown ? span : currentSpan)
    }
  }
  
  // MARK: - Core Type Resolution

  func contextualSelfType() -> Type? {
    if let scoped = currentScope.resolveType("Self") {
      return scoped
    }
    if let functionSelf = currentFunctionSelfType {
      return functionSelf
    }
    if genericTraitBounds["Self"] != nil {
      return .genericParameter(name: "Self")
    }
    return nil
  }
  
  /// 将 TypeNode 解析为语义层 Type，支持函数参数/返回位置的一层 reference(T)
  func resolveTypeNode(_ node: TypeNode) throws -> Type {
    switch node {
    case .identifier(let name, let nameSpan):
      if let t = currentScope.resolveType(name, sourceFile: currentSourceFile) {
        // 检查类型的模块可见性
        try checkTypeVisibility(type: t, typeName: name, span: nameSpan)
        return t
      }
      if name == "Self", let selfType = contextualSelfType() {
        return selfType
      }
      if visibleTraitInfo(name) != nil {
        let (safe, reasons) = try checkObjectSafety(name)
        if !safe {
          try handleError(SemanticError(.generic(
            "Trait '\(name)' is not object-safe: \(reasons.joined(separator: "; "))"
          ), span: nameSpan))
        }
        return .reference(inner: .traitObject(traitDefId: visibleTraitInfo(name)?.defId ?? .invalid, typeArgs: [], isSendable: false))
      }
      if let importError = explicitImportErrorForUnresolvedType(name) {
        throw importError
      }
      // The message names the type, so it points at the type -- not at the
      // declaration or statement that happens to carry the annotation.
      throw SemanticError(.undefinedType(name), span: nameSpan)
    case .inferredSelf(let selfSpan):
      guard let t = contextualSelfType() else {
        throw SemanticError(.undefinedType("Self"), span: selfSpan)
      }
      return t
    case .reference(let inner, let mutable, _):
      return try resolveIndirectionTypeNode(inner: inner, mutable: mutable, wrap: wrapManagedReference)
    case .pointer(let inner, let mutable, _):
      let base = try resolveTypeNode(inner)
      return mutable ? .mutablePointer(element: base) : .pointer(element: base)
    case .slice(let inner, let mutable, let span):
      return try sliceWindowInstance(
        resolvedInner: resolveTypeNode(inner), isMutable: mutable, span: span)
    case .generic(let base, let args, let span):
      if let aliasTemplate = currentScope.lookupGenericAliasTemplate(base) {
        let resolvedArgs = try args.map { try resolveTypeNode($0) }
        return try expandGenericAlias(aliasTemplate, args: resolvedArgs, span: span, checkConformance: false)
      }
      if let template = currentScope.lookupGenericStructTemplate(base) {
        try ensureGenericTemplateVisible(base, templateDefId: template.defId, span: span)
        let resolvedArgs = try args.map { try resolveTypeNode($0) }
        
        // Validate type argument count
        guard template.typeParameters.count == resolvedArgs.count else {
          throw SemanticError.typeMismatch(
            expected: "\(template.typeParameters.count) generic arguments",
            got: "\(resolvedArgs.count)"
          )
        }
        
        if context.isStdNominal(template.defId, context.stdWeakTemplateDefId),
           let inner = resolvedArgs.first {
          try enforceWeakReferenceReferent(inner, span: span)
          return .weakReference(inner: inner)
        }

        // Validate generic constraints
        if !deferGenericConstraintValidation {
          try enforceGenericConstraints(typeParameters: template.typeParameters, args: resolvedArgs)
        }
        
        // Build recursion detection key
        let recursionKey = "\(base)<\(resolvedArgs.map { $0.stableKey }.joined(separator: ","))>"
        
        // Check for recursion - if we're already resolving this type, return parameterized type
        // This allows recursive types through ref (e.g., type [T]Node(value T, next ref [T]Node))
        if resolvingGenericTypes.contains(recursionKey) {
          return .genericStruct(templateDefId: template.defId, args: resolvedArgs)
        }
        
        // Record instantiation request for deferred monomorphization
        // Skip if any argument contains generic parameters (will be recorded when fully resolved)
        if !resolvedArgs.contains(where: { context.containsGenericParameter($0) }) {
          recordInstantiation(InstantiationRequest(
            kind: .structType(template: template, args: resolvedArgs),
            sourceLine: currentLine,
            sourceFileName: currentFileName
          ))
        }
        
        // Return parameterized type instead of instantiating
        return .genericStruct(templateDefId: template.defId, args: resolvedArgs)
      } else if let template = currentScope.lookupGenericEnumTemplate(base) {
        try ensureGenericTemplateVisible(base, templateDefId: template.defId, span: span)
        let resolvedArgs = try args.map { try resolveTypeNode($0) }
        
        // Validate type argument count
        guard template.typeParameters.count == resolvedArgs.count else {
          throw SemanticError.typeMismatch(
            expected: "\(template.typeParameters.count) generic types",
            got: "\(resolvedArgs.count)"
          )
        }
        
        // Validate generic constraints
        if !deferGenericConstraintValidation {
          try enforceGenericConstraints(typeParameters: template.typeParameters, args: resolvedArgs)
        }
        
        // Build recursion detection key
        let recursionKey = "\(base)<\(resolvedArgs.map { $0.stableKey }.joined(separator: ","))>"
        
        // Check for recursion - if we're already resolving this type, return parameterized type
        // This allows recursive types through ref
        if resolvingGenericTypes.contains(recursionKey) {
          return .genericEnum(templateDefId: template.defId, args: resolvedArgs)
        }
        
        // Record instantiation request for deferred monomorphization
        // Skip if any argument contains generic parameters (will be recorded when fully resolved)
        if !resolvedArgs.contains(where: { context.containsGenericParameter($0) }) {
          recordInstantiation(InstantiationRequest(
            kind: .enumType(template: template, args: resolvedArgs),
            sourceLine: currentLine,
            sourceFileName: currentFileName
          ))
        }
        
        // Return parameterized type instead of instantiating
        return .genericEnum(templateDefId: template.defId, args: resolvedArgs)
      } else if visibleTraitInfo(base) != nil {
        let (safe, reasons) = try checkObjectSafety(base)
        if !safe {
          try handleError(SemanticError(.generic(
            "Trait '\(base)' is not object-safe: \(reasons.joined(separator: "; "))"
          ), span: currentSpan))
        }
        let resolvedArgs = try args.map { try resolveTypeNode($0) }
        return .reference(inner: .traitObject(traitDefId: visibleTraitInfo(base)?.defId ?? .invalid, typeArgs: resolvedArgs, isSendable: false))
      } else {
        throw SemanticError.undefinedType(base)
      }
    case .functionType(let paramTypes, let returnType, _):
      // Resolve function type: [ParamType1, ParamType2, ..., ReturnType]Func
      let resolvedParamTypes = try paramTypes.map { try resolveTypeNode($0) }
      let resolvedReturnType = try resolveTypeNode(returnType)
      let parameters = resolvedParamTypes.map { Parameter(type: $0, kind: .byVal) }
      return .function(parameters: parameters, returns: resolvedReturnType, isSendable: false)
    case .sendableQualified(let inner):
      // `sendable` prefix qualifier only qualifies function types; a trait
      // object's sendable comes from `trait sendable` declarations
      // (concurrency-design.md rules 5 and 6).
      let resolvedInner = try resolveTypeNode(inner)
      if resolvedInner.isTraitObjectShape {
        recordError("'sendable' qualifier applies only to function types; declare the trait 'sendable' instead", at: node.span)
        return .error
      }
      if let sendableType = resolvedInner.withSendableQualifier() {
        return sendableType
      }
      recordError("'sendable' qualifier applies only to function types", at: node.span)
      return .error

    case .fixedArray(let size, let elementNode, let nodeSpan):
      // A fixed-size array is C layout: only FFI-shaped elements fit in one.
      let element = try resolveTypeNode(elementNode)
      try enforceForeignConstraint(element, context: "fixed array element type", span: nodeSpan)
      return .fixedArray(size: size, element: element)
    case .foreignFunction(let paramTypes, let returnType, let nodeSpan):
      // A bare C function pointer. Its signature is C's: every component
      // must cross the FFI boundary.
      let resolvedParams = try paramTypes.map { try resolveTypeNode($0) }
      for paramType in resolvedParams {
        // A C function pointer's parameter slot has the same shape rules as a
        // `let foreign` one: no `Void` / `Never` values, no opaque handles.
        try assertNotOpaqueValueType(paramType, span: nodeSpan)
        if paramType == .void || paramType == .never || !isFfiCompatibleType(paramType) {
          throw SemanticError(.ffiIncompatibleType(type: paramType.description, reason: ffiTypeError(paramType)), span: nodeSpan)
        }
      }
      let resolvedReturn = try resolveTypeNode(returnType)
      try assertNotOpaqueValueType(resolvedReturn, span: nodeSpan)
      if !isFfiCompatibleType(resolvedReturn) {
        throw SemanticError(.ffiIncompatibleType(type: resolvedReturn.description, reason: ffiTypeError(resolvedReturn)), span: nodeSpan)
      }
      return .foreignFunction(
        parameters: resolvedParams.map { Parameter(type: $0, kind: .byVal) },
        returns: resolvedReturn)

    case .weakReference(let inner, let mutable, let span):
      let resolved = try resolveIndirectionTypeNode(inner: inner, mutable: mutable, wrap: wrapWeakReference)
      if case .weakReference(let innerType) = resolved {
        try enforceWeakReferenceReferent(innerType, span: span)
      } else if case .mutableWeakReference(let innerType) = resolved {
        try enforceWeakReferenceReferent(innerType, span: span)
      }
      return resolved
    }
  }
  
  /// Resolves a TypeNode to a Type using the given substitution map for type parameters.
  func resolveTypeNodeWithSubstitution(_ node: TypeNode, substitution: [String: Type]) throws -> Type {
    // Everything reached from here is spelled in the template's own signature,
    // not by whoever is instantiating it -- so those names need not be imported.
    let outerSkipImport = skipImportVisibility
    skipImportVisibility = true
    defer { skipImportVisibility = outerSkipImport }
    switch node {
    case .identifier(let name, _):
      // Check if it's a type parameter that should be substituted
      if let substitutedType = substitution[name] {
        return substitutedType
      }
      // Otherwise resolve as a regular type
      return try resolveTypeNode(node)
      
    case .reference(let inner, let mutable, _):
      return try resolveIndirectionTypeNode(inner: inner, mutable: mutable, substitution: substitution, wrap: wrapManagedReference)

    case .pointer(let inner, let mutable, _):
      let base = try resolveTypeNodeWithSubstitution(inner, substitution: substitution)
      return mutable ? .mutablePointer(element: base) : .pointer(element: base)

    case .slice(let inner, let mutable, let span):
      return try sliceWindowInstance(
        resolvedInner: resolveTypeNodeWithSubstitution(inner, substitution: substitution),
        isMutable: mutable, span: span)
      
    case .generic(let base, let args, let span):
      let resolvedArgs = try args.map { try resolveTypeNodeWithSubstitution($0, substitution: substitution) }

      if let aliasTemplate = currentScope.lookupGenericAliasTemplate(base) {
        return try expandGenericAlias(aliasTemplate, args: resolvedArgs, span: span, checkConformance: false)
      }
      if let template = currentScope.lookupGenericStructTemplate(base) {
        try ensureGenericTemplateVisible(base, templateDefId: template.defId, span: span)
        if context.isStdNominal(template.defId, context.stdWeakTemplateDefId),
           let inner = resolvedArgs.first {
          try enforceWeakReferenceReferent(inner, span: span)
          return .weakReference(inner: inner)
        }
        return .genericStruct(templateDefId: template.defId, args: resolvedArgs)
      }
      if let template = currentScope.lookupGenericEnumTemplate(base) {
        try ensureGenericTemplateVisible(base, templateDefId: template.defId, span: span)
        return .genericEnum(templateDefId: template.defId, args: resolvedArgs)
      }
      if visibleTraitInfo(base) != nil {
        let (safe, reasons) = try checkObjectSafety(base)
        if !safe {
          try handleError(SemanticError(.generic(
            "Trait '\(base)' is not object-safe: \(reasons.joined(separator: "; "))"
          ), span: currentSpan))
        }
        return .reference(inner: .traitObject(traitDefId: visibleTraitInfo(base)?.defId ?? .invalid, typeArgs: resolvedArgs, isSendable: false))
      }

      // Conservative default to generic struct if template is unresolved (diagnosed later)
      return .genericStruct(templateDefId: currentScope.lookupGenericStructTemplate(base)?.defId ?? .invalid, args: resolvedArgs)

    case .functionType(let paramTypes, let returnType, _):
      let resolvedParamTypes = try paramTypes.map { try resolveTypeNodeWithSubstitution($0, substitution: substitution) }
      let resolvedReturnType = try resolveTypeNodeWithSubstitution(returnType, substitution: substitution)
      let parameters = resolvedParamTypes.map { Parameter(type: $0, kind: .byVal) }
      return .function(parameters: parameters, returns: resolvedReturnType, isSendable: false)
    case .sendableQualified(let inner):
      // `sendable` prefix qualifier: the same ruling as `resolveTypeNode`, the
      // same anchor.
      let resolvedInner = try resolveTypeNodeWithSubstitution(inner, substitution: substitution)
      if resolvedInner.isTraitObjectShape {
        recordError("'sendable' qualifier applies only to function types; declare the trait 'sendable' instead", at: node.span)
        return .error
      }
      if let sendableType = resolvedInner.withSendableQualifier() {
        return sendableType
      }
      recordError("'sendable' qualifier applies only to function types", at: node.span)
      return .error

    case .fixedArray(let size, let elementNode, let nodeSpan):
      let element = try resolveTypeNodeWithSubstitution(elementNode, substitution: substitution)
      try enforceForeignConstraint(element, context: "fixed array element type", span: nodeSpan)
      return .fixedArray(size: size, element: element)
    case .foreignFunction(let paramTypes, let returnType, let nodeSpan):
      let resolvedParams = try paramTypes.map { try resolveTypeNodeWithSubstitution($0, substitution: substitution) }
      for paramType in resolvedParams {
        // A C function pointer's parameter slot has the same shape rules as a
        // `let foreign` one: no `Void` / `Never` values, no opaque handles.
        try assertNotOpaqueValueType(paramType, span: nodeSpan)
        if paramType == .void || paramType == .never || !isFfiCompatibleType(paramType) {
          throw SemanticError(.ffiIncompatibleType(type: paramType.description, reason: ffiTypeError(paramType)), span: nodeSpan)
        }
      }
      let resolvedReturn = try resolveTypeNodeWithSubstitution(returnType, substitution: substitution)
      try assertNotOpaqueValueType(resolvedReturn, span: nodeSpan)
      if !isFfiCompatibleType(resolvedReturn) {
        throw SemanticError(.ffiIncompatibleType(type: resolvedReturn.description, reason: ffiTypeError(resolvedReturn)), span: nodeSpan)
      }
      return .foreignFunction(
        parameters: resolvedParams.map { Parameter(type: $0, kind: .byVal) },
        returns: resolvedReturn)

    case .inferredSelf:
      if let substitutedType = substitution["Self"] {
        return substitutedType
      }
      return try resolveTypeNode(node)
      
    case .weakReference(let inner, let mutable, let span):
      let resolved = try resolveIndirectionTypeNode(inner: inner, mutable: mutable, substitution: substitution, wrap: wrapWeakReference)
      if case .weakReference(let innerType) = resolved {
        try enforceWeakReferenceReferent(innerType, span: span)
      } else if case .mutableWeakReference(let innerType) = resolved {
        try enforceWeakReferenceReferent(innerType, span: span)
      }
      return resolved
    }
  }
  
  /// Instantiate a generic type alias: `OrdList[Int]` for
  /// `type OrdList[T: Ord] = List[T]`. Arity and bounds are checked here, and
  /// the target resolves with the parameter bindings. Re-entering an alias
  /// that is already mid-expansion is the mutual-recursion case; a direct
  /// self-reference never reaches here because the declaration's spelling
  /// check rejects it first.
  func expandGenericAlias(
    _ template: DefIdMap.GenericAliasTemplateInfo,
    args: [Type],
    span: SourceSpan,
    checkConformance: Bool
  ) throws -> Type {
    let expected = template.typeParameters.count
    if expected != args.count {
      let expectedNote = expected == 1 ? "1 type argument" : "\(expected) type arguments"
      let gotNote = args.count == 1 ? "1" : "\(args.count)"
      throw SemanticError(
        .generic("Type alias '\(template.name)' expects \(expectedNote), got \(gotNote)"),
        span: span
      )
    }
    if checkConformance && !deferGenericConstraintValidation {
      let outerSpan = currentSpan
      currentSpan = span
      defer { currentSpan = outerSpan }
      try enforceGenericConstraints(typeParameters: template.typeParameters, args: args)
    }
    if expandingGenericAliases.contains(template.name) {
      throw SemanticError(.generic("Circular type alias: \(template.name)"), span: span)
    }
    var substitution: [String: Type] = [:]
    for (i, param) in template.typeParameters.enumerated() {
      substitution[param.name] = args[i]
    }
    expandingGenericAliases.insert(template.name)
    defer { expandingGenericAliases.remove(template.name) }
    return try resolveTypeNodeWithSubstitution(template.targetType, substitution: substitution)
  }

  /// Shallow structural substitution of type-parameter names in a TypeNode,
  /// for rewriting a generic alias's target into its instantiation spelling.
  /// Only the identifier/generic shapes participate; anything else is returned
  /// unchanged and the caller falls back.
  func substituteTypeNodeParams(_ node: TypeNode, _ map: [String: TypeNode]) -> TypeNode {
    switch node {
    case .identifier(let name, let span):
      return map[name] ?? .identifier(name, span: span)
    case .generic(let base, let args, let span):
      return .generic(base: base, args: args.map { substituteTypeNodeParams($0, map) }, span: span)
    default:
      return node
    }
  }

  // MARK: - Generic Constraint Enforcement
  
  // Cache for validated generic constraint checks: "Template<Arg1,Arg2>" -> passed
  // (Stored in TypeChecker class, accessed from extension)
  
  func enforceGenericConstraints(typeParameters: [TypeParameterDecl], args: [Type]) throws {
    guard typeParameters.count == args.count else { return }
    
    // Cache check: include full constraint signatures to avoid collisions between
    // templates that share type parameter names but have different trait bounds.
    let paramKey = typeParameters.map { param in
      let constraintsKey = param.constraints.map { boundIdentity($0) }.joined(separator: "&")
      return "\(param.name):\(constraintsKey)"
    }.joined(separator: ",")
    let argsKey = args.map { $0.stableKey }.joined(separator: ",")
    let cacheKey = "\(paramKey)<\(argsKey)>"
    if genericConstraintCache.contains(cacheKey) { return }
    
    // Build a substitution map from type parameter names to actual types
    var substitution: [String: Type] = [:]
    for (i, param) in typeParameters.enumerated() {
      substitution[param.name] = args[i]
    }
    
    for (i, param) in typeParameters.enumerated() {
      for constraint in param.constraints {
        switch constraint {
        case .mutable:
          // `mutable` is a shape requirement, not a trait. A generic-parameter
          // argument satisfies it only if ITS OWN declaration says `T mutable`.
          let ctx = "checking constraint \(param.name): mutable"
          try enforceMutableConstraint(args[i], context: ctx)

        case .foreign:
          // `foreign` is a shape requirement too. Same rule for a
          // generic-parameter argument: it must itself be declared `T foreign`.
          let ctx = "checking constraint \(param.name): foreign"
          try enforceForeignConstraint(args[i], context: ctx)

        case .sendable:
          // `sendable` is a shape requirement too (concurrency-design.md): the
          // argument must be sendable. Same rule for a generic-parameter
          // argument: it must itself be `T sendable` (or bounded by a
          // `trait sendable` trait).
          let ctx = "checking constraint \(param.name): sendable"
          try enforceSendableConstraint(args[i], context: ctx)

        case .trait(_, let traitName, let traitArgs):
          // A real trait bound (e.g. `T Equatable`, `R [T]Iterator`).
          // Identity is the trait's declaration; `traitName` is display-only.

          // Substitute type parameters in the trait arguments. An argument
          // naming a parameter this substitution cannot see -- an ENCLOSING
          // template's parameter, like `chain`'s `R2: Iterator[T]` where `T`
          // belongs to the receiver's given block -- is uncheckable at the
          // call site: read it as "might hold" (mono re-checks at
          // instantiation), the same verdict the koralc mirror gives it, and
          // skip the check. Do not resolve it as a type name -- that reports
          // `Undefined type` for a parameter the call has simply not bound.
          let resolvedTraitArgs: [Type]
          do {
            resolvedTraitArgs = try traitArgs.map { arg -> Type in
              try resolveTypeNodeWithSubstitution(arg, substitution: substitution)
            }
          } catch {
            continue
          }

          // If the argument is a generic parameter, the requirement is that its
          // own declaration carries a bound for the SAME trait -- decided by
          // declaration identity, not by comparing spellings. A name the
          // current scope cannot see at all (an un-inferred slot -- the dict
          // literal echo's residue) is un-checkable here: read it as "might
          // hold" and let mono re-check at instantiation, the same verdict the
          // koralc mirror gives it. Blaming the bare parameter reports
          // "Type K does not implement Hash", a false positive.
          if case .genericParameter(let argName) = args[i] {
            let requiredDefId = resolveBound(constraint).defId ?? .invalid
            let hasRequiredBound =
              (genericTraitBounds[argName] ?? []).contains { boundRequires($0, requiredDefId) }
            if !hasRequiredBound {
              if !genericTraitBounds.keys.contains(argName) {
                continue
              }
              let ctx = "checking constraint \(param.name): \(constraint)"
              throw SemanticError(.generic(
                "Type \(argName) does not explicitly implement trait \(traitName) (\(ctx))"
              ), span: currentSpan)
            }
            continue
          }

          // For concrete types, check trait conformance with the resolved type
          // arguments -- against the bound's DECLARATION identity, never a
          // spelling re-resolved here. A caller does not need the trait (or its
          // original name) in scope: requiring the spelling was what forced
          // every bounded call to import a trait it never names.
          let ctx = "checking constraint \(param.name): \(constraint)"
          let requiredDefId = resolveBound(constraint).defId ?? .invalid
          if traitArgs.isEmpty {
            try enforceTraitConformance(args[i], traitName: traitName, traitDefId: requiredDefId, context: ctx)
          } else {
            try enforceGenericTraitConformance(args[i], traitName: traitName, traitTypeArgs: resolvedTraitArgs, traitDefId: requiredDefId, context: ctx)
          }
        }
      }
    }
    
    // Cache successful constraint check
    genericConstraintCache.insert(cacheKey)
  }
  
  // MARK: - Trait Conformance
  
  /// Extracts the inner type from a type modifier (.reference, .pointer, .weakReference).
  private func typeModifierInnerType(_ type: Type) -> Type? {
    type.indirectionCompatibilityInfo?.inner
  }

  /// Returns the base name string for a type modifier type.
  private func typeModifierBaseName(_ type: Type) -> String {
    guard let info = type.indirectionCompatibilityInfo else {
      return ""
    }
    switch (info.family, info.mutable) {
    case (.managedReference, false): return "Ref"
    case (.managedReference, true): return "MutRef"
    case (.rawPointer, false): return "Ptr"
    case (.rawPointer, true): return "MutPtr"
    case (.weakReference, false): return "WeakRef"
    case (.weakReference, true): return "MutWeakRef"
    }
  }

  /// Looks up the blanket given constraints for a type modifier + trait combination.
  /// Returns the list of constraints the inner type must satisfy, or nil if no blanket given exists.
  ///
  /// Keyed by the trait's DECLARATION identity: `traitName` is display-only, and
  /// two same-named traits from different modules would otherwise share one
  /// slot (rustc: `Res::Def(DefKind::Trait, DefId)`). The returned bounds keep
  /// their kind (Bound.swift): `mutable` / `foreign` are shapes on the inner
  /// type and must not be looked up as trait names.
  private func findBlanketGivenConstraints(baseName: String, traitDefId: DefId) -> [Bound]? {
    let cacheKey = "\(baseName):\(traitDefId.id)"
    return blanketGivenConstraints[cacheKey]
  }

  private func validateCanonicalTraitRef(_ traitRef: CanonicalTraitRef) throws -> TraitDeclInfo {
    // This is the boundary where a spelling becomes a declaration
    // (rustc_resolve: `Res::Def(DefKind::Trait, DefId)`), so resolving the name
    // here is correct -- but ONLY for a ref that carries no declaration yet.
    // When the ref already carries its DefId, the spelling is display only: it
    // may be an alias known only in the importing module, and validating it as
    // a name here (the old first step) rejected every aliased use. Either way
    // the diagnostic prints the spelling.
    let traitInfo: TraitDeclInfo?
    if traitRef.traitDefId.isValid {
      traitInfo = traitDeclsByDefId[traitRef.traitDefId]
    } else {
      try validateTraitName(traitRef.traitName)
      traitInfo = visibleTraitInfo(traitRef.traitName)
    }
    guard let traitInfo else {
      throw SemanticError(.generic("Undefined trait: \(traitRef.traitName)"), span: currentSpan)
    }

    guard traitInfo.typeParameters.count == traitRef.traitTypeArgs.count else {
      throw SemanticError(.generic(
        "Trait \(traitRef.traitName) expects \(traitInfo.typeParameters.count) type arguments, got \(traitRef.traitTypeArgs.count)"
      ), span: currentSpan)
    }

    return traitInfo
  }

  /// Whether the type parameter `name` was itself declared `T mutable`.
  /// A bare `T` gets no free pass -- otherwise `f[T Any]` could satisfy a
  /// `g[T mutable]` requirement by forwarding its own unconstrained `T`.
  private func genericParamHasShapeBound(_ name: String, _ match: (Bound) -> Bool) -> Bool {
    return (genericTraitBounds[name] ?? []).contains(where: match)
  }

  /// Checks that a type satisfies the 'mutable' constraint — i.e., it is declared as 'type mutable'.
  private func enforceMutableConstraint(_ type: Type, context: String? = nil) throws {
    let satisfied: Bool
    switch type {
    case .error:
      // A value that already failed agrees with nothing.
      return
    case .structure(let defId):
      satisfied = context_isTypeMutable(defId)
    case .genericStruct(let templateDefId, _):
      // The type carries the template's DECLARATION; the spelling is not read.
      satisfied = templateDefId.isValid ? context_isTypeMutable(templateDefId) : false
    case .genericParameter(let name):
      satisfied = genericParamHasShapeBound(name) { if case .mutable = $0 { return true }; return false }
    default:
      satisfied = false
    }
    if !satisfied {
      let ctx = context.map { " (\($0))" } ?? ""
      throw SemanticError(.generic(
        "Type '\(type)' does not satisfy the 'mutable' constraint\(ctx). Only types declared with 'type mutable' can be used as weak references."
      ), span: currentSpan)
    }
  }

  /// Checks that a Weak[T] referent satisfies the mutable
  /// constraint - i.e., T is declared 'type mutable'. The message names the
  /// public Weak[T] construct, not the intrinsic that implements it.
  private func enforceWeakReferenceReferent(_ inner: Type, span: SourceSpan) throws {
    let satisfied: Bool
    switch inner {
    case .error:
      return
    case .structure(let defId):
      satisfied = context_isTypeMutable(defId)
    case .genericStruct(let templateDefId, _):
      satisfied = templateDefId.isValid ? context_isTypeMutable(templateDefId) : false
    case .genericParameter(let name):
      satisfied = genericParamHasShapeBound(name) { if case .mutable = $0 { return true }; return false }
    default:
      satisfied = false
    }
    if !satisfied {
      throw SemanticError(.generic(
        "'Weak[\(inner)]' requires a 'type mutable' referent, but '\(inner)' is not declared as 'type mutable'"
      ), span: span)
    }
  }

  /// A generic given's weak self type must see the same referent gate before
  /// locality or conformance checks.
  func enforceGivenSelfTypeWeakReferent(_ typeNode: TypeNode, typeParams: [TypeParameterDecl]) throws {
    let referentNode: TypeNode
    let span: SourceSpan
    switch typeNode {
    case .weakReference(let inner, _, let nodeSpan):
      referentNode = inner
      span = nodeSpan
    case .generic(let base, let args, let nodeSpan):
      guard let template = currentScope.lookupGenericStructTemplate(base),
            context.isStdNominal(template.defId, context.stdWeakTemplateDefId),
            let inner = args.first else {
        return
      }
      referentNode = inner
      span = nodeSpan
    default:
      return
    }
    guard case .identifier(let name, _) = referentNode,
          typeParams.contains(where: { $0.name == name }) else {
      return
    }
    let outerBounds = genericTraitBounds
    defer { genericTraitBounds = outerBounds }
    try recordGenericTraitBounds(typeParams)
    try enforceWeakReferenceReferent(.genericParameter(name: name), span: span)
  }

  /// Whether `type`'s representation is fixed outside Koral's layout freedom and
  /// may therefore cross the FFI boundary. A CLOSED set, decided by the compiler
  /// and not claimable by any user declaration: the built-in scalars, raw
  /// pointers, and `foreign type` declarations. std's `Rune` is not in it
  /// either: like `String` it is a std nominal whose representation is the
  /// compiler's business, so it never crosses.
  func satisfiesForeignConstraint(_ type: Type) -> Bool {
    switch type {
    case .bool, .int, .int8, .int16, .int32, .int64,
         .uint, .uint8, .uint16, .uint32, .uint64,
         .wrappingInt, .wrappingInt8, .wrappingInt16, .wrappingInt32, .wrappingInt64,
         .wrappingUInt, .wrappingUInt8, .wrappingUInt16, .wrappingUInt32, .wrappingUInt64,
         .float32, .float64:
      return true
    case .pointer(let inner), .mutablePointer(let inner):
      // A raw pointer is only FFI-shaped as far as what it POINTS AT is:
      // `*String` carries a managed pointee across the boundary just as much
      // as `String` does. `*Void` is C's `void*` and crosses.
      return inner == .void || satisfiesForeignConstraint(inner)
    case .structure(let defId):
      return context.isForeignStruct(defId)
    case .opaque:
      // An opaque `type foreign X {}` handle: the classic incomplete-struct
      // pointer pattern. Its representation is C's, so it crosses.
      return true
    case .genericParameter(let name):
      return genericParamHasShapeBound(name) { if case .foreign = $0 { return true }; return false }
    case .fixedArray(_, let element):
      // A fixed array is C layout as long as what it holds is.
      return satisfiesForeignConstraint(element)
    case .foreignFunction(let params, let returns):
      // A bare C function pointer crosses when its signature is FFI-shaped
      // (its return may be Void/Never).
      for param in params {
        if !satisfiesForeignConstraint(param.type) { return false }
      }
      return returns == .void || returns == .never || satisfiesForeignConstraint(returns)
    default:
      return false
    }
  }

  /// Checks that a type satisfies the 'foreign' constraint.
  func enforceForeignConstraint(_ type: Type, context ctx: String? = nil, span: SourceSpan? = nil) throws {
    if case .error = type {
      return
    }
    if satisfiesForeignConstraint(type) {
      return
    }
    let ctxText = ctx.map { " (\($0))" } ?? ""
    throw SemanticError(.generic(
      "Type '\(type)' does not satisfy the 'foreign' constraint\(ctxText). Only built-in scalars, raw pointers and 'foreign type' declarations cross the FFI boundary."
    ), span: span ?? currentSpan)
  }

  private func context_isTypeMutable(_ defId: DefId) -> Bool {
    return context.isTypeMutable(defId) || context.isGenericStructTemplateMutable(defId)
  }

  /// Whether the type parameter `name` is KNOWN sendable from its bounds: a
  /// `T sendable` bound, or a bound to a `trait sendable` trait (every impl of
  /// one is sendable). A bare `T` gets no free pass -- the mirror of
  /// `genericParamHasShapeBound`: otherwise `f[T Any]` could satisfy a
  /// `g[T sendable]` requirement by forwarding its own unconstrained `T`.
  private func genericParamIsSendableBounded(_ name: String) -> Bool {
    if genericParamHasShapeBound(name, { if case .sendable = $0 { return true }; return false }) {
      return true
    }
    for bound in genericTraitBounds[name] ?? [] {
      if let boundDefId = bound.defId, context.isSendableTrait(boundDefId) {
        return true
      }
    }
    return false
  }

  /// `sendable` bound satisfaction (concurrency-design.md §派生规则): the
  /// `isSendableType` derivation, except that a bare generic parameter is
  /// sendable only when its bounds say so (see
  /// `genericParamIsSendableBounded`). Generic shapes recurse the conditional
  /// rule strictly -- `Box[T]` is only known sendable when every argument is --
  /// as do arrays and weak references: their inner recursion in `isSendableType`
  /// free-passes bare parameters, which would smuggle a `T: Any` capture past a
  /// `sendable` boundary.
  func satisfiesSendableConstraint(_ type: Type) -> Bool {
    switch type {
    case .genericParameter(let name):
      return genericParamIsSendableBounded(name)
    case .genericStruct(let templateDefId, let args), .genericEnum(let templateDefId, let args):
      if context.typeSendability(templateDefId) == .unmarked {
        return false
      }
      return args.allSatisfy { satisfiesSendableConstraint($0) }
    case .fixedArray(_, let inner):
      return satisfiesSendableConstraint(inner)
    case .weakReference(let inner), .mutableWeakReference(let inner):
      return satisfiesSendableConstraint(inner)
    default:
      return context.isSendableType(type)
    }
  }

  /// Checks that a type satisfies the 'sendable' constraint (concurrency-design.md).
  func enforceSendableConstraint(_ type: Type, context ctx: String? = nil, span: SourceSpan? = nil) throws {
    if case .error = type {
      return
    }
    if satisfiesSendableConstraint(type) {
      return
    }
    let ctxText = ctx.map { " (\($0))" } ?? ""
    throw SemanticError(.generic(
      "Type '\(type)' does not satisfy the 'sendable' constraint\(ctxText). Only types declared 'sendable' or 'unsafe sendable' can cross thread boundaries."
    ), span: span ?? currentSpan)
  }

  private func enforceTraitConformance(
    _ selfType: Type,
    traitRef: CanonicalTraitRef,
    context: String? = nil
  ) throws {
    // A value that already failed agrees with nothing -- including a trait
    // bound. Asking whether it has one is asking about the consequence of the
    // failure, not about a second mistake.
    if selfType == .error {
      return
    }
    if case .genericParameter(let paramName) = selfType {
      let satisfiesBound = traitRef.traitTypeArgs.isEmpty
        ? hasTraitBound(paramName, traitRef.traitName)
        : hasTraitBound(paramName, traitName: traitRef.traitName, traitTypeArgs: traitRef.traitTypeArgs)
      if satisfiesBound {
        return
      }
    }

    if case .traitObject(let tplDefId, let toTraitArgs, _) = selfType {
      let actualTrait = canonicalTraitRef(traitName: Type.spelling(tplDefId), traitTypeArgs: toTraitArgs)
      if actualTrait == traitRef {
        return
      }
      throw SemanticError(.generic(
        "Trait object type '\(selfType)' does not satisfy '\(traitRef)' constraint"
      ), span: currentSpan)
    }

    let cacheKey = traitConformanceCacheKey(selfType: selfType, traitRef: traitRef)
    if let passed = traitConformanceCache[cacheKey], passed {
      return
    }

    _ = try validateCanonicalTraitRef(traitRef)

    if let innerType = typeModifierInnerType(selfType) {
      if case .genericParameter = innerType {
        traitConformanceCache[cacheKey] = true
        return
      }
      let modifierBaseName = typeModifierBaseName(selfType)
      let modifierName = modifierBaseName.lowercased()
      if let constraints = findBlanketGivenConstraints(baseName: modifierBaseName, traitDefId: traitRef.traitDefId) {
        for constraint in constraints {
          do {
            // A bound is a KIND (Bound.swift): `mutable` and `foreign` are
            // shapes on the inner type, not traits called "mutable"/"foreign"
            // that it could implement.
            switch constraint {
            case .mutable:
              try enforceMutableConstraint(innerType)
            case .foreign:
              try enforceForeignConstraint(innerType)
            case .sendable:
              try enforceSendableConstraint(innerType)
            case .trait:
              try enforceTraitConformance(innerType, traitName: constraint.baseName)
            }
          } catch {
            traitConformanceCache[cacheKey] = false
            throw SemanticError(.generic(
              "Type '\(selfType)' does not satisfy trait '\(traitRef)' because inner type '\(innerType)' does not implement '\(constraint.baseName)'"
            ), span: currentSpan)
          }
        }
        traitConformanceCache[cacheKey] = true
        return
      } else {
        traitConformanceCache[cacheKey] = false
        throw SemanticError(.generic(
          "Type '\(selfType)' does not satisfy trait '\(traitRef)'. No blanket given exists for '\(modifierName)' and '\(traitRef.traitName)'"
        ), span: currentSpan)
      }
    }

    if let failure = nominalConformanceFailure(selfType: selfType, traitRef: traitRef) {
      traitConformanceCache[cacheKey] = false
      switch failure {
      case .missingConstraint(let boundType, let constraint, let paramName):
        // 消息按消费器分形，镜像 koralc：无 trait 参数走
        // trait_requirement_missing_constraint_message（引号形），带参数走
        // trait_missing_constraint_message（constraint 形）——两条路径对同一
        // 失败的措辞相同，收集器的去重让它们合并成一条
        // （concurrency-design.md §trait sendability）。
        if traitRef.traitTypeArgs.isEmpty {
          try handleError(SemanticError(.generic(
            "Type '\(selfType)' does not satisfy trait '\(traitRef)' because inner type '\(boundType)' does not implement '\(constraint.baseName)'"
          ), span: currentSpan))
        } else {
          try handleError(SemanticError(.generic(
            "Type \(boundType) does not explicitly implement trait \(constraint.baseName) (checking constraint \(paramName): \(constraint.baseName))"
          ), span: currentSpan))
        }
      case .missingConformance:
        var msg = "Type \(selfType) does not explicitly implement trait \(traitRef)"
        if let context {
          msg += " (\(context))"
        }
        // A missing conformance is one problem among several a program may have.
        // Recording it keeps checking the rest -- a `for` loop whose iterator and
        // iterable are both unqualified has two of them.
        try handleError(SemanticError(.generic(msg), span: currentSpan))
      }
    }

    traitConformanceCache[cacheKey] = true
  }

  func enforceTraitConformance(
    _ selfType: Type,
    traitName: String,
    traitDefId: DefId = .invalid,
    context: String? = nil
  ) throws {
    try enforceTraitConformance(
      selfType,
      traitRef: canonicalTraitRef(traitName: traitName, traitDefId: traitDefId),
      context: context
    )
  }

  /// Checks if a type conforms to a generic trait with specific type arguments.
  /// For example, checking if ListIterator conforms to [Int]Iterator.
  /// - Parameters:
  ///   - selfType: The type to check
  ///   - traitName: The trait name (e.g., "Iterator")
  ///   - traitTypeArgs: The type arguments for the trait (e.g., [Int] for [Int]Iterator)
  ///   - context: Optional context string for error messages
  func enforceGenericTraitConformance(
    _ selfType: Type,
    traitName: String,
    traitTypeArgs: [Type],
    traitDefId: DefId = .invalid,
    context: String? = nil
  ) throws {
    try enforceTraitConformance(
      selfType,
      traitRef: canonicalTraitRef(traitName: traitName, traitDefId: traitDefId, traitTypeArgs: traitTypeArgs),
      context: context
    )
  }

  /// Computes the expected function type for a generic trait method with type substitution.
  func expectedFunctionTypeForGenericTraitMethod(
    _ method: TraitMethodSignature,
    selfType: Type,
    substitution: [String: Type]
  ) throws -> Type {
    return try withNewScope {
      // Bind Self type
      try currentScope.defineType("Self", type: selfType)

      // Bind trait type parameters
      for (name, type) in substitution {
        try currentScope.defineType(name, type: type)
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
          receiverMutable: isMutableNominalReceiverType(selfType)
        )
        let passKind = passKindForResolvedParameter(
          paramName: param.name,
          type: t,
          receiverMutable: isMutableNominalReceiverType(selfType))
        return Parameter(type: t, kind: passKind)
      }
      let ret = try resolveTypeNode(method.returnType)
      return Type.function(parameters: params, returns: ret, isSendable: false)
    }
  }

  /// Formats a generic trait method signature with type substitution for error messages.
  func formatGenericTraitMethodSignature(
    _ method: TraitMethodSignature,
    selfType: Type,
    substitution: [String: Type]
  ) throws -> String {
    return try withNewScope {
      try currentScope.defineType("Self", type: selfType)
      
      for (name, type) in substitution {
        try currentScope.defineType(name, type: type)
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
  
  // MARK: - Type Checking Utilities
  
  func isIntegerType(_ type: Type) -> Bool {
    return type.isIntegerType
  }

  func isFloatType(_ type: Type) -> Bool {
    switch type {
    case .float32, .float64:
      return true
    default:
      return false
    }
  }

  // MARK: - Integer literal range checking

  /// The largest magnitude a literal of this type may carry, split by sign.
  /// `negative` is the largest `-m` allowed (so `Int8` is 128: `-128` fits);
  /// `positive` is the largest `+m`. Zero for `negative` means the type is
  /// unsigned and no negative literal fits.
  private func integerTypeMagnitudeBounds(_ type: Type) -> (negative: UInt64, positive: UInt64)? {
    switch type {
    case .int, .int64, .wrappingInt, .wrappingInt64: return (9223372036854775808, 9223372036854775807)
    case .int8, .wrappingInt8: return (128, 127)
    case .int16, .wrappingInt16: return (32768, 32767)
    case .int32, .wrappingInt32: return (2147483648, 2147483647)
    case .uint, .uint64, .wrappingUInt, .wrappingUInt64: return (0, 18446744073709551615)
    case .uint8, .wrappingUInt8: return (0, 255)
    case .uint16, .wrappingUInt16: return (0, 65535)
    case .uint32, .wrappingUInt32: return (0, 4294967295)
    default: return nil
    }
  }

  /// Parses an integer literal's source text into sign + magnitude.
  /// Accepts a leading `-`, optional `0x` / `0b` / `0o` base prefixes and `_`
  /// digit separators. `overflow` means the magnitude does not fit in UInt64.
  private func parseIntegerLiteralText(_ text: String) -> (negative: Bool, magnitude: UInt64, overflow: Bool) {
    var s = text.replacingOccurrences(of: "_", with: "")
    var negative = false
    if s.hasPrefix("-") {
      negative = true
      s = String(s.dropFirst())
    } else if s.hasPrefix("+") {
      s = String(s.dropFirst())
    }
    var radix = 10
    var digits = s
    if s.hasPrefix("0x") || s.hasPrefix("0X") {
      radix = 16
      digits = String(s.dropFirst(2))
    } else if s.hasPrefix("0b") || s.hasPrefix("0B") {
      radix = 2
      digits = String(s.dropFirst(2))
    } else if s.hasPrefix("0o") || s.hasPrefix("0O") {
      radix = 8
      digits = String(s.dropFirst(2))
    }
    if digits.isEmpty {
      return (negative, 0, true)
    }
    var magnitude: UInt64 = 0
    let radixU = UInt64(radix)
    for ch in digits {
      let digit: UInt64
      switch ch {
      case "0"..."9": digit = UInt64(ch.wholeNumberValue ?? 0)
      case "a"..."f": digit = UInt64(ch.wholeNumberValue ?? 0)
      case "A"..."F": digit = UInt64(ch.wholeNumberValue ?? 0)
      default: return (negative, 0, true)
      }
      if digit >= radixU { return (negative, 0, true) }
      if magnitude > (UInt64.max - digit) / radixU {
        return (negative, 0, true)
      }
      magnitude = magnitude * radixU + digit
    }
    return (negative, magnitude, false)
  }

  /// Enforces that an integer literal's value fits the target integer type.
  /// Called whenever a numeric literal is cast or coerced to a concrete integer
  /// type: `Int8(999)` and `let b Int8 = 999` are both errors.
  func checkIntegerLiteralRange(value: String, targetType: Type, span: SourceSpan) throws {
    guard let bounds = integerTypeMagnitudeBounds(targetType) else { return }
    let parsed = parseIntegerLiteralText(value)
    let fits: Bool
    if parsed.overflow {
      fits = false
    } else if parsed.negative {
      fits = parsed.magnitude <= bounds.negative
    } else {
      fits = parsed.magnitude <= bounds.positive
    }
    if !fits {
      // Show the value as written (decimal-normalized so the two compilers
      // agree even when one keeps the `0x` spelling).
      let display: String
      if parsed.overflow {
        display = value.replacingOccurrences(of: "_", with: "")
      } else {
        display = (parsed.negative ? "-" : "") + String(parsed.magnitude)
      }
      throw SemanticError(.generic(
        "Integer literal \(display) is out of range for \(targetType.plainWidthCounterpart.description)"
      ), span: span)
    }
  }

  /// Std's `String`, by declaration identity -- a user type also named `String`
  /// is a different type and must not be treated as one.
  func isStringType(_ type: Type) -> Bool {
    return context.isStdNominalType(type, context.stdStringDefId)
  }
  
  func singleByteASCII(from value: String) -> UInt8? {
    let bytes = Array(value.utf8)
    guard bytes.count == 1 else { return nil }
    guard bytes[0] <= 0x7F else { return nil }
    return bytes[0]
  }
  
  /// Extract a single Unicode code point from a string literal.
  /// Returns nil if the string contains zero or more than one code point.
  func singleRuneCodePoint(from value: String) -> UInt32? {
    var iterator = value.unicodeScalars.makeIterator()
    guard let scalar = iterator.next() else { return nil }
    guard iterator.next() == nil else { return nil }  // Ensure only one code point
    return scalar.value
  }
  
  /// Check if a type is std's `Rune`, by declaration identity.
  func isRuneType(_ type: Type) -> Bool {
    return context.isStdNominalType(type, context.stdRuneDefId)
  }

  // Coerce numeric literals to the expected numeric type for annotations/parameters.
  func coerceLiteral(_ expr: TypedExpressionNode, to expected: Type, span: SourceSpan? = nil)
    throws -> TypedExpressionNode
  {
    let blame = span ?? currentSpan
    // Something that already failed to check has no type to coerce.
    if expr.type == .error {
      return expr
    }
    // A `Never` value -- a body whose paths all `return` -- fits any expected
    // type: each returned value was already coerced where it was written.
    // Erasing `Never` itself to a trait object would blame the wrapper for a
    // conversion the return statements already made.
    if expr.type == .never {
      return expr
    }
    if case .pointer = expected,
       case .intrinsicCall(.nullPtr) = expr {
      return .intrinsicCall(.nullPtr(resultType: expected))
    }

    if case .mutablePointer = expected,
       case .intrinsicCall(.nullPtr) = expr {
      return .intrinsicCall(.nullPtr(resultType: expected))
    }

    if isIntegerType(expected) {
      if case .integerLiteral(let value, _) = expr {
        try checkIntegerLiteralRange(value: value, targetType: expected, span: blame)
        return .integerLiteral(value: value, type: expected)
      }

      // Allow 'a' (rune literal, single-byte ASCII) to coerce to UInt8.
      // A rune literal that is not a single ASCII character says so at the
      // literal -- the same complaint the binding path makes -- and is
      // coerced to the byte anyway, so the one problem is reported once.
      if expected == .uint8, case .typeConstruction(_, _, let args, let srcType) = expr,
         isRuneType(srcType),
         case .integerLiteral(let cpStr, _) = args.first,
         let cp = UInt32(cpStr) {
        if cp <= 127 {
          return .integerLiteral(value: String(cp), type: .uint8)
        }
        try handleError(SemanticError(
          .generic("Rune literal must be a single ASCII character when used as UInt8"),
          span: blame))
        return .integerLiteral(value: "0", type: .uint8)
      }

    }
    if isFloatType(expected) {
      if case .floatLiteral(let value, _) = expr {
        return .floatLiteral(value: value, type: expected)
      }
    }
    
    // Allow rune literal to coerce to Rune type (already the default, but handle re-coercion).
    // Also allow rune literal to coerce to a different Rune struct if needed.
    if isRuneType(expected), case .typeConstruction(_, _, _, let srcType) = expr, isRuneType(srcType) {
      return expr
    }

    switch (expected, expr.type) {
    case (.reference(let expectedInner), .mutableReference(let actualInner))
      where expectedInner == actualInner:
      return .castExpression(expression: expr, type: expected, span: expr.span)
    case (.pointer(let expectedElement), .mutablePointer(let actualElement))
      where expectedElement == actualElement:
      return .castExpression(expression: expr, type: expected, span: expr.span)
    case (.genericStruct(let expectedDef, let expectedArgs), .genericStruct(let actualDef, let actualArgs))
      where isSliceWindowTemplate(expectedDef, isMutable: false)
        && isSliceWindowTemplate(actualDef, isMutable: true)
        && expectedArgs.count == 1 && actualArgs.count == 1
        && expectedArgs[0] == actualArgs[0]:
      // `[]mutable T` → `[]T` (slice-design): one-way capability narrowing,
      // the `*mutable`-to-`*` shape; same representation, just re-typed.
      return .castExpression(expression: expr, type: expected, span: expr.span)
    default:
      break
    }
    
    // Try trait object conversion if types still don't match
    if expr.type != expected {
      return try tryTraitObjectConversion(expr, to: expected, blame: blame)
    }
    
    return expr
  }

  /// Attempts to wrap an expression in a traitObjectConversion if the target type is a trait object reference
  /// and the source type is a compatible concrete type.
  /// Returns the original expression unchanged if no conversion is needed.
  func tryTraitObjectConversion(
    _ expr: TypedExpressionNode,
    to expected: Type,
    blame: SourceSpan? = nil
  ) throws -> TypedExpressionNode {
    // Extract trait object info from expected type. The DECLARATION travels
    // with it: the spelling is display only and may be an alias known only in
    // this module, so nothing downstream may re-resolve it by name.
    let traitName: String
    let traitDefId: DefId
    let traitTypeArgs: [Type]
    let expectsMutableReference: Bool
    switch expected {
    case .reference(let inner), .mutableReference(let inner):
      expectsMutableReference = {
        if case .mutableReference = expected {
          return true
        }
        return false
      }()
      if case .traitObject(let tplDefId, let args, _) = inner {
        traitName = Type.spelling(tplDefId)
        traitDefId = tplDefId
        traitTypeArgs = args
      } else {
        return expr
      }
    case .weakReference(let inner):
      expectsMutableReference = false
      if case .traitObject(let tplDefId, let args, _) = inner {
        traitName = Type.spelling(tplDefId)
        traitDefId = tplDefId
        traitTypeArgs = args
      } else {
        return expr
      }
    case .mutableWeakReference(let inner):
      expectsMutableReference = false
      if case .traitObject(let tplDefId, let args, _) = inner {
        traitName = Type.spelling(tplDefId)
        traitDefId = tplDefId
        traitTypeArgs = args
      } else {
        return expr
      }
    default:
      return expr
    }

    // Already a matching trait object — no conversion needed
    if expr.type == expected {
      return expr
    }

    // Conformance complaints blame the COERCED VALUE (`blame`, the caller's
    // `at` span), while cursor-fallback diagnostics below stay at the enclosing
    // construct -- the two anchors the other compiler keeps apart.
    func enforceConformance(_ concrete: Type) throws {
      let savedSpan = currentSpan
      if let blame { currentSpan = blame }
      defer { currentSpan = savedSpan }
      if traitTypeArgs.isEmpty {
        if case .genericParameter(let paramName) = concrete,
           hasTraitBound(paramName, traitName) {
          // Bound generic parameters can be erased directly to the trait object.
        } else {
          try enforceTraitConformance(concrete, traitName: traitName, traitDefId: traitDefId)
        }
      } else {
        try enforceGenericTraitConformance(concrete, traitName: traitName, traitTypeArgs: traitTypeArgs, traitDefId: traitDefId, context: nil)
      }
    }

    // Get the concrete type from the source.
    // If needed, materialize a temporary and take an implicit reference so value expressions
    // can be erased to trait objects without user-facing managed ref syntax.
    let concreteType: Type
    let sourceForConversion: TypedExpressionNode
    // 装箱处不做第二种 sendable 判定：`trait sendable` 的实现已在 `given`
    // 处被要求证明 sendable（约束位收口），「X: sendable trait ⟹ X
    // sendable」恒真（concurrency-design.md §trait sendability）。
    switch expr.type {
    case .reference(let inner):
      if expectsMutableReference {
        return expr
      }
      if case .traitObject = inner { return expr } // trait object → trait object: not supported
      concreteType = inner
      sourceForConversion = expr
    case .mutableReference(let inner):
      if case .traitObject = inner { return expr } // trait object → trait object: not supported
      concreteType = inner
      sourceForConversion = expr
    default:
      if expectsMutableReference {
        if expr.valueCategory == .lvalue, canTakeMutableReference(to: expr) {
          concreteType = expr.type
          sourceForConversion = .referenceExpression(
            expression: expr,
            type: .mutableReference(inner: expr.type)
          )
        } else {
          return expr
        }
      } else if expr.valueCategory == .lvalue {
        concreteType = expr.type
        sourceForConversion = .referenceExpression(
          expression: expr,
          type: .reference(inner: expr.type)
        )
      } else {
        let tempSymbol = nextSynthSymbol(prefix: "trait_obj_src", type: expr.type)
        let tempVar: TypedExpressionNode = .variable(identifier: tempSymbol)
        let tempRef: TypedExpressionNode = .referenceExpression(
          expression: tempVar,
          type: .reference(inner: expr.type)
        )

        try enforceConformance(expr.type)

        let conversion: TypedExpressionNode = .traitObjectConversion(
          inner: tempRef,
          traitName: traitName,
          traitDefId: traitDefId,
          traitTypeArgs: traitTypeArgs,
          concreteType: expr.type,
          type: expected
        )
        return .makeLetBlock(identifier: tempSymbol, value: expr, body: conversion, type: expected)
      }
    }

    try enforceConformance(concreteType)

    return .traitObjectConversion(
      inner: sourceForConversion,
      traitName: traitName,
      traitDefId: traitDefId,
      traitTypeArgs: traitTypeArgs,
      concreteType: concreteType,
      type: expected
    )
  }
}
