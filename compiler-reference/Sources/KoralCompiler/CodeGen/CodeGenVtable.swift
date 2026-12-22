// MARK: - Vtable Code Generation
//
// This file contains all vtable-related code generation logic for trait objects:
// - Vtable request processing (resolving method names, orchestrating generation)
// - Vtable struct definition generation
// - Wrapper function generation (for self-by-value methods)
// - Vtable instance generation (static const globals)
// - Trait object conversion (T ref → TraitName ref)
// - Trait method dynamic dispatch calls

// MARK: - Vtable Request Processing

struct CodeGenTraitCallArgument {
  let value: String
  let type: Type
  let ownership: MIROwnershipUse
}

extension CodeGen {

  func emittedMethodSymbol(defId: DefId) -> Symbol? {
    for global in mirProgram.globals {
      switch global {
      case .given(_, _, let methods):
        if let method = methods.first(where: { $0.defId == defId }) {
          return method
        }
      case .function(let identifier, _, _):
        if identifier.defId == defId {
          return identifier
        }
      default:
        continue
      }
    }
    return nil
  }

  func resolveMethodDefIdFromWitness(
    concreteType: Type,
    traitName: String,
    traitDefId: DefId,
    traitTypeArgs: [Type],
    traitMethodDefId: DefId
  ) -> DefId? {
    let traitRef = CanonicalTraitRef(
      traitName: traitName,
      traitDefId: traitDefId,
      traitTypeArgs: traitTypeArgs
    )
    let key = ConformanceWitness.key(selfType: concreteType, traitRef: traitRef)
    guard let witness = mirProgram.conformanceWitnesses[key] else {
      return nil
    }

    if let direct = witness.localImplementationDefIdsByTraitMethodDefId[traitMethodDefId] {
      return direct
    }

    for parentTraitRef in witness.directParentTraitRefs {
      if let defId = resolveMethodDefIdFromWitness(
        concreteType: concreteType,
        traitName: parentTraitRef.traitName,
        traitDefId: parentTraitRef.traitDefId,
        traitTypeArgs: parentTraitRef.traitTypeArgs,
        traitMethodDefId: traitMethodDefId
      ) {
        return defId
      }
    }

    return nil
  }
  
  /// Resolves the actual C function name for a concrete type's trait method implementation.
  ///
  /// Searches through MIR given globals for matching method declarations,
  /// or falls back to the MIR static method lookup table.
  ///
  /// - Parameters:
  ///   - concreteType: The concrete type (e.g., `.structure(defId)`)
  ///   - traitName: The trait name (e.g., "ToString")
  ///   - traitTypeArgs: Concrete trait type arguments for generic traits
  ///   - methodName: The trait method name (e.g., "message")
  /// - Returns: The C identifier for the method implementation, or nil if not found
  private func resolveMethodCName(
    concreteType: Type,
    traitName: String,
    traitDefId: DefId,
    traitTypeArgs: [Type],
    traitMethodDefId: DefId
  ) -> String? {
    if let witnessDefId = resolveMethodDefIdFromWitness(
      concreteType: concreteType,
      traitName: traitName,
      traitDefId: traitDefId,
      traitTypeArgs: traitTypeArgs,
      traitMethodDefId: traitMethodDefId
    ) {
      if let method = emittedMethodSymbol(defId: witnessDefId) {
        return cIdentifier(for: method)
      }
    }

    return nil
  }

