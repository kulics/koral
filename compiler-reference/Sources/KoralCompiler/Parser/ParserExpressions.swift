// ParserExpressions.swift
// Expression parsing methods for the Koral compiler Parser

/// Extension containing all expression parsing methods
extension Parser {

  private enum ComparisonChainDirection {
    case ascending
    case descending
  }

  private func parseBracketedTypeArguments() throws -> [TypeNode] {
    try match(.leftBracket)
    var typeArgs: [TypeNode] = []
    while currentToken !== .rightBracket {
      typeArgs.append(try parseType())
      if currentToken === .comma {
        try match(.comma)
      }
    }
    try match(.rightBracket)
    return typeArgs
  }

  private func parseCallArgumentsList() throws -> [CallArg] {
    try match(.leftParen)
    var arguments: [CallArg] = []
    if currentToken !== .rightParen {
      repeat {
        arguments.append(try parseCallArgument())
        if currentToken === .comma {
          try match(.comma)
          if currentToken === .rightParen { break }
        } else {
          break
        }
      } while true
    }
    try match(.rightParen)
    return arguments
  }

  private func calleeAllowsConstructorArgumentSyntax(_ callee: ExpressionNode) -> Bool {
    switch callee {
    case .identifier(let name, _):
      return isValidTypeName(name)
    case .genericInstantiation(let base, _, _):
      return isValidTypeName(base)
    case .memberPath(_, let path, _):
        return memberPathAllowsConstructorArgumentSyntax(path)
    default:
      return false
    }
  }

    private func memberPathAllowsConstructorArgumentSyntax(_ path: [String]) -> Bool {
      path.last.map(isValidTypeName) ?? false
    }

  private func rejectNonConstructorCallSyntax(arguments: [CallArg], span: SourceSpan) throws {
    // Named labels are now allowed for all calls (functions, methods, constructors)
  }

  /// Non-throwing advance, for the shape scanner only: classification must not
  /// fail on a lexer error, it just runs out of tokens and says "no".
  func advanceShape() {
    if let next = try? lexer.getNextToken() {
      currentToken = next
    } else {
      currentToken = .eof
    }
  }

  /// Whether a type starts at the cursor.
  private func shapeStartsType() -> Bool {
    switch currentToken {
    case .questionMark, .selfTypeKeyword, .sendableKeyword:
      return true
    case .multiply:
      return isTypeHeadToken(lexer.peekNextToken())
    case .identifier(let name):
      return isValidTypeName(name)
    default:
      return false
    }
  }

  /// Whether a token can start a type head (after `*` or at expression start).
  /// Type heads are `mutable`, uppercase identifiers, `Self`, and the
  /// `sendable` qualifier prefix.
  private func isTypeHeadToken(_ token: Token) -> Bool {
    switch token {
    case .mutableKeyword, .selfTypeKeyword, .sendableKeyword:
      return true
    case .identifier(let name):
      return isValidTypeName(name)
    default:
      return false
    }
  }

  /// Whether the run at the cursor is exactly one type. Restores the stream.
  @discardableResult
  private func scanTypeShape() -> Bool {
    let savedLexer = lexer.saveState()
    let savedToken = currentToken
    defer {
      lexer.restoreState(savedLexer)
      currentToken = savedToken
    }
    return scanTypeShapeConsuming()
  }

  /// The same scan, leaving the cursor just past the type it saw. Returns
  /// false (without promising anything about the cursor) when the run is not
  /// a type -- the caller only reaches this after `scanTypeShape` said yes.
  func scanTypeShapeConsuming() -> Bool {
    // Prefixes: `*T`, `*mutable T`, `sendable T`; legacy `?` is retained only
    // for a migration diagnostic. A `(` after
    // `*` is a pointer-to-function type, not a deref -- this is the TYPE shape
    // scan.
    var morePrefixes = true
    while morePrefixes {
      switch currentToken {
      case .questionMark:
        advanceShape()
      case .sendableKeyword:
        advanceShape()
      case .multiply where isTypeHeadToken(lexer.peekNextToken()) || lexer.peekNextToken() === .leftParen:
        advanceShape()
        if currentToken === .mutableKeyword { advanceShape() }
      default:
        morePrefixes = false
      }
    }

    switch currentToken {
    case .selfTypeKeyword:
      advanceShape()
      return true
    case .leftParen:
      // Function type `( <type-list> ) -> <type>`, or a transparent group
      // `( <type> )` around exactly one type.
      guard let list = scanTypeParamListConsuming() else { return false }
      if currentToken === .arrow {
        advanceShape()
        return scanTypeShapeConsuming()
      }
      return list.count == 1 && !list.trailingComma
    case .identifier(let name):
      advanceShape()
      if name == "Func", currentToken === .leftParen {
        guard scanTypeParamListConsuming() != nil else { return false }
        return scanTypeShapeConsuming()
      }
      guard isValidTypeName(name) else { return false }
      if currentToken === .leftBracket {
        return scanTypeArgListConsuming()
      }
      return true
    case .leftBracket:
      // `[N]T` 定长数组与 `[]T` / `[]mutable T` 切片（slice-design）：表达式首
      // 的类型形状扫描要认 `[` 头，否则 `List[[]mutable UInt8].new()` 会被误判
      // 成下标（`[]` 当空表字面量）。
      advanceShape()
      if currentToken === .rightBracket {
        advanceShape()
        if currentToken === .mutableKeyword { advanceShape() }
        return scanTypeShapeConsuming()
      }
      guard case .integer = currentToken else { return false }
      advanceShape()
      guard currentToken === .rightBracket else { return false }
      advanceShape()
      return scanTypeShapeConsuming()
    default:
      return false
    }
  }

  /// Whether `[` `<type-list>` `]` starts at the cursor. Restores the stream.
  private func scanTypeArgList() -> Bool {
    let savedLexer = lexer.saveState()
    let savedToken = currentToken
    defer {
      lexer.restoreState(savedLexer)
      currentToken = savedToken
    }
    return scanTypeArgListConsuming()
  }

  private func scanTypeArgListConsuming() -> Bool {
    guard currentToken === .leftBracket else { return false }
    advanceShape()
    if currentToken === .rightBracket {
      advanceShape()
      return true
    }
    while true {
      guard scanTypeShapeConsuming() else { return false }
      switch currentToken {
      case .comma:
        advanceShape()
        // A trailing comma is allowed: `[A, B,]`.
        if currentToken === .rightBracket {
          advanceShape()
          return true
        }
      case .rightBracket:
        advanceShape()
        return true
      default:
        return false
      }
    }
  }

  /// The parenthesized type list at the cursor, consumed through its `)`:
  /// how many types it holds and whether a trailing comma was written. Nil
  /// when the run is not a well-formed list.
  private func scanTypeParamListConsuming() -> (count: Int, trailingComma: Bool)? {
    guard currentToken === .leftParen else { return nil }
    advanceShape()
    var count = 0
    if currentToken === .rightParen {
      advanceShape()
      return (count: 0, trailingComma: false)
    }
    while true {
      guard scanTypeShapeConsuming() else { return nil }
      count += 1
      switch currentToken {
      case .comma:
        advanceShape()
        if currentToken === .rightParen {
          advanceShape()
          return (count: count, trailingComma: true)
        }
      case .rightParen:
        advanceShape()
        return (count: count, trailingComma: false)
      default:
        return nil
      }
    }
  }

  /// Whether `( <type> )` starts at the cursor -- the shape of the qualification
  /// prefix of a qualified call `base(Trait)`. The prefix is only legal as part
  /// of the composite `base(Trait).method(...)`. Restores the stream.
  private func scanParenTypeSuffix() -> Bool {
    guard currentToken === .leftParen else { return false }
    let savedLexer = lexer.saveState()
    let savedToken = currentToken
    defer {
      lexer.restoreState(savedLexer)
      currentToken = savedToken
    }
    advanceShape()
    guard scanTypeShapeConsuming() else { return false }
    guard currentToken === .rightParen else { return false }
    return true
  }

  /// Whether `=>`, or `<type> =>`, follows a lambda's parameter list.
  /// Restores the stream.
  private func lambdaReturnClauseFollows() -> Bool {
    let savedLexer = lexer.saveState()
    let savedToken = currentToken
    defer {
      lexer.restoreState(savedLexer)
      currentToken = savedToken
    }
    if currentToken === .fatArrow { return true }
    guard currentToken === .colon else { return false }
    advanceShape()
    guard scanTypeShapeConsuming() else { return false }
    return currentToken === .fatArrow
  }

  /// Whether the `(` at the cursor opens a lambda.
  ///
  /// SHAPE, not a trial parse: a lambda is `(params) [Type] => ...`, so the
  /// tell is a `->` immediately after the parameter list's `)`, or after an
  /// optional return type written there. Nothing is built and nothing is
  /// rolled back. This replaces a full trial parse of the parameters and body
  /// that needed anti-backtracking patches -- it re-threw `rejectedConstruct`
  /// and typed parameters "instead of backtracking into a worse diagnostic" --
  /// which was the trial design telling on itself.
  private func shapeIsLambda() -> Bool {
    guard currentToken === .leftParen else { return false }
    let savedLexer = lexer.saveState()
    let savedToken = currentToken
    defer {
      lexer.restoreState(savedLexer)
      currentToken = savedToken
    }
    advanceShape() // `(`
    if currentToken === .rightParen {
      advanceShape()
      return lambdaReturnClauseFollows()
    }
    // Non-empty parameters: the first token is a parameter name.
    guard case .identifier = currentToken else { return false }
    while true {
      guard case .identifier = currentToken else { return false }
      advanceShape()
      // A parameter is `name [: Type]`; the colon separates the name from
      // its type. `name: Type =` is not a lambda parameter at all: lambdas
      // are called positionally, so the real parse reports
      // `Lambda parameters cannot be named (drop the '=')`. A classifier
      // that refused it would re-read the construct as a parenthesized
      // expression and blame the `->` instead.
      if currentToken === .colon {
        advanceShape()
        guard scanTypeShapeConsuming() else { return false }
      } else if currentToken !== .comma && currentToken !== .rightParen {
        return false
      }
      // A named marker `=` is not a lambda parameter, but the scan keeps the
      // shape lambda-like so the real parse reports
      // `Lambda parameters cannot be named (drop the '=')` instead of
      // re-reading the construct as a parenthesized expression.
      if currentToken === .equal {
        advanceShape()
        while currentToken !== .comma && currentToken !== .rightParen && currentToken !== .eof {
          advanceShape()
        }
      }
      if currentToken === .comma {
        advanceShape()
        // A trailing comma before `)` is allowed -- `(x, y,) => ...`
        // (grammar.bnf <lambda-param-list> is `("," <lambda-param>)* ","?`).
        // Without this the loop's next iteration sees `)` where a parameter
        // name belongs and the construct falls through to the pair-literal
        // error.
        if currentToken === .rightParen {
          break
        }
      } else {
        break
      }
    }
    guard currentToken === .rightParen else { return false }
    advanceShape()
    return lambdaReturnClauseFollows()
  }

