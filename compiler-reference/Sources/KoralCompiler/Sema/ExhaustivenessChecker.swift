/// ExhaustivenessChecker verifies that pattern matching in `when` expressions
/// covers all possible values and detects unreachable patterns.
private indirect enum FinitePatternWitness {
    case boolValue(Bool)
    case enumValue(caseName: String, fields: [FinitePatternWitness])
}

public struct ExhaustivenessChecker {
    private let subjectType: Type
    private let patterns: [TypedPattern]
    /// The `when` expression being checked. Used as-is -- this used to
    /// synthesise `SourceSpan(line: currentLine, column: 1)`, hardcoding column
    /// 1, which is why `Non-exhaustive match ...` pointed at the start of the
    /// line rather than at the `when` that is actually missing a case.
    private let currentSpan: SourceSpan
    private let context: CompilerContext

    /// Resolved enum cases for generic enum types
    private let resolvedEnumCases: [EnumCase]?

    public init(
        subjectType: Type,
        patterns: [TypedPattern],
        span: SourceSpan,
        resolvedEnumCases: [EnumCase]? = nil,
        context: CompilerContext
    ) {
        self.subjectType = subjectType
        self.patterns = patterns
        self.currentSpan = span
        self.resolvedEnumCases = resolvedEnumCases
        self.context = context
    }
    
    /// Perform exhaustiveness checking
    /// - Throws: SemanticError if patterns are not exhaustive or contain unreachable patterns
    public func check() throws {
        if subjectIsNonExhaustiveEnum() {
            try checkUnreachablePatterns()
            return
        }

        if let witnesses = finitePatternWitnesses() {
            try checkFinitePatternWitnesses(witnesses)
            return
        }

        // First check for unreachable patterns
        try checkUnreachablePatterns()

        // Then check for exhaustiveness
        try checkExhaustiveness()
    }

    /// Whether `patterns` cover every value of the subject type.
    ///
    /// The `for`-binding question, asked as coverage only: no unreachable
    /// scan, no message. A finite subject space must come back empty after
    /// subtracting the patterns; anything the space cannot describe falls
    /// back to the catchall question. Callers keep their own wording.
    public func coversFullSpace() -> Bool {
        if let witnesses = finitePatternWitnesses() {
            return witnesses.allSatisfy { witness in
                patterns.contains { finitePatternWitnessMatches($0, witness) == true }
            }
        }
        if subjectType.isIntegerType {
            return patternsCoverIntegerDomain()
        }
        if let space = initialFinitePatternSpace() {
            var remaining = space
            for pattern in patterns {
                remaining = remaining.subtract(pattern, type: subjectType, context: context)
            }
            return remaining.isEmpty
        }
        return patterns.contains { isCatchallPattern($0) }
    }
}

// MARK: - Exact Finite Domains

extension ExhaustivenessChecker {
    private static let finiteWitnessLimit = 4096

    private func finitePatternWitnesses() -> [FinitePatternWitness]? {
        guard let witnesses = rawFinitePatternWitnesses(
            for: subjectType,
            activeTypes: []
        ) else {
            return nil
        }
        for pattern in patterns {
            for witness in witnesses where finitePatternWitnessMatches(pattern, witness) == nil {
                return nil
            }
        }
        return witnesses
    }

    private func rawFinitePatternWitnesses(
        for type: Type,
        activeTypes: Set<Type>
    ) -> [FinitePatternWitness]? {
        if type == .bool {
            return [.boolValue(false), .boolValue(true)]
        }
        guard !activeTypes.contains(type) else {
            return nil
        }

        var nextActive = activeTypes
        nextActive.insert(type)

        let cases: [(name: String, fields: [Type])]
        switch type {
        case .`enum`(let defId):
            guard let enumCases = context.getEnumCases(defId) else {
                return nil
            }
            cases = enumCases.map { ($0.name, $0.parameters.map { $0.type }) }
        case .genericEnum(let templateDefId, let typeArgs):
            let resolvedCases: [EnumCase]
            if type == subjectType, let resolved = resolvedEnumCases {
                resolvedCases = resolved
            } else {
                guard let info = context.defIdMap.getGenericEnumTemplateInfo(templateDefId),
                      let declaredCases = context.getEnumCases(templateDefId) else {
                    return nil
                }
                let parameterNames = info.typeParameters.map { $0.name }
                resolvedCases = declaredCases.map { enumCase in
                    EnumCase(
                        name: enumCase.name,
                        parameters: enumCase.parameters.map {
                            (
                                name: $0.name,
                                type: Self.substituteFiniteWitnessType(
                                    $0.type,
                                    parameterNames: parameterNames,
                                    typeArgs: typeArgs
                                ),
                                access: $0.access,
                                named: $0.named,
                                defaultValue: $0.defaultValue
                            )
                        }
                    )
                }
            }
            cases = resolvedCases.map { ($0.name, $0.parameters.map { $0.type }) }
        default:
            return nil
        }

        var values: [FinitePatternWitness] = []
        for enumCase in cases {
            var fieldCombinations: [[FinitePatternWitness]] = [[]]
            for fieldType in enumCase.fields {
                guard let fieldValues = rawFinitePatternWitnesses(
                    for: fieldType,
                    activeTypes: nextActive
                ) else {
                    return nil
                }
                var nextCombinations: [[FinitePatternWitness]] = []
                for prefix in fieldCombinations {
                    for fieldValue in fieldValues {
                        nextCombinations.append(prefix + [fieldValue])
                        if nextCombinations.count > Self.finiteWitnessLimit {
                            return nil
                        }
                    }
                }
                fieldCombinations = nextCombinations
            }
            for fields in fieldCombinations {
                values.append(.enumValue(caseName: enumCase.name, fields: fields))
                if values.count > Self.finiteWitnessLimit {
                    return nil
                }
            }
        }
        if values.isEmpty { return nil }
        return values
    }