  /// Processes all vtable requests collected during monomorphization.
  ///
  /// For each (concreteType, trait) combination in MIR trait-vtable globals:
  /// 1. Generates the vtable struct definition (once per trait)
  /// 2. For each self-by-value method, generates a wrapper function
  /// 3. Generates one external const vtable instance
  ///
  /// This method should be called from `generateProgram()` after function declarations
  /// but before function implementations, so that wrapper functions and vtable instances
  /// are available when function bodies reference them.
  func processVtableRequests() {
    var requestByKey: [MIRTraitVTableKey: MIRTraitVTable] = [:]
    for global in mirProgram.globals {
      if case .traitVTable(let request) = global {
        requestByKey[request.key] = request
      }
    }
    let requests = Array(requestByKey.values)

    // Track which trait vtable struct definitions have been generated
    var generatedVtableStructs: Set<String> = []

    // Sort requests for deterministic output. Ordered by IDENTITY (trait
    // declaration first), not by spelling: two same-named traits would
    // otherwise compare equal at the first step.
    let sortedRequests = requests.sorted { a, b in
      if a.traitDefId != b.traitDefId { return a.traitDefId.id < b.traitDefId.id }
      let aArgs = a.traitTypeArguments.map(\.stableKey).joined(separator: ",")
      let bArgs = b.traitTypeArguments.map(\.stableKey).joined(separator: ",")
      if aArgs != bArgs { return aArgs < bArgs }
      return a.concreteType.stableKey < b.concreteType.stableKey
    }

    if !requests.isEmpty || hasTraitMethodCalls() {
      buffer += "// Vtable definitions\n"
    }

    for request in sortedRequests {
      let traitName = request.traitName
      
      // Get the concrete type's C identifier
      guard let concreteTypeCName = concreteTypeCIdentifier(request.concreteType) else {
        continue
      }
      
      let orderedMethods = request.methods
      
      // For generic traits, the vtable struct key includes type args
      let vtableStructKey = vtableStructKeyName(traitName: traitName, traitDefId: request.traitDefId, traitTypeArgs: request.traitTypeArguments)
      let vtableStructCName = vtableStructCIdentifier(traitName: traitName, traitDefId: request.traitDefId, traitTypeArgs: request.traitTypeArguments)
      
      // Step 1: Generate vtable struct definition (once per trait specialization)
      if !generatedVtableStructs.contains(vtableStructKey) {
        generatedVtableStructs.insert(vtableStructKey)
        if let structDef = generateVtableStructDefinition(
          methods: orderedMethods,
          vtableStructName: vtableStructCName
        ) {
          buffer += structDef
          buffer += "\n"
        }
      }
      
      // Step 2: Resolve actual method C names and generate wrappers
      var actualMethodCNames: [String: String] = [:]
      
      for method in orderedMethods {
        let methodName = method.name
        // Resolve the actual method C name for this concrete type
        guard let actualCName = resolveMethodCName(
          concreteType: request.concreteType,
          traitName: traitName,
          traitDefId: request.traitDefId,
          traitTypeArgs: request.traitTypeArguments,
          traitMethodDefId: method.traitMethodDefId
        ) else {
          continue
        }
        
        actualMethodCNames[methodName] = actualCName
        
        // Generate wrapper function for self-by-value methods
        if let wrapperCode = generateWrapperFunction(
          concreteType: request.concreteType,
          concreteTypeCName: concreteTypeCName,
          traitName: traitName,
          methodName: methodName,
          method: method,
          actualMethodCName: actualCName
        ) {
          beginGeneratedCDefinitionGuard(0)
          buffer += wrapperCode
          buffer += "\n"
          endGeneratedCDefinitionGuard()
        }
      }

      if actualMethodCNames.count != orderedMethods.count {
        let missingMethods = orderedMethods
          .map(\.name)
          .filter { actualMethodCNames[$0] == nil }
          .joined(separator: ", ")
        fatalError(
          "Refusing to emit partial vtable for \(request.traitName) on \(context.getDebugName(request.concreteType)); missing methods: \(missingMethods)"
        )
      }
      
      // Step 3: Generate vtable instance
      if let instanceCode = generateVtableInstance(
        concreteType: request.concreteType,
        concreteTypeCName: concreteTypeCName,
        traitName: traitName,
        traitDefId: request.traitDefId,
        traitTypeArgs: request.traitTypeArguments,
        methods: orderedMethods,
        actualMethodCNames: actualMethodCNames
      ) {
        buffer += instanceCode
        buffer += "\n"
      }
    }

    // Struct-only shapes: a trait method call compiles to a member access on
    // the vtable STRUCT, so the definition must exist even when the program
    // boxes nothing of the trait and no vtable instance is requested (an
    // empty `List[Reader]` still carries MultiReader's dispatch body). The
    // member signatures come from any conformance witness of the same trait
    // metadata; a call whose trait has no witness at all is dead code (it can
    // never receive a receiver) and stays unbacked.
    for shape in collectTraitCallShapes()
    where !generatedVtableStructs.contains(shape.structKey) {
      generatedVtableStructs.insert(shape.structKey)
      guard let witness = matchingWitness(traitDefId: shape.traitDefId, traitTypeArgs: shape.traitTypeArguments) else {
        continue
      }
      let methods = witness.requirementSlots.map { slot in
        MIRTraitVTableMethod(
          traitMethodDefId: slot.traitMethodDefId,
          name: slot.methodName,
          returnType: slot.returnType,
          parameters: slot.parameters.map {
            MIRTraitVTableParameter(
              name: $0.name,
              type: $0.type,
              isSelf: $0.name == "self"
            )
          },
          selfByValue: false
        )
      }
      if let structDef = generateVtableStructDefinition(
        methods: methods,
        vtableStructName: vtableStructCIdentifier(
          traitName: shape.traitName,
          traitDefId: shape.traitDefId,
          traitTypeArgs: shape.traitTypeArguments
        )
      ) {
        buffer += structDef
        buffer += "\n"
      }
    }
  }

