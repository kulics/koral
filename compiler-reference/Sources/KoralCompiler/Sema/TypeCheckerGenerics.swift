import Foundation

// MARK: - Generics and Type Parameter Inference Extension
// This extension contains methods for handling generic trait bounds and type inference.

extension TypeChecker {

  func recordGenericTraitBounds(_ typeParameters: [TypeParameterDecl]) throws {
    for param in typeParameters {
      var bounds: [Bound] = []
      for bound in param.constraints {
        // `mutable` / `foreign` / `sendable` are shape requirements, not
        // traits, so they have no trait declaration to validate. Real trait
        // bounds are resolved to their declaration identity here -- the one
        // boundary where a bound's spelling becomes a declaration -- and every
        // later comparison is on that identity.
        if case .mutable = bound {
          bounds.append(bound)
          continue
        }
        if case .foreign = bound {
          bounds.append(bound)
          continue
        }
        if case .sendable = bound {
          bounds.append(bound)
          continue
        }
        try validateTraitName(bound.baseName)
        bounds.append(resolveBound(bound))
      }
      genericTraitBounds[param.name] = bounds
    }
  }

  /// Constraint-driven inference (the bootstrap's
  /// `bind_type_params_from_constraints`): for a parameter whose constraint
  /// `X: Trait[A...]` names an already-bound `X`, the conformance record's
  /// declared trait arguments (`given[T] List[T]: Iterable[T, ListIterator[T]]`)
  /// determine the unbound `A...`. Runs to a fixpoint because chains resolve
  /// across iterations: `Iterable` yields `R`, then `R`'s own `Iterator` bound
  /// yields `T`. This is what makes a bare `.zip(xs)` inferable.
  func bindTypeParamsFromConstraints(
    typeParameters: [TypeParameterDecl],
    substitution: inout [String: Type]
  ) throws {
    var changed = true
    while changed {
      changed = false
      for param in typeParameters {
        guard let conforming = substitution[param.name],
              !context.containsGenericParameter(conforming) else { continue }
        for constraint in param.constraints {
          guard case .trait(_, _, let traitArgs) = constraint, !traitArgs.isEmpty else { continue }
          let requiredDefId = resolveBound(constraint).defId ?? .invalid
          let required: [Type?] = try withNewScope {
            for genericParam in typeParameters {
              currentScope.defineGenericParameter(
                genericParam.name, type: .genericParameter(name: genericParam.name))
            }
            return traitArgs.map { arg -> Type? in
              // A trait argument naming a parameter this scope cannot see --
              // an ENCLOSING template's parameter, like `chain`'s
              // `R2: Iterator[T]` where `T` belongs to the receiver's given
              // block -- is not a binding source here. Read it as a PARAM NAME
              // (the koralc scan does the same) instead of resolving it as a
              // type: that would report `Undefined type` for a parameter the
              // call has simply not bound.
              try? resolveTypeNode(arg)
            }
          }
          for conf in recordedConformances where conf.traitDefId == requiredDefId {
            var owner: [String: Type] = [:]
            _ = unifyTypes(conf.selfType, conforming, bindings: &owner)
            // A template may contribute its trait arguments only when its
            // TARGET is the conforming type: without this gate a fully
            // concrete template leaks its arguments into unrelated bindings --
            // a concrete `XView: Iterable[A, B]` conformance hijacking `zip`'s
            // inference for `List[Rune]`.
            let instantiatedSelf = SemaUtils.substituteType(conf.selfType, substitution: owner, context: context)
            guard instantiatedSelf == conforming else { continue }
            let instArgs = conf.traitTypeArgs.map {
              SemaUtils.substituteType($0, substitution: owner, context: context)
            }
            guard instArgs.count == required.count else { continue }
            for (expected, actual) in zip(required, instArgs) {
              guard let expected, !context.containsGenericParameter(actual) else { continue }
              let before = substitution
              _ = unifyTypes(expected, actual, bindings: &substitution)
              if before != substitution { changed = true }
            }
          }
        }
      }
    }
  }

