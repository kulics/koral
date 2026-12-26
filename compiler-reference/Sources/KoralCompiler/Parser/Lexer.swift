import Foundation

/// Interpolated string token parts.
///
/// `interpolationStart` carries where the expression begins in the ORIGINAL
/// file. The expression is re-lexed from its own text, and a lexer that starts
/// at line 1 column 1 reports every position inside it relative to that text --
/// which reads as `1:1` in a diagnostic and tells the reader nothing. Handing
/// the nested lexer the real starting position is what keeps those spans
/// absolute.
public enum InterpolatedStringPart: CustomStringConvertible {
  case stringPart(String)
  case interpolationStart(SourceLocation)
  case interpolationEnd

  public var description: String {
    switch self {
    case .stringPart(let value):
      return "StringPart(\(value))"
    case .interpolationStart:
      return "InterpolationStart"
    case .interpolationEnd:
      return "InterpolationEnd"
    }
  }
}

// Define token types for lexical analysis
public enum Token: CustomStringConvertible {
  case bof  // Beginning of file marker
  case eof  // End of file marker
  case integer(String)  // Integer literal as string, e.g.: "42"
  case durationLiteral(value: String, unit: String)  // Duration literal, e.g.: "10s", "250ms"
  case float(String)  // Float literal as string, e.g.: "3.14"
  case string(String)  // String literal, e.g.: "hello"
  case rune(String)    // Rune literal, e.g.: 'A', '\n'
  case interpolatedString(parts: [InterpolatedStringPart])  // Interpolated string literal
  case plus  // Plus operator '+'
  case minus  // Minus operator '-'
  case multiply  // Multiply operator '*'
  case divide  // Divide operator '/'
  case remainder  // Remainder operator '%'
  case equal  // Equal sign '='
  case equalEqual  // Equals operator '=='
  case notEqual  // Not equals operator '!='
  case identityEqual  // Reference identity operator '==='
  case identityNotEqual  // Reference identity negation '!=='
  case greater  // Greater than operator '>'
  case less  // Less than operator '<'
  case greaterEqual  // Greater than or equal operator '>='
  case lessEqual  // Less than or equal operator '<='
  case identifier(String)  // Identifier, e.g.: variableName, Int, Float64, String
  case letKeyword  // 'let' keyword
  case mutableKeyword  // .mutable. keyword
  case sendableKeyword  // 'sendable' keyword
  case semicolon  // Semicolon ';'
  case hash  // '#' — compile-time marker of build-conditional declarations (cffi-design.md §D)
  case leftParen  // Left parenthesis '('
  case rightParen  // Right parenthesis ')'
  case comma  // Comma ','
  case leftBrace  // Left brace '{'
  case rightBrace  // Right brace '}'
  case leftBracket  // Left bracket '['
  case rightBracket  // Right bracket ']'
  case questionMark  // Question mark '?'
  case bool(Bool)  // Boolean literal, e.g.: true, false
  case nullLiteral  // Null pointer literal, e.g.: null
  case ifKeyword  // 'if' keyword
  case thenKeyword  // 'then' keyword
  case elseKeyword  // 'else' keyword
  case whileKeyword  // 'while' keyword
  case andKeyword  // 'and' keyword
  case orKeyword  // 'or' keyword
  case notKeyword  // 'not' keyword
  case colon  // Colon ':'
  case doubleColon // '::'
  case typeKeyword  // 'type' keyword
  case dot  // Dot operator '.'
  case ellipsis // '...'
  case isKeyword  // 'is' keyword
  case inKeyword  // 'in' keyword
  case asKeyword  // 'as' keyword
  case givenKeyword  // 'given' keyword
  case traitKeyword  // 'trait' keyword
  case whenKeyword  // 'when' keyword
  case intrinsicKeyword  // 'intrinsic' keyword
  case foreignKeyword  // 'foreign' keyword
  case ampersand  // '&' - bitwise AND
  case pipe  // '|' - bitwise OR
  case caret  // '^' - bitwise XOR
  case tilde  // '~' - bitwise NOT
  case privateKeyword // 'private' keyword
  case internalKeyword // 'internal' keyword
  case protectedKeyword // 'protected' keyword
  case publicKeyword  // 'public' keyword
  case leftShift  // '<<' - left shift
  case rightShift  // '>>' - right shift
  case arrow  // '->'
  case fatArrow  // '=>' - lambda body
  case plusEqual  // '+='
  case minusEqual  // '-='
  case multiplyEqual  // '*='
  case divideEqual  // '/='
  case remainderEqual  // '%='
  case ampersandEqual  // '&=' - bitwise AND assignment
  case pipeEqual  // '|=' - bitwise OR assignment
  case caretEqual  // '^=' - bitwise XOR assignment
  case leftShiftEqual  // '<<=' - left shift assignment
  case rightShiftEqual  // '>>=' - right shift assignment
  case range  // '..'
  case rangeLess  // '..<'
  case lessRange  // '<..'
  case lessRangeLess  // '<..<'
  case ellipsisLess // '...<'
  case lessEllipsis // '<...'
  case selfKeyword // 'self' keyword
  case selfTypeKeyword // 'Self' keyword
  case returnKeyword // 'return' keyword
  case breakKeyword // 'break' keyword
  case continueKeyword // 'continue' keyword
  case forKeyword // 'for' keyword
  case usingKeyword // 'using' keyword
  case bang // "!" symbol
  case deferKeyword // 'defer' keyword
  case unsafeKeyword // 'unsafe' keyword
  case lockedKeyword // 'locked' keyword
  case whereKeyword // 'where' keyword