  /// Whether any lowered function dispatches through a trait method call.
  private func hasTraitMethodCalls() -> Bool {
    var found = false
    func walkValue(_ value: MIRValue) {
      if found { return }
      switch value {
      case .traitMethodCall:
        found = true
      case .call(let call):
        for argument in call.arguments { walkValue(argument) }
      case .aggregate(let aggregate):
        for field in aggregate.fields { walkValue(field) }
      case .enumCase(let construction):
        for argument in construction.arguments { walkValue(argument) }
      case .enumTag(let tag):
        walkValue(tag.subject)
      case .traitObjectConversion(let conversion):
        walkValue(conversion.inner)
      case .lambda(let lambda):
        walkFunction(lambda.function)
      default:
        break
      }
    }
    func walkFunction(_ function: MIRFunction) {
      if found { return }
      for block in function.blocks {
        for statement in block.statements {
          switch statement {
          case .assign(_, let value), .atomicStore(_, let value),
               .retain(let value), .release(let value), .evaluate(let value):
            walkValue(value)
          case .exchange(_, _, let value):
            walkValue(value)
          default:
            break
          }
        }
      }
    }
    for function in mirProgram.functions {
      walkFunction(function)
      if found { return true }
    }
    return found
  }

  /// The distinct trait shapes some `MIRTraitMethodCall` dispatches through.
  private func collectTraitCallShapes() -> [(
    traitName: String, traitDefId: DefId, traitTypeArguments: [Type], structKey: String
  )] {
    var seen = Set<String>()
    var out: [(String, DefId, [Type], String)] = []
    func note(_ name: String, _ defId: DefId, _ args: [Type]) {
      let key = vtableStructKeyName(traitName: name, traitDefId: defId, traitTypeArgs: args)
      if seen.insert(key).inserted {
        out.append((name, defId, args, key))
      }
    }
    func walkValue(_ value: MIRValue) {
      switch value {
      case .traitMethodCall(let call):
        note(call.traitName, call.traitDefId, call.traitTypeArguments)
        walkValue(call.receiver)
        for argument in call.arguments { walkValue(argument) }
      case .call(let call):
        for argument in call.arguments { walkValue(argument) }
      case .aggregate(let aggregate):
        for field in aggregate.fields { walkValue(field) }
      case .enumCase(let construction):
        for argument in construction.arguments { walkValue(argument) }
      case .enumTag(let tag):
        walkValue(tag.subject)
      case .traitObjectConversion(let conversion):
        walkValue(conversion.inner)
      case .lambda(let lambda):
        walkFunction(lambda.function)
      default:
        break
      }
    }
    func walkFunction(_ function: MIRFunction) {
      for block in function.blocks {
        for statement in block.statements {
          switch statement {
          case .assign(_, let value), .atomicStore(_, let value),
               .retain(let value), .release(let value), .evaluate(let value):
            walkValue(value)
          case .exchange(_, _, let value):
            walkValue(value)
          default:
            break
          }
        }
      }
    }
    for function in mirProgram.functions {
      walkFunction(function)
    }
    return out.map { (traitName: $0.0, traitDefId: $0.1, traitTypeArguments: $0.2, structKey: $0.3) }
  }

  /// Any conformance witness carrying this trait metadata -- its requirement
  /// slots give the vtable struct's member order and signatures.
  private func matchingWitness(traitDefId: DefId, traitTypeArgs: [Type]) -> ConformanceWitness? {
    for witness in mirProgram.conformanceWitnesses.values {
      if witness.traitRef.traitDefId == traitDefId && witness.traitRef.traitTypeArgs == traitTypeArgs {
        return witness
      }
    }
    return nil
  }
}