    private static func substituteFiniteWitnessType(
        _ type: Type,
        parameterNames: [String],
        typeArgs: [Type]
    ) -> Type {
        switch type {
        case .genericParameter(let name):
            guard let index = parameterNames.firstIndex(of: name),
                  index < typeArgs.count else {
                return type
            }
            return typeArgs[index]
        case .genericStruct(let templateDefId, let args):
            return .genericStruct(
                templateDefId: templateDefId,
                args: args.map {
                    substituteFiniteWitnessType(
                        $0,
                        parameterNames: parameterNames,
                        typeArgs: typeArgs
                    )
                }
            )
        case .genericEnum(let templateDefId, let args):
            return .genericEnum(
                templateDefId: templateDefId,
                args: args.map {
                    substituteFiniteWitnessType(
                        $0,
                        parameterNames: parameterNames,
                        typeArgs: typeArgs
                    )
                }
            )
        case .pointer(let inner):
            return .pointer(element: substituteFiniteWitnessType(
                inner,
                parameterNames: parameterNames,
                typeArgs: typeArgs
            ))
        case .mutablePointer(let inner):
            return .mutablePointer(element: substituteFiniteWitnessType(
                inner,
                parameterNames: parameterNames,
                typeArgs: typeArgs
            ))
        case .reference(let inner):
            return .reference(inner: substituteFiniteWitnessType(
                inner,
                parameterNames: parameterNames,
                typeArgs: typeArgs
            ))
        case .mutableReference(let inner):
            return .mutableReference(inner: substituteFiniteWitnessType(
                inner,
                parameterNames: parameterNames,
                typeArgs: typeArgs
            ))
        default:
            return type
        }
    }

    private func finitePatternWitnessMatches(
        _ pattern: TypedPattern,
        _ witness: FinitePatternWitness
    ) -> Bool? {
        switch pattern {
        case .wildcard, .variable, .restPattern:
            return true
        case .booleanLiteral(let expected):
            guard case .boolValue(let actual) = witness else {
                return false
            }
            return expected == actual
        case .enumCase(let expectedName, _, let elements):
            guard case .enumValue(let actualName, let fields) = witness,
                  expectedName == actualName,
                  elements.count == fields.count else {
                return false
            }
            for (element, field) in zip(elements, fields) {
                guard let matches = finitePatternWitnessMatches(element, field) else {
                    return nil
                }
                if !matches {
                    return false
                }
            }
            return true
        case .andPattern(let left, let right):
            let leftMatches = finitePatternWitnessMatches(left, witness)
            if leftMatches == false { return false }
            let rightMatches = finitePatternWitnessMatches(right, witness)
            if rightMatches == false { return false }
            return leftMatches == true && rightMatches == true ? true : nil
        case .orPattern(let left, let right):
            let leftMatches = finitePatternWitnessMatches(left, witness)
            if leftMatches == true { return true }
            let rightMatches = finitePatternWitnessMatches(right, witness)
            if rightMatches == true { return true }
            return leftMatches == false && rightMatches == false ? false : nil
        case .notPattern(let inner):
            guard let matches = finitePatternWitnessMatches(inner, witness) else {
                return nil
            }
            return !matches
        default:
            return false
        }
    }

    private func finitePatternWitnessDescription(
        _ witness: FinitePatternWitness
    ) -> String {
        switch witness {
        case .boolValue(let value):
            return String(value)
        case .enumValue(let caseName, let fields):
            if fields.isEmpty {
                return ".\(caseName)"
            }
            return ".\(caseName)(\(fields.map(finitePatternWitnessDescription).joined(separator: ", ")))"
        }
    }

