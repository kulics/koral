// MonomorphizerTypes.swift
// Extension for Monomorphizer that handles struct and enum type instantiation.
// This file contains methods for instantiating generic struct and enum templates
// with concrete type arguments.

import Foundation

// MARK: - VtableRequest

/// Represents a request to generate a vtable for a specific (concrete type, trait) combination.
/// Used by the Monomorphizer to collect all vtable generation needs during instantiation,
/// which are then passed to CodeGen for vtable struct, wrapper function, and vtable instance generation.
public struct VtableRequest: Hashable {
    /// The concrete type that implements the trait (e.g., .structure(defId))
    public let concreteType: Type
    /// The trait name (e.g., "Error"). Display and C-mangling only.
    public let traitName: String
    /// Identity of the trait's declaration. This is what deduplicates requests:
    /// two same-named traits from different modules are different traits and
    /// need different vtables.
    public let traitDefId: DefId
    /// The trait's type arguments (e.g., [] for non-generic traits)
    public let traitTypeArgs: [Type]
    /// Canonical witness key for this conformance request.
    public let witnessKey: String

    public func hash(into hasher: inout Hasher) {
        hasher.combine(concreteType)
        hasher.combine(traitDefId)
        for arg in traitTypeArgs {
            hasher.combine(arg)
        }
        hasher.combine(witnessKey)
    }

    public static func == (lhs: VtableRequest, rhs: VtableRequest) -> Bool {
        return lhs.concreteType == rhs.concreteType
            && lhs.traitDefId == rhs.traitDefId
            && lhs.traitTypeArgs == rhs.traitTypeArgs
            && lhs.witnessKey == rhs.witnessKey
    }
}

// MARK: - Type Instantiation Extension

extension Monomorphizer {
    
    // MARK: - Struct Instantiation
    
