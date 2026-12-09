// ParserPatterns.swift
// Pattern parsing methods for the Koral compiler Parser

/// Extension containing all pattern parsing methods
extension Parser {
  
  // MARK: - Pattern Parsing

  /// Parse pattern (entry point) - supports combinators with precedence: not > and > or
  func parsePattern() throws -> PatternNode {
    return try parseOrPattern()
  }

  /// Parse a single primary pattern without `and`/`or`/`not` combinators.
  /// Used by `is`/`is not` expressions where `and`/`or`/`not` should be treated
  /// as expression-level logical operators, not pattern combinators.
  func parseSinglePattern() throws -> PatternNode {
    return try parsePrimaryPattern()
  }

  /// Parse a single pattern argument, which may be a named pattern (label = pattern) or positional (pattern).
  private func parsePatternArgument() throws -> PatternArg {
    // The rest marker is a slot of its own: it is never labeled (there is no
    // field for the swallowed slots to land on) and never a full pattern.
    if currentToken === .ellipsis {
      return PatternArg(label: nil, pattern: try parseRestPatternSlot())
    }
    if let name = currentLabeledArgumentName(allowUnderscore: false) {
      // `label = ...` has no meaning -- the rest marker swallows unnamed slots.
      // The labelled path below treats every failure as a failed lookahead and
      // falls through, so reject this one before entering it.
      let probeState = lexer.saveState()
      let probeToken = currentToken
      try match(.identifier(name))
      try match(.equal)
      let labeledRest = currentToken === .ellipsis
      lexer.restoreState(probeState)
      currentToken = probeToken
      if labeledRest {
        throw ParserError.rejectedConstruct(
          span: currentSpan,
          message: "Rest pattern cannot be labeled"
        )
      }

      let savedState = lexer.saveState()
      let savedToken = currentToken
      do {
        try match(.identifier(name))
        try match(.equal)
        let pattern = try parsePattern()
        return PatternArg(label: name, pattern: pattern)
      } catch {
        lexer.restoreState(savedState)
        currentToken = savedToken
      }
    }
    // Parse as positional pattern
    let pattern = try parsePattern()
    return PatternArg(label: nil, pattern: pattern)
  }

  /// Parse the rest marker `...` as one slot of an element list. It swallows
  /// zero or more of the remaining slots and never binds, so anything that
  /// looks like a name after it is a mistake worth naming.
  private func parseRestPatternSlot() throws -> PatternNode {
    let startSpan = currentSpan
    try match(.ellipsis)
    if case .identifier = currentToken {
      throw ParserError.rejectedConstruct(
        span: currentSpan,
        message: "Rest pattern cannot bind a name"
      )
    }
    return .restPattern(span: startSpan)
  }
  
  /// Parse or pattern (lowest precedence)
  private func parseOrPattern() throws -> PatternNode {
    let startSpan = currentSpan
    var left = try parseAndPattern()

    if currentToken === .pipe {
      throw ParserError.rejectedConstruct(
        span: currentSpan,
        message: "Pattern separator '|' is not supported; use 'or'"
      )
    }
    
    while currentToken === .orKeyword {
      try match(.orKeyword)
      let right = try parseAndPattern()
      left = .orPattern(left: left, right: right, span: startSpan)
    }
    
    return left
  }
  
  /// Parse and pattern
  private func parseAndPattern() throws -> PatternNode {
    let startSpan = currentSpan
    var left = try parseNotPattern()
    
    while currentToken === .andKeyword {
      try match(.andKeyword)
      let right = try parseNotPattern()
      left = .andPattern(left: left, right: right, span: startSpan)
    }
    
    return left
  }
  
  /// Parse not pattern (highest precedence among combinators)
  private func parseNotPattern() throws -> PatternNode {
    let startSpan = currentSpan
    
    if currentToken === .notKeyword {
      try match(.notKeyword)
      let pattern = try parseNotPattern()  // Right-associative
      return .notPattern(pattern: pattern, span: startSpan)
    }
    
    return try parsePrimaryPattern()
  }
  