    private func checkFinitePatternWitnesses(
        _ witnesses: [FinitePatternWitness]
    ) throws {
        var covered: Set<Int> = []
        var seenPatterns: Set<String> = []

        for pattern in patterns {
            let hasBinding: Bool = {
                switch pattern {
                case .variable, .traitObjectType, .traitObjectTypeBinding:
                    return true
                default:
                    return false
                }
            }()
            if !hasBinding {
                let description = pattern.description
                if seenPatterns.contains(description) {
                    throw SemanticError(
                        .generic("Duplicate pattern: '\(description)' already matched earlier"),
                        span: currentSpan
                    )
                }
                seenPatterns.insert(description)
            }

            var added = false
            for (index, witness) in witnesses.enumerated()
                where finitePatternWitnessMatches(pattern, witness) == true
                    && !covered.contains(index) {
                covered.insert(index)
                added = true
            }
            if !added {
                throw SemanticError(
                    .unreachablePattern(
                        pattern: pattern.description,
                        reason: "already covered by previous patterns"
                    ),
                    span: currentSpan
                )
            }
        }

        let missing = witnesses.enumerated().compactMap { index, witness in
            covered.contains(index) ? nil : finitePatternWitnessDescription(witness)
        }
        if !missing.isEmpty {
            throw SemanticError(
                .nonExhaustiveMatch(type: finiteWitnessSubjectTypeName(), missing: missing),
                span: currentSpan
            )
        }
    }

    private func finiteWitnessSubjectTypeName() -> String {
        switch subjectType {
        case .`enum`(let defId):
            return context.getName(defId) ?? subjectType.description
        case .genericEnum(let templateDefId, _):
            return Type.spelling(templateDefId)
        case .bool:
            return "Bool"
        default:
            return subjectType.description
        }
    }
}


// MARK: - Unreachable Pattern Detection

extension ExhaustivenessChecker {
    private func initialFinitePatternSpace() -> PatternSpace? {
        switch subjectType {
        case .`enum`:
            return .fullSpace(for: subjectType, context: context)
        case .genericEnum(let tplDefId, _):
            guard let resolved = resolvedEnumCases else {
                return nil
            }
            var cases: [String: [PatternSpace]] = [:]
            for enumCase in resolved {
                cases[enumCase.name] = enumCase.parameters.map { PatternSpace.fullSpace(for: $0.type, context: context) }
            }
            return .enumCases(typeName: Type.spelling(tplDefId), cases: cases)
        case .bool:
            return .fullSpace(for: .bool, context: context)
        case .structure, .genericStruct:
            // A list is the one nominal whose shape a pattern can pin down by
            // length, so its space tracks lengths instead of demanding a
            // catchall outright.
            guard isStdListSubject(subjectType) else {
                return nil
            }
            return .listLengths(type: subjectType, coveredExact: [], coveredTailFrom: nil)
        default:
            return nil
        }
    }

    /// Whether the subject is std's `List[T]`. Declaration identity, never the
    /// spelling: a user type also called `List` is not one.
    private func isStdListSubject(_ type: Type) -> Bool {
        switch type {
        case .structure(let defId):
            return context.isStdNominal(defId, context.stdListTemplateDefId)
        case .genericStruct(let templateDefId, _):
            return context.isStdNominal(templateDefId, context.stdListTemplateDefId)
        default:
            return false
        }
    }

    /// Whether `subtract` can only approximate what this pattern covers.
    ///
    /// A weak binding always leaves the dead case behind, and a refutable list
    /// slot (`[1, ...]`) may match nothing at a length -- in both cases the
    /// space comes back unchanged without the pattern being unreachable.
    private func coverageIsApproximate(_ pattern: TypedPattern) -> Bool {
        switch pattern {
        case .weakBinding:
            return true
        case .integerLiteral, .floatLiteral, .stringLiteral, .comparisonPattern:
            // `subtract` deliberately claims nothing for these (one contiguous
            // range cannot hold "everything except a hole"), so an unchanged
            // space says nothing about the pattern being covered already.
            return true
        case .listPattern(let elements, _):
            return !elements.allSatisfy { $0.isIrrefutable }
        case .enumCase(_, _, let elements),
             .structPattern(_, let elements):
            return elements.contains { coverageIsApproximate($0) }
        case .andPattern(let left, let right),
             .orPattern(let left, let right):
            return coverageIsApproximate(left) || coverageIsApproximate(right)
        case .notPattern(let inner):
            return coverageIsApproximate(inner)
        default:
            return false
        }
    }

