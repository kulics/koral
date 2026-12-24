import Foundation

private func manifestTOMLError(_ path: String, _ detail: String) -> Error {
  PackageManifestError.message("Invalid TOML manifest \(path): \(detail)")
}

private struct ManifestTOMLParser {
  private let source: [Character]
  private var index: Int = 0
  private var currentPath: [String] = []
  private var root: [String: Any] = [:]
  private var definedTables: Set<[String]> = []

  init(_ text: String) {
    source = Array(text)
  }

  mutating func parse(path: String) throws -> [String: Any] {
    for statement in try logicalStatements() {
      let trimmed = statement.trimmingCharacters(in: .whitespaces)
      if trimmed.isEmpty { continue }
      if trimmed.hasPrefix("[") {
        if trimmed.hasPrefix("[[") {
          throw manifestTOMLError(path, "array-of-tables are not part of the manifest schema")
        }
        guard trimmed.hasSuffix("]") else {
          throw manifestTOMLError(path, "unterminated table header")
        }
        let body = String(trimmed.dropFirst().dropLast())
        currentPath = try parseKeyPath(body, path: path)
        if definedTables.contains(currentPath) {
          throw manifestTOMLError(path, "table redefined: \(currentPath.joined(separator: "."))")
        }
        definedTables.insert(currentPath)
        try ensureTable(at: currentPath, path: path, in: &root)
        continue
      }

      var reader = CharacterReader(Array(trimmed))
      let keyPath = try reader.readKeyPath(path: path)
      reader.skipWhitespace()
      try reader.expect("=", path: path)
      let value = try reader.readValue(path: path)
      reader.skipWhitespace()
      guard reader.isAtEnd else {
        throw manifestTOMLError(path, "unexpected characters after value")
      }
      try insert(value, at: currentPath + keyPath, path: path, in: &root)
    }
    return root
  }

  private func logicalStatements() throws -> [String] {
    var result: [String] = []
    var current = ""
    var inBasic = false
    var inLiteral = false
    var escaped = false
    var inComment = false
    var arrayDepth = 0
    var inlineDepth = 0
    var seenEquals = false

    for char in source {
      if inComment {
        if char == "\n" {
          inComment = false
          if arrayDepth > 0 || inlineDepth > 0 {
            current.append(" ")
          } else {
            if !current.trimmingCharacters(in: .whitespaces).isEmpty {
              result.append(current)
            }
            current = ""
            seenEquals = false
          }
        }
        continue
      }

      if inBasic {
        current.append(char)
        if escaped {
          escaped = false
        } else if char == "\\" {
          escaped = true
        } else if char == "\"" {
          inBasic = false
        }
        continue
      }
      if inLiteral {
        current.append(char)
        if char == "'" {
          inLiteral = false
        }
        continue
      }

      switch char {
      case "\"":
        inBasic = true
        current.append(char)
      case "'":
        inLiteral = true
        current.append(char)
      case "#":
        inComment = true
      case "=":
        seenEquals = true
        current.append(char)
      case "[" where seenEquals:
        arrayDepth += 1
        current.append(char)
      case "]" where seenEquals && arrayDepth > 0:
        arrayDepth -= 1
        current.append(char)
      case "{" where seenEquals:
        inlineDepth += 1
        current.append(char)
      case "}" where seenEquals && inlineDepth > 0:
        inlineDepth -= 1
        current.append(char)
      case "\n":
        if arrayDepth > 0 || inlineDepth > 0 {
          current.append(" ")
        } else {
          if !current.trimmingCharacters(in: .whitespaces).isEmpty {
            result.append(current)
          }
          current = ""
          seenEquals = false
        }
      default:
        current.append(char)
      }
    }

    if inBasic || inLiteral || arrayDepth != 0 || inlineDepth != 0 {
      throw manifestTOMLError("", "unterminated TOML value")
    }
    if !current.trimmingCharacters(in: .whitespaces).isEmpty {
      result.append(current)
    }
    return result
  }

  private func parseKeyPath(_ text: String, path: String) throws -> [String] {
    var reader = CharacterReader(Array(text))
    let result = try reader.readKeyPath(path: path)
    reader.skipWhitespace()
    guard reader.isAtEnd else {
      throw manifestTOMLError(path, "invalid table key")
    }
    return result
  }