  func unifyWithTraitInference(
    template: GenericFunctionTemplate,
    arguments: [TypedExpressionNode],
    inferred: inout [String: Type]
  ) throws {
    let typeParams = template.typeParameters.map { $0.name }
    
    // First, do basic unification from argument types
    for (typedArg, param) in zip(arguments, template.parameters) {
      if case .identifier(let name, _) = param.type,
         typeParams.contains(name),
         let existing = inferred[name],
         typedArg.type != existing {
        switch typedArg {
        case .integerLiteral:
          if isIntegerType(existing) { continue }
        case .floatLiteral:
          if isFloatType(existing) { continue }
        case .typeConstruction(_, _, _, let srcType):
          // Rune literal (typeConstruction with Rune type) can coerce to Rune or UInt8
          if isRuneType(srcType) && (isRuneType(existing) || existing == .uint8) { continue }
        default:
          break
        }
      }
      try unify(node: param.type, type: typedArg.type, inferred: &inferred, typeParams: typeParams)
    }
    
    // Constraint-driven inference from conformance records first (the shared
    // helper -- see bindTypeParamsFromConstraints). This is what makes a bare
    // `.zip(xs)` inferable; the method-signature pass below fills anything the
    // records do not cover.
    try bindTypeParamsFromConstraints(typeParameters: template.typeParameters, substitution: &inferred)

    // Now try to infer remaining type parameters from trait bounds
    // We need to iterate multiple times because some inferences depend on others
    var madeProgress = true
    var iterations = 0
    let maxIterations = template.typeParameters.count * 2
    
    while madeProgress && iterations < maxIterations {
      madeProgress = false
      iterations += 1
      
      for typeParam in template.typeParameters {
        for constraint in typeParam.constraints {
          switch constraint {
          case .trait(_, let traitName, let traitArgs):
            // A bound `[A...]Trait` on a parameter whose type is already known
            // gives us the trait arguments of that conformance, and therefore
            // `A...`.
            //
            // The arguments are read off the conformance itself, by unifying
            // the trait's required method signatures against the concrete
            // type's. Partial is fine: `[T, R]Iterable` yields `R` first, and
            // `R`'s own `[T]Iterator` bound then yields `T` on the next pass.
            guard !traitArgs.isEmpty,
                  let concreteSelfType = inferred[typeParam.name],
                  let concreteTraitArgs = try? inferTraitTypeArgumentsFromConformance(
                    selfType: concreteSelfType, traitName: traitName),
                  concreteTraitArgs.count == traitArgs.count else {
              continue
            }

            let unresolvedTraitArgs: [Type?] = try withNewScope {
              for genericParam in template.typeParameters {
                currentScope.defineGenericParameter(
                  genericParam.name, type: .genericParameter(name: genericParam.name))
              }
              return traitArgs.map { arg -> Type? in
                // Mirror of bindTypeParamsFromConstraints: a constraint
                // argument naming a parameter this scope cannot see -- an
                // ENCLOSING template's parameter, like `chain`'s
                // `R2: Iterator[T]` where `T` belongs to the receiver's given
                // block -- is not a binding source here. Read it as a PARAM
                // NAME instead of resolving it as a type: that would report
                // `Undefined type` for a parameter the call has not bound.
                try? resolveTypeNode(arg)
              }
            }

            for (expectedTraitArg, actualTraitArg) in zip(unresolvedTraitArgs, concreteTraitArgs) {
              guard let expectedTraitArg else { continue }
              let before = inferred
              _ = unifyTypes(expectedTraitArg, actualTraitArg, bindings: &inferred)
              if before != inferred {
                madeProgress = true
              }
            }
          case .mutable, .foreign, .sendable:
            continue
          }
        }
      }
    }
  }