// MARK: - Vtable Struct Generation

extension CodeGen {

  /// Generates the vtable struct type definition for a trait.
  ///
  /// For example, for `trait Error { message(self) String }`, generates:
  /// ```c
  /// struct __koral_vtable_Error {
  ///     struct std_String (*message)(struct Ref);
  /// };
  /// ```
  ///
  /// All function pointers in the vtable take `struct Ref` as the first parameter (the receiver).
  /// Methods are ordered by declaration order, with parent trait methods first.
  ///
  /// - Parameters:
  ///   - methods: Ordered vtable methods lowered into MIR
  ///   - vtableStructName: The C name for the vtable struct
  /// - Returns: The generated C code for the vtable struct definition
  func generateVtableStructDefinition(methods: [MIRTraitVTableMethod], vtableStructName: String) -> String? {
    // Build the vtable struct
    var code = "struct \(vtableStructName) {\n"
    // 公共前缀必须是第一个成员：trait object 的类型擦除销毁统一从 vtable
    // 起始处取 drop glue，不用知道具体 trait。布局上它落在 offset 0。
    //
    // 字段名 `_Base` 取在 `sanitizeCIdentifier` 的转义区（`_` 开头且第二字符大写）：
    // Koral 方法名若叫 `_Base`，会被转义成 `_k__Base`，永远落不到 `_Base`。
    // 所以「trait 方法名」和「这个头字段」按构造不相交——曾经这里叫 `base`，
    // 任何声明了 `base` 方法的 trait 都会撞出 duplicate member。
    code += "    struct __koral_VTableHeader _Base;\n"

    for method in methods {
      let returnCType = method.returnType.map { cTypeName($0) } ?? "void"

      // Build parameter list: first param is always struct Ref (the receiver)
      var paramTypes = ["struct __koral_Ref"]

      // Add non-self parameters
      for param in method.parameters where !param.isSelf {
        if let type = param.type {
          paramTypes.append(cTypeName(type))
        }
      }

      let paramsStr = paramTypes.joined(separator: ", ")
      let sanitizedMethodName = sanitizeCIdentifier(method.name)
      code += "    \(returnCType) (*\(sanitizedMethodName))(\(paramsStr));\n"
    }

    code += "};\n"
    return code
  }
}

// MARK: - Wrapper Function Generation

extension CodeGen {
  
  /// Returns the C identifier for a concrete type, used in function names like `std_String`.
  ///
  /// For `.structure(defId)` → looks up the C identifier from the defId map
  /// For `.enum(defId)` → same lookup
  /// For primitive types → returns the C type name directly
  func concreteTypeCIdentifier(_ type: Type) -> String? {
    switch type {
    case .structure(let defId):
      return cIdentifierByDefId[defIdKey(defId)] ?? context.getCIdentifier(defId) ?? "T_\(defId.id)"
    case .`enum`(let defId):
      return cIdentifierByDefId[defIdKey(defId)] ?? context.getCIdentifier(defId) ?? "U_\(defId.id)"
    default:
      return nil
    }
  }
  
  /// Determines whether a concrete type has a compiler-generated copy function (`__koral_{name}_copy`).
  ///
  /// Structs and enums always have copy functions. Primitive types do not.
  func hasCopyFunction(_ type: Type) -> Bool {
    switch type {
    case .structure, .`enum`:
      return true
    default:
      return false
    }
  }
  