  /// `m[T](...)` after a `.member`: `[` `<type-list>` `]` `(` is a generic
  /// method call; the same without the `(` is type arguments written on a
  /// method that takes none. Restores the stream. `nil` when the cursor is not
  /// on a bracketed type list at all.
  private func methodTypeArgumentsShape() -> Bool? {
    guard currentToken === .leftBracket else { return nil }
    let savedLexer = lexer.saveState()
    let savedToken = currentToken
    defer {
      lexer.restoreState(savedLexer)
      currentToken = savedToken
    }
    guard scanTypeArgListConsuming() else { return nil }
    return currentToken === .leftParen
  }

  /// Parses the `(Trait[Args])` qualification of a qualified call.
  /// The SHAPE has already been decided by `scanParenTypeSuffix` -- this only
  /// builds the node, so there is nothing to roll back.
  private func parseQualifiedTraitRef() throws -> TypeNode {
    try match(.leftParen)
    let trait = try parseType()
    guard currentToken === .rightParen else {
      throw ParserError.unexpectedToken(span: currentSpan, got: currentToken.description)
    }
    try match(.rightParen)
    return trait
  }

  /// Parses the composite `base(Trait).method(...)` /
  /// `base(Trait).method[TypeArgs](...)` qualified call. The `(Trait)` SHAPE
  /// has already been decided by `scanParenTypeSuffix`; this consumes the
  /// qualification AND the method call, so the prefix never exists on its own.
  ///
  /// `base` is a type name for the type-qualified form `Type(Trait).method`,
  /// and any other expression for the receiver-qualified form
  /// `expr(Trait).method`.
  private func parseQualifiedCallSuffix(base: ExpressionNode) throws -> ExpressionNode {
    let traitRef = try parseQualifiedTraitRef()
    guard currentToken === .dot else {
      throw ParserError.rejectedConstruct(
        span: SourceSpan(start: base.span.start, end: currentSpan.end),
        message: "A qualified call must include its method call: write 'base(Trait).method(...)'. Casts are written 'expr as Type', not 'expr(Type)'"
      )
    }
    try match(.dot)
    guard case .identifier(let member) = currentToken else {
      throw ParserError.expectedIdentifier(
        span: currentSpan, got: currentToken.description, context: "qualified method call")
    }
    try match(.identifier(member))
    let typeArgsShape = methodTypeArgumentsShape()
    let bareMethodTypeArgs = typeArgsShape == false
    let methodTypeArgs: [TypeNode] = typeArgsShape == true ? try parseBracketedTypeArguments() : []
    guard currentToken === .leftParen else {
      if bareMethodTypeArgs {
        throw ParserError.unexpectedToken(
          span: currentSpan, got: currentToken.description, expected: "'(' after generic method name")
      }
      throw ParserError.unexpectedToken(span: currentSpan, got: currentToken.description, expected: "(")
    }
    let arguments = try parseCallArgumentsList()
    try rejectNonConstructorCallSyntax(arguments: arguments, span: base.span)
    if methodTypeArgs.isEmpty {
      return .qualifiedMethodCall(
        base: base,
        trait: traitRef,
        methodName: member,
        arguments: arguments,
        span: SourceSpan(start: base.span.start, end: currentSpan.end)
      )
    }
    return .qualifiedGenericMethodCall(
      base: base,
      trait: traitRef,
      methodTypeArgs: methodTypeArgs,
      methodName: member,
      arguments: arguments,
      span: SourceSpan(start: base.span.start, end: currentSpan.end)
    )
  }

  /// A postfix generic application `Name[Types]`. The SHAPE has already been
  /// decided by `scanTypeArgList` -- this only builds the node.
  private func parsePostfixGenericApplication(name: String, base: ExpressionNode) throws -> ExpressionNode {
    let typeArgs = try parseTypeListInBrackets()
    return .genericInstantiation(base: name, args: typeArgs, span: SourceSpan(start: base.span.start, end: currentSpan.end))
  }
  
  // MARK: - Expression Entry Point

  /// Parse expression rule - main entry point for expression parsing
  func expression() throws -> ExpressionNode {
    let operand = try parseLogicalNotExpression()
    return try parseLayeredTail(operand)
  }

  // MARK: - Flow layer / logical layer
  //
  // `and then` / `and let` / `or else` / `or let` / `or return` are ONE
  // layer -- value flow -- and `and` / `or` are another -- boolean logic.
  // Precedence inside a layer is unchanged: successful-flow links bind
  // tighter than `or else` / `or let` / `or return`, and `and` binds tighter
  // than `or`. The layers do not mix implicitly.
  //
  // Everything below the layers -- comparison, range, `is`, `not`, the
  // arithmetic ladder -- binds TIGHTER than both of them: the operand parsed
  // here already includes comparison, so `a == b or else c` is
  // `(a == b) or else c`, never `a == (b or else c)`.
  //
  // Crossing from one layer to the other takes parentheses, the way `??`
  // refuses to sit beside `||` in the languages that have it:
  //
  //   `a and (b or else c)`                   -- fine, and means that
  //   `(a and b) or else c`                   -- fine, and means something else
  //   `a and b or else c`                     -- refused: it means neither
  //   `opt and let v in v == 1 and false`    -- the logical chain is the body
  //
  // So the operand is parsed first, and the operator that follows it decides
  // which chain continues. Both chains stop at the other layer's operators and
  // refuse them there instead of guessing a grouping.

  /// Continue `operand` in whichever layer its next operator belongs to.
  private func parseLayeredTail(_ operand: ExpressionNode) throws -> ExpressionNode {
    if startsFlowChain {
      let flowed = try parseFlowTail(operand)
      return try rejectLogicalAtFlowLayer(flowed)
    }
    if startsLogicalChain {
      let logical = try parseLogicalTail(operand)
      return try rejectFlowAtLogicalLayer(logical)
    }
    return operand
  }

  /// Whether the operator at the cursor is a flow operator.
  private var startsFlowChain: Bool {
    switch currentToken {
    case .andKeyword:
      return lexer.peekNextToken() === .thenKeyword || lexer.peekNextToken() === .letKeyword
    case .orKeyword:
      return lexer.peekNextToken() === .elseKeyword ||
        lexer.peekNextToken() === .letKeyword ||
        lexer.peekNextToken() === .returnKeyword
    default: return false
    }
  }

  /// Whether the operator at the cursor is a logical operator.
  private var startsLogicalChain: Bool {
    switch currentToken {
    case .andKeyword:
      return lexer.peekNextToken() !== .thenKeyword &&
        lexer.peekNextToken() !== .letKeyword
    case .orKeyword:
      return lexer.peekNextToken() !== .elseKeyword &&
        lexer.peekNextToken() !== .letKeyword &&
        lexer.peekNextToken() !== .returnKeyword
    default: return false
    }
  }

  /// Binary operators that cannot follow a `and then .member()` chain -- the
  /// chain is postfix-only, and one of these means the reader tried to compute
  /// on the value through the sugar.
  private static func isChainBinaryContinuation(_ token: Token) -> Bool {
    switch token {
    case .plus, .minus, .multiply, .divide, .remainder,
         .ampersand, .pipe, .caret, .leftShift, .rightShift,
         .equalEqual, .notEqual, .identityEqual, .identityNotEqual,
         .greater, .less, .greaterEqual, .lessEqual,
         .range, .rangeLess, .lessRange, .lessRangeLess, .ellipsisLess, .lessEllipsis,
         .isKeyword, .asKeyword:
      return true
    default:
      return false
    }
  }

  /// The right operand of one `and then` link is a receiver-elided member
  /// chain such as `.f(x).g`. Named computation uses the sibling `and let`
  /// form, whose body parses exactly like a lambda body.
  ///
  /// A leading dot here is the chain, never an implicit member: `and then` does
  /// not push an expected type into the transform, so the implicit-member
  /// reading was never reachable in this slot.
  private func parseAndThenOperand() throws -> ExpressionNode {
    if currentToken === .dot {
      let dotSpan = currentSpan
      // The leading `.` is consumed by the dot-suffix parse, which the postfix
      // loop runs on the elided receiver.
      let base = ExpressionNode.flowReceiver(span: dotSpan)
      let chain = try parsePostfixSuffixes(from: base)
      // The chain is postfix-only. A binary continuation here means the
      // reader tried to compute on the value through the sugar -- point at
      // the binder instead of leaving a bare "expected ';'".
      if Self.isChainBinaryContinuation(currentToken) {
        throw ParserError.rejectedConstruct(
          span: currentSpan,
          message: "'and then' chain is postfix-only -- compute on the value with 'and let name in ...'"
        )
      }
      return .flowChainExpression(chain: chain,
                                  span: SourceSpan(start: dotSpan.start, end: chain.span.end))
    }
    if currentToken === .asKeyword {
      throw ParserError.rejectedConstruct(
        span: currentSpan,
        message: "'and then as' is not a flow form; use 'and let name in body'"
      )
    }
    throw ParserError.rejectedConstruct(
      span: currentSpan,
      message: "'and then' takes a '.member()' chain; use 'and let name in body' to bind the payload"
    )
  }

  /// The right operand of bare `or else`; a leading dot stays an implicit
  /// member. Named failure payloads use the sibling `or let` form.
  private func parseOrElseOperand() throws -> ExpressionNode {
    if currentToken === .asKeyword {
      throw ParserError.rejectedConstruct(
        span: currentSpan,
        message: "'or else as' is not a flow form; use 'or let name in body'"
      )
    }
    return try parseLogicalNotExpression()
  }