  private func unify(
    node: TypeNode, type: Type, inferred: inout [String: Type], typeParams: [String]
  ) throws {
    // print("Unify node: \(node) with type: \(type) (canonical: \(type.canonical))")
    switch node {
    case .identifier(let name, _):
      if typeParams.contains(name) {
        if let existing = inferred[name] {
          if existing != type && existing != .error && type != .error {
            throw SemanticError.typeMismatch(expected: existing.description, got: type.description)
          }
        } else if case .genericParameter(let boundName) = type, boundName == name,
                  case .genericParameter = currentScope.lookupType(name) {
          // A binding of the parameter to the name's ENCLOSING generic of the
          // same spelling: the nested-generic case (`outer[T]` calling `f[T]`
          // with a `*mutable T` value). It is kept -- the monomorphizer
          // substitutes the outer parameter by name.
          inferred[name] = type
        } else if case .genericParameter(let boundName) = type, boundName == name {
          // A binding of the parameter to ITSELF learns nothing: it is what a
          // pointer literal joining `*mutable T` leaves behind, the pointee
          // being the parameter itself. Leave it unbound so the call reports
          // the ordinary missing-inference error.
        } else {
          inferred[name] = type
        }
      }
    case .inferredSelf:
      break
    case .reference(let inner, mutable: let mutable, span: _):
      if let actual = Type.reference(inner: .void).compatibleIndirectionInners(with: type)?.actualInner,
         (!mutable || type.indirectionCompatibilityInfo?.mutable == true),
         type.indirectionCompatibilityInfo?.family == .managedReference {
        try unify(node: inner, type: actual, inferred: &inferred, typeParams: typeParams)
      } else {
        try unify(node: inner, type: type, inferred: &inferred, typeParams: typeParams)
      }
    case .pointer(let inner, mutable: let mutable, span: _):
      if mutable, case .mutablePointer(let elementType) = type {
        try unify(node: inner, type: elementType, inferred: &inferred, typeParams: typeParams)
      } else if !mutable {
        switch type {
        case .pointer(let elementType), .mutablePointer(let elementType):
          try unify(node: inner, type: elementType, inferred: &inferred, typeParams: typeParams)
        default:
          break
        }
      }
    case .slice(let inner, mutable: let mutable, span: _):
      // `[]T`/`[]mutable T` (slice-design): the spelling resolves to its
      // declaration, identity is DefId. A read-only pattern also accepts a
      // MUTABLE window (the pointer/reference rule: `!mutable || actual`) --
      // `[]mutable T` is usable wherever `[]T` is expected, so the element
      // type binds through the weakening.
      if case .genericStruct(let tplDefId, let typeArgs) = type, typeArgs.count == 1 {
        // Slice-window identity is anchored to std's templates
        // (`isSliceWindowTemplate`); a read-only pattern also accepts a
        // MUTABLE window (the pointer/reference rule: `!mutable || actual`).
        let matches = mutable
          ? isSliceWindowTemplate(tplDefId, isMutable: true)
          : (isSliceWindowTemplate(tplDefId, isMutable: false)
             || isSliceWindowTemplate(tplDefId, isMutable: true))
        if matches {
          try unify(node: inner, type: typeArgs[0], inferred: &inferred, typeParams: typeParams)
        }
      }
    case .generic(let base, let args, _):
      // `base` is a SOURCE SPELLING: resolve it to its declaration once here,
      // then the two sides compare as identities.
      if case .genericStruct(let tplDefId, let typeArgs) = type {
        if currentScope.lookupGenericStructTemplate(base)?.defId == tplDefId, typeArgs.count == args.count {
          for (argNode, argType) in zip(args, typeArgs) {
            try unify(node: argNode, type: argType, inferred: &inferred, typeParams: typeParams)
          }
        }
      } else if case .genericEnum(let tplDefId, let typeArgs) = type {
        if currentScope.lookupGenericEnumTemplate(base)?.defId == tplDefId, typeArgs.count == args.count {
          for (argNode, argType) in zip(args, typeArgs) {
            try unify(node: argNode, type: argType, inferred: &inferred, typeParams: typeParams)
          }
        }
      }
    case .functionType(let paramTypes, let returnType, _):
      // Match against function type
      if case .function(let params, let returns, _) = type {
        if params.count == paramTypes.count {
          for (paramNode, param) in zip(paramTypes, params) {
            try unify(node: paramNode, type: param.type, inferred: &inferred, typeParams: typeParams)
          }
          try unify(node: returnType, type: returns, inferred: &inferred, typeParams: typeParams)
        }
      }
    case .fixedArray(let size, let elementNode, _):
      if case .fixedArray(let actualSize, let actualElement) = type, actualSize == size {
        try unify(node: elementNode, type: actualElement, inferred: &inferred, typeParams: typeParams)
      }
    case .weakReference(let inner, let mutable, _):
      if mutable, case .mutableWeakReference(let innerType) = type {
        try unify(node: inner, type: innerType, inferred: &inferred, typeParams: typeParams)
      } else if !mutable {
        switch type {
        case .weakReference(let innerType), .mutableWeakReference(let innerType):
          try unify(node: inner, type: innerType, inferred: &inferred, typeParams: typeParams)
        default:
          break
        }
      }
    case .fixedArray(let size, let elementNode, _):
      if case .fixedArray(let actualSize, let actualElement) = type, actualSize == size {
        try unify(node: elementNode, type: actualElement, inferred: &inferred, typeParams: typeParams)
      }
    case .foreignFunction(let paramNodes, let returnNode, _):
      if case .foreignFunction(let actualParams, let actualReturns) = type,
        paramNodes.count == actualParams.count {
        for (paramNode, param) in zip(paramNodes, actualParams) {
          try unify(node: paramNode, type: param.type, inferred: &inferred, typeParams: typeParams)
        }
        try unify(node: returnNode, type: actualReturns, inferred: &inferred, typeParams: typeParams)
      }
    case .sendableQualified(let inner):
      // The `sendable` slot never participates in identity/inference: match
      // the qualified shape (koralc's flag-erased comparison semantics).
      try unify(node: inner, type: type, inferred: &inferred, typeParams: typeParams)
    }
  }