  // Add static operator function to compare if the same item
  public static func === (lhs: Token, rhs: Token) -> Bool {
    switch (lhs, rhs) {
    case (.integer(_), .integer(_)):
      return true
    case (.durationLiteral(_, _), .durationLiteral(_, _)):
      return true
    case (.float(_), .float(_)):
      return true
    case (.string(_), .string(_)):
      return true
    case (.rune(_), .rune(_)):
      return true
    case (.interpolatedString(_), .interpolatedString(_)):
      return true
    case (.bool(_), .bool(_)):
      return true
    case (.nullLiteral, .nullLiteral):
      return true
    case (.identifier(_), .identifier(_)):
      return true
    case (.plus, .plus), (.minus, .minus), (.multiply, .multiply), (.divide, .divide), (.remainder, .remainder):
      return true
    case (.equal, .equal), (.equalEqual, .equalEqual), (.notEqual, .notEqual),
      (.identityEqual, .identityEqual), (.identityNotEqual, .identityNotEqual):
      return true
    case (.greater, .greater), (.less, .less), (.greaterEqual, .greaterEqual), (.lessEqual, .lessEqual):
      return true
    case (.letKeyword, .letKeyword), (.mutableKeyword, .mutableKeyword), (.sendableKeyword, .sendableKeyword):
      return true
    case (.semicolon, .semicolon), (.comma, .comma), (.colon, .colon), (.doubleColon, .doubleColon), (.dot, .dot), (.ellipsis, .ellipsis), (.arrow, .arrow), (.fatArrow, .fatArrow), (.hash, .hash):
      return true
    case (.leftParen, .leftParen), (.rightParen, .rightParen):
      return true
    case (.leftBrace, .leftBrace), (.rightBrace, .rightBrace):
      return true
    case (.leftBracket, .leftBracket), (.rightBracket, .rightBracket), (.questionMark, .questionMark):
      return true
    case (.ifKeyword, .ifKeyword), (.thenKeyword, .thenKeyword), (.elseKeyword, .elseKeyword), (.whileKeyword, .whileKeyword):
      return true
    case (.andKeyword, .andKeyword), (.orKeyword, .orKeyword), (.notKeyword, .notKeyword):
      return true
    case (.typeKeyword, .typeKeyword), (.isKeyword, .isKeyword), (.inKeyword, .inKeyword), (.asKeyword, .asKeyword):
      return true
    case (.givenKeyword, .givenKeyword), (.traitKeyword, .traitKeyword), (.whenKeyword, .whenKeyword), (.intrinsicKeyword, .intrinsicKeyword), (.foreignKeyword, .foreignKeyword):
      return true
    case (.ampersand, .ampersand), (.pipe, .pipe), (.caret, .caret), (.tilde, .tilde):
      return true
    case (.leftShift, .leftShift), (.rightShift, .rightShift):
      return true
    case (.privateKeyword, .privateKeyword), (.internalKeyword, .internalKeyword), (.protectedKeyword, .protectedKeyword), (.publicKeyword, .publicKeyword):
      return true
    case (.plusEqual, .plusEqual), (.minusEqual, .minusEqual), (.multiplyEqual, .multiplyEqual), (.divideEqual, .divideEqual), (.remainderEqual, .remainderEqual):
      return true
    case (.ampersandEqual, .ampersandEqual), (.pipeEqual, .pipeEqual), (.caretEqual, .caretEqual), (.leftShiftEqual, .leftShiftEqual), (.rightShiftEqual, .rightShiftEqual):
      return true
    case (.range, .range), (.rangeLess, .rangeLess), (.lessRange, .lessRange), (.lessRangeLess, .lessRangeLess):
      return true
    case (.ellipsisLess, .ellipsisLess), (.lessEllipsis, .lessEllipsis):
      return true
    case (.selfKeyword, .selfKeyword):
      return true
    case (.selfTypeKeyword, .selfTypeKeyword):
      return true
    case (.returnKeyword, .returnKeyword), (.breakKeyword, .breakKeyword), (.continueKeyword, .continueKeyword):
      return true
    case (.forKeyword, .forKeyword):
      return true
    case (.usingKeyword, .usingKeyword):
      return true
    case (.bang, .bang):
      return true
    case (.deferKeyword, .deferKeyword):
      return true
    case (.unsafeKeyword, .unsafeKeyword):
      return true
    case (.lockedKeyword, .lockedKeyword):
      return true
    case (.whereKeyword, .whereKeyword):
      return true
    case (.bof, .bof), (.eof, .eof):
      return true
    default:
      return false
    }
  }

  public static func !== (lhs: Token, rhs: Token) -> Bool {
    return !(lhs === rhs)
  }

  public var description: String {
    switch self {
    case .integer(let value):
      return "Integer(\(value))"
    case .durationLiteral(let value, let unit):
      return "DurationLiteral(\(value)\(unit))"
    case .float(let value):
      return "Float(\(value))"
    case .string(let value):
      return "String(\(value))"
    case .rune(let value):
      return "Rune('\(value)')"
    case .interpolatedString:
      // A stable placeholder, not the AST dump: this text lands in
      // `Unexpected token: <...>` diagnostics and must read like a token kind
      // (koralc prints `<interpolated-string>`).
      return "<interpolated-string>"
    case .plus:
      return "+"
    case .minus:
      return "-"
    case .multiply:
      return "*"
    case .divide:
      return "/"
    case .remainder:
      return "%"
    case .equal:
      return "="
    case .equalEqual:
      return "=="
    case .notEqual:
      return "!="
    case .identityEqual:
      return "==="
    case .identityNotEqual:
      return "!=="
    case .greater:
      return ">"
    case .less:
      return "<"
    case .greaterEqual:
      return ">="
    case .lessEqual:
      return "<="
    case .identifier(let value):
      return "Identifier(\(value))"
    case .letKeyword:
      return "let"
    case .mutableKeyword:
      return "mutable"
    case .semicolon:
      return ";"
    case .hash:
      return "#"
    case .leftParen:
      return "("
    case .rightParen:
      return ")"
    case .comma:
      return ","
    case .leftBrace:
      return "{"
    case .rightBrace:
      return "}"
    case .questionMark:
      return "?"
    case .leftBracket:
      return "["
    case .rightBracket:
      return "]"
    case .eof:
      return "EOF"
    case .bof:
      return "BOF"
    case .bool(let value):
      return "Bool(\(value))"
    case .nullLiteral:
      return "null"
    case .ifKeyword:
      return "if"
    case .thenKeyword:
      return "then"
    case .elseKeyword:
      return "else"
    case .whileKeyword:
      return "while"
    case .andKeyword:
      return "and"
    case .orKeyword:
      return "or"
    case .notKeyword:
      return "not"
    case .colon:
      return ":"
    case .doubleColon:
      return "::"
    case .typeKeyword:
      return "type"
    case .dot:
      return "."
    case .ellipsis:
      return "..."
    case .selfKeyword: return "self"
    case .selfTypeKeyword: return "Self"
    case .returnKeyword: return "return"
    case .breakKeyword: return "break"
    case .continueKeyword: return "continue"
    case .forKeyword: return "for"
    case .usingKeyword: return "using"
      case .isKeyword:
      return "is"
    case .inKeyword:
      return "in"
    case .asKeyword:
      return "as"
    case .givenKeyword:
      return "given"
    case .traitKeyword:
      return "trait"
    case .whenKeyword:
      return "when"
    case .intrinsicKeyword:
      return "intrinsic"
    case .foreignKeyword:
      return "foreign"
    case .ampersand:
      return "&"
    case .pipe:
      return "|"
    case .caret:
      return "^"
    case .tilde:
      return "~"
    case .privateKeyword:
      return "private"
    case .internalKeyword:
      return "internal"
    case .protectedKeyword:
      return "protected"
    case .publicKeyword:
      return "public"
    case .leftShift:
      return "<<"
    case .rightShift:
      return ">>"
    case .arrow:
      return "->"
    case .fatArrow:
      return "=>"
    case .plusEqual:
      return "+="
    case .minusEqual:
      return "-="
    case .multiplyEqual:
      return "*="
    case .divideEqual:
      return "/="
    case .remainderEqual:
      return "%="
    case .ampersandEqual:
      return "&="
    case .pipeEqual:
      return "|="
    case .caretEqual:
      return "^="
    case .leftShiftEqual:
      return "<<="
    case .rightShiftEqual:
      return ">>="
    case .range:
      return ".."
    case .rangeLess:
      return "..<"
    case .lessRange:
      return "<.."
    case .lessRangeLess:
      return "<..<"
    case .ellipsisLess:
      return "...<"
    case .lessEllipsis:
      return "<..."
    case .bang:
      return "!"
    case .deferKeyword:
      return "defer"
    case .unsafeKeyword:
      return "unsafe"
    case .lockedKeyword:
      return "locked"
    case .sendableKeyword:
      return "sendable"
    case .whereKeyword:
      return "where"
    }
  }
}