  private func ensureTable(
    at path: [String],
    path errorPath: String,
    in table: inout [String: Any]
  ) throws {
    guard let first = path.first else { return }
    if path.count == 1 {
      if let existing = table[first] {
        guard existing is [String: Any] else {
          throw manifestTOMLError(errorPath, "table conflicts with value '\(first)'")
        }
      } else {
        table[first] = [String: Any]()
      }
      return
    }

    var child: [String: Any]
    if let existing = table[first] {
      guard let existingTable = existing as? [String: Any] else {
        throw manifestTOMLError(errorPath, "table conflicts with value '\(first)'")
      }
      child = existingTable
    } else {
      child = [:]
    }
    try ensureTable(at: Array(path.dropFirst()), path: errorPath, in: &child)
    table[first] = child
  }

  private func insert(
    _ value: Any,
    at path: [String],
    path errorPath: String,
    in table: inout [String: Any]
  ) throws {
    guard let first = path.first else { return }
    if path.count == 1 {
      guard table[first] == nil else {
        throw manifestTOMLError(errorPath, "key redefined: \(first)")
      }
      table[first] = value
      return
    }

    var child: [String: Any]
    if let existing = table[first] {
      guard let existingTable = existing as? [String: Any] else {
        throw manifestTOMLError(errorPath, "dotted key conflicts with value '\(first)'")
      }
      child = existingTable
    } else {
      child = [:]
    }
    try insert(value, at: Array(path.dropFirst()), path: errorPath, in: &child)
    table[first] = child
  }
}

private struct CharacterReader {
  private let chars: [Character]
  private var index: Int = 0

  init(_ chars: [Character]) {
    self.chars = chars
  }

  var isAtEnd: Bool { index >= chars.count }

  mutating func skipWhitespace() {
    while !isAtEnd, chars[index].isWhitespace {
      index += 1
    }
  }

  mutating func expect(_ expected: Character, path: String) throws {
    skipWhitespace()
    guard !isAtEnd, chars[index] == expected else {
      throw manifestTOMLError(path, "expected '\(expected)'")
    }
    index += 1
  }

  mutating func readKeyPath(path: String) throws -> [String] {
    var result: [String] = []
    while true {
      skipWhitespace()
      guard !isAtEnd else {
        throw manifestTOMLError(path, "missing key")
      }
      if chars[index] == "\"" {
        result.append(try readBasicString(path: path))
      } else if chars[index] == "'" {
        result.append(try readLiteralString(path: path))
      } else {
        let start = index
        while !isAtEnd {
          let char = chars[index]
          if char == "." || char == "=" || char == "]" || char.isWhitespace {
            break
          }
          guard char.isLetter || char.isNumber || char == "_" || char == "-" else {
            throw manifestTOMLError(path, "invalid bare key")
          }
          index += 1
        }
        guard index > start else {
          throw manifestTOMLError(path, "missing key")
        }
        result.append(String(chars[start..<index]))
      }
      skipWhitespace()
      if isAtEnd || chars[index] != "." {
        return result
      }
      index += 1
    }
  }

  mutating func readValue(path: String) throws -> Any {
    skipWhitespace()
    guard !isAtEnd else {
      throw manifestTOMLError(path, "missing value")
    }
    switch chars[index] {
    case "\"":
      return try readBasicString(path: path)
    case "'":
      return try readLiteralString(path: path)
    case "[":
      return try readArray(path: path)
    case "{":
      return try readInlineTable(path: path)
    default:
      let start = index
      while !isAtEnd {
        let char = chars[index]
        if char == "," || char == "}" || char.isWhitespace {
          break
        }
        index += 1
      }
      let token = String(chars[start..<index])
      if token == "true" { return true }
      if token == "false" { return false }
      if let integer = Int64(token) { return integer }
      if let number = Double(token) { return number }
      throw manifestTOMLError(path, "unsupported bare value '\(token)'")
    }
  }

  private mutating func readArray(path: String) throws -> [Any] {
    try expect("[", path: path)
    var result: [Any] = []
    skipWhitespace()
    if !isAtEnd, chars[index] == "]" {
      index += 1
      return result
    }
    while true {
      result.append(try readValue(path: path))
      skipWhitespace()
      if !isAtEnd, chars[index] == "," {
        index += 1
        skipWhitespace()
        if !isAtEnd, chars[index] == "]" {
          index += 1
          return result
        }
        continue
      }
      try expect("]", path: path)
      return result
    }
  }

