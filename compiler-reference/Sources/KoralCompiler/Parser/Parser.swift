// Parser class
public class Parser {
  let lexer: Lexer
  var currentToken: Token

  /// "TraitName#methodName#paramName" keys whose default came from a trait
  /// method signature.
  public var traitDeclaredParameterDefaults: Set<String> = []
  nonisolated(unsafe) public static var allTraitDeclaredParameterDefaults: Set<String> = []

  /// "methodName#paramName" keys whose default came from a `given` method
  /// implementation (including non-trait `given` blocks).
  public var implDeclaredParameterDefaults: Set<String> = []

  /// Extra statements produced while parsing a `let` with nested tuple
  /// destructuring. They are spliced into the enclosing statement list after
  /// the statement that produced them.
  var pendingStatements: [StatementNode] = []

  nonisolated(unsafe) public static var allImplDeclaredParameterDefaults: Set<String> = []

  /// The build target's condition atoms (cffi-design.md §D) — what `#if`
  /// branches are selected against. `""` matches no condition.
  var targetOS: String
  var targetArch: String
  /// Whether this file belongs to the root target of a test compilation.
  var testMode: Bool
  /// Stable package-relative spelling injected into `#expect`.
  var testSourceFile: String?
  var parsingTestDeclaration = false
  var testForbiddenModifiers: [String] = []

  public init(
    lexer: Lexer,
    targetOS: String = "",
    targetArch: String = "",
    testMode: Bool = false,
    testSourceFile: String? = nil
  ) {
    self.lexer = lexer
    self.currentToken = .bof
    self.targetOS = targetOS
    self.targetArch = targetArch
    self.testMode = testMode
    self.testSourceFile = testSourceFile
  }
  
  /// Get the current token's source span
  var currentSpan: SourceSpan {
    lexer.tokenSpan
  }
  
  /// Get a source span at the current location
  var currentLocation: SourceSpan {
    SourceSpan(location: lexer.currentLocation)
  }

  // Match current token type
  func match(_ expected: Token) throws {
    if currentToken === expected {
      currentToken = try lexer.getNextToken()
    } else {
      throw ParserError.unexpectedToken(
        span: currentSpan,
        got: currentToken.description,
        expected: "'\(expected.description)'"
      )
    }
  }
  


  /// Require an explicit semicolon. No implicit newline-based termination.
  func requireSemicolon() throws {
    if currentToken === .semicolon {
      try match(.semicolon)
    } else {
      throw ParserError.unexpectedToken(span: currentSpan, got: currentToken.description, expected: "';'")
    }
  }


  // Parse program
  public func parse() throws -> ASTNode {
    self.currentToken = try self.lexer.getNextToken()
    // `#if` items parse into their own tree; the partition rule sees every
    // branch, then the build target selects one side of each construct
    // (cffi-design.md §D). The public AST only ever sees the survivors.
    let items = try parseBuildItemList(inBlock: false)
    try checkBuildCondPartitions(items)
    return .program(globalNodes: selectBuildDecls(items))
  }
  
  // MARK: - Statement Parsing

  // Parse statement
  func statement() throws -> StatementNode {
    let startSpan = currentSpan

    switch currentToken {
    case .letKeyword:
      let decl = try variableDeclaration()
      try requireSemicolon()
      return decl
    case .returnKeyword:
      try match(.returnKeyword)
      if currentToken === .semicolon {
        try requireSemicolon()
        return .return(value: nil, span: startSpan)
      }
      let value = try expression()
      try requireSemicolon()
      return .return(value: value, span: startSpan)
    case .breakKeyword:
      try match(.breakKeyword)
      try requireSemicolon()
      return .break(span: startSpan)
    case .continueKeyword:
      try match(.continueKeyword)
      try requireSemicolon()
      return .continue(span: startSpan)
    case .deferKeyword:
      try match(.deferKeyword)
      let expr = try expression()
      try requireSemicolon()
      return .deferStatement(expression: expr, span: startSpan)
    default:
      let expr = try expression()

      if currentToken === .equal {
        try match(.equal)
        let value = try expression()
        try requireSemicolon()
        return .assignment(target: expr, operator: nil, value: value, span: startSpan)
      } else if let op = getCompoundAssignmentOperator(currentToken) {
        try match(currentToken)
        let value = try expression()
        try requireSemicolon()
        return .assignment(
          target: expr, operator: op, value: value, span: startSpan)
      }
      try requireSemicolon()
      return .expression(expr, span: startSpan)
    }
  }