// Enumeration for number literal return values
private enum NumberLiteral {
  case integer(String)
  case duration(value: String, unit: String)
  case float(String)
}

// Lexical analyzer class
public class Lexer {
  private let input: String
  private var position: String.Index
  private var _line: Int = 1
  private var _fileName: String? = nil
  private var _column: Int = 1
  
  // Token start position tracking
  private var _tokenStartLine: Int = 1
  private var _tokenStartColumn: Int = 1
  
  // Newline tracking for automatic statement termination
  private var _hasNewlineBeforeCurrentToken: Bool = false
  
  // Column tracking for unreadChar - stores the column before newline
  private var _previousLineColumn: Int = 1

  public struct State {
    fileprivate let position: String.Index
    fileprivate let line: Int
    fileprivate let column: Int
    fileprivate let tokenStartLine: Int
    fileprivate let tokenStartColumn: Int
    fileprivate let hasNewlineBeforeCurrentToken: Bool
    fileprivate let previousLineColumn: Int
  }

  // Current line number property
  public var currentLine: Int {
    self._line
  }
  
  // Current column number property
  public var currentColumn: Int {
    self._column
  }
  
  // Current location as SourceLocation
  public var currentLocation: SourceLocation {
    SourceLocation(line: _line, column: _column, fileName: _fileName)
  }
  
  // Token start location
  public var tokenStartLocation: SourceLocation {
    SourceLocation(line: _tokenStartLine, column: _tokenStartColumn, fileName: _fileName)
  }
  
  // Token span from start to current position
  public var tokenSpan: SourceSpan {
    SourceSpan(start: tokenStartLocation, end: currentLocation)
  }
  
  // Whether there was a newline before the current token
  public var newlineBeforeCurrent: Bool {
    self._hasNewlineBeforeCurrentToken
  }

  /// - Parameters:
  ///   - input: the text to lex
  ///   - start: where `input` sits in the file it came from. A fragment such as
  ///     an interpolated expression is lexed on its own, so without this every
  ///     position inside it would be relative to the fragment.
  public init(input: String, start: SourceLocation = SourceLocation(line: 1, column: 1)) {
    self.input = input
    self.position = input.startIndex
    self._line = start.line
    self._column = start.column
    self._tokenStartLine = start.line
    self._tokenStartColumn = start.column
    self._fileName = start.fileName
  }

  public func saveState() -> State {
    State(
      position: position,
      line: _line,
      column: _column,
      tokenStartLine: _tokenStartLine,
      tokenStartColumn: _tokenStartColumn,
      hasNewlineBeforeCurrentToken: _hasNewlineBeforeCurrentToken,
      previousLineColumn: _previousLineColumn
    )
  }

  public func restoreState(_ state: State) {
    position = state.position
    _line = state.line
    _column = state.column
    _tokenStartLine = state.tokenStartLine
    _tokenStartColumn = state.tokenStartColumn
    _hasNewlineBeforeCurrentToken = state.hasNewlineBeforeCurrentToken
    _previousLineColumn = state.previousLineColumn
  }

  /// Peek at the next token without consuming it.
  /// Saves and restores lexer state so the current position is unchanged.
  public func peekNextToken() -> Token {
    let saved = saveState()
    let next = (try? getNextToken()) ?? .eof
    restoreState(saved)
    return next
  }
  
  // Record the start position of a token
  private func markTokenStart() {
    _tokenStartLine = _line
    _tokenStartColumn = _column
  }

  // Step back one character, fixing line and column counters
  private func unreadChar(_ char: Character) {
    position = input.index(before: position)
    if char.isNewline {
      _line -= 1
      _column = _previousLineColumn
    } else {
      _column -= 1
    }
  }

  // Get next character
  private func getNextChar() -> Character? {
    guard position < input.endIndex else { return nil }
    let char = input[position]
    position = input.index(after: position)
    if char.isNewline {
      _previousLineColumn = _column
      _line += 1
      _column = 1
    } else {
      _column += 1
    }
    return char
  }

  // Skip whitespace and comments, tracking whether any newline was crossed.
  private func skipWhitespaceAndComments() throws -> Bool {
    var sawNewline = false
    
    while true {
      // First skip any whitespace
      while let char = getNextChar() {
        if char.isNewline {
          sawNewline = true
        } else if char.isWhitespace {
          continue
        } else {
          unreadChar(char)
          break
        }
      }
      
      // Check for comments
      guard let char = getNextChar() else { break }
      
      if char == "/" {
        if let nextChar = getNextChar() {
          if nextChar == "/" {
            // Line comment
            sawNewline = skipLineComment() || sawNewline
            continue
          } else if nextChar == "*" {
            // Block comment
            sawNewline = (try skipBlockComment()) || sawNewline
            continue
          }
          unreadChar(nextChar)
        }
        unreadChar(char)
        break
      } else {
        unreadChar(char)
        break
      }
    }
    
    return sawNewline
  }

  // Skip line comments
  private func skipLineComment() -> Bool {
    while let char = getNextChar() {
      if char.isNewline {
        return true
      }
    }
    return false
  }

  // Skip block comments /* ... */
  private func skipBlockComment() throws -> Bool {
    var sawNewline = false
    while let char = getNextChar() {
        if char.isNewline {
            sawNewline = true
        }
        if char == "*" {
            if let nextChar = getNextChar() {
                if nextChar == "/" {
                    return sawNewline
                }
                unreadChar(nextChar)
            }
        }
    }
    // If we reach here, it means we hit EOF before closing */
    throw LexerError.unexpectedEndOfFile(span: SourceSpan(location: currentLocation))
  }