  /// `let name in body`. The body is a complete expression, like the body of a
  /// lambda. Parenthesize the completed flow expression to continue outside it.
  private func parseFlowBind() throws -> ExpressionNode {
    let startSpan = currentSpan
    try match(.letKeyword)
    guard case .identifier(let name) = currentToken else {
      throw ParserError.expectedIdentifier(span: currentSpan, got: currentToken.description,
                                           context: "flow binding name")
    }
    try match(.identifier(name))
    guard currentToken === .inKeyword else {
      throw ParserError.unexpectedToken(span: currentSpan, got: currentToken.description,
                                        expected: "'in' after flow binding name")
    }
    try match(.inKeyword)
    let body = try expression()
    return .flowBindExpression(name: name, body: body,
                               span: SourceSpan(start: startSpan.start, end: body.span.end))
  }

  /// `and then` and `and let` bind tightest among flow links. Both map once;
  /// the latter is
  /// greedy by design: its lambda-like body consumes the rest of the
  /// expression unless a delimiter or parentheses ends it.
  private func parseAndThenChain(_ operand: ExpressionNode) throws -> ExpressionNode {
    var left = operand

    while currentToken === .andKeyword {
      let transformExpr: ExpressionNode
      if lexer.peekNextToken() === .thenKeyword {
        try match(.andKeyword)
        try match(.thenKeyword)
        transformExpr = try parseAndThenOperand()
      } else if lexer.peekNextToken() === .letKeyword {
        try match(.andKeyword)
        transformExpr = try parseFlowBind()
      } else {
        break
      }
      left = .andThenExpression(operand: left, transformExpr: transformExpr,
                                span: SourceSpan(start: left.span.start, end: transformExpr.span.end))
    }
    return left
  }

  /// `or else` / `or let` / `or return` sit between successful-flow links and
  /// the end of the layer. `or let` has a lambda-like full-expression body.
  private func parseFlowTail(_ operand: ExpressionNode) throws -> ExpressionNode {
    var left = try parseAndThenChain(operand)

    while currentToken === .orKeyword {
      if lexer.peekNextToken() === .elseKeyword {
        try match(.orKeyword)
        try match(.elseKeyword)
        let rhsOperand = try parseOrElseOperand()
        let defaultExpr = try parseAndThenChain(rhsOperand)
        left = .orElseExpression(operand: left, defaultExpr: defaultExpr,
                                span: SourceSpan(start: left.span.start, end: defaultExpr.span.end))
        continue
      }

      if lexer.peekNextToken() === .letKeyword {
        try match(.orKeyword)
        let defaultExpr = try parseFlowBind()
        left = .orElseExpression(operand: left, defaultExpr: defaultExpr,
                                span: SourceSpan(start: left.span.start, end: defaultExpr.span.end))
        continue
      }

      if lexer.peekNextToken() === .returnKeyword {
        let orSpan = currentSpan
        try match(.orKeyword)
        try match(.returnKeyword)
        left = .orReturnExpression(operand: left, span: SourceSpan(start: left.span.start, end: orSpan.end))
        continue
      }

      break
    }

    return left
  }

  private func parseLogicalAndChain(_ operand: ExpressionNode) throws -> ExpressionNode {
    var left = operand

    while currentToken === .andKeyword &&
      lexer.peekNextToken() !== .thenKeyword &&
      lexer.peekNextToken() !== .letKeyword {
      try match(.andKeyword)
      let right = try parseLogicalNotExpression()
      left = .andExpression(left: left, right: right, span: SourceSpan(start: left.span.start, end: right.span.end))
    }
    return left
  }

  private func parseLogicalTail(_ operand: ExpressionNode) throws -> ExpressionNode {
    var left = try parseLogicalAndChain(operand)

    while currentToken === .orKeyword
      && lexer.peekNextToken() !== .elseKeyword
      && lexer.peekNextToken() !== .letKeyword
      && lexer.peekNextToken() !== .returnKeyword
    {
      try match(.orKeyword)
      let right = try parseLogicalAndChain(try parseLogicalNotExpression())
      left = .orExpression(left: left, right: right, span: SourceSpan(start: left.span.start, end: right.span.end))
    }
    return left
  }

  /// A logical operator arriving after a flow chain. The span is the operator
  /// itself, so the caret sits on the token to parenthesize around.
  private func rejectLogicalAtFlowLayer(_ expr: ExpressionNode) throws -> ExpressionNode {
    if currentToken === .andKeyword &&
      lexer.peekNextToken() !== .thenKeyword &&
      lexer.peekNextToken() !== .letKeyword {
      throw ParserError.rejectedConstruct(
        span: currentSpan,
        message: "'and' cannot be mixed with the flow operators 'and then' / 'and let' / 'or else' / 'or let' / 'or return' without parentheses"
      )
    }
    if currentToken === .orKeyword
      && lexer.peekNextToken() !== .elseKeyword
      && lexer.peekNextToken() !== .letKeyword
      && lexer.peekNextToken() !== .returnKeyword
    {
      throw ParserError.rejectedConstruct(
        span: currentSpan,
        message: "'or' cannot be mixed with the flow operators 'and then' / 'and let' / 'or else' / 'or let' / 'or return' without parentheses"
      )
    }
    return expr
  }

  /// A flow operator arriving after a logical chain.
  private func rejectFlowAtLogicalLayer(_ expr: ExpressionNode) throws -> ExpressionNode {
    if currentToken === .andKeyword && lexer.peekNextToken() === .thenKeyword {
      throw ParserError.rejectedConstruct(
        span: currentSpan,
        message: "'and then' cannot be mixed with logical 'and' / 'or' without parentheses"
      )
    }
    if currentToken === .andKeyword && lexer.peekNextToken() === .letKeyword {
      throw ParserError.rejectedConstruct(
        span: currentSpan,
        message: "'and let' cannot be mixed with logical 'and' / 'or' without parentheses"
      )
    }
    if currentToken === .orKeyword && lexer.peekNextToken() === .elseKeyword {
      throw ParserError.rejectedConstruct(
        span: currentSpan,
        message: "'or else' cannot be mixed with logical 'and' / 'or' without parentheses"
      )
    }
    if currentToken === .orKeyword && lexer.peekNextToken() === .letKeyword {
      throw ParserError.rejectedConstruct(
        span: currentSpan,
        message: "'or let' cannot be mixed with logical 'and' / 'or' without parentheses"
      )
    }
    if currentToken === .orKeyword && lexer.peekNextToken() === .returnKeyword {
      throw ParserError.rejectedConstruct(
        span: currentSpan,
        message: "'or return' cannot be mixed with logical 'and' / 'or' without parentheses"
      )
    }
    return expr
  }


  private func parseLogicalNotExpression() throws -> ExpressionNode {
    if currentToken === .notKeyword {
      let startSpan = currentSpan
      try match(.notKeyword)
      let expr = try parseIsExpression()
      return .notExpression(expr, span: SourceSpan(start: startSpan.start, end: expr.span.end))
    }
    return try parseIsExpression()
  }

  // MARK: - Is / Is Not Expressions

  /// One or more `is` tests on a single subject, joined by the two-token
  /// connectors `and is` / `or is`.
  ///
  /// The chain is one PATTERN, not several tests: `x is A or is B` is
  /// `x is (A or B)`, so the two sides share bindings the way an `or` pattern
  /// does in a `when` arm. Building it as an expression `or` of two `is` tests
  /// would instead fall under "bindings in `is` are not allowed in `or`
  /// branches" and reject `x is Point(a, b) or is Circle(a)`.
  ///
  /// Each slot is `is` `not`? `<primary-pattern>`; combinators live between
  /// slots, never inside one. `and` alone is the expression operator, so a
  /// connector is only one when it is followed by `is`. `and is` binds tighter
  /// than `or is`, and the whole chain sits where a lone `is` sat -- tighter
  /// than expression `and` / `or`.
  private func parseIsExpression() throws -> ExpressionNode {
    let subject = try parseRangeExpression()
    guard currentToken === .isKeyword else { return subject }
    let pattern = try parseIsOrPattern()
    // A lone negated slot keeps its own node, so `x is not P` is unchanged;
    // negations inside a chain live in the combined pattern.
    if case .notPattern(let inner, _) = pattern {
      return .isNotExpression(subject: subject, pattern: inner,
                              span: SourceSpan(start: subject.span.start, end: pattern.span.end))
    }
    return .isExpression(subject: subject, pattern: pattern,
                         span: SourceSpan(start: subject.span.start, end: pattern.span.end))
  }

  private func parseIsOrPattern() throws -> PatternNode {
    var left = try parseIsAndPattern()
    while currentToken === .orKeyword, nextTokenIsIsKeyword {
      try match(.orKeyword)
      let right = try parseIsAndPattern()
      left = .orPattern(left: left, right: right,
                        span: SourceSpan(start: left.span.start, end: right.span.end))
    }
    return left
  }

  private func parseIsAndPattern() throws -> PatternNode {
    var left = try parseIsSlotPattern()
    while currentToken === .andKeyword, nextTokenIsIsKeyword {
      try match(.andKeyword)
      let right = try parseIsSlotPattern()
      left = .andPattern(left: left, right: right,
                         span: SourceSpan(start: left.span.start, end: right.span.end))
    }
    return left
  }

  private func parseIsSlotPattern() throws -> PatternNode {
    let startSpan = currentSpan
    try match(.isKeyword)
    if currentToken === .notKeyword {
      try match(.notKeyword)
      let inner = try parseSinglePattern()
      return .notPattern(pattern: inner,
                         span: SourceSpan(start: startSpan.start, end: inner.span.end))
    }
    return try parseSinglePattern()
  }

  /// Whether the token after the current one is `is` -- the signal that this
  /// `and` / `or` joins two `is` tests rather than two expressions.
  private var nextTokenIsIsKeyword: Bool {
    let savedState = lexer.saveState()
    let savedToken = currentToken
    defer {
      lexer.restoreState(savedState)
      currentToken = savedToken
    }
    guard let advanced = try? lexer.getNextToken() else { return false }
    return advanced === .isKeyword
  }

  // MARK: - Bitwise Expressions
  
  private func parseBitwiseOrExpression() throws -> ExpressionNode {
    var left = try parseBitwiseXorExpression()
    while currentToken === .pipe {
      try match(.pipe)
      let right = try parseBitwiseXorExpression()
      left = .bitwiseExpression(left: left, operator: .or, right: right, span: SourceSpan(start: left.span.start, end: right.span.end))
    }
    return left
  }