    /// Instantiates a generic struct template with concrete type arguments.
    /// - Parameters:
    ///   - template: The generic struct template
    ///   - args: The concrete type arguments
    /// - Returns: The instantiated concrete type
    internal func instantiateStruct(template: GenericStructTemplate, args: [Type]) throws -> Type {
        if context.isStdNominal(template.defId, context.stdWeakTemplateDefId),
           args.count == 1 {
            return .weakReference(inner: args[0])
        }
        // 同步入口闸（见 guardInstantiationGrowth）：无穷类型链在此拦住。
        // 位置与 koralc 的 instantiate_struct_impl 一致（先于 arity 检查）。
        try guardInstantiationGrowth(args)
        guard template.typeParameters.count == args.count else {
            throw SemanticError.typeMismatch(
                expected: "\(template.typeParameters.count) generic arguments",
                got: "\(args.count)"
            )
        }
        
        // Note: Trait constraints were already validated by TypeChecker at declaration time

        let templateName = context.getName(template.defId) ?? "<unknown>"
        
        // Check cache
        let key: InstantiationKey = .structType(templateDefId: template.defId, args: args)
        if let cached = instantiatedTypes[key] {
            return cached
        }
        
        // Calculate layout name
        let layoutName = SemaUtils.makeLayoutName(
            baseName: templateName, args: args, context: context, templateDefId: template.defId)
        
        // Create placeholder for recursion detection
        let defId = getOrAllocateTypeDefId(name: layoutName, kind: .structure)
        context.updateStructInfo(defId: defId, members: [], isGenericInstantiation: true, typeArguments: args, templateName: templateName, templateDefId: template.defId, isMutable: template.isMutable)
        // Propagate the template's sendability CONDITIONALLY (concurrency-design.md
        // §派生规则): the instantiation is sendable only when every type argument is.
        // `unsafe` does not exempt the argument condition.
        let templateSendability = context.typeSendability(template.defId)
        if templateSendability != .unmarked, context.allSendableTypes(args) {
            context.setTypeSendability(defId, templateSendability)
        }
        let placeholder = Type.structure(defId: defId)
        instantiatedTypes[key] = placeholder

        // Resolve members with concrete types
        var resolvedMembers: [(name: String, type: Type, mutable: Bool, access: AccessModifier, named: Bool, defaultValue: ExpressionNode?)] = []
        do {
            // Create type substitution map
            var typeSubstitution: [String: Type] = [:]
            for (i, paramInfo) in template.typeParameters.enumerated() {
                typeSubstitution[paramInfo.name] = args[i]
            }
            
            for param in template.parameters {
                var fieldType = try resolveTypeNode(param.type, substitution: typeSubstitution)
                // Allow direct recursion in generic structs — the compiler will
                // automatically insert hidden indirect layers for recursive types.
                // Resolve any nested genericStruct/genericEnum types
                // This ensures types like List<T ref> get instantiated
                fieldType = resolveParameterizedType(fieldType, visited: [])
                resolvedMembers.append((name: param.name, type: fieldType, mutable: param.mutable, access: param.access, named: param.named, defaultValue: param.defaultValue))
            }
        } catch {
            instantiatedTypes.removeValue(forKey: key)
            throw error
        }
        
        // Create the concrete type
        context.updateStructInfo(defId: defId, members: resolvedMembers, isGenericInstantiation: true, typeArguments: args, templateName: templateName, templateDefId: template.defId, isMutable: template.isMutable)
        let specificType = Type.structure(defId: defId)
        instantiatedTypes[key] = specificType
        layoutToTemplateInfo[layoutName] = (base: templateName, args: args)
        
        // Force instantiate Drop trait method if it exists for this type.
        // The std `Drop` is a LANG ITEM, so this compares declarations: a bare
        // `traits["Drop"]` would also answer for a user trait named `Drop`, and
        // with a nil lang item `nil == nil` would match every untraited method.
        if let methods = input.genericTemplates.extensionMethods[context.methodOwner(of: specificType)],
           let stdDropDefId = context.stdDropTraitDefId {
            for entry in methods {
                if entry.conformanceTraitDefId == stdDropDefId && entry.method.name == "drop" {
                    _ = try instantiateExtensionMethodFromEntry(
                        baseType: specificType,
                        structureName: templateName,
                        genericArgs: args,
                        methodTypeArgs: [],
                        methodInfo: entry
                    )
                }
            }
        }
        
        // Skip code generation if type still contains generic parameters
        if specificType.containsGenericParameter(in: context) {
            return specificType
        }

        // Generate global type declaration if not already generated
        if !generatedLayouts.contains(layoutName) {
            generatedLayouts.insert(layoutName)
            
            // Convert to TypedGlobalNode using resolved members (not canonical)
            // The canonical transformation is only for C type mapping, not for type identity
            let params = resolvedMembers.map { param in
                makeSymbol(
                    name: param.name,
                    type: param.type,
                    kind: param.mutable ? .variable(.MutableValue) : .variable(.Value)
                )
            }
            
            let typeSymbol = makeSymbol(name: layoutName, type: specificType, kind: .type)
            generatedNodes.append(.globalStructDeclaration(identifier: typeSymbol, parameters: params))
        }
        
        return specificType
    }
    
    // MARK: - Enum Instantiation
    