    /// Whether `subtract` can only over-claim what this pattern covers.
    ///
    /// The field-wise box subtraction loses the correlation between a
    /// constructor's fields -- `(true, true)` eaten field-wise eats
    /// `(true, *)` and `(*, true)` -- so a space that comes back unchanged may
    /// simply have been emptied early. Only a subtraction that is precise for
    /// this pattern and this space may stand as "already covered"; anything
    /// else contributes its (possibly over-claimed) reduction and draws no
    /// complaint. This is the gate `can_precisely_subtract_pattern` keeps in
    /// the bootstrap compiler, for the same reason.
    private func canPreciselySubtract(_ pattern: TypedPattern, space: PatternSpace, type: Type) -> Bool {
        switch pattern {
        case .wildcard, .variable:
            return true
        case .booleanLiteral:
            if case .boolValues = space {
                return true
            }
            return false
        case .integerLiteral, .floatLiteral, .stringLiteral, .nullLiteral, .comparisonPattern:
            // `subtract` claims nothing for these: an unchanged space says
            // nothing about the pattern being covered already.
            return false
        case .enumCase(let caseName, _, let elements):
            guard let caseFields = space.caseFieldSpaces(for: caseName, type: type, context: context) else {
                return false
            }
            if elements.allSatisfy({ isCatchallPattern($0) }) {
                return true
            }
            guard caseFields.count == elements.count else {
                return false
            }
            guard elements.filter({ !$0.isIrrefutable }).count <= 1 else {
                return false
            }
            for (field, element) in zip(caseFields, elements) {
                if !canPreciselySubtract(element, space: field, type: patternSpaceType(field)) {
                    return false
                }
            }
            return true
        case .orPattern(let left, let right):
            return canPreciselySubtract(left, space: space, type: type)
                && canPreciselySubtract(right, space: space, type: type)
        case .andPattern(let left, let right):
            return canPreciselySubtract(left, space: space, type: type)
                && canPreciselySubtract(right, space: space, type: type)
        default:
            return false
        }
    }

    /// The type a field space stands for, the recursion's subject type.
    private func patternSpaceType(_ space: PatternSpace) -> Type {
        switch space {
        case .full(let t):
            return t
        case .listLengths(let t, _, _):
            return t
        case .boolValues:
            return .bool
        default:
            return .void
        }
    }

    /// Check for unreachable patterns (patterns that can never match)
    private func checkUnreachablePatterns() throws {
        var catchallIndex: Int? = nil
        var catchallPattern: String? = nil
        var coveredTraitObjectTypes: Set<Type> = []
        var remainingFiniteSpace = initialFinitePatternSpace()
        var seenPatterns: Set<String> = []
        var previousIntegerPatterns: [TypedPattern] = []
        
        for (index, pattern) in patterns.enumerated() {
            let hasBindingLikeIdentity: Bool = {
                switch pattern {
                case .variable, .traitObjectType, .traitObjectTypeBinding:
                    return true
                default:
                    return false
                }
            }()
            if !hasBindingLikeIdentity {
                let patternDescription = pattern.description
                if seenPatterns.contains(patternDescription) {
                    throw SemanticError(
                        .generic("Duplicate pattern: '\(patternDescription)' already matched earlier"),
                        span: currentSpan
                    )
                }
                seenPatterns.insert(patternDescription)
            }

            // Check if we already have a catchall pattern
            if let catchallIdx = catchallIndex {
                throw SemanticError(
                    .unreachablePattern(
                        pattern: pattern.description,
                        reason: "already covered by '\(catchallPattern ?? "_")' at position \(catchallIdx + 1)"
                    ),
                    span: currentSpan
                )
            }
            if subjectType.isIntegerType,
               integerPatternsCoverDomain(previousIntegerPatterns) {
                throw SemanticError(
                    .unreachablePattern(
                        pattern: pattern.description,
                        reason: "already covered by previous patterns"
                    ),
                    span: currentSpan
                )
            }

            if let finiteSpace = remainingFiniteSpace {
                // `?name` is refutable (alive/dead); it always contributes the
                // alive case, so it is never "already covered" by earlier
                // patterns. It does not cover the dead case, so `_` after it
                // is reachable. A refutable list slot has the same shape, so
                // both are exempt from the "unchanged means covered" reading.
                let reduced = finiteSpace.subtract(pattern, type: subjectType, context: context)
                if coverageIsApproximate(pattern) {
                    remainingFiniteSpace = reduced
                } else if canPreciselySubtract(pattern, space: finiteSpace, type: subjectType),
                          reduced.structurallyEquals(finiteSpace) {
                    throw SemanticError(
                        .unreachablePattern(
                            pattern: pattern.description,
                            reason: "already covered by previous patterns"
                        ),
                        span: currentSpan
                    )
                } else {
                    remainingFiniteSpace = reduced
                }
            }
            
            // Check if this is a catchall pattern
            if isCatchallPattern(pattern) {
                catchallIndex = index
                catchallPattern = pattern.description
                continue
            }
            previousIntegerPatterns.append(pattern)

            let traitObjectTypesInPattern = collectTraitObjectTypes(pattern)
            if !traitObjectTypesInPattern.isEmpty {
                let alreadyCovered = traitObjectTypesInPattern.intersection(coveredTraitObjectTypes)
                if let repeated = alreadyCovered.first {
                    throw SemanticError(
                        .unreachablePattern(
                            pattern: pattern.description,
                            reason: "implementation type pattern '\(repeated)' is already covered"
                        ),
                        span: currentSpan
                    )
                }
                coveredTraitObjectTypes.formUnion(traitObjectTypesInPattern)
            }
        }
    }