  private func parseBitwiseXorExpression() throws -> ExpressionNode {
    var left = try parseBitwiseAndExpression()
    while currentToken === .caret {
      try match(.caret)
      let right = try parseBitwiseAndExpression()
      left = .bitwiseExpression(left: left, operator: .xor, right: right, span: SourceSpan(start: left.span.start, end: right.span.end))
    }
    return left
  }

  private func parseBitwiseAndExpression() throws -> ExpressionNode {
    var left = try parseShiftExpression()
    while currentToken === .ampersand {
      try match(.ampersand)
      let right = try parseShiftExpression()
      left = .bitwiseExpression(left: left, operator: .and, right: right, span: SourceSpan(start: left.span.start, end: right.span.end))
    }
    return left
  }
  
  // MARK: - Range Expressions
  
  /// Range expressions: a..b, a..<b, a<..b, a<..<b, a.., a<.., ..b, ..<b, ..
  private func parseRangeExpression() throws -> ExpressionNode {
    // Prefix ranges: `...b`, `...<b`, `...` -- the `...` marks the elided
    // left bound (grammar.bnf <open-range-op>).
    if currentToken === .ellipsis {
      let opSpan = currentSpan
      try match(.ellipsis)
      if canStartRangeBound() {
        let right = try parseComparisonExpression()
        return .rangeExpression(operator: .to, left: nil, right: right,
                                span: SourceSpan(start: opSpan.start, end: right.span.end))
      }
      return .rangeExpression(operator: .full, left: nil, right: nil,
                              span: SourceSpan(start: opSpan.start, end: opSpan.end))
    }
    if currentToken === .ellipsisLess {
      let opSpan = currentSpan
      try match(.ellipsisLess)
      let right = try parseComparisonExpression()
      return .rangeExpression(operator: .toOpen, left: nil, right: right,
                              span: SourceSpan(start: opSpan.start, end: right.span.end))
    }
    if currentToken === .range || currentToken === .rangeLess {
      throw ParserError.rejectedConstruct(
        span: currentSpan,
        message: "open ranges are spelled with '...': write '...b', '...<b', or '...'"
      )
    }
    if currentToken === .lessEllipsis {
      throw ParserError.rejectedConstruct(
        span: currentSpan,
        message: "'<...' follows a range bound; write 'a<...'"
      )
    }

    let left = try parseComparisonExpression()

    // Infix and postfix range operators. `..`-family operators take both
    // bounds; `...`-family operators elide one and never take the other.
    switch currentToken {
    case .range:  // a..b
      let closedOpSpan = currentSpan
      try match(.range)
      guard canStartRangeBound() else {
        throw ParserError.rejectedConstruct(
          span: closedOpSpan,
          message: "open ranges are spelled with '...': write 'a...' or 'a<...'"
        )
      }
      let right = try parseComparisonExpression()
      return .rangeExpression(operator: .closed, left: left, right: right,
                              span: SourceSpan(start: left.span.start, end: right.span.end))
    case .rangeLess:  // a..<b
      try match(.rangeLess)
      let right = try parseComparisonExpression()
      return .rangeExpression(operator: .closedOpen, left: left, right: right,
                              span: SourceSpan(start: left.span.start, end: right.span.end))
    case .lessRange:  // a<..b
      let openClosedOpSpan = currentSpan
      try match(.lessRange)
      guard canStartRangeBound() else {
        throw ParserError.rejectedConstruct(
          span: openClosedOpSpan,
          message: "open ranges are spelled with '...': write 'a...' or 'a<...'"
        )
      }
      let right = try parseComparisonExpression()
      return .rangeExpression(operator: .openClosed, left: left, right: right,
                              span: SourceSpan(start: left.span.start, end: right.span.end))
    case .lessRangeLess:  // a<..<b
      try match(.lessRangeLess)
      let right = try parseComparisonExpression()
      return .rangeExpression(operator: .open, left: left, right: right,
                              span: SourceSpan(start: left.span.start, end: right.span.end))
    case .ellipsis:  // a...
      try match(.ellipsis)
      if canStartRangeBound() {
        throw ParserError.rejectedConstruct(
          span: currentSpan,
          message: "a '...' range takes at most one bound; write 'a..b' for a closed range"
        )
      }
      return .rangeExpression(operator: .from, left: left, right: nil,
                              span: SourceSpan(start: left.span.start, end: currentSpan.end))
    case .lessEllipsis:  // a<...
      try match(.lessEllipsis)
      if canStartRangeBound() {
        throw ParserError.rejectedConstruct(
          span: currentSpan,
          message: "a '...' range takes at most one bound; write 'a..b' for a closed range"
        )
      }
      return .rangeExpression(operator: .fromOpen, left: left, right: nil,
                              span: SourceSpan(start: left.span.start, end: currentSpan.end))
    case .ellipsisLess:  // ...<b has no left bound
      throw ParserError.rejectedConstruct(
        span: currentSpan,
        message: "'...<' opens a range with no left bound; write '...<b'"
      )
    default:
      return left
    }
  }

  
  // MARK: - Comparison Expressions

  private func isEqualityComparisonToken(_ token: Token) -> Bool {
    token === .equalEqual || token === .notEqual ||
      token === .identityEqual || token === .identityNotEqual
  }

  private func isOrderingComparisonToken(_ token: Token) -> Bool {
    token === .greater || token === .less || token === .greaterEqual || token === .lessEqual
  }

  private func isComparisonToken(_ token: Token) -> Bool {
    isEqualityComparisonToken(token) || isOrderingComparisonToken(token)
  }

  private func comparisonChainDirection(for token: Token) -> ComparisonChainDirection? {
    switch token {
    case .less, .lessEqual:
      return .ascending
    case .greater, .greaterEqual:
      return .descending
    default:
      return nil
    }
  }

  private func comparisonChainError(at span: SourceSpan) -> ParserError {
    ParserError.invalidComparisonChain(
      span: span,
      message: "Comparison chains only support same-direction ordering operators (<, <=) or (>, >=). Use 'and' to combine other comparisons explicitly."
    )
  }
  
  /// Fourth level: Comparisons
  private func parseComparisonExpression() throws -> ExpressionNode {
    let startSpan = currentSpan
    let left = try parseBitwiseOrExpression()

    guard isComparisonToken(currentToken) else {
      return left
    }

    if isEqualityComparisonToken(currentToken) {
      let op = currentToken
      try match(op)
      let right = try parseBitwiseOrExpression()
      if isComparisonToken(currentToken) {
        throw comparisonChainError(at: currentSpan)
      }
      let span = SourceSpan(start: left.span.start, end: right.span.end)
      if op === .identityEqual || op === .identityNotEqual {
        return .identityExpression(
          left: left,
          operator: tokenToIdentityOperator(op),
          right: right,
          span: span
        )
      }
      return .comparisonExpression(
        left: left, operator: tokenToComparisonOperator(op), right: right, span: span)
    }

    let firstToken = currentToken
    let firstDirection = comparisonChainDirection(for: firstToken)
    try match(firstToken)
    let firstRight = try parseBitwiseOrExpression()

    guard let direction = firstDirection else {
      return .comparisonExpression(
        left: left,
        operator: tokenToComparisonOperator(firstToken),
        right: firstRight,
        span: SourceSpan(start: left.span.start, end: firstRight.span.end)
      )
    }

    var operands: [ExpressionNode] = [left, firstRight]
    var operators: [ComparisonOperator] = [tokenToComparisonOperator(firstToken)]

    while isComparisonToken(currentToken) {
      guard isOrderingComparisonToken(currentToken), comparisonChainDirection(for: currentToken) == direction else {
        throw comparisonChainError(at: currentSpan)
      }

      let op = currentToken
      try match(op)
      let right = try parseBitwiseOrExpression()
      operands.append(right)
      operators.append(tokenToComparisonOperator(op))
    }

    if operators.count == 1 {
      return .comparisonExpression(
        left: left,
        operator: operators[0],
        right: firstRight,
        span: SourceSpan(start: left.span.start, end: firstRight.span.end)
      )
    }

    return .comparisonChainExpression(operands: operands, operators: operators, span: startSpan)
  }

  private func parseShiftExpression() throws -> ExpressionNode {
    var left = try parseAdditiveExpression()
    while currentToken === .leftShift || currentToken === .rightShift {
      let op = currentToken
      try match(op)
      let right = try parseAdditiveExpression()
      let bitOp: BitwiseOperator = (op === .leftShift) ? .shiftLeft : .shiftRight
      left = .bitwiseExpression(left: left, operator: bitOp, right: right, span: SourceSpan(start: left.span.start, end: right.span.end))
    }
    return left
  }
  
  // MARK: - Arithmetic Expressions
  
  /// Fifth level: Addition and subtraction
  private func parseAdditiveExpression() throws -> ExpressionNode {
    var left = try parseMultiplicativeExpression()

    while currentToken === .plus || currentToken === .minus {
      let op = currentToken
      try match(op)
      let right = try parseMultiplicativeExpression()
      left = .arithmeticExpression(
        left: left,
        operator: tokenToArithmeticOperator(op),
        right: right,
        span: SourceSpan(start: left.span.start, end: right.span.end)
      )
    }
    return left
  }

  /// Sixth level: Multiplication, division, and remainder. Operands are cast
  /// expressions, so `p * q as *T` is `p * (q as *T)`.
  private func parseMultiplicativeExpression() throws -> ExpressionNode {
    var left = try parseCastExpression()

    while currentToken === .multiply || currentToken === .divide || currentToken === .remainder {
      let op = currentToken
      try match(op)
      let right = try parseCastExpression()
      left = .arithmeticExpression(
        left: left,
        operator: tokenToArithmeticOperator(op),
        right: right,
        span: SourceSpan(start: left.span.start, end: right.span.end)
      )
    }
    return left
  }


  // MARK: - Cast Expressions

  /// `<cast-expression> ::= <prefix-expression> ("as" <type>)*` -- the `as`
  /// reinterpretation cast, left-associative: `p as UInt as *mutable UInt` is
  /// `(p as UInt) as *mutable UInt`. Sits between the multiplicative and prefix
  /// levels (Rust's position), so `&x as *T` is `(&x) as *T`, `*p as *Int` is
  /// `(*p) as *Int`, and `p as *Int == q` is `(p as *Int) == q`. A cast result
  /// takes parentheses before a method call: `(self as *T).equals(...)`.
  private func parseCastExpression() throws -> ExpressionNode {
    var expr = try parsePrefixExpression()
    while currentToken === .asKeyword {
      try match(.asKeyword)
      let targetType = try parseType()
      expr = .castExpression(
        type: targetType,
        expression: expr,
        span: SourceSpan(start: expr.span.start, end: targetType.span.end)
      )
    }
    return expr
  }