    /// Instantiates a generic enum template with concrete type arguments.
    /// - Parameters:
    ///   - template: The generic enum template
    ///   - args: The concrete type arguments
    /// - Returns: The instantiated concrete type
    internal func instantiateEnum(template: GenericEnumTemplate, args: [Type]) throws -> Type {
        // 同步入口闸（见 guardInstantiationGrowth）：payload 挂出的类型链
        // 在此拦住。
        try guardInstantiationGrowth(args)
        guard template.typeParameters.count == args.count else {
            throw SemanticError.typeMismatch(
                expected: "\(template.typeParameters.count) generic types", got: "\(args.count)")
        }
        
        // Note: Trait constraints were already validated by TypeChecker at declaration time

        let templateName = context.getName(template.defId) ?? "<unknown>"

        // Check cache
        let key: InstantiationKey = .enumType(templateDefId: template.defId, args: args)
        if let existing = instantiatedTypes[key] {
            return existing
        }
        
        // Calculate layout name
        let layoutName = SemaUtils.makeLayoutName(
            baseName: templateName, args: args, context: context, templateDefId: template.defId)
        
        // Create placeholder for recursion
        let defId = getOrAllocateTypeDefId(name: layoutName, kind: .`enum`)
        context.updateEnumInfo(
            defId: defId,
            cases: [],
            isNonExhaustive: template.isNonExhaustive,
            isGenericInstantiation: true,
            typeArguments: args,
            templateName: templateName,
            templateDefId: template.defId
        )
        let placeholder = Type.`enum`(defId: defId)
        instantiatedTypes[key] = placeholder
        
        // Resolve cases with concrete types
        var resolvedCases: [EnumCase] = []
        do {
            var typeSubstitution: [String: Type] = [:]
            for (i, paramInfo) in template.typeParameters.enumerated() {
                typeSubstitution[paramInfo.name] = args[i]
            }
            
            for c in template.cases {
                var params: [(name: String, type: Type, access: AccessModifier, named: Bool, defaultValue: ExpressionNode?)] = []
                for p in c.parameters {
                    var resolved = try resolveTypeNode(p.type, substitution: typeSubstitution)
                    // Allow direct recursion in generic enums — the compiler will
                    // automatically insert hidden indirect layers for recursive types.
                    // Resolve any nested genericStruct/genericEnum types
                    // This ensures types like List<Expr ref> get instantiated
                    resolved = resolveParameterizedType(resolved, visited: [])
                    params.append((name: p.name, type: resolved, access: AccessModifier.public, named: p.named, defaultValue: p.defaultValue))
                }
                resolvedCases.append(EnumCase(name: c.name, parameters: params))
            }
        } catch {
            instantiatedTypes.removeValue(forKey: key)
            throw error
        }
        
        // Create the concrete type
        context.updateEnumInfo(
            defId: defId,
            cases: resolvedCases,
            isNonExhaustive: template.isNonExhaustive,
            isGenericInstantiation: true,
            typeArguments: args,
            templateName: templateName,
            templateDefId: template.defId
        )
        let specificType = Type.`enum`(defId: defId)
        instantiatedTypes[key] = specificType
        layoutToTemplateInfo[layoutName] = (base: templateName, args: args)

        // Force instantiate Drop trait method if it exists.
        // Lang item, declaration identity -- see the struct branch above.
        if let methods = input.genericTemplates.extensionMethods[context.methodOwner(of: specificType)],
           let stdDropDefId = context.stdDropTraitDefId {
            for entry in methods {
                if entry.conformanceTraitDefId == stdDropDefId && entry.method.name == "drop" {
                    _ = try instantiateExtensionMethodFromEntry(
                        baseType: specificType,
                        structureName: templateName,
                        genericArgs: args,
                        methodTypeArgs: [],
                        methodInfo: entry
                    )
                }
            }
        }
        
        // Skip code generation if type still contains generic parameters
        if specificType.containsGenericParameter(in: context) {
            return specificType
        }
        
        // Generate global declaration for CodeGen
        if !generatedLayouts.contains(layoutName) {
            generatedLayouts.insert(layoutName)
            
            // Use resolved cases directly (not canonical) for the declaration
            // The canonical transformation is only for C type mapping, not for type identity
            let typeSymbol = makeSymbol(name: layoutName, type: specificType, kind: .type)
            generatedNodes.append(
                .globalEnumDeclaration(
                    identifier: typeSymbol,
                    cases: resolvedCases,
                    isNonExhaustive: template.isNonExhaustive
                ))
        }
        
        return specificType
    }
}