  // Check for and reject numeric type suffixes (i32, u64, f32, etc.)
  // These are no longer supported; users should use cast syntax instead.
  private func checkAndRejectTypeSuffix(isFloat: Bool) throws {
    if let firstChar = getNextChar() {
      if firstChar == "i" || firstChar == "u" || firstChar == "f" {
        var suffixStr = String(firstChar)
        while let char = getNextChar() {
          if char.isLetter || char.isNumber {
            suffixStr.append(char)
          } else {
            unreadChar(char)
            break
          }
        }
        let message = "Numeric type suffixes are no longer supported. Use cast syntax instead. Example: Use '(Int32)42' instead of '42\(suffixStr)'"
        if isFloat {
          throw LexerError.invalidFloat(span: tokenSpan, message)
        } else {
          throw LexerError.invalidInteger(span: tokenSpan, message)
        }
      } else {
        unreadChar(firstChar)
      }
    }
  }

  /// Attempt to consume a duration suffix immediately after an integer literal.
  /// Supported suffixes: s, ms, us, ns.
  private func readDurationSuffixIfPresent() -> String? {
    let allowed: Set<String> = ["s", "ms", "us", "ns"]

    guard let first = getNextChar() else { return nil }
    guard first.isLetter else {
      unreadChar(first)
      return nil
    }

    var letters = String(first)
    while let ch = getNextChar() {
      if ch.isLetter {
        letters.append(ch)
      } else {
        unreadChar(ch)
        break
      }
    }

    // A suffix must be exact and not be followed by identifier continuation chars.
    if allowed.contains(letters) {
      if let next = getNextChar() {
        if next.isLetter || next.isNumber || next == "_" {
          unreadChar(next)
          for c in letters.reversed() {
            unreadChar(c)
          }
          return nil
        }
        unreadChar(next)
      }
      return letters
    }

    // Not a recognized duration suffix. Restore input so parser can see identifier token(s).
    for c in letters.reversed() {
      unreadChar(c)
    }
    return nil
  }

  // Read an integer literal with a specific base (binary, octal, hexadecimal)
  // The prefix (0b, 0o, 0x) has already been consumed before calling this method.
  //
  // Digit separator rule (`_`): a separator may only sit between two digits of
  // the literal. It may not lead (including right after the base prefix), not
  // trail, not double, and not sit against `.`. `0x1_2` is 0x12; `0x_1`,
  // `0x1_`, `0x1__2`, `0b1_` are lexical errors.
  private func readIntegerWithBase(_ base: Int, prefix: String, validDigits: String) throws -> NumberLiteral {
    let validSet = Set(validDigits)
    var digits = ""
    var lastWasDigit = false

    while let char = getNextChar() {
      if char == "_" {
        // Digit separator: must be followed by another digit of this base and
        // must have a digit in front of it.
        guard lastWasDigit, let next = getNextChar(), validSet.contains(next) else {
          throw LexerError.invalidInteger(span: tokenSpan,
            "Invalid digit separator '_' in numeric literal")
        }
        digits.append(next)
        lastWasDigit = true
        continue
      }
      if validSet.contains(char) {
        digits.append(char)
        lastWasDigit = true
      } else if char.isNumber {
        // Digit character but not valid for this base (e.g., '2' in binary)
        throw LexerError.invalidInteger(span: tokenSpan,
          "Invalid digit '\(char)' in \(prefix) literal")
      } else if char == "." {
        // Check if this is a float attempt
        if let nextChar = getNextChar() {
          if nextChar.isNumber || validSet.contains(nextChar) {
            throw LexerError.invalidFloat(span: tokenSpan,
              "\(prefix) literals do not support floating point")
          }
          unreadChar(nextChar)
        }
        unreadChar(char)
        break
      } else {
        unreadChar(char)
        break
      }
    }
    
    // Must have at least one valid digit after prefix
    guard !digits.isEmpty else {
      throw LexerError.invalidInteger(span: tokenSpan,
        "\(prefix) literal must have at least one digit")
    }
    
    // Check for type suffix (reuse extracted method)
    try checkAndRejectTypeSuffix(isFloat: false)

    // Normalize to decimal text when the value fits UInt64; keep the source
    // spelling past that. Both compilers' lexers share this rule (koralc's
    // scanner normalizes the same way), so sema sees the same string for a
    // `0x`/`0b`/`0o` literal as for the decimal spelling of its value -- and
    // the same raw string when no 64-bit form exists.
    if let value = UInt64(digits, radix: base) {
      return .integer(String(value))
    }
    return .integer(prefix + digits)
  }