  // MARK: - Prefix Expressions
  
  private func parsePrefixExpression() throws -> ExpressionNode {
    if currentToken === .ifKeyword {
      return try ifExpression()
    }
    if currentToken === .whileKeyword {
      return try whileExpression()
    }
    if currentToken === .whenKeyword {
      return try whenExpression()
    }
    if currentToken === .forKeyword {
      return try forExpression()
    }
    if currentToken === .minus {
      // The literal's span covers the leading minus as well.
      let startSpan = currentSpan
      try match(.minus)
      switch currentToken {
      case .integer(let num):
        try match(.integer(num))
        return .integerLiteral("-\(num)", span: startSpan)
      case .float(let num):
        try match(.float(num))
        return .floatLiteral("-\(num)", span: startSpan)
      default:
        let expr = try parsePrefixExpression()
        return .unaryMinusExpression(expr, span: SourceSpan(start: startSpan.start, end: expr.span.end))
      }
    }
    if currentToken === .bang {
      let startSpan = currentSpan
      try match(.bang)
      let expr = try parsePrefixExpression()
      return .bitwiseNotExpression(expr, span: SourceSpan(start: startSpan.start, end: expr.span.end))
    }
    if currentToken === .ampersand {
      // Anchored at the `&`, which is where the reference starts -- the
      // construct a `cannot take & of ...` diagnostic is about.
      let ampersandSpan = currentSpan
      try match(.ampersand)
      let mutable = currentToken === .mutableKeyword
      if mutable {
        try match(.mutableKeyword)
      }
      let expr = try parsePrefixExpression()
      return .ptrExpression(expr, mutable: mutable, span: ampersandSpan)
    }
    if currentToken === .multiply {
      // Expression-leading `*` is ALWAYS the dereference operator: the operand
      // recursion reaches the full postfix chain, so `*Int(u)` reads as
      // `*(Int(u))`.
      let startSpan = currentSpan
      try match(.multiply)
      let expr = try parsePrefixExpression()
      return .derefExpression(expr, span: SourceSpan(start: startSpan.start, end: expr.span.end))
    }
    if currentToken === .questionMark {
      throw ParserError.rejectedConstruct(
        span: currentSpan,
        message: "Weak references are upgraded with 'weak.upgrade()'; '?' is no longer weak syntax"
      )
    }
    return try parsePostfixExpression()
  }

  // MARK: - Postfix Expressions
  
  private func parsePostfixExpression() throws -> ExpressionNode {
    let expr = try term()
    let result = try parsePostfixSuffixes(from: expr)
    if case .identifier("Self", let span) = expr,
       !isSelfStaticCallRoot(result) {
      throw ParserError.rejectedConstruct(
        span: span,
        message: "'Self' is a type and cannot be used as an expression"
      )
    }
    return result
  }

  private func isSelfStaticCallRoot(_ expr: ExpressionNode) -> Bool {
    switch expr {
    case .staticMethodCall(let typeName, _, _, _, _):
      return typeName == "Self"
    case .genericMethodCall(let base, _, _, _, _):
      if case .identifier("Self", _) = base {
        return true
      }
      return isSelfStaticCallRoot(base)
    case .call(let callee, _, _):
      return isSelfStaticCallRoot(callee)
    case .memberPath(let base, _, _):
      return isSelfStaticCallRoot(base)
    case .subscriptExpression(let base, _, _):
      return isSelfStaticCallRoot(base)
    default:
      return false
    }
  }

  /// Postfix suffixes (calls, subscripts, member access, qualified calls)
  /// applied to an already-parsed expression.
  private func parsePostfixSuffixes(from startExpr: ExpressionNode) throws -> ExpressionNode {
    var expr = startExpr
    while true {
      if currentToken === .dot {
        try match(.dot)
        
        guard case .identifier(let member) = currentToken else {
          throw ParserError.expectedIdentifier(
            span: currentSpan, got: currentToken.description, context: "member access")
        }
        try match(.identifier(member))

        // One shape scan answers both: `[` `<type-list>` `]` `(` is a generic
        // method call; the same without the `(` is type arguments on a method
        // that takes none (a diagnostic). Nothing is tried and rolled back.
        let typeArgsShape = methodTypeArgumentsShape()
        let bareMethodTypeArgs = typeArgsShape == false
        let methodTypeArgs: [TypeNode] = typeArgsShape == true ? try parseBracketedTypeArguments() : []

        // Check if this is a static method call: TypeName.methodName(...)
        // TypeName starts with uppercase, methodName starts with lowercase
        if isValidTypeName(member) == false {
          // member is lowercase - could be a method or field
          // Check if base is a type identifier (uppercase) - this would be a static method call
          if case .identifier(let baseName, _) = expr, isValidTypeName(baseName) {
            // This is TypeName.methodName - check for call
            if currentToken === .leftParen {
              let arguments = try parseCallArgumentsList()
              try rejectNonConstructorCallSyntax(arguments: arguments, span: expr.span)
              if methodTypeArgs.isEmpty {
                expr = .staticMethodCall(typeName: baseName, typeArgs: [], methodName: member, arguments: arguments, span: SourceSpan(start: expr.span.start, end: currentSpan.end))
              } else {
                expr = .genericMethodCall(base: expr, methodTypeArgs: methodTypeArgs, methodName: member, arguments: arguments, span: SourceSpan(start: expr.span.start, end: currentSpan.end))
              }
              continue
            }
          }
          // Check if base is a generic instantiation: TypeName[T].methodName(...)
          if case .genericInstantiation(let baseName, let typeArgs, _) = expr {
            if currentToken === .leftParen {
              let arguments = try parseCallArgumentsList()
              try rejectNonConstructorCallSyntax(arguments: arguments, span: expr.span)
              if methodTypeArgs.isEmpty {
                expr = .staticMethodCall(typeName: baseName, typeArgs: typeArgs, methodName: member, arguments: arguments, span: SourceSpan(start: expr.span.start, end: currentSpan.end))
              } else {
                expr = .genericMethodCall(base: expr, methodTypeArgs: methodTypeArgs, methodName: member, arguments: arguments, span: SourceSpan(start: expr.span.start, end: currentSpan.end))
              }
              continue
            }
          }

          // A parenthesized type head with no nameable spelling:
          // `(*Foo).f(...)` is a static call on the TYPE, keyed by the type
          // itself rather than by a name.
          if case .typeReference(let baseType, _) = expr {
            if currentToken === .leftParen {
              let arguments = try parseCallArgumentsList()
              try rejectNonConstructorCallSyntax(arguments: arguments, span: expr.span)
              expr = .typedStaticMethodCall(base: baseType, methodName: member, methodTypeArgs: methodTypeArgs, arguments: arguments, span: SourceSpan(start: expr.span.start, end: currentSpan.end))
              continue
            }
          }

          if !methodTypeArgs.isEmpty, currentToken === .leftParen {
            let arguments = try parseCallArgumentsList()
            try rejectNonConstructorCallSyntax(arguments: arguments, span: expr.span)
            expr = .genericMethodCall(base: expr, methodTypeArgs: methodTypeArgs, methodName: member, arguments: arguments, span: SourceSpan(start: expr.span.start, end: currentSpan.end))
            continue
          }

          if !methodTypeArgs.isEmpty {
            throw ParserError.unexpectedToken(
              span: currentSpan,
              got: currentToken.description,
              expected: "("
            )
          }
        } else if !methodTypeArgs.isEmpty {
          throw ParserError.unexpectedToken(
            span: currentSpan,
            got: currentToken.description,
            expected: "("
          )
        }

        if !methodTypeArgs.isEmpty {
          if currentToken === .leftParen {
            let arguments = try parseCallArgumentsList()
            try rejectNonConstructorCallSyntax(arguments: arguments, span: expr.span)
            expr = .genericMethodCall(base: expr, methodTypeArgs: methodTypeArgs, methodName: member, arguments: arguments, span: SourceSpan(start: expr.span.start, end: currentSpan.end))
              continue
          }
        }

        if bareMethodTypeArgs {
          throw ParserError.unexpectedToken(
            span: currentSpan,
            got: currentToken.description,
            expected: "'(' after generic method name"
          )
        }
        
        // Regular member path
        if case .memberPath(let base, let path, let pathSpan) = expr {
          expr = .memberPath(base: base, path: path + [member], span: SourceSpan(start: pathSpan.start, end: currentSpan.end))
        } else {
          expr = .memberPath(base: expr, path: [member], span: SourceSpan(start: expr.span.start, end: currentSpan.end))
        }
      } else if currentToken === .leftParen {
        // One bounded shape scan decides what `(` opens. `( <type> )` is the
        // qualification of a composite qualified call `base(Trait).method(...)`
        // -- the method call is parsed here too, so the prefix never stands
        // alone. Anything else is a call, which includes the type application
        // `Type(expr)` / `Type(args)` (the type checker decides cast vs
        // construction). Trying each in turn and rolling back is what made a
        // failed branch swallow the diagnostic the real parse would give.
        if scanParenTypeSuffix() {
          expr = try parseQualifiedCallSuffix(base: expr)
        } else {
          expr = try parseCall(expr)
        }
      } else if currentToken === .leftBracket {
        // `[]` is neither a generic application nor a subscript: the BNF
        // subscript suffix takes exactly one index. Blame the `]` -- the same
        // anchor and message koralc's parse_subscript_suffix uses.
        if lexer.peekNextToken() === .rightBracket {
          try match(.leftBracket)
          throw ParserError.rejectedConstruct(
            span: currentSpan,
            message: "Subscript expression requires one index argument"
          )
        }
        // `[` `<type-list>` `]` is a generic application; anything else is a
        // subscript. One bounded scan decides -- no trial parse, no rollback.
        if case .identifier(let name, _) = expr, scanTypeArgList() {
          expr = try parsePostfixGenericApplication(name: name, base: expr)
        } else {
          try match(.leftBracket)
          var args: [ExpressionNode] = []
          if currentToken !== .rightBracket {
            repeat {
              args.append(try expression())
              if currentToken === .comma {
                // Exactly one index (grammar.bnf <subscript-suffix> "Exactly
                // ONE index"): there is no collection in the language that
                // indexes by a tuple. The blame lands on the `,`, the token
                // that says "more than one index" -- the same anchor koralc
                // uses.
                throw ParserError.rejectedConstruct(
                  span: currentSpan,
                  message: "Subscript expression supports exactly one index"
                )
              } else {
                break
              }
            } while true
          }
          try match(.rightBracket)
          expr = .subscriptExpression(base: expr, arguments: args, span: SourceSpan(start: expr.span.start, end: currentSpan.end))
        }
      } else {
        break
      }
    }
    return expr
  }

  
  // MARK: - Call Expression