  private func getCompoundAssignmentOperator(_ token: Token) -> CompoundAssignmentOperator? {
    switch token {
    case .plusEqual: return .plus
    case .minusEqual: return .minus
    case .multiplyEqual: return .multiply
    case .divideEqual: return .divide
    case .remainderEqual: return .remainder
    case .ampersandEqual: return .bitwiseAnd
    case .pipeEqual: return .bitwiseOr
    case .caretEqual: return .bitwiseXor
    case .leftShiftEqual: return .shiftLeft
    case .rightShiftEqual: return .shiftRight
    default: return nil
    }
  }

  func parseLetContent() throws -> (
    name: String, type: TypeNode?, value: ExpressionNode, mutable: Bool
  ) {
    try match(.letKeyword)
    var mutable = false
    if currentToken === .mutableKeyword {
      try match(.mutableKeyword)
      mutable = true
    }
    guard case .identifier(let name) = currentToken else {
      throw ParserError.expectedIdentifier(span: currentSpan, got: currentToken.description, context: "let declaration")
    }

    if !isValidVariableName(name) {
      throw ParserError.invalidVariableName(span: currentSpan, name: name)
    }

    try match(.identifier(name))

    var type: TypeNode? = nil
    if currentToken === .colon {
      try match(.colon)
      type = try parseType()
    }

    try match(.equal)
    let value = try expression()
    return (name, type, value, mutable)
  }

  // Parse variable declaration or tuple destructuring
  private func variableDeclaration() throws -> StatementNode {
    // Record the span at the start of the declaration (at 'let' keyword)
    let startSpan = currentSpan
    try match(.letKeyword)

    // After 'let', if we see '(' it's tuple destructuring: let (a, b, c) = expr
    if currentToken === .leftParen {
      return try parseTupleVariableDeclaration(startSpan: startSpan)
    }

    // Normal variable declaration: let [mutable] name [Type] = expr
    var mutable = false
    if currentToken === .mutableKeyword {
      try match(.mutableKeyword)
      mutable = true
    }
    guard case .identifier(let name) = currentToken else {
      throw ParserError.expectedIdentifier(span: currentSpan, got: currentToken.description, context: "let declaration")
    }

    if !isValidVariableName(name) {
      throw ParserError.invalidVariableName(span: currentSpan, name: name)
    }

    try match(.identifier(name))

    var type: TypeNode? = nil
    if currentToken === .colon {
      try match(.colon)
      type = try parseType()
    }

    try match(.equal)
    let value = try expression()

    return .variableDeclaration(
      name: name, type: type, value: value, mutable: mutable, span: startSpan)
  }

  /// Parse tuple destructuring: `let (binding1, binding2, ...) = expr`
  /// Each binding is: `_` | `[mutable] name [Type]` | `( nested, ... )`.
  /// A comma marks the tuple, so `(binding,)` is the one-slot form. Nested
  /// slots expand to extra flat tuple lets of
  /// synthetic temps, spliced into the enclosing statement list.
  private func parseTupleVariableDeclaration(startSpan: SourceSpan) throws -> StatementNode {
    try match(.leftParen)

    var bindings: [PairBindingElement] = [try parsePairBindingElement()]
    // A comma is what distinguishes the tuple from a parenthesized binding.
    guard currentToken === .comma else {
      throw ParserError.rejectedConstruct(
        span: currentSpan, message: "Expected ',' in tuple let statement")
    }
    try match(.comma)
    while currentToken !== .rightParen {
      bindings.append(try parsePairBindingElement())
      if currentToken === .comma {
        try match(.comma)
      } else {
        break
      }
    }

    guard currentToken === .rightParen else {
      throw ParserError.rejectedConstruct(
        span: currentSpan, message: "Expected ')' in tuple let statement")
    }
    try match(.rightParen)
    try match(.equal)

    let value = try expression()

    let (flat, extras) = flattenNestedBindings(bindings)
    for (extraBindings, tempName) in extras {
      pendingStatements.append(
        .tupleVariableDeclaration(
          bindings: extraBindings,
          value: .identifier(tempName, span: startSpan),
          span: startSpan
        )
      )
    }
    return .tupleVariableDeclaration(bindings: flat, value: value, span: startSpan)
  }