  /// Generates a wrapper function for a `self` by value trait method.
  ///
  /// The wrapper receives `struct Ref` as the first parameter (matching the vtable signature),
  /// reads the concrete type value from `ref.ptr` using the copy function, then calls the actual method.
  ///
  /// For `*self` methods, returns `nil` — no wrapper is needed since the actual method
  /// already takes `struct Ref`.
  ///
  /// Example output for `String` implementing `Error.message(self) String`:
  /// ```c
  /// static struct std_String __koral_wrapper_std_String_Error_message(struct Ref self_ref) {
  ///     struct std_String self_val = __koral_std_String_copy((struct std_String*)self_ref.ptr);
  ///     return std_String_Error_message(self_val);
  /// }
  /// ```
  func generateWrapperFunction(
    concreteType: Type,
    concreteTypeCName: String,
    traitName: String,
    methodName: String,
    method: MIRTraitVTableMethod,
    actualMethodCName: String
  ) -> String? {
    // Managed receiver methods don't need a wrapper
    guard method.selfByValue else {
      return nil
    }
    
    let sanitizedTraitName = sanitizeCIdentifier(traitName)
    let sanitizedMethodName = sanitizeCIdentifier(methodName)
    let sanitizedConcreteTypeCName = sanitizeCIdentifier(concreteTypeCName)
    let wrapperName = "__koral_wrapper_\(sanitizedConcreteTypeCName)_\(sanitizedTraitName)_\(sanitizedMethodName)"
    
    let returnCType = method.returnType.map { cTypeName($0) } ?? "void"
    
    // Build parameter list: first is always `struct Ref self_ref`
    var paramDecls = ["struct __koral_Ref self_ref"]
    var paramNames: [String] = []
    
    // Add non-self parameters
    for param in method.parameters where !param.isSelf {
      let paramCName = sanitizeCIdentifier(param.name)
      if let type = param.type {
        paramDecls.append("\(cTypeName(type)) \(paramCName)")
        paramNames.append(paramCName)
      }
    }
    
    let paramsStr = paramDecls.joined(separator: ", ")
    
    // Generate the wrapper function body
    var code = "static \(returnCType) \(wrapperName)(\(paramsStr)) {\n"
    
    // Read the concrete value from ref.ptr
    let concreteCType = cTypeName(concreteType)
    if hasCopyFunction(concreteType) {
      // Use copy function to properly retain internal reference fields
      code += "    \(concreteCType) self_val = __koral_\(sanitizedConcreteTypeCName)_copy((\(concreteCType)*)self_ref.ptr);\n"
    } else {
      // Pure value type (primitive) — bitwise copy is sufficient
      code += "    \(concreteCType) self_val = *(\(concreteCType)*)self_ref.ptr;\n"
    }
    
    // Build the actual method call
    var callArgs = ["self_val"]
    callArgs.append(contentsOf: paramNames)
    let callArgsStr = callArgs.joined(separator: ", ")
    
    let isVoidReturn = (returnCType == "void")
    // 头里不存析构函数：销毁 boxed 具体值的 glue 在这里单态化。
    let releaseSelfRef = "    __koral_release_value(self_ref.ptr, \(dropFunctionPointer(for: concreteType)));\n"
    if isVoidReturn {
      code += "    \(actualMethodCName)(\(callArgsStr));\n"
      code += releaseSelfRef
    } else {
      code += "    \(returnCType) __koral_ret = \(actualMethodCName)(\(callArgsStr));\n"
      code += releaseSelfRef
      code += "    return __koral_ret;\n"
    }
    
    code += "}\n"
    return code
  }
  
  /// Returns the wrapper function name for a given (concreteType, trait, method) combination.
  ///
  /// Naming convention: `__koral_wrapper_{ConcreteType}_{TraitName}_{methodName}`
  func wrapperFunctionName(
    concreteTypeCName: String,
    traitName: String,
    methodName: String
  ) -> String {
    let sanitizedConcreteTypeCName = sanitizeCIdentifier(concreteTypeCName)
    let sanitizedTraitName = sanitizeCIdentifier(traitName)
    let sanitizedMethodName = sanitizeCIdentifier(methodName)
    return "__koral_wrapper_\(sanitizedConcreteTypeCName)_\(sanitizedTraitName)_\(sanitizedMethodName)"
  }
}

// MARK: - Generic Trait Vtable Naming

extension CodeGen {
  
  /// The trait's identity as a C-safe string: its DECLARATION, never its
  /// spelling, plus its type arguments.
  ///
  /// Two same-named traits declared in different modules are different traits.
  /// Keying a vtable on the spelling gave them one name, one dedup slot and one
  /// C symbol. The `d<id>` disambiguator is the same one type names already
  /// carry (`List_I_d58`).
  private func mangledTraitName(traitName: String, traitDefId: DefId, traitTypeArgs: [Type]) -> String {
    var mangled = "\(traitName)_d\(traitDefId.id)"
    if !traitTypeArgs.isEmpty {
      mangled += "_" + traitTypeArgs.map { sanitizeCIdentifier(cTypeName($0)) }.joined(separator: "_") + "_"
    }
    return mangled
  }