  /// Parse a single call argument, which may be a named argument (label = expr) or positional (expr).
  private func parseCallArgument() throws -> CallArg {
    // A bounded two-token shape rule decides named vs positional: a lower-first
    // `ident` immediately followed by `=`. Once that matches, the argument IS
    // labeled -- `ident = …` can never be a positional argument (`=` never
    // joins two expressions; an assignment is a statement, not a value), so a
    // failure inside it is reported as what it is. This used to restore and
    // re-parse positionally, which always produced the wrong diagnostic:
    // `f(a = (1, 2))` said "unexpected `=`" after re-parsing `a`, instead of
    // the pair-literal error the labeled parse had.
    if let name = currentLabeledArgumentName(allowUnderscore: false) {
      // Anchored at the label: an argument-shape diagnostic is about the
      // `label = value` pair as written, and the label is where it starts.
      let labelSpan = currentSpan
      try match(.identifier(name))
      try match(.equal)
      let expr = try expression()
      return CallArg(label: name, expression: expr, span: labelSpan)
    }
    // Parse as positional argument
    let expr = try expression()
    return CallArg(label: nil, expression: expr, span: expr.span)
  }
  
  private func parseCall(_ callee: ExpressionNode) throws -> ExpressionNode {
    try match(.leftParen)
    var arguments: [CallArg] = []

    if currentToken !== .rightParen {
      repeat {
        arguments.append(try parseCallArgument())
        if currentToken === .comma {
          try match(.comma)
          // Allow trailing comma.
          if currentToken === .rightParen { break }
        } else {
          break
        }
      } while true
    }

    try match(.rightParen)

    if !calleeAllowsConstructorArgumentSyntax(callee) {
      try rejectNonConstructorCallSyntax(arguments: arguments, span: callee.span)
    }

    return .call(callee: callee, arguments: arguments, span: SourceSpan(start: callee.span.start, end: currentSpan.end))
  }
  
  // MARK: - Primary Term
  
  /// Parse term - primary expressions
  private func term() throws -> ExpressionNode {
    // The term's own span: `match` advances past it, so `currentSpan` after the
    // match is the NEXT token.
    let startSpan = currentSpan
    switch currentToken {
    case .hash:
      return try parseExpectExpression()
    case .identifier(let name):
      try match(.identifier(name))
      return .identifier(name, span: startSpan)
    case .selfKeyword:
      try match(.selfKeyword)
      return .identifier("self", span: startSpan)
    case .selfTypeKeyword:
      try match(.selfTypeKeyword)
      return .identifier("Self", span: startSpan)
    case .integer(let num):
      try match(.integer(num))
      return .integerLiteral(num, span: startSpan)
    case .durationLiteral(let value, let unit):
      try match(.durationLiteral(value: value, unit: unit))
      return try buildDurationLiteralExpression(value: value, unit: unit, span: startSpan)
    case .float(let num):
      try match(.float(num))
      return .floatLiteral(num, span: startSpan)
    case .string(let str):
      try match(.string(str))
      return .stringLiteral(str, span: startSpan)
    case .rune(let str):
      try match(.rune(str))
      return .runeLiteral(str, span: startSpan)
    case .interpolatedString(let parts):
      let span = currentSpan
      try match(.interpolatedString(parts: parts))
      return try parseInterpolatedString(parts, span: span)
    case .bool(let value):
      try match(.bool(value))
      return .booleanLiteral(value, span: startSpan)
    case .nullLiteral:
      try match(.nullLiteral)
      return .nullLiteral(span: startSpan)
    case .leftBrace:
      return try blockExpression()
    case .unsafeKeyword:
      // `unsafe { … }` is a primary (like koralc's dispatch): postfix
      // suffixes continue on it (`unsafe { p }.x`).
      return try parseUnsafeExpression()
    case .lockedKeyword:
      return try parseLockedExpression()
    case .leftParen:
      // Could be: parenthesized expression (expr) or lambda expression (params) -> body
      return try parseParenOrLambda()
    case .leftBracket:
      return try parseCollectionLiteralExpression()
    case .dot:
      // Implicit member expression: .memberName(args)
      return try parseImplicitMemberExpression()
    default:
      throw ParserError.unexpectedToken(
        span: currentSpan,
        got: currentToken.description,
        expected: "number, identifier, boolean literal, block expression, or collection literal"
      )
    }

  }

  private func parseExpectExpression() throws -> ExpressionNode {
    let startSpan = currentSpan
    try match(.hash)
    guard case .identifier("expect") = currentToken else {
      throw ParserError.rejectedConstruct(
        span: currentSpan, message: "unknown special expression after '#'; expected 'expect'")
    }
    try match(.identifier("expect"))
    guard currentToken === .leftParen else {
      throw ParserError.rejectedConstruct(
        span: currentSpan, message: "expected '(' after '#expect'")
    }
    try match(.leftParen)
    guard currentToken !== .rightParen else {
      throw ParserError.rejectedConstruct(
        span: currentSpan, message: "'#expect' requires a condition")
    }

    let condition = try expression()
    var message: ExpressionNode?
    if currentToken === .comma {
      try match(.comma)
      if currentToken === .rightParen {
        try match(.rightParen)
        let file = testSourceFile ?? startSpan.start.fileName ?? ""
        return .expectExpression(
          condition: condition,
          message: nil,
          file: file,
          line: startSpan.start.line,
          column: startSpan.start.column,
          span: SourceSpan(start: startSpan.start, end: currentSpan.end)
        )
      }
      guard case .identifier(let label) = currentToken else {
        throw ParserError.rejectedConstruct(
          span: currentSpan, message: "'#expect' second argument must use 'message ='")
      }
      let labelSpan = currentSpan
      guard label == "message" else {
        throw ParserError.rejectedConstruct(
          span: labelSpan, message: "unknown '#expect' argument '\(label)'; expected 'message ='")
      }
      try match(.identifier(label))
      guard currentToken === .equal else {
        throw ParserError.rejectedConstruct(
          span: currentSpan, message: "'#expect' message must be a named argument: 'message = ...'")
      }
      try match(.equal)
      message = try expression()
      if currentToken === .comma {
        try match(.comma)
      }
    }
    guard currentToken === .rightParen else {
      throw ParserError.rejectedConstruct(
        span: currentSpan, message: "expected ')' after '#expect' arguments")
    }
    try match(.rightParen)
    let file = testSourceFile ?? startSpan.start.fileName ?? ""
    return .expectExpression(
      condition: condition,
      message: message,
      file: file,
      line: startSpan.start.line,
      column: startSpan.start.column,
      span: SourceSpan(start: startSpan.start, end: currentSpan.end)
    )
  }

  private func parseCollectionLiteralExpression() throws -> ExpressionNode {
    let startSpan = currentSpan
    try match(.leftBracket)

    if currentToken === .rightBracket {
      try match(.rightBracket)
      return .emptyLiteral(span: startSpan)
    }

    let first = try expression()

    // Dict literal: [key: value, ...]
    if currentToken === .colon {
      var entries: [(key: ExpressionNode, value: ExpressionNode)] = []
      try match(.colon)
      let firstValue = try expression()
      entries.append((key: first, value: firstValue))

      while currentToken === .comma {
        try match(.comma)

        // Allow trailing comma.
        if currentToken === .rightBracket {
          break
        }

        let keyExpr = try expression()
        guard currentToken === .colon else {
          throw ParserError.unexpectedToken(
            span: currentSpan,
            got: currentToken.description,
            expected: "':' in dict literal entry"
          )
        }
        try match(.colon)
        let valueExpr = try expression()
        entries.append((key: keyExpr, value: valueExpr))
      }

      try match(.rightBracket)
      return .dictLiteral(entries: entries, span: startSpan)
    }

    // Collection literal: [e1, e2, ...]
    var elements: [ExpressionNode] = [first]
    while currentToken === .comma {
      try match(.comma)

      // Allow trailing comma.
      if currentToken === .rightBracket {
        break
      }

      let element = try expression()
      if currentToken === .colon {
        throw ParserError.unexpectedToken(
          span: currentSpan,
          got: currentToken.description,
          expected: "no ':' in collection literal element"
        )
      }
      elements.append(element)
    }

    try match(.rightBracket)
    return .collectionLiteral(elements: elements, span: startSpan)
  }

  /// Parse implicit member expression: .memberName(args)
  /// This is used for enum case construction or static method calls when the expected type is known.
  private func parseImplicitMemberExpression() throws -> ExpressionNode {
    let startSpan = currentSpan
    try match(.dot)
    
    // Expect an identifier (member name)
    guard case .identifier(let memberName) = currentToken else {
      throw ParserError.expectedIdentifier(span: currentSpan, got: currentToken.description, context: "implicit member name")
    }
    try match(.identifier(memberName))
    
    // Must have parentheses for implicit member expression
    guard currentToken === .leftParen else {
      throw ParserError.unexpectedToken(
        span: currentSpan,
        got: currentToken.description,
        expected: "'(' after implicit member name"
      )
    }
    
    // Parse arguments
    try match(.leftParen)
    var arguments: [CallArg] = []
    if currentToken !== .rightParen {
      repeat {
        arguments.append(try parseCallArgument())
        if currentToken === .comma {
          try match(.comma)
          // Allow trailing comma.
          if currentToken === .rightParen { break }
        } else {
          break
        }
      } while true
    }
    try match(.rightParen)
    
    return .implicitMemberExpression(
      memberName: memberName,
      arguments: arguments,
      span: startSpan
    )
  }