  /// Expand nested tuple-binding slots into a flat binding list plus the extra
  /// `let (..) = temp;` destructurings they imply.
  func flattenNestedBindings(
    _ bindings: [PairBindingElement]
  ) -> (flat: [PairBindingElement], extras: [([PairBindingElement], String)]) {
    var flat: [PairBindingElement] = []
    var extras: [([PairBindingElement], String)] = []
    for binding in bindings {
      if let children = binding.nested {
        let tempName =
          "__koral_nslot_\(binding.span.start.line)_\(binding.span.start.column)"
        flat.append(
          PairBindingElement(
            name: tempName, type: nil, mutable: false, isDiscard: false, span: binding.span)
        )
        let childFlattened = flattenNestedBindings(children)
        extras.append((childFlattened.flat, tempName))
        extras.append(contentsOf: childFlattened.extras)
      } else {
        flat.append(binding)
      }
    }
    return (flat, extras)
  }

  /// Parse a single binding element inside pair destructuring:
  /// `_` | `[mutable] name [Type]` | `( nested, ... )`
  private func parsePairBindingElement() throws -> PairBindingElement {
    let elemSpan = currentSpan

    // Nested tuple binding: `(a, (b, c))`. `(x)` is not a binding, while
    // `(x,)` is the one-slot tuple form.
    if currentToken === .leftParen {
      try match(.leftParen)
      var children: [PairBindingElement] = [try parsePairBindingElement()]
      guard currentToken === .comma else {
        throw ParserError.rejectedConstruct(
          span: currentSpan, message: "Expected ',' in tuple binding")
      }
      try match(.comma)
      while currentToken !== .rightParen {
        children.append(try parsePairBindingElement())
        if currentToken === .comma {
          try match(.comma)
        } else {
          break
        }
      }
      try match(.rightParen)
      return PairBindingElement(
        name: "_", type: nil, mutable: false, isDiscard: true, span: elemSpan,
        nested: children)
    }

    // Check for wildcard
    if case .identifier("_") = currentToken {
      try match(.identifier("_"))
      return PairBindingElement(name: "_", type: nil, mutable: false, isDiscard: true, span: elemSpan)
    }

    // Check for mutable
    var mutable = false
    if currentToken === .mutableKeyword {
      try match(.mutableKeyword)
      mutable = true
    }

    // Expect identifier
    guard case .identifier(let name) = currentToken else {
      throw ParserError.expectedIdentifier(span: currentSpan, got: currentToken.description, context: "pair let binding")
    }

    if !isValidVariableName(name) {
      throw ParserError.invalidVariableName(span: currentSpan, name: name)
    }

    try match(.identifier(name))

    // Optional type annotation: `name: Type`
    var type: TypeNode? = nil
    if currentToken === .colon {
      try match(.colon)
      type = try parseType()
    }

    return PairBindingElement(name: name, type: type, mutable: mutable, isDiscard: false, span: elemSpan)
  }

  // MARK: - Default Value Parsing