  private mutating func readInlineTable(path: String) throws -> [String: Any] {
    try expect("{", path: path)
    var result: [String: Any] = [:]
    skipWhitespace()
    if !isAtEnd, chars[index] == "}" {
      index += 1
      return result
    }
    while true {
      let keyPath = try readKeyPath(path: path)
      skipWhitespace()
      try expect("=", path: path)
      let value = try readValue(path: path)
      var copy = result
      try ManifestTOMLParser.insertIntoInline(
        value,
        at: keyPath,
        path: path,
        in: &copy
      )
      result = copy
      skipWhitespace()
      if !isAtEnd, chars[index] == "," {
        index += 1
        skipWhitespace()
        continue
      }
      try expect("}", path: path)
      return result
    }
  }

  private mutating func readBasicString(path: String) throws -> String {
    try expect("\"", path: path)
    var out = ""
    while !isAtEnd {
      let char = chars[index]
      index += 1
      if char == "\"" {
        return out
      }
      if char != "\\" {
        guard char != "\n" else {
          throw manifestTOMLError(path, "newline in basic string")
        }
        out.append(char)
        continue
      }
      guard !isAtEnd else {
        throw manifestTOMLError(path, "unterminated escape")
      }
      let escaped = chars[index]
      index += 1
      switch escaped {
      case "b": out.append("\u{8}")
      case "t": out.append("\t")
      case "n": out.append("\n")
      case "f": out.append("\u{C}")
      case "r": out.append("\r")
      case "\"": out.append("\"")
      case "\\": out.append("\\")
      case "u":
        out.append(try readUnicodeScalar(length: 4, path: path))
      case "U":
        out.append(try readUnicodeScalar(length: 8, path: path))
      default:
        throw manifestTOMLError(path, "invalid escape sequence")
      }
    }
    throw manifestTOMLError(path, "unterminated basic string")
  }

  private mutating func readLiteralString(path: String) throws -> String {
    try expect("'", path: path)
    let start = index
    while !isAtEnd, chars[index] != "'" {
      guard chars[index] != "\n" else {
        throw manifestTOMLError(path, "newline in literal string")
      }
      index += 1
    }
    guard !isAtEnd else {
      throw manifestTOMLError(path, "unterminated literal string")
    }
    let result = String(chars[start..<index])
    index += 1
    return result
  }

  private mutating func readUnicodeScalar(length: Int, path: String) throws -> Character {
    guard index + length <= chars.count else {
      throw manifestTOMLError(path, "short unicode escape")
    }
    let hex = String(chars[index..<(index + length)])
    index += length
    guard let value = UInt32(hex, radix: 16),
          let scalar = UnicodeScalar(value) else {
      throw manifestTOMLError(path, "invalid unicode escape")
    }
    return Character(scalar)
  }
}

private extension ManifestTOMLParser {
  static func insertIntoInline(
    _ value: Any,
    at path: [String],
    path errorPath: String,
    in table: inout [String: Any]
  ) throws {
    guard let first = path.first else { return }
    if path.count == 1 {
      guard table[first] == nil else {
        throw manifestTOMLError(errorPath, "key redefined: \(first)")
      }
      table[first] = value
      return
    }
    var child = (table[first] as? [String: Any]) ?? [:]
    try insertIntoInline(value, at: Array(path.dropFirst()), path: errorPath, in: &child)
    table[first] = child
  }
}

private func expectTOMLTable(
  _ value: Any?,
  path: String
) throws -> [String: Any] {
  guard let table = value as? [String: Any] else {
    throw PackageManifestError.invalidField(path: path, message: "expected table")
  }
  return table
}

private func rejectUnknownTOMLFields(
  _ table: [String: Any],
  allowed: Set<String>,
  path: String
) throws {
  for key in table.keys.sorted() where !allowed.contains(key) {
    let field = path.isEmpty ? key : "\(path).\(key)"
    throw PackageManifestError.invalidField(path: field, message: "unsupported field")
  }
}