    /// The trait-object types a pattern covers. Held as `Type`, not as a key
    /// string: `Type` is `Hashable` on identity (`stableHashKey`), while the
    /// message that reports a repeat names the type in display form. Keying
    /// this set on text is what made that report print the identity spelling.
    private func collectTraitObjectTypes(_ pattern: TypedPattern) -> Set<Type> {
        var types: Set<Type> = []
        collectTraitObjectTypes(pattern, into: &types)
        return types
    }
    
    private func isCatchallPattern(_ pattern: TypedPattern) -> Bool {
        switch pattern {
        case .wildcard, .variable:
            return true
        case .traitObjectType, .traitObjectTypeBinding:
            return false
        case .comparisonPattern:
            // Comparison patterns are not catchall - they only match values within the comparison
            return false
        case .andPattern(let left, let right):
            // And pattern is catchall only if both sub-patterns are catchall
            return isCatchallPattern(left) && isCatchallPattern(right)
        case .orPattern(let left, let right):
            // Or pattern is catchall if either sub-pattern is catchall
            return isCatchallPattern(left) || isCatchallPattern(right)
        case .notPattern:
            // Not patterns are never catchall (they exclude values)
            return false
        case .structPattern(_, let elements):
            // Struct pattern is catchall if all sub-patterns are catchall
            return elements.allSatisfy { isCatchallPattern($0) }
        case .restPattern:
            // A rest slot constrains nothing: like a wildcard, it swallows
            // whatever slots were not written.
            return true
        case .listPattern(let elements, _):
            // Only the bare rest marker `[...]` matches every list. A fixed
            // slot -- even an irrefutable one -- still constrains the length,
            // so `[_, ...]` misses `[]`.
            return elements.count == 1 && elements[0].isRestSlot
        default:
            return false
        }
    }
    
}


// MARK: - Exhaustiveness Checking

extension ExhaustivenessChecker {
    private struct IntegerCoverage {
        var hasLowerBound: Bool
        var lowerBound: Int64
        var hasUpperBound: Bool
        var upperBound: Int64

        var isEmpty: Bool {
            hasLowerBound && hasUpperBound && lowerBound > upperBound
        }

        func coversAllIntegers(bounds: (hasMin: Bool, min: Int64, hasMax: Bool, max: Int64)) -> Bool {
            guard !isEmpty else { return false }
            let lowerOK = bounds.hasMin
                ? (hasLowerBound && lowerBound <= bounds.min)
                : !hasLowerBound
            let upperOK = bounds.hasMax
                ? (hasUpperBound && upperBound >= bounds.max)
                : !hasUpperBound
            return lowerOK && upperOK
        }

        func intersecting(_ other: IntegerCoverage) -> IntegerCoverage {
            let nextHasLower = hasLowerBound || other.hasLowerBound
            let nextLower: Int64
            if hasLowerBound && other.hasLowerBound {
                nextLower = max(lowerBound, other.lowerBound)
            } else if hasLowerBound {
                nextLower = lowerBound
            } else {
                nextLower = other.lowerBound
            }

            let nextHasUpper = hasUpperBound || other.hasUpperBound
            let nextUpper: Int64
            if hasUpperBound && other.hasUpperBound {
                nextUpper = min(upperBound, other.upperBound)
            } else if hasUpperBound {
                nextUpper = upperBound
            } else {
                nextUpper = other.upperBound
            }

            return IntegerCoverage(
                hasLowerBound: nextHasLower,
                lowerBound: nextLower,
                hasUpperBound: nextHasUpper,
                upperBound: nextUpper
            )
        }

        func clamped(to bounds: (hasMin: Bool, min: Int64, hasMax: Bool, max: Int64)) -> IntegerCoverage {
            var result = self
            if bounds.hasMin && (!result.hasLowerBound || result.lowerBound < bounds.min) {
                result.hasLowerBound = true
                result.lowerBound = bounds.min
            }
            if bounds.hasMax && (!result.hasUpperBound || result.upperBound > bounds.max) {
                result.hasUpperBound = true
                result.upperBound = bounds.max
            }
            return result
        }