  /// Returns a deduplication key for a vtable struct definition.
  ///
  /// Identity, not spelling: the trait's DECLARATION plus its type arguments.
  func vtableStructKeyName(traitName: String, traitDefId: DefId, traitTypeArgs: [Type]) -> String {
    let argKeys = traitTypeArgs.map { $0.stableKey }.joined(separator: ",")
    return "d\(traitDefId.id)<\(argKeys)>"
  }

  /// Returns the C identifier for a vtable struct.
  /// For non-generic traits: `__koral_vtable_Error_d42`
  /// For generic traits: `__koral_vtable_Converter_d42_std_String`
  func vtableStructCIdentifier(traitName: String, traitDefId: DefId, traitTypeArgs: [Type]) -> String {
    let sanitizedTraitName = sanitizeCIdentifier(mangledTraitName(traitName: traitName, traitDefId: traitDefId, traitTypeArgs: traitTypeArgs))
    return "__koral_vtable_\(sanitizedTraitName)"
  }
}

// MARK: - Vtable Instance Generation

extension CodeGen {
  
  /// Returns the vtable instance variable name for a given (concreteType, trait) combination.
  ///
  /// Naming convention: `__koral_vtable_{TraitName}_for_{ConcreteType}`
  /// For generic traits: `__koral_vtable_{TraitName}_{TypeArgs}_for_{ConcreteType}`
  func vtableInstanceName(
    concreteTypeCName: String,
    traitName: String,
    traitDefId: DefId,
    traitTypeArgs: [Type] = []
  ) -> String {
    let sanitizedConcreteTypeCName = sanitizeCIdentifier(concreteTypeCName)
    let vtableStructName = vtableStructCIdentifier(traitName: traitName, traitDefId: traitDefId, traitTypeArgs: traitTypeArgs)
    return "\(vtableStructName)_for_\(sanitizedConcreteTypeCName)"
  }
  
  /// Generates a global `static const` vtable instance for a (concrete type, trait) combination.
  ///
  /// For each method in the trait (ordered by declaration, parent methods first):
  /// - If `self` by value: uses the wrapper function name
  /// - If `*self`: uses the actual method C name directly (no wrapper needed)
  ///
  /// Returns `nil` if the trait is not found or if this combination has already been generated.
  func generateVtableInstance(
    concreteType: Type,
    concreteTypeCName: String,
    traitName: String,
    traitDefId: DefId,
    traitTypeArgs: [Type] = [],
    methods: [MIRTraitVTableMethod],
    actualMethodCNames: [String: String]
  ) -> String? {
    let instanceName = vtableInstanceName(
      concreteTypeCName: concreteTypeCName,
      traitName: traitName,
      traitDefId: traitDefId,
      traitTypeArgs: traitTypeArgs
    )

    // Deduplicate: skip if already generated. `instanceName` mangles the
    // trait's DECLARATION, so the name is a faithful key and two same-named
    // traits cannot share a slot.
    if generatedVtableInstances.contains(instanceName) {
      return nil
    }
    generatedVtableInstances.insert(instanceName)

    let vtableStructName = vtableStructCIdentifier(traitName: traitName, traitDefId: traitDefId, traitTypeArgs: traitTypeArgs)

    var code = "extern const struct \(vtableStructName) \(instanceName);\n"
    code += "#if !defined(KORAL_CODEGEN_TU) || KORAL_CODEGEN_TU == 0\n"
    code += "const struct \(vtableStructName) \(instanceName) = {\n"
    // 公共前缀：trait object 释放时从这里取具体类型的 drop glue。
    code += "    ._Base = { \(dropFunctionPointer(for: concreteType)) },\n"

    for method in methods {
      let methodName = method.name
      let sanitizedMethodName = sanitizeCIdentifier(methodName)
      
      let functionRef: String
      if method.selfByValue {
        // self by value: vtable entry points to the wrapper function
        functionRef = wrapperFunctionName(
          concreteTypeCName: concreteTypeCName,
          traitName: traitName,
          methodName: methodName
        )
      } else {
        // Managed receiver: vtable entry points directly to the actual method
        guard let actualName = actualMethodCNames[methodName] else {
          fatalError(
            "Missing vtable method binding for \(traitName).\(methodName) on \(concreteTypeCName)"
          )
        }
        functionRef = actualName
      }
      
      code += "    .\(sanitizedMethodName) = \(functionRef),\n"
    }
    
    code += "};\n"
    code += "#endif\n"
    return code
  }
}

// MARK: - Trait Object Conversion

extension CodeGen {