private func normalizeTOMLModule(
  _ raw: Any,
  path: String
) throws -> [String: Any] {
  var table = try expectTOMLTable(raw, path: path)
  try rejectUnknownTOMLFields(
    table,
    allowed: ["entry", "links", "c_sources", "target"],
    path: path
  )
  if let rawTargets = table["target"] {
    let targets = try expectTOMLTable(rawTargets, path: "\(path).target")
    for (os, rawOverlay) in targets {
      guard isOSConditionAtom(os) || os == "default" else {
        throw PackageManifestError.invalidField(
          path: "\(path).target.\(os)",
          message: "unknown target; expected windows, linux, macos, or default"
        )
      }
      let overlay = try expectTOMLTable(
        rawOverlay,
        path: "\(path).target.\(os)"
      )
      try rejectUnknownTOMLFields(
        overlay,
        allowed: ["links", "c_sources"],
        path: "\(path).target.\(os)"
      )
    }
    table.removeValue(forKey: "target")
    table["platform"] = targets
  }
  return table
}

func parseTOMLManifest(
  data: Data,
  path: String
) throws -> [String: Any] {
  guard let text = String(data: data, encoding: .utf8) else {
    throw manifestTOMLError(path, "document is not valid UTF-8")
  }
  var parser = ManifestTOMLParser(text)
  let raw = try parser.parse(path: path)
  for obsolete in ["name", "entry", "requires", "module_aliases", "links", "c_sources", "platform"] {
    if (raw[obsolete] != nil) {
      throw PackageManifestError.invalidField(
        path: obsolete,
        message: obsoleteFieldHint(obsolete)
      )
    }
  }
  try rejectUnknownTOMLFields(
    raw,
    allowed: ["package", "main", "modules", "dependencies", "lint"],
    path: ""
  )

  let package = try expectTOMLTable(raw["package"], path: "package")
  try rejectUnknownTOMLFields(
    package,
    allowed: ["name", "version"],
    path: "package"
  )

  var normalized: [String: Any] = [:]
  normalized["package"] = package["name"]
  normalized["version"] = package["version"]

  var modules: [String: Any] = [:]
  if let rawMain = raw["main"] {
    modules["."] = try normalizeTOMLModule(rawMain, path: "main")
  }
  if let rawModules = raw["modules"] {
    let moduleTable = try expectTOMLTable(rawModules, path: "modules")
    for (name, module) in moduleTable {
      guard modules[name] == nil else {
        throw PackageManifestError.invalidField(
          path: "modules.\(name)",
          message: "module name is declared more than once"
        )
      }
      modules[name] = try normalizeTOMLModule(module, path: "modules.\(name)")
    }
  }
  normalized["modules"] = modules

  if let rawDependencies = raw["dependencies"] {
    let dependencies = try expectTOMLTable(
      rawDependencies,
      path: "dependencies"
    )
    for (name, rawDependency) in dependencies {
      let dependency = try expectTOMLTable(
        rawDependency,
        path: "dependencies.\(name)"
      )
      try rejectUnknownTOMLFields(
        dependency,
        allowed: ["source", "version"],
        path: "dependencies.\(name)"
      )
    }
    normalized["dependencies"] = dependencies
  }

  if let rawLint = raw["lint"] {
    let lint = try expectTOMLTable(rawLint, path: "lint")
    try rejectUnknownTOMLFields(lint, allowed: ["exclude"], path: "lint")
    if let exclude = lint["exclude"] {
      guard let values = exclude as? [Any],
            values.allSatisfy({ $0 is String }) else {
        throw PackageManifestError.invalidField(
          path: "lint.exclude",
          message: "expected string array"
        )
      }
      normalized["exclude"] = exclude
    }
  }
  return normalized
}

func packageManifestPath(in directory: String) throws -> String {
  let root = URL(fileURLWithPath: directory).standardized
  let toml = root.appendingPathComponent("koral.toml").path
  let json = root.appendingPathComponent("koral.json").path
  let hasTOML = FileManager.default.fileExists(atPath: toml)
  let hasJSON = FileManager.default.fileExists(atPath: json)
  if hasTOML && hasJSON {
    throw PackageManifestError.message(
      "Both koral.toml and koral.json exist in \(root.path); keep exactly one manifest"
    )
  }
  if hasTOML { return toml }
  if hasJSON { return json }
  throw PackageManifestError.fileNotFound(toml)
}