  private func parseInterpolatedString(
    _ parts: [InterpolatedStringPart],
    span: SourceSpan
  ) throws -> ExpressionNode {
    var resultParts: [InterpolatedPart] = []
    var index = 0
    var containsInterpolation = false

    while index < parts.count {
      switch parts[index] {
      case .stringPart(let value):
        resultParts.append(.literal(value))
        index += 1

      case .interpolationStart(let exprStart):
        containsInterpolation = true
        index += 1
        var exprSource = ""
        while index < parts.count {
          switch parts[index] {
          case .interpolationEnd:
            break
          case .stringPart(let value):
            exprSource.append(value)
            index += 1
            continue
          case .interpolationStart:
            throw ParserError.unexpectedToken(span: span, got: "\\(", expected: "expression")
          }
          break
        }

        if index >= parts.count {
          throw ParserError.unexpectedEndOfFile(span: span)
        }

        if exprSource.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty {
          throw ParserError.emptyInterpolationExpression(span: span)
        }

        let expr = try parseInterpolatedExpression(exprSource, start: exprStart)
        resultParts.append(.expression(expr))

        if case .interpolationEnd = parts[index] {
          index += 1
        }

      case .interpolationEnd:
        throw ParserError.unexpectedToken(span: span, got: ")", expected: "expression")
      }
    }

    if resultParts.count == 1, !containsInterpolation, case .literal(let str) = resultParts[0] {
      return .stringLiteral(str, span: span)
    }

    return .interpolatedString(parts: resultParts, span: span)
  }

  /// `start` is where `source` begins in the file. Without it the nested lexer
  /// places every token at 1:1 and a diagnostic about the expression points at
  /// the first line of the file.
  private func parseInterpolatedExpression(_ source: String, start: SourceLocation) throws -> ExpressionNode {
    let lexer = Lexer(input: source, start: start)
    let parser = Parser(lexer: lexer)
    parser.currentToken = try parser.lexer.getNextToken()
    let expr = try parser.expression()
    if parser.currentToken !== .eof {
      throw ParserError.unexpectedToken(
        span: parser.currentSpan,
        got: parser.currentToken.description,
        expected: "end of interpolation"
      )
    }
    return expr
  }

  
  // MARK: - Parenthesized Expression or Lambda
  
  /// Parse either a parenthesized expression or a lambda expression.
  /// Lambda syntax:
  ///   () => expr                    // no params
  ///   (x) => expr                   // single param, type inferred
  ///   (x, y) => expr                // multiple params, types inferred
  ///   (x Int) => expr               // single param with type
  ///   (x Int, y Int) => expr        // multiple params with types
  ///   (x Int, y Int) Int => expr    // with return type
  private func parseParenOrLambda() throws -> ExpressionNode {
    let startSpan = currentSpan

    // `(` opens a lambda, a parenthesized TYPE head, or a parenthesized
    // expression. The shape classifier decides BEFORE anything is built -- a
    // lambda is `(params) [Type] => ...`, so the `=>` is the tell; a type head
    // is `( <type> )`, exactly one type ending at `)`. There is no trial to
    // roll back and no failed branch to swallow the diagnostic the real parse
    // would produce.
    if shapeIsLambda() {
      return try parseLambdaExpression(startSpan: startSpan)
    }

    if parenthesizedTypeHeadFollows() {
      // Parentheses are transparent around a type: `(Point)(1, 2)` IS
      // `Point(1, 2)`, and the postfix suffixes continue on the head below.
      let typeNode = try parseParenthesizedTypeHead(startSpan: startSpan)
      return expressionNodeTypeHead(typeNode)
    }

    try match(.leftParen)
    let first = try expression()
    if currentToken === .comma {
      // There is no tuple/pair literal. A `Pair` is built with its own
      // constructor, like any other type. The blame lands on the `,` -- the
      // token that says "literal" here.
      throw ParserError.rejectedConstruct(
        span: currentSpan,
        message: "A pair literal is not an expression: construct a Pair with 'Pair(first, second)'"
      )
    }
    try match(.rightParen)
    return first
  }

  /// Whether the `(` at the cursor encloses exactly one type ending at `)` --
  /// a parenthesized type head in expression position. A trailing comma
  /// disqualifies. Restores the stream.
  private func parenthesizedTypeHeadFollows() -> Bool {
    guard currentToken === .leftParen else { return false }
    let savedLexer = lexer.saveState()
    let savedToken = currentToken
    defer {
      lexer.restoreState(savedLexer)
      currentToken = savedToken
    }
    advanceShape()
    guard scanTypeShapeConsuming() else { return false }
    return currentToken === .rightParen
  }

  /// Parses `( <type> )` -- parentheses transparent around the type, whose
  /// span widens to cover them. The shape has already been decided.
  private func parseParenthesizedTypeHead(startSpan: SourceSpan) throws -> TypeNode {
    try match(.leftParen)
    let inner = try parseType()
    guard currentToken === .rightParen else {
      throw ParserError.unexpectedToken(
        span: currentSpan, got: currentToken.description, expected: "')' after type")
    }
    let closeSpan = currentSpan
    try match(.rightParen)
    return typeNodeWithSpan(inner, SourceSpan(start: startSpan.start, end: closeSpan.end))
  }

  /// The expression a parenthesized type head reads as. A nameable head is the
  /// bare spelling's own node -- `(Point)` IS `Point` -- and anything else
  /// (`(*Foo)`, `(?Box)`, `((T) -> R)`, `(Self)`) is a type reference: a type
  /// the postfix chain continues on, but which has no value of its own.
  private func expressionNodeTypeHead(_ typeNode: TypeNode) -> ExpressionNode {
    switch typeNode {
    case .identifier(let name, let span):
      return .identifier(name, span: span)
    case .generic(let base, let args, let span):
      return .genericInstantiation(base: base, args: args, span: span)
    default:
      return .typeReference(typeNode, span: typeNode.span)
    }
  }

  /// Parses a lambda whose SHAPE `shapeIsLambda` has already confirmed.
  private func parseLambdaExpression(startSpan: SourceSpan) throws -> ExpressionNode {
    try match(.leftParen)

    var parameters: [(name: String, type: TypeNode?)] = []
    if currentToken !== .rightParen {
      while true {
        guard case .identifier(let paramName) = currentToken else {
          throw ParserError.unexpectedToken(span: currentSpan, got: currentToken.description)
        }
        if !isValidVariableName(paramName) {
          throw ParserError.invalidParameterName(span: currentSpan, name: paramName)
        }
        try match(.identifier(paramName))

        // Lambda parameters are `name [: Type]`; the colon separates the
        // name from its type. Lambdas are called positionally, so `=` (the
        // named-parameter marker) is not accepted here.
        var paramType: TypeNode? = nil
        if currentToken === .colon {
          try match(.colon)
          paramType = try parseType()
        }
        if currentToken === .equal {
          throw ParserError.rejectedConstruct(span: currentSpan, message: "Lambda parameters cannot be named (drop the '=')")
        }
        parameters.append((name: paramName, type: paramType))

        if currentToken === .comma {
          try match(.comma)
          // A trailing comma before `)` is allowed -- `(x, y,) => ...`.
          if currentToken === .rightParen {
            break
          }
        } else {
          break
        }
      }
    }
    try match(.rightParen)

    var returnType: TypeNode? = nil
    if currentToken === .colon {
      try match(.colon)
      returnType = try parseType()
    }
    // `=>` opens the body.
    guard currentToken === .fatArrow else {
      throw ParserError.expectedArrow(span: currentSpan)
    }
    try match(.fatArrow)
    let body = try expression()
    return .lambdaExpression(parameters: parameters, returnType: returnType, body: body, span: startSpan)
  }

  func buildDurationLiteralExpression(
    value: String,
    unit: String,
    span: SourceSpan
  ) throws -> ExpressionNode {
    guard let raw = Int64(value) else {
      throw ParserError.unexpectedToken(
        span: span,
        got: "\(value)\(unit)",
        expected: "duration literal within Int64 range"
      )
    }

    let nanosPerSec: Int64 = 1_000_000_000
    let secs: Int64
    let nanos: Int64

    switch unit {
    case "s":
      secs = raw
      nanos = 0
    case "ms":
      secs = raw / 1_000
      nanos = (raw % 1_000) * 1_000_000
    case "us":
      secs = raw / 1_000_000
      nanos = (raw % 1_000_000) * 1_000
    case "ns":
      secs = raw / nanosPerSec
      nanos = raw % nanosPerSec
    default:
      throw ParserError.unexpectedToken(
        span: span,
        got: "\(value)\(unit)",
        expected: "supported duration suffix (s|ms|us|ns)"
      )
    }

    let ctorCall: ExpressionNode = .staticMethodCall(
      typeName: "Duration",
      typeArgs: [],
      methodName: "new",
      arguments: [
        CallArg(label: "seconds", expression: .integerLiteral(String(secs), span: span)),
        CallArg(label: "nanoseconds", expression: .integerLiteral(String(nanos), span: span))
      ],
      span: span
    )

    return .call(
      callee: .memberPath(base: ctorCall, path: ["unwrap"], span: span),
      arguments: [],
      span: span
    )
  }

  
  // MARK: - Block Expression