  // Read a number, handling both integers and floats
  // Returns the number as a string to support arbitrary precision
  //
  // Digit separator rule (`_`): a separator may only sit between two digits of
  // the same digit run (integer part, fractional part, or exponent digits).
  // It may not lead, not trail, not double, and not sit against `.`:
  // `1_000`, `1.0_0`, `1_0e1_0` are fine; `1_`, `_1`, `1__0`, `1_.0`, `1.0_`
  // are lexical errors. `_1` never reaches this method (`_` starts an
  // identifier), and `1._x` is member access on `1`, not a float.
  private func readNumber() throws -> NumberLiteral {
    var numStr = ""
    var hasDot = false
    // Whether the previous consumed character of the current digit run was a
    // digit. A `_` is only legal when it sits between two digits.
    var lastWasDigit = false
    while let char = getNextChar() {
      if char.isNumber {
        // Check for base prefix when first digit is '0'
        if char == "0" && numStr.isEmpty {
          if let prefixChar = getNextChar() {
            switch prefixChar {
            case "b":
              return try readIntegerWithBase(2, prefix: "0b", validDigits: "01")
            case "o":
              return try readIntegerWithBase(8, prefix: "0o", validDigits: "01234567")
            case "x":
              return try readIntegerWithBase(16, prefix: "0x", validDigits: "0123456789abcdefABCDEF")
            default:
              unreadChar(prefixChar)
            }
          }
        }
        numStr.append(char)
        lastWasDigit = true
      } else if char == "_" {
        // Digit separator (e.g. 1_000_000): must sit between two digits of
        // this digit run.
        guard lastWasDigit, let next = getNextChar(), next.isNumber else {
          throw LexerError.invalidInteger(span: tokenSpan,
            "Invalid digit separator '_' in numeric literal")
        }
        numStr.append(next)
        lastWasDigit = true
      } else if char == "." {
        // Check if this is a range operator (.., ..., etc.) rather than a decimal point
        if let nextChar = getNextChar() {
          if nextChar == "." || nextChar == "<" {
            // This is a range operator, not a decimal point
            unreadChar(nextChar)
            unreadChar(char)
            break
          }
          // Check if next char is a digit (valid decimal)
          if !nextChar.isNumber {
            // Not a decimal number, put back both chars
            unreadChar(nextChar)
            unreadChar(char)
            break
          }
          unreadChar(nextChar)
        } else {
          // EOF after dot, put back the dot
          unreadChar(char)
          break
        }
        
        if hasDot {
          throw LexerError.invalidFloat(span: tokenSpan, "consecutive dots are not allowed")
        }
        hasDot = true
        numStr.append(char)
        lastWasDigit = false
      } else if char == "e" {
        // Exponent notation: e.g. 1e10, 2.5e-3, 1e+6
        // Peek ahead to confirm this is actually an exponent: `e` only starts
        // one when followed by a digit or [sign] digit. Otherwise it belongs to
        // a following identifier (`1exp` is `1` then `exp`).
        if let nextChar = getNextChar() {
          let isSign = nextChar == "+" || nextChar == "-"
          if isSign {
            // Need a digit after the sign
            if let digitChar = getNextChar() {
              if digitChar.isNumber {
                numStr.append(char)   // e/E
                numStr.append(nextChar) // +/-
                numStr.append(digitChar)
                hasDot = true // treat as float
                lastWasDigit = true
              } else {
                unreadChar(digitChar)
                unreadChar(nextChar)
                unreadChar(char)
                break
              }
            } else {
              unreadChar(nextChar)
              unreadChar(char)
              break
            }
          } else if nextChar.isNumber {
            numStr.append(char)    // e/E
            numStr.append(nextChar)
            hasDot = true // treat as float
            lastWasDigit = true
          } else {
            unreadChar(nextChar)
            unreadChar(char)
            break
          }
          // Consume remaining exponent digits ('_' only between digits)
          while let expChar = getNextChar() {
            if expChar.isNumber {
              numStr.append(expChar)
              lastWasDigit = true
            } else if expChar == "_" {
              guard lastWasDigit, let nextExp = getNextChar(), nextExp.isNumber else {
                throw LexerError.invalidInteger(span: tokenSpan,
                  "Invalid digit separator '_' in numeric literal")
              }
              numStr.append(nextExp)
              lastWasDigit = true
            } else {
              unreadChar(expChar)
              break
            }
          }
        } else {
          unreadChar(char)
          break
        }
      } else {
        unreadChar(char)
        break
      }
    }

    // Koral has no C-style octal literals: a decimal literal may not carry
    // leading zeros (write `0o7` for octal). Otherwise `007` reaches the C
    // backend as an octal constant and silently changes value.
    let integerPart = numStr.prefix { $0.isNumber }
    if integerPart.count > 1 && integerPart.hasPrefix("0") {
      throw LexerError.invalidInteger(span: tokenSpan,
        "Leading zeros are not allowed in integer literals")
    }

    if !hasDot, let unit = readDurationSuffixIfPresent() {
      return .duration(value: numStr, unit: unit)
    }

    try checkAndRejectTypeSuffix(isFloat: hasDot)

    if hasDot {
      return .float(numStr)
    }
    return .integer(numStr)
  }

  // Read a multiline string literal delimited by """...""" (Swift-style indentation rules).
  // The opening """ must be followed immediately by a newline.
  // The closing """ must begin on a new line; its leading whitespace defines the indentation
  // prefix that is stripped from every content line.
  // Supports the same escape sequences and \(...) interpolation as regular strings.
  private func readMultilineStringToken() throws -> Token {
    // Consume the mandatory newline after the opening """
    guard let firstChar = getNextChar(), firstChar.isNewline else {
      throw LexerError.invalidString(span: tokenSpan,
        "multi-line string literal content must begin on a new line")
    }

    // Collect raw lines until we find """ at the start of a new line (after indentation).
    // Each element is the raw text of a content line (without the trailing newline).
    var rawLines: [String] = []
    var closingIndent: String = ""

    lineLoop: while true {
      var currentLine = ""

      while let char = getNextChar() {
        if char == " " || char == "\t" {
          currentLine.append(char)
          continue
        }
        unreadChar(char)
        break
      }

      let delimiterState = saveState()
      if let first = getNextChar(), first == "\"",
         let second = getNextChar(), second == "\"",
         let third = getNextChar(), third == "\"" {
        closingIndent = currentLine
        break lineLoop
      }
      restoreState(delimiterState)

      while let char = getNextChar() {
        if char.isNewline {
          if currentLine.contains("\"\"\"") {
            throw LexerError.invalidString(span: tokenSpan,
              "multi-line string literal closing delimiter must begin on a new line")
          }
          rawLines.append(currentLine)
          continue lineLoop
        }
        currentLine.append(char)
      }

      if currentLine.contains("\"\"\"") {
        throw LexerError.invalidString(span: tokenSpan,
          "multi-line string literal closing delimiter must begin on a new line")
      }
      throw LexerError.invalidString(span: tokenSpan, "unterminated multiline string literal")
    }

    // Validate that every content line either is empty or starts with closingIndent
    for line in rawLines {
      if line.isEmpty { continue }
      if !line.hasPrefix(closingIndent) {
        throw LexerError.invalidString(span: tokenSpan,
          "insufficient indentation in multiline string literal: each line must be indented at least as much as the closing \"\"\"")
      }
    }

    // Strip the closing indent prefix from each line
    let strippedLines = rawLines.map { line -> String in
      if line.isEmpty { return "" }
      return String(line.dropFirst(closingIndent.count))
    }

    // Now process escape sequences and interpolation on the joined content.
    // We join lines with \n, then lex the escape/interpolation sequences.
    let joined = strippedLines.joined(separator: "\n")

    // Parse escape sequences and interpolation from the joined content string.
    return try processStringContent(joined, isMultiline: true)
  }