        func touchesOrOverlaps(_ other: IntegerCoverage) -> Bool {
            guard !isEmpty, !other.isEmpty else { return false }
            if !hasUpperBound || !other.hasLowerBound {
                return true
            }
            if upperBound == Int64.max {
                return true
            }
            return other.lowerBound <= upperBound + 1
        }

        func merged(with other: IntegerCoverage) -> IntegerCoverage {
            let nextHasLower = hasLowerBound && other.hasLowerBound
            let nextLower = nextHasLower ? min(lowerBound, other.lowerBound) : 0
            let nextHasUpper = hasUpperBound && other.hasUpperBound
            let nextUpper = nextHasUpper ? max(upperBound, other.upperBound) : 0
            return IntegerCoverage(
                hasLowerBound: nextHasLower,
                lowerBound: nextLower,
                hasUpperBound: nextHasUpper,
                upperBound: nextUpper
            )
        }
    }

    private func integerTypeBounds(_ type: Type) -> (hasMin: Bool, min: Int64, hasMax: Bool, max: Int64) {
        switch type {
        case .uint8, .wrappingUInt8:
            return (true, 0, true, 255)
        case .uint16, .wrappingUInt16:
            return (true, 0, true, 65535)
        case .uint32, .wrappingUInt32:
            return (true, 0, true, 4_294_967_295)
        case .uint64, .uint, .wrappingUInt64, .wrappingUInt:
            return (true, 0, false, 0)
        case .int8, .wrappingInt8:
            return (true, -128, true, 127)
        case .int16, .wrappingInt16:
            return (true, -32768, true, 32767)
        case .int32, .wrappingInt32:
            return (true, Int64(Int32.min), true, Int64(Int32.max))
        case .int64, .int, .wrappingInt64, .wrappingInt:
            return (true, Int64.min, true, Int64.max)
        default:
            return (false, 0, false, 0)
        }
    }

    private func baseIntegerCoverage(for pattern: TypedPattern) -> IntegerCoverage? {
        switch pattern {
        case .wildcard, .variable:
            return IntegerCoverage(hasLowerBound: false, lowerBound: 0, hasUpperBound: false, upperBound: 0)
        case .integerLiteral(let value):
            guard let parsed = Int64(value) else { return nil }
            return IntegerCoverage(hasLowerBound: true, lowerBound: parsed, hasUpperBound: true, upperBound: parsed)
        case .comparisonPattern(let op, let value):
            // A rune value is desugared to its code point, so it parses as an
            // integer; a float spelling never does, and a float comparison
            // contributes no coverage (there is no finite float domain).
            guard let parsed = Int64(value) else { return nil }
            switch op {
            case .greater:
                if parsed == Int64.max { return IntegerCoverage(hasLowerBound: true, lowerBound: 1, hasUpperBound: true, upperBound: 0) }
                return IntegerCoverage(hasLowerBound: true, lowerBound: parsed + 1, hasUpperBound: false, upperBound: 0)
            case .greaterEqual:
                return IntegerCoverage(hasLowerBound: true, lowerBound: parsed, hasUpperBound: false, upperBound: 0)
            case .less:
                if parsed == Int64.min { return IntegerCoverage(hasLowerBound: true, lowerBound: 1, hasUpperBound: true, upperBound: 0) }
                return IntegerCoverage(hasLowerBound: false, lowerBound: 0, hasUpperBound: true, upperBound: parsed - 1)
            case .lessEqual:
                return IntegerCoverage(hasLowerBound: false, lowerBound: 0, hasUpperBound: true, upperBound: parsed)
            }
        default:
            return nil
        }
    }

    private func integerCoverages(for pattern: TypedPattern) -> [IntegerCoverage] {
        if let coverage = baseIntegerCoverage(for: pattern) {
            return [coverage]
        }

        switch pattern {
        case .orPattern(let left, let right):
            return integerCoverages(for: left) + integerCoverages(for: right)
        case .andPattern(let left, let right):
            let leftCoverages = integerCoverages(for: left)
            let rightCoverages = integerCoverages(for: right)
            guard !leftCoverages.isEmpty, !rightCoverages.isEmpty else {
                return []
            }
            var intersections: [IntegerCoverage] = []
            for leftCoverage in leftCoverages {
                for rightCoverage in rightCoverages {
                    let intersection = leftCoverage.intersecting(rightCoverage)
                    if !intersection.isEmpty {
                        intersections.append(intersection)
                    }
                }
            }
            return intersections
        default:
            return []
        }
    }

    private func patternsCoverIntegerDomain() -> Bool {
        integerPatternsCoverDomain(patterns)
    }