  private func blockCompoundAssignmentOperator(_ token: Token) -> CompoundAssignmentOperator? {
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
  
  /// `unsafe { … }` (docs/design/unsafe-design.md §A): the block's lexical
  /// scope is the unsafe context. Only the block form exists; anything else
  /// after `unsafe` is an error.
  private func parseUnsafeExpression() throws -> ExpressionNode {
    let startSpan = currentSpan
    try match(.unsafeKeyword)
    guard currentToken === .leftBrace else {
      throw ParserError.rejectedConstruct(span: currentSpan, message: "Expected '{' after 'unsafe'")
    }
    let block = try blockExpression()
    return .unsafeExpression(block: block, span: SourceSpan(start: startSpan.start, end: block.span.end))
  }

  /// `locked <subject> as <name> in <body>`: acquire the subject's reentrant
  /// object lock for the complete body.
  private func parseLockedExpression() throws -> ExpressionNode {
    let startSpan = currentSpan
    try match(.lockedKeyword)
    let subject = try parsePostfixExpression()
    guard currentToken === .asKeyword else {
      throw ParserError.rejectedConstruct(
        span: currentSpan,
        message: "Expected 'as' in locked expression"
      )
    }
    try match(.asKeyword)
    guard case .identifier(let name) = currentToken else {
      throw ParserError.expectedIdentifier(
        span: currentSpan,
        got: currentToken.description,
        context: "locked binder name"
      )
    }
    try match(.identifier(name))
    guard currentToken === .inKeyword else {
      throw ParserError.rejectedConstruct(
        span: currentSpan,
        message: "Expected 'in' in locked expression"
      )
    }
    try match(.inKeyword)
    let body: ExpressionNode
    if currentToken === .leftBrace {
      body = try blockExpression()
    } else {
      body = try expression()
    }
    return .lockedExpression(
      subject: subject,
      name: name,
      body: body,
      span: SourceSpan(start: startSpan.start, end: body.span.end)
    )
  }

  /// Parse block expression
  private func blockExpression() throws -> ExpressionNode {
    let startSpan = currentSpan
    try match(.leftBrace)
    var statements: [StatementNode] = []
    var tailExpression: ExpressionNode? = nil

    while currentToken !== .rightBrace {
      if currentToken === .eof {
        throw ParserError.unexpectedEndOfFile(span: currentSpan)
      }

      switch currentToken {
      case .letKeyword, .returnKeyword, .breakKeyword, .continueKeyword, .deferKeyword:
        statements.append(try statement())
        while !pendingStatements.isEmpty {
          statements.append(pendingStatements.removeFirst())
        }
        continue
      default:
        break
      }

      let startSpan = currentSpan
      let expr = try expression()

      if currentToken === .equal {
        try match(.equal)
        let value = try expression()
        try requireSemicolon()
        statements.append(.assignment(target: expr, operator: nil, value: value, span: startSpan))
        continue
      }

      if let op = blockCompoundAssignmentOperator(currentToken) {
        try match(currentToken)
        let value = try expression()
        try requireSemicolon()
        statements.append(.assignment(target: expr, operator: op, value: value, span: startSpan))
        continue
      }

      if currentToken === .semicolon {
        try requireSemicolon()
        statements.append(.expression(expr, span: startSpan))
        continue
      }

      tailExpression = expr
      break
    }
    
    try match(.rightBrace)
    return .blockExpression(statements: statements, tailExpression: tailExpression, span: SourceSpan(start: startSpan.start, end: currentSpan.end))
  }
  
  // MARK: - Control Flow Expressions

  /// A branch body -- the slot after `then` / `else` in `if` / `while` /
  /// `for` and the `then` of a `when` arm. It is an expression, or one of
  /// the three CONTROL TRANSFERS written bare: `return <value>?` / `break` /
  /// `continue`. A bare transfer is sugar for a single-jump block (`then
  /// return v` is exactly `then { return v; }`, typed `Never`); it is not an
  /// expression and is admitted nowhere else.
  private func branchBody() throws -> ExpressionNode {
    switch currentToken {
    case .returnKeyword, .breakKeyword, .continueKeyword:
      return try jumpBody()
    default:
      return try expression()
    }
  }

  /// The bare control transfer of a branch body, desugared to the block a
  /// reader would otherwise have to write: a one-statement block with no tail.
  /// Every later phase already understands that shape, so the sugar stops here.
  private func jumpBody() throws -> ExpressionNode {
    let startSpan = currentSpan
    var statements: [StatementNode] = []
    switch currentToken {
    case .returnKeyword:
      try match(.returnKeyword)
      var value: ExpressionNode? = nil
      if jumpBodyValueFollows() {
        value = try expression()
      }
      statements.append(.return(value: value, span: SourceSpan(start: startSpan.start, end: currentSpan.end)))
    case .breakKeyword:
      try match(.breakKeyword)
      statements.append(.break(span: SourceSpan(start: startSpan.start, end: currentSpan.end)))
    case .continueKeyword:
      try match(.continueKeyword)
      statements.append(.continue(span: SourceSpan(start: startSpan.start, end: currentSpan.end)))
    default:
      throw ParserError.unexpectedToken(
        span: currentSpan,
        got: currentToken.description,
        expected: "'return', 'break', or 'continue'"
      )
    }
    return .blockExpression(
      statements: statements, tailExpression: nil,
      span: SourceSpan(start: startSpan.start, end: currentSpan.end))
  }

  /// Does `return` in a branch body carry a value? The body slot ends at
  /// exactly the tokens that may follow a complete body (`;` closing the
  /// enclosing statement, `else`, the `,` / `}` of `when` arms, a closing
  /// bracket, end of file) and at a statement head (`let` / `return` /
  /// `break` / `continue` / `defer`), where the author is missing a `;`.
  /// Anything else starts the return value -- the same greedy rule the
  /// `return <value>;` statement follows.
  private func jumpBodyValueFollows() -> Bool {
    switch currentToken {
    case .semicolon, .elseKeyword, .comma, .rightBrace, .rightParen, .rightBracket,
      .eof, .letKeyword, .returnKeyword, .breakKeyword, .continueKeyword, .deferKeyword:
      return false
    default:
      return true
    }
  }

  private func ifExpression() throws -> ExpressionNode {
    // `else if` chains are consumed ITERATIVELY (2026-11-12): the else slot
    // used to re-enter the full expression grammar per clause (~17 native
    // frames each), so ~150 links overflowed the stack. Clauses are collected
    // and folded into the same nested if-expression shape afterwards; every
    // nested span still runs from its own `if` keyword to the chain end.
    var clauseStarts: [SourceSpan] = []
    var conditions: [ExpressionNode] = []
    var thenBranches: [ExpressionNode] = []
    clauseStarts.append(currentSpan)
    try match(.ifKeyword)
    conditions.append(try expression())
    try match(.thenKeyword)
    thenBranches.append(try branchBody())
    var elseBranch: ExpressionNode? = nil
    while currentToken === .elseKeyword {
      try match(.elseKeyword)
      if currentToken === .ifKeyword {
        clauseStarts.append(currentSpan)
        try match(.ifKeyword)
        conditions.append(try expression())
        try match(.thenKeyword)
        thenBranches.append(try branchBody())
      } else {
        elseBranch = try branchBody()
        break
      }
    }
    var folded = elseBranch
    var i = conditions.count - 1
    while i >= 0 {
      folded = .ifExpression(
        condition: conditions[i], thenBranch: thenBranches[i], elseBranch: folded,
        span: SourceSpan(start: clauseStarts[i].start, end: currentSpan.end))
      i -= 1
    }
    return folded!
  }

  private func whileExpression() throws -> ExpressionNode {
    let startSpan = currentSpan
    try match(.whileKeyword)
    let condition = try expression()
    try match(.thenKeyword)
    let body = try branchBody()
    return .whileExpression(condition: condition, body: body, span: SourceSpan(start: startSpan.start, end: currentSpan.end))
  }

  /// Parse for expression: `for <match-pattern> in <expression> ("where" <expression>)? then <body>`
  ///
  /// The binding is a full match pattern -- the same one a `when` arm takes.
  /// It must be irrefutable; that is the checker's business, not the parser's.
  /// The optional `where` guard sits after the iterable, right before `then`,
  /// the same slot a `when` arm guard takes before its `then`.
  private func forExpression() throws -> ExpressionNode {
    let startSpan = currentSpan
    try match(.forKeyword)
    let pattern = try parsePattern()
    try match(.inKeyword)
    let iterable = try expression()
    var guardExpr: ExpressionNode? = nil
    if currentToken === .whereKeyword {
      try match(.whereKeyword)
      guardExpr = try expression()
    } else if currentToken === .ifKeyword {
      // The retired guard spelling, and the one a reader coming from `when`
      // arms reaches for first. Falling through would say "expected 'then'" --
      // true, but nowhere near the mistake.
      throw ParserError.rejectedConstruct(
        span: currentSpan,
        message: "Pattern guards use 'where', not 'if'"
      )
    }
    try match(.thenKeyword)
    let body = try branchBody()
    return .forExpression(
      pattern: pattern, iterable: iterable, body: body, guardExpr: guardExpr,
      span: SourceSpan(start: startSpan.start, end: currentSpan.end))
  }

  
  // MARK: - When/Match Expression
  
  private func whenExpression() throws -> ExpressionNode {
    let startSpan = currentSpan
    try match(.whenKeyword)
    let subject = try expression()
    try match(.inKeyword)
    try match(.leftBrace)
    var cases: [MatchCaseNode] = []
    while currentToken !== .rightBrace {
      let pattern = try parsePattern()

      // Arm guard: `pat where cond then body`. The condition parses like an
      // `if` condition and stops before `then`.
      var guardExpr: ExpressionNode? = nil
      if currentToken === .whereKeyword {
        try match(.whereKeyword)
        guardExpr = try expression()
      } else if currentToken === .ifKeyword {
        // The retired guard spelling. Letting it fall through would say
        // "expected 'then'" -- true, but nowhere near the mistake, so it names
        // the replacement here the way the lexer names `<>`.
        throw ParserError.rejectedConstruct(
          span: currentSpan,
          message: "Pattern guards use 'where', not 'if'"
        )
      }

      try match(.thenKeyword)

      let body: ExpressionNode
      if currentToken === .leftBrace {
        body = try blockExpression()
      } else {
        body = try branchBody()
      }

      cases.append(MatchCaseNode(pattern: pattern, guardExpr: guardExpr, body: body))

      // Match arms are separated by commas; a trailing comma before '}' is allowed.
      if currentToken === .comma {
        try match(.comma)
      } else if currentToken !== .rightBrace {
        throw ParserError.unexpectedToken(
          span: currentSpan,
          got: currentToken.description,
          expected: "',' or '}' after when arm"
        )
      }
    }
    try match(.rightBrace)
    return .whenExpression(subject: subject, cases: cases, span: startSpan)
  }
  
  // MARK: - Operator Conversion Helpers
  
  private func tokenToArithmeticOperator(_ token: Token) -> ArithmeticOperator {
    switch token {
    case .plus: return .plus
    case .minus: return .minus
    case .multiply: return .multiply
    case .divide: return .divide
    case .remainder: return .remainder
    default: fatalError("Invalid arithmetic operator token")
    }
  }

  private func tokenToComparisonOperator(_ token: Token) -> ComparisonOperator {
    switch token {
    case .equalEqual: return .equal
    case .notEqual: return .notEqual
    case .greater: return .greater
    case .less: return .less
    case .greaterEqual: return .greaterEqual
    case .lessEqual: return .lessEqual
    default: fatalError("Invalid comparison operator token")
    }
  }

  private func tokenToIdentityOperator(_ token: Token) -> IdentityOperator {
    switch token {
    case .identityEqual: return .equal
    case .identityNotEqual: return .notEqual
    default: fatalError("Invalid identity operator token")
    }
  }
}