  // Shared helper: process escape sequences and \(...) interpolation in a raw string value.
  // Returns .string or .interpolatedString token.
  private func processStringContent(_ content: String, isMultiline: Bool) throws -> Token {
    var literalBuffer = ""
    var parts: [InterpolatedStringPart] = []
    var sawInterpolation = false

    var idx = content.startIndex
    while idx < content.endIndex {
      let char = content[idx]
      idx = content.index(after: idx)

      if char == "\\" {
        guard idx < content.endIndex else {
          throw LexerError.invalidString(span: tokenSpan, "unterminated escape sequence")
        }
        let escaped = content[idx]
        idx = content.index(after: idx)

        if escaped == "(" {
          sawInterpolation = true
          if !literalBuffer.isEmpty {
            parts.append(.stringPart(literalBuffer))
            literalBuffer = ""
          }
          // `processStringContent` walks a de-quoted buffer with no absolute
          // positions, so the fragment keeps the literal's own start.
          parts.append(.interpolationStart(tokenStartLocation))
          // Extract interpolation expression from content string
          var expr = ""
          var depth = 1
          while idx < content.endIndex {
            let c = content[idx]
            idx = content.index(after: idx)
            if c == "(" {
              depth += 1
              expr.append(c)
            } else if c == ")" {
              depth -= 1
              if depth == 0 { break }
              expr.append(c)
            } else {
              expr.append(c)
            }
          }
          if depth != 0 {
            throw LexerError.invalidString(span: tokenSpan, "unterminated string interpolation")
          }
          parts.append(.stringPart(expr))
          parts.append(.interpolationEnd)
          continue
        }

        switch escaped {
        case "n": literalBuffer.append("\n")
        case "t": literalBuffer.append("\t")
        case "r": literalBuffer.append("\r")
        case "v": literalBuffer.append("\u{000B}")
        case "f": literalBuffer.append("\u{000C}")
        case "0": literalBuffer.append("\0")
        case "\\": literalBuffer.append("\\")
        case "\"": literalBuffer.append("\"")
        case "'": literalBuffer.append("'")
        case "x":
          var hex = ""
          for _ in 0..<2 {
            guard idx < content.endIndex else {
              throw LexerError.invalidString(span: tokenSpan, "\\x escape requires exactly 2 hex digits")
            }
            let h = content[idx]
            idx = content.index(after: idx)
            guard h.isHexDigit else {
              throw LexerError.invalidString(span: tokenSpan, "invalid hex digit '\(h)' in \\x escape")
            }
            hex.append(h)
          }
          let byte = UInt8(hex, radix: 16)!
          literalBuffer.append(Character(UnicodeScalar(byte)))
        case "u":
          guard idx < content.endIndex, content[idx] == "{" else {
            throw LexerError.invalidString(span: tokenSpan, "\\u escape requires braces: \\u{HHHH}")
          }
          idx = content.index(after: idx)
          var hex = ""
          while idx < content.endIndex {
            let h = content[idx]
            idx = content.index(after: idx)
            if h == "}" { break }
            guard h.isHexDigit else {
              throw LexerError.invalidString(span: tokenSpan, "invalid hex digit '\(h)' in \\u escape")
            }
            hex.append(h)
            if hex.count > 6 {
              throw LexerError.invalidString(span: tokenSpan, "\\u escape has too many digits (max 6)")
            }
          }
          guard !hex.isEmpty else {
            throw LexerError.invalidString(span: tokenSpan, "\\u{} escape requires at least one hex digit")
          }
          guard let codePoint = UInt32(hex, radix: 16),
                let scalar = Unicode.Scalar(codePoint) else {
            throw LexerError.invalidString(span: tokenSpan, "\\u{\(hex)} is not a valid Unicode scalar")
          }
          literalBuffer.append(Character(scalar))
        default:
          throw LexerError.invalidString(span: tokenSpan, "unknown escape: \\\(escaped)")
        }
        continue
      }

      literalBuffer.append(char)
    }

    if sawInterpolation {
      if !literalBuffer.isEmpty {
        parts.append(.stringPart(literalBuffer))
      }
      return .interpolatedString(parts: parts)
    }
    return .string(literalBuffer)
  }

  // Read a string literal or interpolated string
  private func readStringToken() throws -> Token {
    var literalBuffer = ""
    var parts: [InterpolatedStringPart] = []
    var sawInterpolation = false

    guard let startChar = getNextChar(), startChar == "\"" else {
      throw LexerError.invalidString(span: tokenSpan, "expected string start with \"")
    }
    let quote = startChar

    // Check for multiline string: """
    if let second = getNextChar() {
      if second == "\"" {
        if let third = getNextChar() {
          if third == "\"" {
            // Opening """ consumed — delegate to multiline handler
            return try readMultilineStringToken()
          }
          unreadChar(third)
        }
        // Two quotes: empty string "" followed by another "
        unreadChar(second)
      } else {
        unreadChar(second)
      }
    }

    while let char = getNextChar() {
      if char == quote {
        if sawInterpolation {
          if !literalBuffer.isEmpty {
            parts.append(.stringPart(literalBuffer))
          }
          return .interpolatedString(parts: parts)
        }
        return .string(literalBuffer)
      }

      if char == "\\" {
        guard let escaped = getNextChar() else {
          throw LexerError.invalidString(span: tokenSpan, "unterminated escape sequence")
        }

        if escaped == "(" {
          sawInterpolation = true
          if !literalBuffer.isEmpty {
            parts.append(.stringPart(literalBuffer))
            literalBuffer = ""
          }
          parts.append(.interpolationStart(currentLocation))
          let expr = try readInterpolationExpression()
          parts.append(.stringPart(expr))
          parts.append(.interpolationEnd)
          continue
        }

        switch escaped {
        case "n": literalBuffer.append("\n")
        case "t": literalBuffer.append("\t")
        case "r": literalBuffer.append("\r")
        case "v": literalBuffer.append("\u{000B}")
        case "f": literalBuffer.append("\u{000C}")
        case "0": literalBuffer.append("\0")
        case "\\": literalBuffer.append("\\")
        case "\"": literalBuffer.append("\"")
        case "'": literalBuffer.append("'")
        case "x":
          // \xHH — exactly 2 hex digits, produces a single byte
          var hex = ""
          for _ in 0..<2 {
            guard let h = getNextChar() else {
              throw LexerError.invalidString(span: tokenSpan, "\\x escape requires exactly 2 hex digits")
            }
            guard h.isHexDigit else {
              throw LexerError.invalidString(span: tokenSpan, "invalid hex digit '\(h)' in \\x escape")
            }
            hex.append(h)
          }
          let byte = UInt8(hex, radix: 16)!
          literalBuffer.append(Character(UnicodeScalar(byte)))
        case "u":
          // \u{HHHH} — 1–6 hex digits, produces a Unicode scalar
          guard let brace = getNextChar(), brace == "{" else {
            throw LexerError.invalidString(span: tokenSpan, "\\u escape requires braces: \\u{HHHH}")
          }
          var hex = ""
          while let h = getNextChar() {
            if h == "}" { break }
            guard h.isHexDigit else {
              throw LexerError.invalidString(span: tokenSpan, "invalid hex digit '\(h)' in \\u escape")
            }
            hex.append(h)
            if hex.count > 6 {
              throw LexerError.invalidString(span: tokenSpan, "\\u escape has too many digits (max 6)")
            }
          }
          guard !hex.isEmpty else {
            throw LexerError.invalidString(span: tokenSpan, "\\u{} escape requires at least one hex digit")
          }
          guard let codePoint = UInt32(hex, radix: 16),
                let scalar = Unicode.Scalar(codePoint) else {
            throw LexerError.invalidString(span: tokenSpan, "\\u{\(hex)} is not a valid Unicode scalar")
          }
          literalBuffer.append(Character(scalar))
        default:
          throw LexerError.invalidString(span: tokenSpan, "unknown escape: \\\(escaped)")
        }
        continue
      }

      literalBuffer.append(char)
    }

    throw LexerError.invalidString(span: tokenSpan, "unterminated string literal")
  }