    private func integerPatternsCoverDomain(_ sourcePatterns: [TypedPattern]) -> Bool {
        guard subjectType.isIntegerType else { return false }
        if sourcePatterns.contains(where: { isCatchallPattern($0) }) {
            return true
        }
        if sourcePatterns.contains(where: integerPatternIsTotal) {
            return true
        }

        let bounds = integerTypeBounds(subjectType)
        var intervals: [IntegerCoverage] = []

        for pattern in sourcePatterns {
            for coverage in integerCoverages(for: pattern) {
                let clamped = coverage.clamped(to: bounds)
                if !clamped.isEmpty {
                    intervals.append(clamped)
                }
            }
        }
        guard !intervals.isEmpty else { return false }
        intervals.sort { lhs, rhs in
            switch (lhs.hasLowerBound, rhs.hasLowerBound) {
            case (false, true):
                return true
            case (true, false):
                return false
            case (false, false):
                if lhs.hasUpperBound != rhs.hasUpperBound {
                    return lhs.hasUpperBound
                }
                return lhs.upperBound < rhs.upperBound
            case (true, true):
                if lhs.lowerBound != rhs.lowerBound {
                    return lhs.lowerBound < rhs.lowerBound
                }
                if lhs.hasUpperBound != rhs.hasUpperBound {
                    return !lhs.hasUpperBound
                }
                return lhs.upperBound < rhs.upperBound
            }
        }

        var merged: [IntegerCoverage] = []
        for interval in intervals {
            if let last = merged.last, last.touchesOrOverlaps(interval) {
                merged[merged.count - 1] = last.merged(with: interval)
            } else {
                merged.append(interval)
            }
        }

        return merged.contains { $0.coversAllIntegers(bounds: bounds) }
    }

    private func integerPatternIsTotal(_ pattern: TypedPattern) -> Bool {
        switch pattern {
        case .comparisonPattern(let op, let value):
            guard op == .lessEqual else {
                return false
            }
            switch subjectType {
            case .uint, .uint64, .wrappingUInt, .wrappingUInt64:
                return unsignedPatternLiteralValue(value) == UInt64.max
            default:
                return false
            }
        case .orPattern(let left, let right):
            return integerPatternIsTotal(left) || integerPatternIsTotal(right)
        case .andPattern(let left, let right):
            return integerPatternIsTotal(left) && integerPatternIsTotal(right)
        default:
            return false
        }
    }

    private func unsignedPatternLiteralValue(_ spelling: String) -> UInt64? {
        let cleaned = spelling.replacingOccurrences(of: "_", with: "")
        if cleaned.isEmpty || cleaned.hasPrefix("-") {
            return nil
        }
        if cleaned.hasPrefix("0x") || cleaned.hasPrefix("0X") {
            return UInt64(cleaned.dropFirst(2), radix: 16)
        }
        if cleaned.hasPrefix("0o") || cleaned.hasPrefix("0O") {
            return UInt64(cleaned.dropFirst(2), radix: 8)
        }
        if cleaned.hasPrefix("0b") || cleaned.hasPrefix("0B") {
            return UInt64(cleaned.dropFirst(2), radix: 2)
        }
        return UInt64(cleaned, radix: 10)
    }

    /// Check that all possible values are covered by the patterns
    private func subjectIsNonExhaustiveEnum() -> Bool {
        switch subjectType {
        case .`enum`(let defId):
            return context.getEnumNonExhaustive(defId)
        case .genericEnum(let templateDefId, _):
            return context.defIdMap
                .getGenericEnumTemplateInfo(templateDefId)?
                .isNonExhaustive ?? false
        default:
            return false
        }
    }