  /// Infer type arguments for a generic struct constructor call
  /// e.g., Stream(iter) -> [T, R]Stream(iter) where T and R are inferred from iter's type
  func inferGenericStructConstruction(
    template: GenericStructTemplate,
    name: String,
    callArgs: [CallArg],
    span: SourceSpan = .unknown
  ) throws -> TypedExpressionNode {
    try ensureStructConstructionAccess(
      typeName: name,
      defId: template.defId,
      members: template.parameters.map { param in
        (name: param.name, type: .void, mutable: param.mutable, access: param.access, named: param.named, defaultValue: param.defaultValue)
      },
      span: span
    )

    let plan = try planConstructorArguments(
      callArgs,
      fieldNames: template.parameters.map { $0.name },
      fieldIsNamed: template.parameters.map { $0.named },
      fieldDefaults: template.parameters.map { $0.defaultValue },
      constructorDescription: name,
      parentName: name
    )
    
    var typedArguments: [TypedExpressionNode] = []
    for callArg in plan.orderedCallArgs {
      guard let expression = callArg?.expression else {
        continue
      }
      let typedArg = try inferTypedExpression(expression)
      typedArguments.append(typedArg)
    }
    
    // Infer type arguments from constructor arguments
    var inferred: [String: Type] = [:]
    let typeParamNames = template.typeParameters.map { $0.name }
    var explicitArgIndex = 0
    for (paramIndex, param) in template.parameters.enumerated() {
      guard let callArg = plan.orderedCallArgs[paramIndex], callArg.expression != nil else {
        continue
      }
      let typedArg = typedArguments[explicitArgIndex]
      explicitArgIndex += 1
      try unify(node: param.type, type: typedArg.type, inferred: &inferred, typeParams: typeParamNames)
    }
    
    // Try to infer remaining type parameters from trait bounds (similar to unifyWithTraitInference)
    var madeProgress = true
    var iterations = 0
    let maxIterations = template.typeParameters.count * 2
    
    while madeProgress && iterations < maxIterations {
      madeProgress = false
      iterations += 1
      
      for typeParam in template.typeParameters {
        for constraint in typeParam.constraints {
          switch constraint {
          case .trait(_, let traitName, let traitArgs):
            // A bound `[A...]Trait` on a parameter whose type is already known
            // gives us the trait arguments of that conformance, and therefore
            // `A...`.
            //
            // The arguments are read off the conformance itself, by unifying
            // the trait's required method signatures against the concrete
            // type's. Partial is fine: `[T, R]Iterable` yields `R` first, and
            // `R`'s own `[T]Iterator` bound then yields `T` on the next pass.
            guard !traitArgs.isEmpty,
                  let concreteSelfType = inferred[typeParam.name],
                  let concreteTraitArgs = try? inferTraitTypeArgumentsFromConformance(
                    selfType: concreteSelfType, traitName: traitName),
                  concreteTraitArgs.count == traitArgs.count else {
              continue
            }

            let unresolvedTraitArgs: [Type?] = try withNewScope {
              for genericParam in template.typeParameters {
                currentScope.defineGenericParameter(
                  genericParam.name, type: .genericParameter(name: genericParam.name))
              }
              return traitArgs.map { arg -> Type? in
                // Mirror of bindTypeParamsFromConstraints: a constraint
                // argument naming a parameter this scope cannot see -- an
                // ENCLOSING template's parameter, like `chain`'s
                // `R2: Iterator[T]` where `T` belongs to the receiver's given
                // block -- is not a binding source here. Read it as a PARAM
                // NAME instead of resolving it as a type: that would report
                // `Undefined type` for a parameter the call has not bound.
                try? resolveTypeNode(arg)
              }
            }

            for (expectedTraitArg, actualTraitArg) in zip(unresolvedTraitArgs, concreteTraitArgs) {
              guard let expectedTraitArg else { continue }
              let before = inferred
              _ = unifyTypes(expectedTraitArg, actualTraitArg, bindings: &inferred)
              if before != inferred {
                madeProgress = true
              }
            }
          case .mutable, .foreign, .sendable:
            continue
          }
        }
      }
    }

    // Build resolved type arguments
    let resolvedArgs = try template.typeParameters.map { param -> Type in
      guard let type = inferred[param.name] else {
        if false {
          throw SemanticError(.generic(
            "Cannot infer type parameter '\(param.name)' from default-filled constructor fields; specify type arguments or an expected type"
          ), span: currentSpan)
        }
        throw SemanticError.typeMismatch(
          expected: "inferred type for \(param.name)", got: "unknown")
      }
      return type
    }
    
    // Validate generic constraints
    try enforceGenericConstraints(typeParameters: template.typeParameters, args: resolvedArgs)
    
    // Record instantiation request for deferred monomorphization
    if !resolvedArgs.contains(where: { context.containsGenericParameter($0) }) {
      recordInstantiation(InstantiationRequest(
        kind: .structType(template: template, args: resolvedArgs),
        sourceLine: currentLine,
        sourceFileName: currentFileName
      ))
    }
    
    // Create type substitution map and resolve member types
    var substitution: [String: Type] = [:]
    for (i, param) in template.typeParameters.enumerated() {
      substitution[param.name] = resolvedArgs[i]
    }
    
    let memberTypes = try withConstructionSourceFile(span) {
      try withNewScope {
        for (paramName, paramType) in substitution {
          try currentScope.defineType(paramName, type: paramType)
        }
        return try template.parameters.map { param -> (name: String, type: Type, mutable: Bool) in
          let fieldType = try resolveTypeNode(param.type)
          return (name: param.name, type: fieldType, mutable: param.mutable)
        }
      }
    }
    
    let finalTypedArguments = try typeCheckConstructorArguments(
      plan: plan,
      members: memberTypes.map { (name: $0.name, type: $0.type, named: false, defaultValue: nil) },
      constructorDescription: name
    )
    
    let genericType = genericStructType(template: name, args: resolvedArgs)
    
    return .typeConstruction(
      identifier: makeLocalSymbol(name: name, type: genericType, kind: .type),
      typeArgs: resolvedArgs,
      arguments: finalTypedArguments,
      type: genericType
    )
  }
}