  // Read a rune literal (single-quoted): 'A', '\n', '\u{1F600}'
  // Produces a .rune(String) token where the string is the post-escape content.
  private func readInterpolationExpression() throws -> String {
    var expr = ""
    var depth = 1

    while let char = getNextChar() {
      if char == "\\" {
        throw LexerError.invalidString(span: tokenSpan, "escape sequences are not allowed in string interpolation")
      }

      if char == "\"" || char == "'" {
        expr.append(char)
        try readInterpolationStringLiteral(quote: char, into: &expr)
        continue
      }

      if char == "(" {
        depth += 1
        expr.append(char)
        continue
      }

      if char == ")" {
        depth -= 1
        if depth == 0 {
          return expr
        }
        expr.append(char)
        continue
      }

      expr.append(char)
    }

    throw LexerError.invalidString(span: tokenSpan, "unterminated string interpolation")
  }

  private func readInterpolationStringLiteral(quote: Character, into expr: inout String) throws {
    while let char = getNextChar() {
      expr.append(char)
      if char == "\\" {
        throw LexerError.invalidString(span: tokenSpan, "escape sequences are not allowed in string interpolation")
      }
      if char == quote {
        return
      }
    }

    throw LexerError.invalidString(span: tokenSpan, "unterminated string interpolation")
  }

  private func readQuoteToken() throws -> Token {
    // The opening ' has already been consumed by the main dispatch.
    // Read the next character to decide: rune literal or escape sequence?
    guard let next = getNextChar() else {
      throw LexerError.invalidString(span: tokenSpan, "unterminated rune literal")
    }

    if next.isLetter || next == "_" {
      // Rune literal: 'a' or '\\n'
      var name = String(next)
      while let c = getNextChar() {
        if c.isLetter || c.isNumber || c == "_" {
          name.append(c)
        } else {
          unreadChar(c)
          break
        }
      }
      // Must be followed by a closing quote for rune literal
      guard let close = getNextChar() else {
        throw LexerError.invalidString(span: tokenSpan, "unterminated rune literal")
      }
      guard close == "'" else {
        throw LexerError.invalidString(span: tokenSpan, "expected closing quote for rune literal")
      }
      return .rune(name)
    }

    // Not a letter/underscore → must be a rune literal
    // unreadChar(next) and readQuote are already consumed; reconstruct by
    // unreading next and letting readRuneToken re-read the full rune literal.
    // But readRuneToken expects to read the opening ' itself, so we need
    // to unread both. Since we can only unread one char, handle this case inline.
    var literalBuffer = String(next)

    if next == "\\" {
      guard let escaped = getNextChar() else {
        throw LexerError.invalidString(span: tokenSpan, "unterminated escape sequence in rune literal")
      }
      literalBuffer = try readRuneEscape(escaped)
    }

    // Read until closing '
    while let char = getNextChar() {
      if char == "'" {
        return .rune(literalBuffer)
      }
      if char == "\\" {
        guard let escaped = getNextChar() else {
          throw LexerError.invalidString(span: tokenSpan, "unterminated escape sequence in rune literal")
        }
        literalBuffer += try readRuneEscape(escaped)
        continue
      }
      literalBuffer.append(char)
    }

    throw LexerError.invalidString(span: tokenSpan, "unterminated rune literal")
  }

  private func readRuneEscape(_ escaped: Character) throws -> String {
    switch escaped {
    case "n": return "\n"
    case "t": return "\t"
    case "r": return "\r"
    case "v": return "\u{000B}"
    case "f": return "\u{000C}"
    case "0": return "\0"
    case "\\": return "\\"
    case "'": return "'"
    case "\"": return "\""
    case "x":
      var hex = ""
      for _ in 0..<2 {
        guard let h = getNextChar() else {
          throw LexerError.invalidString(span: tokenSpan, "\\x escape requires exactly 2 hex digits")
        }
        guard h.isHexDigit else {
          throw LexerError.invalidString(span: tokenSpan, "invalid hex digit '\(h)' in \\x escape")
        }
        hex.append(h)
      }
      let byte = UInt8(hex, radix: 16)!
      return String(Character(UnicodeScalar(byte)))
    case "u":
      guard let brace = getNextChar(), brace == "{" else {
        throw LexerError.invalidString(span: tokenSpan, "\\u escape requires braces: \\u{HHHH}")
      }
      var hex = ""
      while let h = getNextChar() {
        if h == "}" { break }
        guard h.isHexDigit else {
          throw LexerError.invalidString(span: tokenSpan, "invalid hex digit '\(h)' in \\u escape")
        }
        hex.append(h)
        if hex.count > 6 {
          throw LexerError.invalidString(span: tokenSpan, "\\u escape has too many digits (max 6)")
        }
      }
      guard !hex.isEmpty else {
        throw LexerError.invalidString(span: tokenSpan, "\\u{} escape requires at least one hex digit")
      }
      guard let codePoint = UInt32(hex, radix: 16),
            let scalar = Unicode.Scalar(codePoint) else {
        throw LexerError.invalidString(span: tokenSpan, "\\u{\(hex)} is not a valid Unicode scalar")
      }
      return String(Character(scalar))
    default:
      throw LexerError.invalidString(span: tokenSpan, "unknown escape: \\\(escaped)")
    }
  }

  // Read an identifier
  private func readIdentifier() -> String {
    var idStr = ""
    while let char = getNextChar() {
      if char.isLetter || char.isNumber || char == "_" {
        idStr.append(char)
      } else {
        unreadChar(char)
        break
      }
    }
    return idStr
  }