  func generateTraitObjectConversionABI(
    innerResult: String,
    innerType: Type,
    sourceOwnership: MIROwnershipUse,
    traitName: String,
    traitDefId: DefId,
    traitTypeArgs: [Type] = [],
    concreteType: Type
  ) -> String {
    let result = nextTempWithDecl(cType: "struct __koral_TraitRef")
    let traitObjectLikeSource: Bool = {
      switch concreteType {
      case .traitObject:
        return true
      case .reference(let inner), .mutableReference(let inner),
        .borrowedReference(let inner), .mutableBorrowedReference(let inner),
        .weakReference(let inner), .mutableWeakReference(let inner):
        if case .traitObject = inner { return true }
        return false
      default:
        return false
      }
    }()

    switch innerType {
    case .reference, .mutableReference:
      break
    default:
      fatalError("Trait object conversion requires a reference type source, got \(innerType)")
    }

    addIndent()
    appendToBuffer("\(result).ptr = \(innerResult).ptr;\n")
    addIndent()
    if traitObjectLikeSource {
      appendToBuffer("\(result).vtable = \(innerResult).vtable;\n")
    } else {
      let concreteTypeCName = concreteTypeCIdentifier(concreteType) ?? cTypeName(concreteType)
      let vtableName = vtableInstanceName(
        concreteTypeCName: concreteTypeCName,
        traitName: traitName,
        traitDefId: traitDefId,
        traitTypeArgs: traitTypeArgs
      )
      appendToBuffer("\(result).vtable = &\(vtableName);\n")
    }
    addIndent()
    if traitObjectLikeSource {
      appendToBuffer("\(result).identity = \(innerResult).identity;\n")
    } else if usesManagedNominalRepresentation(concreteType) {
      let concreteTypeCName = concreteTypeCIdentifier(concreteType) ?? cTypeName(concreteType)
      appendToBuffer(
        "\(result).identity = ((struct \(concreteTypeCName)*)\(innerResult).ptr)->ptr;\n")
    } else {
      appendToBuffer("\(result).identity = \(result).ptr;\n")
    }
    if sourceOwnership == .copy {
      addIndent()
      appendToBuffer("__koral_retain_value(\(result).ptr);\n")
    }

    return result
  }
}

// MARK: - Trait Method Call

extension CodeGen {

  func generateTraitMethodCallABI(
    receiverResult: String,
    receiverOwnership: MIROwnershipUse,
    traitName: String,
    traitDefId: DefId,
    traitTypeArgs: [Type] = [],
    methodName: String,
    arguments: [CodeGenTraitCallArgument],
    type: Type
  ) -> String {
    let vtableStructName = vtableStructCIdentifier(traitName: traitName, traitDefId: traitDefId, traitTypeArgs: traitTypeArgs)
    let vtVar = nextTempWithInit(cType: "const struct \(vtableStructName)*", initExpr: "(const struct \(vtableStructName)*)\(receiverResult).vtable")

    // 5. Build argument list: construct struct Ref from TraitRef fields as first arg, then the rest.
    // Receiver follows the same copy/move rule as normal calls:
    // - lvalue receiver: retain copied self
    // - rvalue receiver: move ownership directly
    let sanitizedMethodName = sanitizeCIdentifier(methodName)
    let selfArg = nextTempWithInit(cType: "struct __koral_Ref", initExpr: "(struct __koral_Ref){\(receiverResult).ptr}")
    if receiverOwnership == .copy {
      addIndent()
      appendToBuffer("__koral_retain_value(\(selfArg).ptr);\n")
    }
    var allArgs = [selfArg]
    for argument in arguments {
      if argument.ownership == .copy {
        let copyResult = nextTempWithDecl(cType: cTypeName(argument.type))
        appendCopyAssignment(for: argument.type, source: argument.value, dest: copyResult, indent: indent)
        allArgs.append(copyResult)
      } else {
        allArgs.append(argument.value)
      }
    }
    let argsStr = allArgs.joined(separator: ", ")

    // 6. Generate the function pointer call
    if type == .void || type == .never {
      addIndent()
      appendToBuffer("\(vtVar)->\(sanitizedMethodName)(\(argsStr));\n")
      return ""
    } else {
      let result = nextTempWithInit(cType: cTypeName(type), initExpr: "\(vtVar)->\(sanitizedMethodName)(\(argsStr))")
      return result
    }
  }
}