  /// Parse a default value literal for a named parameter.
  /// Supported values: a closed literal, a #let name, an empty collection
  /// ([]), or a full-range (..).
  /// A leading `-` is accepted for numeric literals (`x: Int = -1`), and a
  /// VALUE-LESS enum construction (`Enum.Case()` / `.Case()`) is a literal too.
  func parseDefaultValueLiteral() throws -> ExpressionNode {
    // The literal's own span: `match` advances past it, so `currentSpan` after
    // the match is the NEXT token.
    let startSpan = currentSpan
    // Negative numeric defaults: `= -1`, `= -2.5`.
    if currentToken === .minus {
      try match(.minus)
      switch currentToken {
      case .integer(let value):
        try match(.integer(value))
        return .integerLiteral("-\(value)", span: startSpan)
      case .float(let value):
        try match(.float(value))
        return .floatLiteral("-\(value)", span: startSpan)
      default:
        throw ParserError.unexpectedToken(
          span: startSpan,
          got: "-",
          expected: "a literal default value (number, bool, string, rune, [], range, null, or enum case)")
      }
    }
    switch currentToken {
    case .integer(let value):
      try match(.integer(value))
      return .integerLiteral(value, span: startSpan)
    case .float(let value):
      try match(.float(value))
      return .floatLiteral(value, span: startSpan)
    case .durationLiteral(let value, let unit):
      // A duration literal (`0ms`, `5s`) is a numeric literal with a unit.
      try match(.durationLiteral(value: value, unit: unit))
      return try buildDurationLiteralExpression(value: value, unit: unit, span: startSpan)
    case .string(let value):
      try match(.string(value))
      return .stringLiteral(value, span: startSpan)
    case .rune(let value):
      try match(.rune(value))
      return .runeLiteral(value, span: startSpan)
    case .bool(true):
      try match(.bool(true))
      return .booleanLiteral(true, span: startSpan)
    case .bool(false):
      try match(.bool(false))
      return .booleanLiteral(false, span: startSpan)
    case .nullLiteral:
      try match(.nullLiteral)
      return .nullLiteral(span: startSpan)
    case .dot:
      // `.Case()` -- a value-less enum construction resolved against the
      // parameter's declared type.
      try match(.dot)
      return try parseDefaultEnumCaseTail(typeName: nil, startSpan: startSpan)
    case .identifier(let typeName):
      if isValidVariableName(typeName) {
        try match(.identifier(typeName))
        guard currentToken === .comma || currentToken === .rightParen
          || currentToken === .rightBrace || currentToken === .semicolon
          || currentToken === .eof else {
          throw ParserError.unexpectedToken(
            span: currentSpan,
            got: currentToken.description,
            expected: "a literal default value (number, bool, string, rune, [], range, null, or enum case)")
        }
        return .identifier(typeName, span: startSpan)
      }
      // `Enum.Case()` -- a value-less enum construction, built in the same
      // shape the expression parser produces for it.
      guard isValidTypeName(typeName) else {
        throw ParserError.unexpectedToken(
          span: currentSpan,
          got: currentToken.description,
          expected: "a literal default value (number, bool, string, rune, [], range, null, or enum case)")
      }
      try match(.identifier(typeName))
      guard currentToken === .dot else {
        throw ParserError.unexpectedToken(
          span: currentSpan,
          got: currentToken.description,
          expected: "a literal default value (number, bool, string, rune, [], range, null, or enum case)")
      }
      try match(.dot)
      return try parseDefaultEnumCaseTail(typeName: typeName, startSpan: startSpan)
    case .leftBracket:
      let span = currentSpan
      try match(.leftBracket)
      if currentToken === .rightBracket {
        try match(.rightBracket)
        return .emptyLiteral(span: span)
      }
      throw ParserError.unexpectedToken(span: span, got: currentToken.description, expected: "empty default value '[]'")
    case .range:
      throw ParserError.rejectedConstruct(
        span: currentSpan,
        message: "open ranges are spelled with '...': write '...b', '...<b', or '...'"
      )
    case .ellipsis:
      let span = currentSpan
      try match(.ellipsis)
      return .rangeExpression(operator: .full, left: nil, right: nil, span: span)
    default:
      throw ParserError.unexpectedToken(span: currentSpan, got: currentToken.description, expected: "a literal default value (number, bool, string, rune, [], range, null, or enum case)")
    }
  }