  // Get next token
  public func getNextToken() throws -> Token {
    // Track whether any newline was crossed before this token.
    _hasNewlineBeforeCurrentToken = try skipWhitespaceAndComments()
    
    // Record token start position before reading the first character
    markTokenStart()
    
    guard let char = getNextChar() else {
      return .eof
    }
    switch char {
    case "+":
      if let nextChar = getNextChar() {
        if nextChar == "=" { return .plusEqual }
        unreadChar(nextChar)
      }
      return .plus
    case "-":
      if let nextChar = getNextChar() {
        if nextChar == "=" { return .minusEqual }
        if nextChar == ">" { return .arrow }
        unreadChar(nextChar)
      }
      return .minus
    case "*":
      if let nextChar = getNextChar() {
        if nextChar == "=" { return .multiplyEqual }
        unreadChar(nextChar)
      }
      return .multiply
    case "/":
      if let nextChar = getNextChar() {
        if nextChar == "/" {
          let commentSawNewline = skipLineComment()
          // Re-track newlines after comment
          let sawNewline = try skipWhitespaceAndComments()
          _hasNewlineBeforeCurrentToken = _hasNewlineBeforeCurrentToken || commentSawNewline || sawNewline
          return try getNextToken()
        } else if nextChar == "*" {
          let commentSawNewline = try skipBlockComment()
          // Re-track newlines after comment
          let sawNewline = try skipWhitespaceAndComments()
          _hasNewlineBeforeCurrentToken = _hasNewlineBeforeCurrentToken || commentSawNewline || sawNewline
          return try getNextToken()
        } else if nextChar == "=" {
          return .divideEqual
        } else {
          unreadChar(nextChar)
        }
      }
      return .divide
    case "%":
      if let nextChar = getNextChar() {
        if nextChar == "=" { return .remainderEqual }
        unreadChar(nextChar)
      }
      return .remainder
    case "?":
      return .questionMark
    case "^":
      if let nextChar = getNextChar() {
        if nextChar == "=" { return .caretEqual }
        unreadChar(nextChar)
      }
      return .caret
    case "=":
      if let nextChar = getNextChar() {
        if nextChar == "=" {
          let thirdChar = getNextChar()
          if thirdChar == "=" {
            return .identityEqual
          }
          if let thirdChar { unreadChar(thirdChar) }
          return .equalEqual
        }
        if nextChar == ">" {
          return .fatArrow
        }
        unreadChar(nextChar)
      }
      return .equal
    case "!":
      // `!` is unary bitwise NOT; followed by `=` / `==` it is the
      // value / identity not-equal token.
      if let nextChar = getNextChar() {
        if nextChar == "=" {
          let thirdChar = getNextChar()
          if thirdChar == "=" {
            return .identityNotEqual
          }
          if let thirdChar { unreadChar(thirdChar) }
          return .notEqual
        }
        unreadChar(nextChar)
      }
      return .bang
    case "&":
      if let nextChar = getNextChar() {
        if nextChar == "=" { return .ampersandEqual }
        unreadChar(nextChar)
      }
      return .ampersand
    case "|":
      if let nextChar = getNextChar() {
        if nextChar == "=" { return .pipeEqual }
        unreadChar(nextChar)
      }
      return .pipe
    case "~":
      return .tilde
    case ">":
      if let nextChar = getNextChar() {
        if nextChar == ">" {
          if let nextNextChar = getNextChar() {
            if nextNextChar == "=" { return .rightShiftEqual }
            unreadChar(nextNextChar)
          }
          return .rightShift
        }
        if nextChar == "=" {
          return .greaterEqual
        }
        unreadChar(nextChar)
      }
      return .greater
    case "<":
      if let nextChar = getNextChar() {
        if nextChar == "<" {
          if let nextNextChar = getNextChar() {
            if nextNextChar == "=" { return .leftShiftEqual }
            unreadChar(nextNextChar)
          }
          return .leftShift
        }
        if nextChar == ">" {
          throw LexerError.rejectedSyntax(
            span: tokenSpan, "'<>' is not supported; use '!='")
        }
        if nextChar == "=" {
          return .lessEqual
        }
        if nextChar == "." {
          if let nextNextChar = getNextChar() {
            if nextNextChar == "." {
              if let nextNextNextChar = getNextChar() {
                if nextNextNextChar == "<" {
                  return .lessRangeLess
                }
                if nextNextNextChar == "." {
                  return .lessEllipsis
                }
                unreadChar(nextNextNextChar)
              }
              return .lessRange
            }
            unreadChar(nextNextChar)
          }
        }
        unreadChar(nextChar)
      }
      return .less
    case ";":
      return .semicolon
    case "#":
      return .hash
    case "(":
      return .leftParen
    case ")":
      return .rightParen
    case ",":
      return .comma
    case "{":
      return .leftBrace
    case "}":
      return .rightBrace
    case "[":
      return .leftBracket
    case "]":
      return .rightBracket
    case ":":
      if let nextChar = getNextChar() {
        if nextChar == ":" {
          return .doubleColon
        }
        unreadChar(nextChar)
      }
      return .colon
    case ".":
      if let nextChar = getNextChar() {
        if nextChar == "." {
          if let nextNextChar = getNextChar() {
            if nextNextChar == "." {
              if let nextNextNextChar = getNextChar() {
                if nextNextNextChar == "<" {
                  return .ellipsisLess
                }
                unreadChar(nextNextNextChar)
              }
              return .ellipsis
            }
            if nextNextChar == "<" {
              return .rangeLess
            }
            unreadChar(nextNextChar)
          }
          return .range
        }
        unreadChar(nextChar)
      }
      return .dot
    case "\"":
      unreadChar(char)
      return try readStringToken()
    case "'":
      let token = try readQuoteToken()
      return token
    case let c where c.isNumber:
      unreadChar(c)
      let numberLiteral = try readNumber()
      return switch numberLiteral {
      case .integer(let num):
        .integer(num)
      case .duration(let value, let unit):
        .durationLiteral(value: value, unit: unit)
      case .float(let num):
        .float(num)
      }
    case let c where c.isLetter || c == "_":
      unreadChar(c)
      let id = readIdentifier()
      return switch id {
      case "let": .letKeyword
      case "mutable": .mutableKeyword
      case "sendable": .sendableKeyword
      case "true": .bool(true)
      case "false": .bool(false)
      case "null": .nullLiteral
      case "if": .ifKeyword
      case "then": .thenKeyword
      case "else": .elseKeyword
      case "while": .whileKeyword
      case "and": .andKeyword
      case "or": .orKeyword
      case "not": .notKeyword
      case "type": .typeKeyword
      case "is": .isKeyword
      case "in": .inKeyword
      case "as": .asKeyword
      case "given": .givenKeyword
      case "trait": .traitKeyword
      case "when": .whenKeyword
      case "intrinsic": .intrinsicKeyword
      case "foreign": .foreignKeyword
      case "private": .privateKeyword
      case "internal": .internalKeyword
      case "protected": .protectedKeyword
      case "public": .publicKeyword
      case "self": .selfKeyword
      case "Self": .selfTypeKeyword
      case "using": .usingKeyword
      case "return": .returnKeyword
      case "break": .breakKeyword
      case "continue": .continueKeyword
      case "for": .forKeyword
      // raw is no longer a keyword; use '!' for raw pointers
      case "defer": .deferKeyword
      case "unsafe": .unsafeKeyword
      case "locked": .lockedKeyword
      case "where": .whereKeyword
      default: .identifier(id)
      }
    default:
      throw LexerError.unexpectedCharacter(span: tokenSpan, String(char))
    }
  }
}