    private func checkExhaustiveness() throws {
        if var remaining = initialFinitePatternSpace() {
            for pattern in patterns {
                remaining = remaining.subtract(pattern, type: subjectType, context: context)
            }
            if !remaining.isEmpty {
                let typeName: String = {
                    switch subjectType {
                    case .`enum`(let defId):
                        return context.getName(defId) ?? subjectType.description
                    case .genericEnum(let tplDefId, _):
                        return Type.spelling(tplDefId)
                    case .bool:
                        return "Bool"
                    default:
                        return subjectType.description
                    }
                }()
                throw SemanticError(
                    .nonExhaustiveMatch(type: typeName, missing: remaining.missingCases()),
                    span: currentSpan
                )
            }
            return
        }

        // Check if we have a catchall pattern (wildcard or variable binding)
        let hasCatchall = patterns.contains { isCatchallPattern($0) }
        
        // Handle different types
        switch subjectType {
        case .`enum`(let defId):
            let typeName = context.getName(defId) ?? subjectType.description
            let cases = context.getEnumCases(defId) ?? []
            try checkEnumExhaustiveness(typeName: typeName, cases: cases, hasCatchall: hasCatchall)
            
        case .genericEnum(let tplDefId, _):
            // Use resolved cases if available
            if let resolved = resolvedEnumCases {
                try checkEnumExhaustiveness(typeName: Type.spelling(tplDefId), cases: resolved, hasCatchall: hasCatchall)
            } else if hasCatchall {
                // If we have a catchall, it's exhaustive
                return
            } else {
                // Can't check without resolved cases, require catchall
                throw SemanticError(
                    .missingCatchallPattern(type: subjectType.description),
                    span: currentSpan
                )
            }
            
        case .bool:
            try checkBoolExhaustiveness(hasCatchall: hasCatchall)
            
        case .int, .int8, .int16, .int32, .int64,
             .uint, .uint8, .uint16, .uint32, .uint64,
             .wrappingInt, .wrappingInt8, .wrappingInt16, .wrappingInt32, .wrappingInt64,
             .wrappingUInt, .wrappingUInt8, .wrappingUInt16, .wrappingUInt32, .wrappingUInt64,
             .float32, .float64:
            if subjectType.isIntegerType {
                if patternsCoverIntegerDomain() {
                    return
                }
            }

            // Numeric types have infinite domain unless integer comparison patterns fully cover them.
            if !hasCatchall {
                throw SemanticError(
                    .missingCatchallPattern(type: subjectType.description),
                    span: currentSpan
                )
            }
            
        case .structure(let defId):
            // Struct types require catchall (can't enumerate all values)
            if !hasCatchall {
                let name = context.getName(defId) ?? subjectType.description
                throw SemanticError(
                    .missingCatchallPattern(type: name),
                    span: currentSpan
                )
            }
            
        default:
            // For other types (String, etc.), require catchall
            if !hasCatchall && !isStringType(subjectType) {
                throw SemanticError(
                    .missingCatchallPattern(type: subjectType.description),
                    span: currentSpan
                )
            } else if isStringType(subjectType) && !hasCatchall {
                throw SemanticError(
                    .missingCatchallPattern(type: "String"),
                    span: currentSpan
                )
            }
        }
    }
    
    private func checkEnumExhaustiveness(typeName: String, cases: [EnumCase], hasCatchall: Bool) throws {
        if hasCatchall {
            return // Catchall covers everything
        }
        
        // Collect all covered case names (including from or patterns)
        var coveredCases: Set<String> = []
        for pattern in patterns {
            collectEnumCasesFromPattern(pattern, into: &coveredCases)
        }
        
        // Find missing cases
        let allCaseNames = Set(cases.map { $0.name })
        let missingCases = allCaseNames.subtracting(coveredCases)
        
        if !missingCases.isEmpty {
            let sortedMissing = missingCases.sorted().map { ".\($0)" }
            throw SemanticError(
                .nonExhaustiveMatch(type: typeName, missing: sortedMissing),
                span: currentSpan
            )
        }
    }
    
    /// Recursively collect enum case names from a pattern, handling or patterns
    private func collectEnumCasesFromPattern(_ pattern: TypedPattern, into coveredCases: inout Set<String>) {
        switch pattern {
        case .enumCase(let caseName, _, _):
            coveredCases.insert(caseName)
        case .orPattern(let left, let right):
            // Recursively collect from both sides of or pattern
            collectEnumCasesFromPattern(left, into: &coveredCases)
            collectEnumCasesFromPattern(right, into: &coveredCases)
        default:
            break
        }
    }

    private func collectTraitObjectTypes(_ pattern: TypedPattern, into types: inout Set<Type>) {
        switch pattern {
        case .traitObjectType(let targetType):
            types.insert(targetType)
        case .traitObjectTypeBinding(_, let targetType):
            types.insert(targetType)
        case .orPattern(let left, let right):
            collectTraitObjectTypes(left, into: &types)
            collectTraitObjectTypes(right, into: &types)
        default:
            break
        }
    }
    
    private func checkBoolExhaustiveness(hasCatchall: Bool) throws {
        if hasCatchall {
            return
        }
        
        // Collect covered boolean values
        var coveredValues: Set<Bool> = []
        for pattern in patterns {
            if case .booleanLiteral(let value) = pattern {
                coveredValues.insert(value)
            }
        }
        
        // Check if both true and false are covered
        let missingValues = Set([true, false]).subtracting(coveredValues)
        
        if !missingValues.isEmpty {
            let sortedMissing = missingValues.map { String($0) }.sorted()
            throw SemanticError(
                .nonExhaustiveMatch(type: "Bool", missing: sortedMissing),
                span: currentSpan
            )
        }
    }
    
    /// Std's `String`, by declaration identity -- string patterns get their own
    /// exhaustiveness rule, and it must not apply to a user type of the same name.
    private func isStringType(_ type: Type) -> Bool {
        return context.isStdNominalType(type, context.stdStringDefId)
    }
}