  /// The `Case()` tail of a value-less enum construction default, already past
  /// the qualifier (or its leading `.`). The produced node is exactly what the
  /// expression parser builds for `Enum.Case()`, so ordinary expression
  /// checking (against the parameter's declared type) applies unchanged.
  func parseDefaultEnumCaseTail(typeName: String?, startSpan: SourceSpan) throws -> ExpressionNode {
    guard case .identifier(let caseName) = currentToken, isValidTypeName(caseName) else {
      throw ParserError.unexpectedToken(
        span: currentSpan,
        got: currentToken.description,
        expected: "a value-less enum case name")
    }
    try match(.identifier(caseName))
    guard currentToken === .leftParen else {
      throw ParserError.unexpectedToken(
        span: currentSpan,
        got: currentToken.description,
        expected: "'(' after the enum case name")
    }
    try match(.leftParen)
    guard currentToken === .rightParen else {
      throw ParserError.unexpectedToken(
        span: currentSpan,
        got: currentToken.description,
        expected: "')' -- a default enum case carries no arguments")
    }
    try match(.rightParen)
    if let typeName {
      return .call(
        callee: .memberPath(
          base: .identifier(typeName, span: startSpan),
          path: [caseName],
          span: startSpan),
        arguments: [],
        span: startSpan)
    }
    return .implicitMemberExpression(memberName: caseName, arguments: [], span: startSpan)
  }

  // MARK: - Utility Methods

  enum IdentifierStyle {
    case value
    case type
    case underscoreOnly
    case invalid
  }

  func isASCIIUppercase(_ char: Character) -> Bool {
    guard char.unicodeScalars.count == 1, let scalar = char.unicodeScalars.first else {
      return false
    }
    return scalar.value >= 65 && scalar.value <= 90
  }

  func isASCIILowercase(_ char: Character) -> Bool {
    guard char.unicodeScalars.count == 1, let scalar = char.unicodeScalars.first else {
      return false
    }
    return scalar.value >= 97 && scalar.value <= 122
  }

  func identifierStyle(of name: String) -> IdentifierStyle {
    guard !name.isEmpty else { return .invalid }
    for char in name {
      if char == "_" { continue }
      if isASCIILowercase(char) { return .value }
      if isASCIIUppercase(char) { return .type }
      return .invalid
    }
    return .underscoreOnly
  }

  func canStartTypeSyntax() -> Bool {
    switch currentToken {
    case .selfTypeKeyword, .leftBracket,
         .multiply:
      return true
    case .identifier:
      return true
    default:
      return false
    }
  }

  func canStartRangeBound() -> Bool {
    switch currentToken {
    case .ifKeyword, .whileKeyword, .whenKeyword, .forKeyword:
      return true
    case .minus, .bang, .ampersand, .multiply:
      return true
    case .identifier(_), .selfKeyword, .integer(_), .durationLiteral(_, _), .float(_), .string(_), .rune(_), .interpolatedString(_), .bool(_):
      return true
    case .leftBrace, .leftParen, .leftBracket, .dot:
      return true
    default:
      return false
    }
  }

  func currentLabeledArgumentName(allowUnderscore: Bool) -> String? {
    guard case .identifier(let name) = currentToken else { return nil }
    guard isValidVariableName(name) else { return nil }
    if !allowUnderscore && name == "_" {
      return nil
    }
    return lexer.peekNextToken() === .equal ? name : nil
  }

  func isValidVariableName(_ name: String) -> Bool {
    switch identifierStyle(of: name) {
    case .value, .underscoreOnly:
      return true
    case .type, .invalid:
      return false
    }
  }

  func isValidTypeName(_ name: String) -> Bool {
    identifierStyle(of: name) == .type
  }

  func isValidModuleName(_ name: String) -> Bool {
    guard !name.isEmpty, let first = name.first, isASCIILowercase(first) else {
      return false
    }

    for char in name {
      let isDigit = char >= "0" && char <= "9"
      if isASCIILowercase(char) || isDigit || char == "_" {
        continue
      }
      return false
    }
    return true
  }
}