  /// Parse primary pattern (literals, wildcards, variables, enum cases, comparison patterns)
  private func parsePrimaryPattern() throws -> PatternNode {
    let startSpan = currentSpan

    if currentToken === .equalEqual || currentToken === .notEqual {
      let negated = currentToken === .notEqual
      try match(currentToken)
      var isNegative = false
      if currentToken === .minus {
        try match(.minus)
        isNegative = true
      }

      let operand: PatternNode
      switch currentToken {
      case .identifier(let name):
        if isNegative {
          throw ParserError.rejectedConstruct(
            span: currentSpan,
            message: "Expected integer or float literal after '-'")
        }
        if !isValidVariableName(name) {
          throw ParserError.invalidVariableName(span: currentSpan, name: name)
        }
        try match(.identifier(name))
        return .compileTimeLiteralPattern(
          name: name, negated: negated, span: startSpan)
      case .integer(let value):
        try match(.integer(value))
        operand = isNegative
          ? .negativeIntegerLiteral(value: value, span: startSpan)
          : .integerLiteral(value: value, span: startSpan)
      case .float(let value):
        try match(.float(value))
        operand = .floatLiteral(
          value: isNegative ? "-\(value)" : value, span: startSpan)
      case .bool(let value):
        if isNegative {
          throw ParserError.rejectedConstruct(
            span: currentSpan,
            message: "Expected integer or float literal after '-'")
        }
        try match(.bool(value))
        operand = .booleanLiteral(value: value, span: startSpan)
      case .string(let value):
        if isNegative {
          throw ParserError.rejectedConstruct(
            span: currentSpan,
            message: "Expected integer or float literal after '-'")
        }
        try match(.string(value))
        operand = .stringLiteral(value: value, span: startSpan)
      case .rune(let value):
        if isNegative {
          throw ParserError.rejectedConstruct(
            span: currentSpan,
            message: "Expected integer or float literal after '-'")
        }
        try match(.rune(value))
        operand = .runeLiteral(value: value, span: startSpan)
      case .nullLiteral:
        if isNegative {
          throw ParserError.rejectedConstruct(
            span: currentSpan,
            message: "Expected integer or float literal after '-'")
        }
        try match(.nullLiteral)
        operand = .nullLiteral(span: startSpan)
      default:
        throw ParserError.rejectedConstruct(
          span: currentSpan,
          message: "Expected literal or #let name in equality pattern")
      }
      return negated
        ? .notPattern(pattern: operand, span: startSpan)
        : operand
    }

    // The rest marker is only ever a slot of a list / enum-case / struct /
    // tuple element list, where it swallows the slots that were not written.
    // Everywhere else -- a whole arm, an `is` subject, `not ...`, a lone
    // `( ... )` -- there is no element list to swallow, so it is a mistake.
    if currentToken === .ellipsis {
      throw ParserError.rejectedConstruct(
        span: currentSpan,
        message: "Rest pattern must be inside a list, enum, struct, or tuple pattern"
      )
    }

    // Comparison patterns: > n, < n, >= n, <= n
    if currentToken === .greater || currentToken === .less ||
       currentToken === .greaterEqual || currentToken === .lessEqual {
      let op: ComparisonPatternOperator
      switch currentToken {
      case .greater:
        op = .greater
        try match(.greater)
      case .less:
        op = .less
        try match(.less)
      case .greaterEqual:
        op = .greaterEqual
        try match(.greaterEqual)
      case .lessEqual:
        op = .lessEqual
        try match(.lessEqual)
      default:
        fatalError("Unreachable")
      }
      
      // Comparison operand: an integer, float, or rune literal. A sign folds
      // into a numeric value; a rune is never negative.
      var isNegative = false
      if currentToken === .minus {
        try match(.minus)
        isNegative = true
      }

      switch currentToken {
      case .integer(let v):
        try match(.integer(v))
        return .comparisonPattern(
          operator: op,
          value: isNegative ? "-\(v)" : v,
          valueKind: .integer,
          span: startSpan
        )
      case .float(let v):
        try match(.float(v))
        return .comparisonPattern(
          operator: op,
          value: isNegative ? "-\(v)" : v,
          valueKind: .float,
          span: startSpan
        )
      case .rune(let v):
        if isNegative {
          throw ParserError.rejectedConstruct(
            span: currentSpan,
            message: "Expected integer or float literal after '-'"
          )
        }
        try match(.rune(v))
        return .comparisonPattern(operator: op, value: v, valueKind: .rune, span: startSpan)
      case .identifier(let name):
        if isNegative {
          throw ParserError.rejectedConstruct(
            span: currentSpan,
            message: "Expected integer or float literal after '-'")
        }
        if !isValidVariableName(name) {
          throw ParserError.invalidVariableName(span: currentSpan, name: name)
        }
        try match(.identifier(name))
        return .comparisonPattern(
          operator: op, value: name, valueKind: .compileTimeLiteral,
          span: startSpan)
      default:
        throw ParserError.rejectedConstruct(
          span: currentSpan,
          message: "Expected integer, float, rune literal, or #let name in comparison pattern"
        )
      }
    }

    // Negative numeric literal pattern: -n, -1.5
    if currentToken === .minus {
      try match(.minus)
      if case .float(let v) = currentToken {
        try match(.float(v))
        return .floatLiteral(value: "-\(v)", span: startSpan)
      }
      guard case .integer(let v) = currentToken else {
        throw ParserError.rejectedConstruct(
          span: currentSpan,
          message: "Expected integer or float literal after '-'"
        )
      }
      try match(.integer(v))
      return .negativeIntegerLiteral(value: v, span: startSpan)
    }
    
    // Range pattern error - no longer supported
    if currentToken === .range || currentToken === .rangeLess {
      throw ParserError.rejectedConstruct(
        span: currentSpan,
        message: "Range patterns are no longer supported. Use comparison patterns instead (e.g., > 5 and < 10)."
      )
    }
    
    // Integer literal pattern
    if case .integer(let v) = currentToken {
      try match(.integer(v))
      
      // Check for range operator - error if found
      if currentToken === .range || currentToken === .rangeLess ||
        currentToken === .lessRange || currentToken === .lessRangeLess {
        throw ParserError.rejectedConstruct(
          span: currentSpan,
          message: "Range patterns are no longer supported. Use comparison patterns instead (e.g., >= \(v) and < end)."
        )
      }
      
      return .integerLiteral(value: v, span: startSpan)
    }

    // Float literal pattern: 1.5, 1e-3
    if case .float(let v) = currentToken {
      try match(.float(v))
      return .floatLiteral(value: v, span: startSpan)
    }
    
    // Boolean literal pattern
    if case .bool(let v) = currentToken {
      try match(.bool(v))
      return .booleanLiteral(value: v, span: startSpan)
    }

    // Null pointer literal pattern
    if currentToken === .nullLiteral {
      try match(.nullLiteral)
      return .nullLiteral(span: startSpan)
    }

    // Identifier pattern (wildcard, variable binding, or struct destructuring)
    if case .identifier(let name) = currentToken {
      if name == "_" {
        try match(.identifier(name))
        return .wildcard(span: startSpan)
      }
      try match(.identifier(name))

      // Type pattern binding: `name: TypeName`
      if currentToken === .colon {
        try match(.colon)
        let targetNode = try parseType()
        let span = SourceSpan(start: startSpan.start, end: currentSpan.end)
        return .traitObjectTypeBinding(name: name, mutable: false, targetType: targetNode, span: span)
      }
      
      // Struct destructuring pattern: TypeName(pattern1, pattern2, ...)
      if currentToken === .leftParen, isValidTypeName(name) {
        var args: [PatternArg] = []
        try match(.leftParen)
        while currentToken !== .rightParen {
          args.append(try parsePatternArgument())
          if currentToken === .comma {
            try match(.comma)
          } else if currentToken !== .rightParen {
            throw ParserError.rejectedConstruct(
              span: currentSpan,
              message: "Expected ',' or ')' in struct pattern argument list"
            )
          }
        }
        try match(.rightParen)
        try checkRestSlots(args.map { $0.pattern }, restMustStandAlone: true)
        return .structPattern(typeName: name, elements: args, span: startSpan)
      }

      // Bare type name pattern (no binding): e.g., `err is ProbeIoError`
      if isValidTypeName(name) {
        let targetNode: TypeNode
        if currentToken === .leftBracket {
          targetNode = .generic(
            base: name,
            args: try parseTypeListInBrackets(),
            span: SourceSpan(start: startSpan.start, end: currentSpan.end)
          )
        } else {
          targetNode = .identifier(name, span: startSpan)
        }
        let span = SourceSpan(start: startSpan.start, end: currentSpan.end)
        return .traitObjectType(targetType: targetNode, span: span)
      }

      if !isValidVariableName(name) {
        throw ParserError.invalidVariableName(span: startSpan, name: name)
      }

      return .variable(name: name, mutable: false, span: startSpan)
    }
    
    // String literal pattern
    if case .string(let str) = currentToken {
      try match(.string(str))
      return .stringLiteral(value: str, span: startSpan)
    }
    
    // Rune literal pattern
    if case .rune(let str) = currentToken {
      try match(.rune(str))
      return .runeLiteral(value: str, span: startSpan)
    }
    
    // Mutable variable binding pattern
    if currentToken === .mutableKeyword {
      try match(.mutableKeyword)
      guard case .identifier(let name) = currentToken else {
        throw ParserError.expectedIdentifier(span: currentSpan, got: currentToken.description, context: "mutable pattern variable")
      }
      if !isValidVariableName(name) {
        throw ParserError.invalidVariableName(span: currentSpan, name: name)
      }
      try match(.identifier(name))

      // Type pattern binding: `mutable name: TypeName`.
      // (`guide/grammar.bnf` <trait-object-type-binding-pattern>.)
      if currentToken === .colon {
        try match(.colon)
        let targetNode = try parseType()
        let span = SourceSpan(start: startSpan.start, end: currentSpan.end)
        return .traitObjectTypeBinding(name: name, mutable: true, targetType: targetNode, span: span)
      }

      return .variable(name: name, mutable: true, span: startSpan)
    }
    
    // Enum case pattern
    if currentToken === .dot {
      try match(.dot)
      guard case .identifier(let name) = currentToken else {
        throw ParserError.expectedIdentifier(span: currentSpan, got: currentToken.description, context: "enum case pattern")
      }
      if !isValidTypeName(name) {
        throw ParserError.invalidEnumCaseName(span: currentSpan, name: name)
      }
      try match(.identifier(name))
      var args: [PatternArg] = []
      try match(.leftParen)
      while currentToken !== .rightParen {
        args.append(try parsePatternArgument())
        if currentToken === .comma {
          try match(.comma)
        } else if currentToken !== .rightParen {
          throw ParserError.rejectedConstruct(
            span: currentSpan,
            message: "Expected ',' or ')' in enum case pattern argument list"
          )
        }
      }
      try match(.rightParen)
      try checkRestSlots(args.map { $0.pattern }, restMustStandAlone: true)
      return .enumCase(caseName: name, elements: args, span: startSpan)
    }
    // List destructuring pattern: `[a, b]` against a `List[T]`. A rest slot
    // turns the exact length into a lower bound.
    if currentToken === .leftBracket {
      try match(.leftBracket)
      var elements: [PatternNode] = []
      while currentToken !== .rightBracket {
        elements.append(try parsePatternSlot())
        if currentToken === .comma {
          try match(.comma)
        } else if currentToken !== .rightBracket {
          throw ParserError.rejectedConstruct(
            span: currentSpan,
            message: "Expected ',' or ']' in list pattern"
          )
        }
      }
      try match(.rightBracket)
      try checkRestSlots(elements, restMustStandAlone: false)
      return .listPattern(elements: elements, span: startSpan)
    }

    // `(p, q, ...)` is a TUPLE pattern: positional destructuring of a struct
    // with exactly that many fields, in declaration order. There must be at
    // least two slots -- `(` never groups a single pattern. `Pair` is
    // destructured this way too -- it is simply a two-field struct.
    if currentToken === .leftParen {
      try match(.leftParen)
      let first = try parsePatternSlot()
      if currentToken === .comma {
        var elements: [PatternNode] = [first]
        while currentToken === .comma {
          try match(.comma)
          // A trailing comma is allowed: `(a, b,)`.
          if currentToken === .rightParen { break }
          elements.append(try parsePatternSlot())
        }
        try match(.rightParen)
        try checkRestSlots(elements, restMustStandAlone: true)
        return .tuplePattern(elements: elements.map { PatternArg(label: nil, pattern: $0) }, span: startSpan)
      }
      // `(` in pattern position opens a tuple; a comma marks even the
      // one-slot form `(p,)`. A lone parenthesized pattern groups nothing.
      throw ParserError.rejectedConstruct(
        span: startSpan,
        message: "A parenthesized pattern groups nothing; `(` starts a tuple pattern, and a comma marks a one-slot tuple as `(p,)`. Under 'is', combine tests with 'or is' / 'and is'"
      )
    }

    throw ParserError.unexpectedToken(span: currentSpan, got: currentToken.description)
  }

  /// Parse one slot of an element list: a sub-pattern, or the rest marker `...`.
  private func parsePatternSlot() throws -> PatternNode {
    if currentToken === .ellipsis {
      return try parseRestPatternSlot()
    }
    return try parsePattern()
  }

  /// Whether a rest slot may share its element list with other slots.
  ///
  /// In a LIST element list `...` swallows the unwritten middle, so it sits
  /// among the written slots. In a fixed-arity element list -- struct, enum
  /// case, tuple -- it is whole-list elision and nothing else, so it must be
  /// the only slot: the fields it would ignore are named by the declaration,
  /// and `...` has no per-field opinion to offer.
  private func checkRestSlots(_ elements: [PatternNode], restMustStandAlone: Bool) throws {
    var seen = false
    for element in elements {
      if case .restPattern = element {
        if restMustStandAlone, elements.count > 1 {
          throw ParserError.rejectedConstruct(
            span: element.span,
            message: "Rest pattern must be the only slot in a struct, enum or tuple pattern; use '_' for the other fields"
          )
        }
        if seen {
          throw ParserError.rejectedConstruct(
            span: element.span,
            message: "Only one rest pattern is allowed per element list"
          )
        }
        seen = true
      }
    }
  }
}
