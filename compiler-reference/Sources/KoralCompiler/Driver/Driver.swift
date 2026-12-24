import Foundation

private enum TestProcessResult {
  case exit(Int32)
  case timeout
  case launchFailed(String)
}

enum DriverCommand: String {
  case build
  case run
  case check
  case test
  case emitC = "emit-c"
}

public class Driver {
  private struct NativeCompileUnit {
    let sourceURL: URL
    let objectURL: URL
    let cacheURL: URL?
    let needsCompile: Bool
    let isRuntime: Bool
    let isGenerated: Bool
  }

  /// Source manager for error rendering with code snippets
  private var sourceManager = SourceManager()

  private struct InvocationOptions {
    var packageConfigPath: String?
    var entryFilePath: String?
    var targetModuleName: String?
    var requiresRoot: String?
    var stdConfigPath: String?
    var outputDir: String?
    var noStd = false
    var optimizeArgs: [String] = Driver.defaultOptimizeArgs
    var testFilter: String?
    var exactTests = false
    var skippedTests: [String] = []
    var listTests = false
    var verboseTests = false
    var isolateTests = false

    func selectsTest(_ name: String) -> Bool {
      if let filter = testFilter {
        if exactTests ? name != filter : !name.contains(filter) {
          return false
        }
      }
      return !skippedTests.contains { name.contains($0) }
    }
  }

  /// Optimization/debug flags handed to clang for the generated C.
  /// `-O1` matches historical behaviour; `--debug` / `--release` select the
  /// conventional debug and release pair.
  private static let defaultOptimizeArgs = ["-O1"]

  /// Active clang flags for this invocation; set by `process` from the options.
  private var optimizeArgs: [String] = Driver.defaultOptimizeArgs
  private var activeTestOptions: InvocationOptions?
  private var activeTestWorkingDirectory: URL?

  public init() {}

  private func writeStdout(_ text: String, newline: Bool = true) {
    let payload = newline ? text + "\n" : text
    FileHandle.standardOutput.write(Data(payload.utf8))
  }

  private func writeStderr(_ text: String, newline: Bool = true) {
    let payload = newline ? text + "\n" : text
    FileHandle.standardError.write(Data(payload.utf8))
  }

  private func envFlag(_ name: String) -> Bool {
    guard let value = ProcessInfo.processInfo.environment[name] else {
      return false
    }
    return value == "1" || value == "true" || value == "TRUE"
  }

  private func generatedCMultiTUThresholdBytes() -> Int {
    guard let raw = ProcessInfo.processInfo.environment["KORAL_MULTI_TU_THRESHOLD"],
          let value = Int(raw.trimmingCharacters(in: .whitespacesAndNewlines)),
          value > 0 else {
      return CodeGen.generatedCMultiTUThreshold
    }
    return value
  }

  private func debugPhase(_ message: String) {
    if envFlag("KORAL_DEBUG_PHASE") {
      writeStderr("[phase] \(message)")
    }
  }

  private func phaseTimingEnabled() -> Bool {
    envFlag("KORAL_PROFILE_PHASES")
  }

  private func profilePhase(_ message: String, start: DispatchTime) {
    guard phaseTimingEnabled() else {
      return
    }
    let durationMs = (DispatchTime.now().uptimeNanoseconds - start.uptimeNanoseconds) / 1_000_000
    writeStderr("[phase-ms] \(message) duration_ms=\(durationMs)")
  }

  private func cacheDisabled() -> Bool {
    envFlag("KORAL_DISABLE_CACHE")
  }

  private func objectCacheDirectory(namespace: String) -> URL? {
    if cacheDisabled() {
      return nil
    }

    let environment = ProcessInfo.processInfo.environment
    let baseURL: URL
    if let configured = environment["KORAL_CACHE_DIR"], !configured.isEmpty {
      baseURL = URL(fileURLWithPath: configured).standardizedFileURL
    } else {
      #if os(Windows)
      if let localAppData = environment["LOCALAPPDATA"], !localAppData.isEmpty {
        baseURL = URL(fileURLWithPath: localAppData)
          .appendingPathComponent("koral")
          .appendingPathComponent("Cache")
      } else {
        baseURL = FileManager.default.homeDirectoryForCurrentUser
          .appendingPathComponent("AppData")
          .appendingPathComponent("Local")
          .appendingPathComponent("koral")
          .appendingPathComponent("Cache")
      }
      #elseif os(macOS)
      baseURL = FileManager.default.homeDirectoryForCurrentUser
        .appendingPathComponent("Library")
        .appendingPathComponent("Caches")
        .appendingPathComponent("koral")
      #else
      if let xdgCacheHome = environment["XDG_CACHE_HOME"], !xdgCacheHome.isEmpty {
        baseURL = URL(fileURLWithPath: xdgCacheHome).appendingPathComponent("koral")
      } else {
        baseURL = FileManager.default.homeDirectoryForCurrentUser
          .appendingPathComponent(".cache")
          .appendingPathComponent("koral")
      }
      #endif
    }

    let directory = baseURL
      .appendingPathComponent(namespace)
      .appendingPathComponent("v1")
    do {
      try FileManager.default.createDirectory(
        at: directory,
        withIntermediateDirectories: true
      )
      return directory
    } catch {
      writeStderr(
        "warning: \(namespace) object cache disabled: \(directory.path): \(error.localizedDescription)"
      )
      return nil
    }
  }

  private func cacheDirectory() -> URL? {
    objectCacheDirectory(namespace: "runtime")
  }

  private func generatedCacheDirectory() -> URL? {
    objectCacheDirectory(namespace: "generated")
  }

  private func isNonemptyFile(_ url: URL) -> Bool {
    guard let attributes = try? FileManager.default.attributesOfItem(atPath: url.path),
          let type = attributes[.type] as? FileAttributeType,
          type == .typeRegular,
          let size = attributes[.size] as? NSNumber,
          size.int64Value > 0 else {
      return false
    }
    return true
  }

  private func appendCacheInput(_ target: inout String, _ label: String, _ value: String) {
    target += label
    target += "="
    target += value
    target += "\n"
  }

  private func cacheFileDigest(_ url: URL) throws -> String {
    moduleIdentityHash(try String(contentsOf: url, encoding: .utf8))
  }

  private func runtimeCacheBaseDigest(
    stdPath: String,
    clangPath: String,
    optimizeArgs: [String],
    sdkPath: String?
  ) throws -> String {
    let stdURL = URL(fileURLWithPath: stdPath)
      .standardizedFileURL
      .resolvingSymlinksInPath()
    let clangURL = URL(fileURLWithPath: clangPath)
      .standardizedFileURL
      .resolvingSymlinksInPath()
    let clangAttributes = try FileManager.default.attributesOfItem(atPath: clangURL.path)
    let clangSize = (clangAttributes[.size] as? NSNumber)?.int64Value ?? 0
    let clangModified = Int64(
      (clangAttributes[.modificationDate] as? Date)?.timeIntervalSince1970 ?? 0
    )

    var input = ""
    appendCacheInput(&input, "schema", "koral-runtime-object-v2")
    appendCacheInput(&input, "abi", String(CodeGen.runtimeABIVersion))
    appendCacheInput(&input, "os", hostOSAtom)
    appendCacheInput(&input, "arch", BuildTarget.archAtom)
    appendCacheInput(&input, "clang", clangURL.path)
    appendCacheInput(&input, "clang-size", String(clangSize))
    appendCacheInput(&input, "clang-mtime-seconds", String(clangModified))
    appendCacheInput(&input, "std", stdURL.path)
    appendCacheInput(&input, "sdk", sdkPath ?? "")
    appendCacheInput(&input, "flags", optimizeArgs.joined(separator: "\n"))

    for relativePath in [
      "koral_runtime.h",
      "runtime/internal.h",
      "runtime/unicode_properties_data.h",
      "runtime/unicode_normalization_data.h",
    ] {
      let url = stdURL.appendingPathComponent(relativePath)
      appendCacheInput(
        &input,
        "dependency-path",
        url.standardizedFileURL.resolvingSymlinksInPath().path
      )
      appendCacheInput(&input, "dependency-content", try String(contentsOf: url, encoding: .utf8))
    }
    return moduleIdentityHash(input)
  }

  private func runtimeCacheKey(
    baseDigest: String,
    sourceURL: URL
  ) throws -> String {
    var input = ""
    appendCacheInput(&input, "base-digest", baseDigest)
    appendCacheInput(
      &input,
      "source-path",
      sourceURL.standardizedFileURL.resolvingSymlinksInPath().path
    )
    appendCacheInput(
      &input,
      "source-digest",
      try cacheFileDigest(sourceURL)
    )
    return moduleIdentityHash(input)
  }

  private func generatedCacheKey(
    baseDigest: String,
    sourceURL: URL,
    commonHeaderDigest: String?
  ) throws -> String {
    var input = ""
    appendCacheInput(&input, "base-digest", baseDigest)
    appendCacheInput(&input, "generated-schema", "koral-generated-object-v2")
    appendCacheInput(
      &input,
      "source-digest",
      try cacheFileDigest(sourceURL)
    )
    let ownHeaderURL = sourceURL.deletingPathExtension().appendingPathExtension("h")
    if FileManager.default.fileExists(atPath: ownHeaderURL.path) {
      appendCacheInput(
        &input,
        "own-header-digest",
        try cacheFileDigest(ownHeaderURL)
      )
    }
    appendCacheInput(&input, "common-header-digest", commonHeaderDigest ?? "")
    return moduleIdentityHash(input)
  }

  private func removeCachedObjectTemporary(_ objectURL: URL) {
    guard FileManager.default.fileExists(atPath: objectURL.path) else {
      return
    }
    do {
      try FileManager.default.removeItem(at: objectURL)
    } catch {
      writeStderr(
        "warning: could not remove object cache temporary \(objectURL.path): \(error.localizedDescription)"
      )
    }
  }

  private func installCachedObject(from objectURL: URL, to cacheURL: URL) -> URL {
    if isNonemptyFile(cacheURL) {
      removeCachedObjectTemporary(objectURL)
      return cacheURL
    }

    if FileManager.default.fileExists(atPath: cacheURL.path) {
      do {
        try FileManager.default.removeItem(at: cacheURL)
      } catch {
        writeStderr(
          "warning: could not replace invalid object cache entry \(cacheURL.path): \(error.localizedDescription)"
        )
      }
    }

    do {
      try FileManager.default.moveItem(at: objectURL, to: cacheURL)
      return cacheURL
    } catch {
      if isNonemptyFile(cacheURL) {
        removeCachedObjectTemporary(objectURL)
        return cacheURL
      }
      writeStderr(
        "warning: object cache publication failed for \(cacheURL.path): \(error.localizedDescription)"
      )
      return objectURL
    }
  }

  private func generatedCCompileSources(
    cFileURL: URL,
    baseName: String,
    parts: GeneratedCSourceParts
  ) throws -> [(sourceURL: URL, objectStem: String)] {
    let size = parts.prelude.utf8.count
      + parts.functionUnits.reduce(0) { $0 + $1.source.utf8.count }
    guard !envFlag("KORAL_DISABLE_MULTI_TU"),
          size >= generatedCMultiTUThresholdBytes() else {
      var amalgamated = parts.prelude
      var moduleBodies: [String: String] = [:]
      for unit in parts.functionUnits {
        moduleBodies[unit.moduleKey, default: ""] += unit.source
      }
      for moduleKey in moduleBodies.keys.sorted() {
        amalgamated += moduleBodies[moduleKey] ?? ""
      }
      try amalgamated.write(to: cFileURL, atomically: true, encoding: .utf8)
      return [(cFileURL, baseName)]
    }

    enum Section {
      case header
      case metadata(depth: Int)
      case module(String)
      case shared
    }

    final class GeneratedCLineBuffer {
      var text = ""
      func append(_ line: String) {
        text += line
        text += "\n"
      }
      func appendSource(_ source: String) {
        text += source
      }
    }

    let commonHeader = GeneratedCLineBuffer()
    let metadata = GeneratedCLineBuffer()
    let shared = GeneratedCLineBuffer()
    var modules: [String: GeneratedCLineBuffer] = [:]
    for unit in parts.functionUnits {
      let body: GeneratedCLineBuffer
      if let existing = modules[unit.moduleKey] {
        body = existing
      } else {
        body = GeneratedCLineBuffer()
        modules[unit.moduleKey] = body
      }
      body.appendSource(unit.source)
    }
    var section = Section.header

    for line in parts.prelude.split(separator: "\n", omittingEmptySubsequences: false).map(String.init) {
      switch section {
      case .header:
        if line.hasPrefix("/* KORAL_MODULE_BEGIN ") && line.hasSuffix(" */") {
          let prefix = "/* KORAL_MODULE_BEGIN "
          let key = String(line.dropFirst(prefix.count).dropLast(3))
          section = .module(key)
        } else if line.hasPrefix("#if !defined(KORAL_CODEGEN_TU) || KORAL_CODEGEN_TU == 0") {
          section = .metadata(depth: 1)
        } else if line == "/* KORAL_SHARED_C_BEGIN */" {
          section = .shared
        } else {
          commonHeader.append(line)
        }
      case .metadata(let depth):
        let trimmed = line.trimmingCharacters(in: .whitespaces)
        var nextDepth = depth
        if trimmed.hasPrefix("#if") {
          nextDepth += 1
        } else if trimmed.hasPrefix("#endif") {
          nextDepth -= 1
          if nextDepth == 0 {
            section = .header
            continue
          }
        }
        metadata.append(line)
        section = .metadata(depth: nextDepth)
      case .module(let key):
        if line.hasPrefix("/* KORAL_MODULE_END ") {
          section = .header
        } else {
          let body: GeneratedCLineBuffer
          if let existing = modules[key] {
            body = existing
          } else {
            body = GeneratedCLineBuffer()
            modules[key] = body
          }
          body.append(line)
        }
      case .shared:
        if line == "/* KORAL_SHARED_C_END */" {
          section = .header
        } else {
          shared.append(line)
        }
      }
    }

    let outputDirectory = cFileURL.deletingLastPathComponent()
    func safeStem(_ text: String) -> String {
      let mapped = text.unicodeScalars.map { scalar -> Character in
        let value = scalar.value
        return value == 95
          || (value >= 48 && value <= 57)
          || (value >= 65 && value <= 90)
          || (value >= 97 && value <= 122)
          ? Character(String(scalar))
          : "_"
      }
      return String(mapped)
    }

    let commonName = "\(baseName)_common.h"
    let commonGuard = "KORAL_GENERATED_\(safeStem(baseName).uppercased())_COMMON_H"
    let commonText = """
      #ifndef \(commonGuard)
      #define \(commonGuard)
      \(commonHeader.text)
      #endif
      """
    try commonText.write(
      to: outputDirectory.appendingPathComponent(commonName),
      atomically: true,
      encoding: .utf8
    )

    var sources: [(URL, String)] = []
    let metadataStem = "\(baseName)_metadata"
    let metadataHeaderName = "\(metadataStem).h"
    let metadataHeaderGuard = "KORAL_GENERATED_\(safeStem(metadataStem).uppercased())_H"
    try """
      #ifndef \(metadataHeaderGuard)
      #define \(metadataHeaderGuard)
      #include "\(commonName)"
      #endif
      """.write(
        to: outputDirectory.appendingPathComponent(metadataHeaderName),
        atomically: true,
        encoding: .utf8
      )
    let metadataSource = outputDirectory.appendingPathComponent("\(metadataStem).c")
    try """
      #include "\(metadataHeaderName)"
      \(shared.text)
      \(metadata.text)
      """.write(to: metadataSource, atomically: true, encoding: .utf8)
    sources.append((metadataSource, metadataStem))

    for key in modules.keys.sorted() {
      let moduleStem = "\(baseName)_\(safeStem(key))"
      let moduleHeaderName = "\(moduleStem).h"
      let moduleHeaderGuard = "KORAL_GENERATED_\(safeStem(moduleStem).uppercased())_H"
      try """
        #ifndef \(moduleHeaderGuard)
        #define \(moduleHeaderGuard)
        #include "\(commonName)"
        #endif
        """.write(
          to: outputDirectory.appendingPathComponent(moduleHeaderName),
          atomically: true,
          encoding: .utf8
        )
      let moduleSource = outputDirectory.appendingPathComponent("\(moduleStem).c")
      try """
        #include "\(moduleHeaderName)"
        \(shared.text)
        \(modules[key]?.text ?? "")
        """.write(to: moduleSource, atomically: true, encoding: .utf8)
      sources.append((moduleSource, moduleStem))
    }

    let moduleList = (["metadata"] + modules.keys.sorted()).joined(separator: "\n") + "\n"
    try moduleList.write(
      to: outputDirectory.appendingPathComponent("\(baseName)_modules.txt"),
      atomically: true,
      encoding: .utf8
    )
    if FileManager.default.fileExists(atPath: cFileURL.path) {
      do {
        try FileManager.default.removeItem(at: cFileURL)
      } catch {
        writeStderr(
          "warning: could not remove stale generated C amalgamation \(cFileURL.path): \(error.localizedDescription)"
        )
      }
    }
    return sources
  }

  public func run(args: [String]) {
    guard args.count > 1 else {
      printUsage()
      return
    }

    let commandStr = args[1]
    if commandStr == "help" || commandStr == "-h" || commandStr == "--help" {
      printUsage()
      return
    }
    let command = DriverCommand(rawValue: commandStr)
    var mode: DriverCommand
    var remainingArgs: [String] = []

    if let cmd = command {
      mode = cmd
      if args.count > 2 {
        remainingArgs = Array(args[2...])
      }
    } else if commandStr.hasPrefix("-") {
      mode = .build
      remainingArgs = Array(args[1...])
    } else {
      mode = .build
      remainingArgs = Array(args[1...])
    }

    // Parse options
    var options = InvocationOptions()
    var i = 0
    while i < remainingArgs.count {
      let arg = remainingArgs[i]
      if arg == "-h" || arg == "--help" {
        printUsage()
        return
      } else if arg == "-o" || arg == "--output" {
        if i + 1 < remainingArgs.count {
          options.outputDir = remainingArgs[i + 1]
          i += 2
        } else {
          writeStderr("Error: Missing path for -o option")
          exit(1)
        }
      } else if arg == "--package-config" {
        if i + 1 < remainingArgs.count {
          options.packageConfigPath = remainingArgs[i + 1]
          i += 2
        } else {
          writeStderr("Error: Missing path for --package-config option")
          exit(1)
        }
      } else if arg == "--target-module" || arg == "--module" {
        if i + 1 < remainingArgs.count {
          options.targetModuleName = remainingArgs[i + 1]
          i += 2
        } else {
          writeStderr("Error: Missing value for --target-module option")
          exit(1)
        }
      } else if arg == "--requires-root" {
        if i + 1 < remainingArgs.count {
          options.requiresRoot = remainingArgs[i + 1]
          i += 2
        } else {
          writeStderr("Error: Missing path for --requires-root option")
          exit(1)
        }
      } else if arg == "--std-config" {
        if i + 1 < remainingArgs.count {
          options.stdConfigPath = remainingArgs[i + 1]
          i += 2
        } else {
          writeStderr("Error: Missing path for --std-config option")
          exit(1)
        }
      } else if arg == "--no-std" {
        options.noStd = true
        i += 1
      } else if arg == "--filter" {
        guard i + 1 < remainingArgs.count else {
          writeStderr("Error: Missing value for --filter option")
          exit(1)
        }
        options.testFilter = remainingArgs[i + 1]
        i += 2
      } else if arg == "--exact" {
        options.exactTests = true
        i += 1
      } else if arg == "--skip" {
        guard i + 1 < remainingArgs.count, !remainingArgs[i + 1].hasPrefix("-") else {
          writeStderr("Error: Missing value for --skip option")
          exit(1)
        }
        options.skippedTests.append(remainingArgs[i + 1])
        i += 2
      } else if arg == "--list" {
        options.listTests = true
        i += 1
      } else if arg == "--verbose" {
        options.verboseTests = true
        i += 1
      } else if arg == "--isolate" {
        options.isolateTests = true
        i += 1
      } else if arg == "--debug" {
        options.optimizeArgs = ["-O0", "-g"]
        i += 1
      } else if arg == "--release" {
        options.optimizeArgs = ["-O3"]
        i += 1
      } else if arg == "--optimize" {
        if i + 1 < remainingArgs.count, !remainingArgs[i + 1].hasPrefix("-") {
          let level = remainingArgs[i + 1]
          guard ["0", "1", "2", "3", "s", "fast"].contains(level) else {
            writeStderr("Error: Invalid value for --optimize (expected 0, 1, 2, 3, s or fast): \(level)")
            exit(1)
          }
          options.optimizeArgs = ["-O\(level)"]
          i += 2
        } else {
          writeStderr("Error: Missing value for --optimize option")
          exit(1)
        }
      } else if arg.hasPrefix("-") {
        writeStderr("Error: Unknown argument: \(arg)")
        printUsage()
        exit(1)
      } else {
        if options.entryFilePath == nil && options.packageConfigPath == nil {
          options.entryFilePath = arg
          i += 1
        } else {
          writeStderr("Error: Unknown positional argument: \(arg)")
          printUsage()
          exit(1)
        }
      }
    }

    if options.packageConfigPath == nil && options.entryFilePath == nil {
      writeStderr("Error: Missing input file or --package-config")
      printUsage()
      exit(1)
    }
    if options.packageConfigPath != nil && options.entryFilePath != nil {
      writeStderr("Error: Cannot combine direct file input with --package-config")
      printUsage()
      exit(1)
    }

    do {
      try process(mode: mode, options: options)
    } catch var error as DiagnosticError {
      // Attach source manager for rendering with code snippets
      error.sourceManager = sourceManager
      writeStderr(error.renderForCLI())
      exit(activeTestOptions == nil ? 1 : 2)
    } catch let error as DiagnosticCollector {
      writeStderr(error.formatWithSource(sourceManager: sourceManager))
      exit(activeTestOptions == nil ? 1 : 2)
    } catch let error as ParserError {
      writeStderr("Parser Error: \(error)")
      exit(activeTestOptions == nil ? 1 : 2)
    } catch let error as LexerError {
      writeStderr("Lexer Error: \(error)")
      exit(activeTestOptions == nil ? 1 : 2)
    } catch let error as SemanticError {
      // Fallback if semantic errors escape without being wrapped.
      writeStderr("\(error.fileName): Semantic Error: \(error)")
      exit(activeTestOptions == nil ? 1 : 2)
    } catch let error as ModuleError {
      // A parse failure inside the module pipeline is still a syntax error, and
      // must be reported like one -- same location/stage/message shape as every
      // other parse diagnostic. Only genuine module-resolution problems get the
      // `Module Error` framing.
      if case .parseError(let file, let underlying) = error {
        let stage: DiagnosticError.Stage
        if underlying is LexerError {
          stage = .lexer
        } else if underlying is ParserError {
          stage = .parser
        } else {
          stage = .other
        }
        var diagnostic = DiagnosticError(
          stage: stage, fileName: file, underlying: underlying)
        diagnostic.sourceManager = sourceManager
        writeStderr(diagnostic.renderForCLI())
        exit(activeTestOptions == nil ? 1 : 2)
      }
      // No `Module Error:` category prefix. A module-resolution failure that
      // carries a span goes through `renderForCLI()` above like every other
      // diagnostic; this branch is the span-less remainder, and it prints its
      // message alone -- the same shape the bootstrap compiler uses.
      writeStderr("\(error)")
      exit(activeTestOptions == nil ? 1 : 2)
    } catch {
      // The driver's own failures (a subprocess like clang) print their
      // message alone -- the bare `clang compilation failed` shape the
      // bootstrap compiler uses -- not an NSError dump with its domain and
      // user-info dictionary. Everything else keeps its `Error: <description>`
      // framing (PackageManifestError et al. render through `description`).
      let nsError = error as NSError
      if nsError.domain == "Driver" {
        writeStderr(nsError.localizedDescription)
      } else {
        writeStderr("Error: \(error)")
      }
      exit(activeTestOptions == nil ? 1 : 2)
    }
  }

  private func parseProgram(source: String, fileName: String) throws -> [GlobalNode] {
    // Register source with source manager for error rendering
    sourceManager.loadFile(name: fileName, content: source)
    
    let lexer = Lexer(input: source, start: SourceLocation(line: 1, column: 1, fileName: fileName))
    let parser = Parser(
      lexer: lexer,
      targetOS: BuildTarget.osAtom,
      targetArch: BuildTarget.archAtom
    )
    do {
      let ast = try parser.parse()
      guard case .program(let nodes) = ast else {
        throw DiagnosticError(
          stage: .other,
          fileName: fileName,
          underlying: NSError(
            domain: "Driver", code: 1,
            userInfo: [NSLocalizedDescriptionKey: "Invalid program structure"]
          ),
          sourceManager: sourceManager
        )
      }
      return nodes
    } catch let error as LexerError {
      throw DiagnosticError(stage: .lexer, fileName: fileName, underlying: error, sourceManager: sourceManager)
    } catch let error as ParserError {
      throw DiagnosticError(stage: .parser, fileName: fileName, underlying: error, sourceManager: sourceManager)
    }
  }

  private func registerModuleSources(from module: ModuleInfo, displayPrefix: String) {
    if let source = try? String(contentsOfFile: module.entryFile, encoding: .utf8) {
      let displayName = "\(displayPrefix)/" + URL(fileURLWithPath: module.entryFile).lastPathComponent
      sourceManager.loadFile(name: displayName, content: source)
    }
    for mergedSubmodule in module.mergedSubmodules {
      if let source = try? String(contentsOfFile: mergedSubmodule, encoding: .utf8) {
        let displayName = "\(displayPrefix)/" + URL(fileURLWithPath: mergedSubmodule).lastPathComponent
        sourceManager.loadFile(name: displayName, content: source)
      }
    }
  }

  private func sanitizeModuleArtifactName(_ moduleName: String) -> String {
    moduleName
      .replacingOccurrences(of: "::", with: "__")
      .replacingOccurrences(of: "/", with: "__")
  }

  private func packageID(for kind: ResolvedPackageKind, packageName: String) -> String {
    switch kind {
    case .root:
      return "root:\(packageName)"
    case .std:
      return "std:\(packageName)"
    case .dependency(let key):
      return "dependency:\(key)"
    }
  }

  /// The default build target is the main module -- the one declared under the
  /// `modules` key `"."`. A package with no main module has no default (§5.1);
  /// the caller has to say which module it wants.
  private func mainModuleFullName(of package: LoadedPackage) -> String? {
    guard package.manifest.modules["."] != nil else { return nil }
    return package.selfName
  }

  /// Turn a module full name written the way source writes it
  /// (`package[/subpath]`) into the module it names, looked up in `root`'s
  /// table -- a build target is named from the project's own point of view.
  private func resolveTargetSpec(
    named rawName: String,
    root: LoadedPackage,
    registry: PackageRegistry
  ) throws -> ResolvedModuleSpec {
    let parts = rawName.split(separator: "/").map(String.init)
    guard let head = parts.first, isValidPackageOrSegmentName(head) else {
      throw PackageManifestError.missingTargetModule(rawName)
    }
    guard let owner = registry.resolveName(head, from: root) else {
      throw PackageManifestError.unknownPackageName(
        name: head,
        context: "--target-module",
        known: registry.knownNames(for: root)
      )
    }
    let subpath = parts.dropFirst().joined(separator: "/")
    let key = subpath.isEmpty ? "." : subpath
    guard let config = owner.manifest.modules[key] else {
      if subpath.isEmpty {
        // Naming the package root asks for the main module. Say that this
        // package has none and what it does have -- stuffing the reason into
        // the name yields a target name nobody wrote.
        throw PackageManifestError.noMainModule(
          packageName: owner.selfName,
          declared: owner.manifest.modules.keys.sorted()
        )
      }
      throw PackageManifestError.missingTargetModule(rawName)
    }
    let rootName = rootViewName(of: owner, registry: registry, root: root)
    return makeResolvedModuleSpec(key: key, config: config, rootName: rootName, owner: owner)
  }

  /// The standard library's main module is the prelude: it is compiled in and
  /// in scope in every non-std module without being named (see
  /// `VisibilityChecker`, "std root is a compiler-provided prelude"). It is
  /// therefore NOT part of the `using` graph -- it is the base the graph sits
  /// on, which is what §6.4's "主模块是基础层" means.
  private func loadPrelude(
    registry: PackageRegistry,
    resolver: ModuleResolver,
    unit: CompilationUnit
  ) throws {
    guard let stdPackage = registry.stdPackage else { return }
    guard let config = stdPackage.manifest.modules["."] else { return }
    let spec = makeResolvedModuleSpec(key: ".", config: config, rootName: "std", owner: stdPackage)
    guard unit.loadedModules[spec.fullName] == nil else { return }
    do {
      _ = try resolver.resolveModule(spec: spec, unit: unit)
    } catch let error as ModuleError {
      throw DiagnosticError(
        stage: .other,
        fileName: error.locationFile ?? spec.entryFile,
        underlying: error,
        sourceManager: sourceManager
      )
    }
  }

  /// Load the target module and everything its `using` statements reach. The
  /// module graph is exactly those edges (§5.4) -- nothing is loaded that no
  /// `using` asked for, and nothing that IS asked for is skipped.
  private func loadCompilationUnit(
    targetSpec: ResolvedModuleSpec,
    registry: PackageRegistry,
    root: LoadedPackage,
    testMode: Bool,
    stdManifestPath: String?
  ) throws -> (unit: CompilationUnit, resolver: ModuleResolver) {
    let resolver = initializeModuleResolver(stdManifestPath: stdManifestPath)
    resolver.testMode = testMode
    resolver.testRootModuleName = targetSpec.fullName
    resolver.registry = registry
    resolver.rootPackage = root
    let unit = CompilationUnit()
    do {
      try loadPrelude(registry: registry, resolver: resolver, unit: unit)
      let targetModule = try resolver.resolveModule(spec: targetSpec, unit: unit)
      if testMode {
        try resolver.installTestMain(targetModule)
      }
    } catch let error as ModuleError {
      throw DiagnosticError(
        stage: error.stage,
        fileName: error.locationFile ?? targetSpec.entryFile,
        underlying: error,
        sourceManager: sourceManager
      )
    }
    return (unit, resolver)
  }

  /// The host os atom for `platform` overlay lookup: the same closed
  /// vocabulary as `#if os("...")` (cffi-design.md §D/§E), resolved once per
  /// process. Mirrors std/os `host_os_name()`.
  private var hostOSAtom: String {
    #if os(Windows)
    return "windows"
    #elseif os(Linux)
    return "linux"
    #elseif os(macOS)
    return "macos"
    #else
    return ""
    #endif
  }

  /// `links` follow the code (§5.4): a module that needs `-lm` says so, and
  /// anything that imports that module inherits the requirement. Each module's
  /// `platform.<os>` overlay adds to its own list (cffi-design.md §E).
  private func linkedLibraries(in unit: CompilationUnit) -> [String] {
    var result: [String] = []
    for name in unit.loadOrder {
      guard let spec = unit.loadedModules[name]?.spec else { continue }
      result.append(
        contentsOf: effectiveLinksForOS(spec.links, platform: spec.platform, osAtom: hostOSAtom)
      )
    }
    return result
  }

  /// `c_sources` follow the same graph as `links` (§E): declared per module,
  /// inherited by importers, and each `.c` is compiled once however many
  /// modules name it.
  private func cSources(in unit: CompilationUnit) -> [String] {
    var result: [String] = []
    var seen = Set<String>()
    for name in unit.loadOrder {
      guard let spec = unit.loadedModules[name]?.spec else { continue }
      for source in effectiveCSourcesForOS(
        spec.cSources,
        platform: spec.platform,
        osAtom: hostOSAtom
      ) where seen.insert(source).inserted {
        result.append(source)
      }
    }
    return result
  }

  /// Module path (dotted) -> derived symbol key (§5.3.1) for every module in
  /// the unit. The key is what C symbol prefixes are derived from; the path is
  /// what `using` and diagnostics spell.
  private func moduleSymbolKeys(in unit: CompilationUnit) -> [String: String] {
    var result: [String: String] = [:]
    for module in unit.loadedModules.values {
      let pathKey = module.path.joined(separator: ".")
      guard !pathKey.isEmpty else { continue }
      result[pathKey] = module.symbolKey.isEmpty ? module.path.joined(separator: "_") : module.symbolKey
    }
    return result
  }

  /// Whether a `.koral` file under the package root belongs to any module is a
  /// question about the PROJECT, not about the program: a file outside this
  /// target's closure is not being compiled and the compiler has no opinion on
  /// it. `koral lint` owns it (§7).

  private func registerLoadedSources(unit: CompilationUnit) {
    for name in unit.loadOrder {
      guard let module = unit.loadedModules[name] else { continue }
      let displayPrefix = module.spec?.fullName ?? module.path.joined(separator: "/")
      registerModuleSources(from: module, displayPrefix: displayPrefix)
    }
  }

  /// Split loaded nodes into standard-library and everything else, and give
  /// each the package identity the later passes key visibility on.
  private func collectNodes(from unit: CompilationUnit) -> (
    stdGlobalNodes: [GlobalNode],
    stdNodeSourceInfoList: [GlobalNodeSourceInfo],
    userGlobalNodes: [GlobalNode],
    userNodeSourceInfoList: [GlobalNodeSourceInfo]
  ) {
    var stdGlobalNodes: [GlobalNode] = []
    var stdNodeSourceInfoList: [GlobalNodeSourceInfo] = []
    var userGlobalNodes: [GlobalNode] = []
    var userNodeSourceInfoList: [GlobalNodeSourceInfo] = []

    // Load order is discovery order. The symbol tables want an order that does
    // not depend on which `using` happened to be seen first, so emit in
    // MODULE-PATH order -- the same key the bootstrap compiler sorts by, since
    // the two must build identical tables from identical input.
    let orderedModules = unit.loadOrder.compactMap { unit.loadedModules[$0] }
      .sorted { $0.pathString < $1.pathString }
    for module in orderedModules {
      // A module with no manifest behind it is a bare-file entry point, which
      // is never part of the standard library.
      let isStd: Bool
      if let spec = module.spec, case .std = spec.packageKind {
        isStd = true
      } else {
        isStd = false
      }
      // Not named `packageID`: a local of that name shadows the
      // `packageID(for:packageName:)` method and the call below stops resolving.
      // A spec-less module is the bare-file entry point; it belongs to the
      // anonymous root package, same id as its local modules.
      let resolvedPackageID = module.spec.map {
        self.packageID(for: $0.packageKind, packageName: $0.packageIdentity)
      } ?? "root:user"
      for (node, sourceFile) in module.globalNodes {
        let sourceInfo = GlobalNodeSourceInfo(
          sourceFile: sourceFile,
          modulePath: module.path,
          packageID: resolvedPackageID,
          node: node,
          testMode: module.testMode
        )
        if isStd {
          stdGlobalNodes.append(node)
          stdNodeSourceInfoList.append(sourceInfo)
        } else {
          userGlobalNodes.append(node)
          userNodeSourceInfoList.append(sourceInfo)
        }
      }
    }
    return (stdGlobalNodes, stdNodeSourceInfoList, userGlobalNodes, userNodeSourceInfoList)
  }

  private func process(mode: DriverCommand, options: InvocationOptions) throws {
    optimizeArgs = options.optimizeArgs
    activeTestOptions = mode == .test ? options : nil
    activeTestWorkingDirectory = nil
    if let packageConfigPath = options.packageConfigPath {
      try processPackage(
        packageConfigPath: packageConfigPath,
        targetModuleName: options.targetModuleName,
        mode: mode,
        outputDir: options.outputDir,
        noStd: options.noStd,
        requiresRoot: options.requiresRoot,
        stdConfigPath: options.stdConfigPath
      )
      return
    }

    guard let entryFilePath = options.entryFilePath else {
      throw NSError(
        domain: "Driver",
        code: 1,
        userInfo: [NSLocalizedDescriptionKey: "Missing input file or --package-config"]
      )
    }

    try processSingleFile(
      entryFilePath: entryFilePath,
      mode: mode,
      outputDir: options.outputDir,
      noStd: options.noStd,
      stdConfigPath: options.stdConfigPath
    )
  }

  private func processPackage(
    packageConfigPath: String,
    targetModuleName: String?,
    mode: DriverCommand,
    outputDir: String?,
    noStd: Bool,
    requiresRoot: String?,
    stdConfigPath: String?
  ) throws {
    let packageConfigURL = URL(fileURLWithPath: packageConfigPath).standardized
    let runtimeStdManifestPath = stdConfigPath ?? getStdManifestPath()
    let resolvedStdConfigPath = noStd ? nil : runtimeStdManifestPath
    let registry = try loadPackageRegistry(
      rootManifestPath: packageConfigURL.path,
      stdManifestPath: resolvedStdConfigPath,
      fetchRoot: requiresRoot
    )
    guard let root = registry.rootPackage else {
      throw PackageManifestError.fileNotFound(packageConfigURL.path)
    }

    let targetFullName: String
    if let targetModuleName {
      targetFullName = targetModuleName
    } else if let mainName = mainModuleFullName(of: root) {
      targetFullName = mainName
    } else {
      // No main module means there is no default build target (§5.1). Name a
      // placeholder and the reader is told a module called '<unspecified>' is
      // missing; say what is actually missing instead.
      throw PackageManifestError.message("Missing default target module; pass --target-module")
    }
    let targetSpec = try resolveTargetSpec(named: targetFullName, root: root, registry: registry)

    let (unit, _) = try loadCompilationUnit(
      targetSpec: targetSpec,
      registry: registry,
      root: root,
      testMode: mode == .test,
      stdManifestPath: runtimeStdManifestPath
    )

    let packageRootURL = packageConfigURL.deletingLastPathComponent()
    let outputDirectory: URL
    if let outputDir {
      outputDirectory = URL(fileURLWithPath: outputDir).standardized
    } else {
      outputDirectory = packageRootURL
    }

    let baseName = sanitizeModuleArtifactName(targetFullName)
    let parts = collectNodes(from: unit)
    registerLoadedSources(unit: unit)
    if mode == .test {
      activeTestWorkingDirectory = URL(fileURLWithPath: targetSpec.entryFile)
        .deletingLastPathComponent()
        .standardized
    }

    try performCompilation(
      baseName: baseName,
      outputDirectory: outputDirectory,
      mode: mode,
      runtimeStdManifestPath: runtimeStdManifestPath,
      stdDisplayName: resolvedStdConfigPath ?? "std/koral.toml",
      userDisplayName: targetFullName,
      stdGlobalNodes: parts.stdGlobalNodes,
      allGlobalNodes: parts.stdGlobalNodes + parts.userGlobalNodes,
      nodeSourceInfoList: parts.stdNodeSourceInfoList + parts.userNodeSourceInfoList,
      importGraph: unit.importGraph,
      extraLinkedLibraries: linkedLibraries(in: unit),
      extraCSources: cSources(in: unit),
      moduleSymbolKeys: moduleSymbolKeys(in: unit)
    )
  }

  private func processSingleFile(
    entryFilePath: String,
    mode: DriverCommand,
    outputDir: String?,
    noStd: Bool,
    stdConfigPath: String?
  ) throws {
    let entryURL = URL(fileURLWithPath: entryFilePath).standardized
    let runtimeStdManifestPath = stdConfigPath ?? getStdManifestPath()
    let resolver = initializeModuleResolver(stdManifestPath: runtimeStdManifestPath)
    let unit = CompilationUnit()

    // A bare file has no package of its own. The standard library is still
    // nameable -- `using "std/io";` is a package import even here -- so the
    // registry std brings with it is installed before the file is read.
    if !noStd, let resolvedStdConfigPath = runtimeStdManifestPath {
      let stdRegistry = try loadPackageRegistry(
        rootManifestPath: resolvedStdConfigPath,
        stdManifestPath: resolvedStdConfigPath,
        fetchRoot: nil
      )
      if stdRegistry.stdPackage != nil {
        // The bare entry gets an anonymous package identity of its own: the
        // entry and its local modules all belong to it (the std package is
        // only the importable library, never the owner).
        let anonymousRoot = anonymousRootPackage(entryFile: entryURL.path)
        stdRegistry.register(anonymousRoot)
        resolver.registry = stdRegistry
        resolver.rootPackage = anonymousRoot
      }
    }

    let entryModule = ModuleInfo(
      path: [moduleFileNameToIdentifier(entryURL.deletingPathExtension().lastPathComponent)],
      entryFile: entryURL.path,
      symbolKey: moduleSymbolKey(
        sourceTag: "single",
        entryFile: entryURL.path,
        packageRoot: entryURL.deletingLastPathComponent().path
      ),
      testMode: mode == .test
    )
    if let registry = resolver.registry {
      try loadPrelude(registry: registry, resolver: resolver, unit: unit)
    }
    unit.loadedModules[entryModule.pathString] = entryModule
    unit.loadOrder.append(entryModule.pathString)

    do {
      try resolver.resolveSingleFile(into: entryModule, unit: unit)
      if mode == .test {
        try resolver.installTestMain(entryModule)
      }
    } catch let error as ModuleError {
      throw DiagnosticError(
        stage: error.stage,
        fileName: error.locationFile ?? entryURL.path,
        underlying: error,
        sourceManager: sourceManager
      )
    }

    let parts = collectNodes(from: unit)
    registerLoadedSources(unit: unit)

    let outputDirectory = outputDir.map { URL(fileURLWithPath: $0).standardized }
      ?? entryURL.deletingLastPathComponent()
    let baseName = entryURL.deletingPathExtension().lastPathComponent
    if mode == .test {
      activeTestWorkingDirectory = entryURL.deletingLastPathComponent().standardized
    }

    try performCompilation(
      baseName: baseName,
      outputDirectory: outputDirectory,
      mode: mode,
      runtimeStdManifestPath: runtimeStdManifestPath,
      stdDisplayName: runtimeStdManifestPath ?? "std/koral.toml",
      userDisplayName: entryURL.path,
      stdGlobalNodes: parts.stdGlobalNodes,
      allGlobalNodes: parts.stdGlobalNodes + parts.userGlobalNodes,
      nodeSourceInfoList: parts.stdNodeSourceInfoList + parts.userNodeSourceInfoList,
      importGraph: unit.importGraph,
      extraLinkedLibraries: linkedLibraries(in: unit),
      extraCSources: cSources(in: unit),
      moduleSymbolKeys: moduleSymbolKeys(in: unit)
    )
  }

  private func performCompilation(
    baseName: String,
    outputDirectory: URL,
    mode: DriverCommand,
    runtimeStdManifestPath: String?,
    stdDisplayName: String,
    userDisplayName: String,
    stdGlobalNodes: [GlobalNode],
    allGlobalNodes: [GlobalNode],
    nodeSourceInfoList: [GlobalNodeSourceInfo],
    importGraph: ImportGraph,
    extraLinkedLibraries: [String],
    extraCSources: [String],
    moduleSymbolKeys: [String: String] = [:]
  ) throws {
    let fileManager = FileManager.default
    // Shared ambient for name resolution: a spelling resolves through the
    // importing module's imports, not through a global name table. Installed
    // here so every pass sees it regardless of which `DefIdMap` instance it
    // holds -- see `DefIdMap.sharedImportGraph`.
    DefIdMap.sharedImportGraph = importGraph
    // Symbol prefixes derive from (package source, entry position), not from
    // the consumer's module spelling (§5.3.1). Shared ambient for the same
    // reason the import graph is: per-pass `DefIdMap` instances come and go.
    DefIdMap.sharedModuleSymbolKeys = moduleSymbolKeys
    var moduleSymbolKeysBySourceFile: [String: String] = [:]
    for info in nodeSourceInfoList {
      let pathKey = info.modulePath.joined(separator: ".")
      if let symbolKey = moduleSymbolKeys[pathKey] {
        let sourceKey = info.sourceFile
          .replacingOccurrences(of: "\\", with: "/")
          .lowercased()
        moduleSymbolKeysBySourceFile[sourceKey] = symbolKey
      }
    }
    DefIdMap.sharedModuleSymbolKeysBySourceFile = moduleSymbolKeysBySourceFile
    let combinedAST: ASTNode = .program(globalNodes: allGlobalNodes)
    let phasePrefix = mode.rawValue
    let totalStart = DispatchTime.now()

    debugPhase("\(phasePrefix): type check")
    let typeCheckStart = DispatchTime.now()
    let typeChecker = TypeChecker(
      ast: combinedAST,
      nodeSourceInfoList: nodeSourceInfoList,
      coreGlobalCount: stdGlobalNodes.count,
      coreFileName: stdDisplayName,
      userFileName: userDisplayName,
      importGraph: importGraph
    )
    let typeCheckerOutput: TypeCheckerOutput
    do {
      typeCheckerOutput = try typeChecker.check()
    } catch let error as SemanticError {
      throw DiagnosticError(
        stage: .semantic,
        fileName: error.fileName,
        underlying: error,
        sourceManager: sourceManager
      )
    }
    profilePhase("\(phasePrefix): type check", start: typeCheckStart)

    if mode == .check {
      debugPhase("check: done")
      return
    }
    if mode == .test, activeTestOptions?.listTests == true {
      for sourceInfo in nodeSourceInfoList {
        guard case .testDeclaration(let declaration, _, _, _, _) = sourceInfo.node,
              case .globalFunctionDeclaration(let name, _, _, _, _, _, _, _, _) = declaration
        else {
          continue
        }
        let fullName = modulePathToUsingSpecifier(sourceInfo.modulePath) + "/" + name
        if let options = activeTestOptions, !options.selectsTest(fullName) {
          continue
        }
        writeStdout(fullName)
      }
      return
    }

    debugPhase("\(phasePrefix): monomorphize")
    let monoStart = DispatchTime.now()
    let monomorphizer = Monomorphizer(input: typeCheckerOutput)
    let monomorphizedProgram: MonomorphizedProgram
    do {
      monomorphizedProgram = try monomorphizer.monomorphize()
    } catch let error as SemanticError {
      throw DiagnosticError(
        stage: .semantic,
        fileName: error.fileName,
        underlying: error,
        sourceManager: sourceManager
      )
    }
    profilePhase("\(phasePrefix): monomorphize", start: monoStart)
    if phaseTimingEnabled() {
      writeStderr(
        "[mono] initial_requests=\(typeCheckerOutput.instantiationRequests.count) " +
        "processed_requests=\(monomorphizer.processedRequestKeys.count) " +
        "generated_nodes=\(monomorphizer.generatedNodes.count) " +
        "output_nodes=\(monomorphizedProgram.globalNodes.count)"
      )
    }

    debugPhase("\(phasePrefix): mir")
    let mirStart = DispatchTime.now()
    let mirProgram = MIRLowerer(
      program: monomorphizedProgram,
      context: monomorphizer.context
    ).lower()
    try MIRVerifier(program: mirProgram).verify()
    let dumpMIR = envFlag("KORAL_DUMP_MIR")
    let dumpMIRStats = envFlag("KORAL_DUMP_MIR_STATS")
    if dumpMIR || dumpMIRStats {
      let mirPrinter = MIRPrinter(program: mirProgram)
      if dumpMIR {
        writeStderr(mirPrinter.render(), newline: false)
      } else {
        writeStderr(mirPrinter.renderSummary(), newline: false)
      }
    }
    profilePhase("\(phasePrefix): mir", start: mirStart)

    debugPhase("\(phasePrefix): codegen")
    let codegenStart = DispatchTime.now()
    let codeGen = CodeGen(
      mirProgram: mirProgram,
      context: monomorphizer.context,
      testMode: mode == .test
    )
    let cSourceParts = try codeGen.generateSourceParts()
    profilePhase("\(phasePrefix): codegen", start: codegenStart)

    if !fileManager.fileExists(atPath: outputDirectory.path) {
      try fileManager.createDirectory(at: outputDirectory, withIntermediateDirectories: true, attributes: nil)
    }

    let cFileURL: URL
    var temporaryCFileURL: URL?
    if mode == .emitC {
      cFileURL = outputDirectory.appendingPathComponent("\(baseName).c")
    } else {
      let tempFileName = "koralc_\(baseName)_\(UUID().uuidString).c"
      let tempFileURL = fileManager.temporaryDirectory.appendingPathComponent(tempFileName)
      cFileURL = tempFileURL
      temporaryCFileURL = tempFileURL
    }
    // The exports header renders from the same CodeGen state as the C, so
    // every type spelling in its prototypes matches by construction. It lives
    // in the output directory -- the `c_sources` include path -- even in build
    // mode where the generated C itself is temporary (cffi-design.md §E).
    let exportsHeaderURL = outputDirectory.appendingPathComponent("koral_exports.h")
    try codeGen.generateExportsHeader().write(
      to: exportsHeaderURL,
      atomically: true,
      encoding: .utf8
    )
    let generatedSources = try generatedCCompileSources(
      cFileURL: cFileURL,
      baseName: baseName,
      parts: cSourceParts
    )

    defer {
      if let temporaryCFileURL {
        try? fileManager.removeItem(at: temporaryCFileURL)
      }
    }

    if mode == .emitC {
      debugPhase("emit-c: done")
      profilePhase("emit-c: total", start: totalStart)
      return
    }

    #if os(Windows)
    let exeURL = outputDirectory.appendingPathComponent(baseName + ".exe")
    #else
    let exeURL = outputDirectory.appendingPathComponent(baseName)
    #endif

    // The generated C includes koral_runtime.h and needs every runtime C unit
    // at link time. A missing std is a hard error here -- proceeding without
    // it produces an unreadable clang failure instead of a diagnosis.
    guard let stdPath = getStdLibPath(manifestPath: runtimeStdManifestPath) else {
      throw NSError(
        domain: "Driver",
        code: 1,
        userInfo: [NSLocalizedDescriptionKey: "Could not locate the standard library (std/). Use an extracted release package or pass --std-config explicitly."]
      )
    }
    let runtimeRelativePaths = [
      "koral_runtime.c",
      "runtime/koral_runtime_os.c",
      "runtime/koral_runtime_process.c",
      "runtime/koral_runtime_thread.c",
      "runtime/koral_runtime_net.c",
      "runtime/koral_runtime_unicode.c",
    ]
    let runtimeURLs = runtimeRelativePaths.map {
      URL(fileURLWithPath: stdPath).appendingPathComponent($0)
    }
    for runtimeURL in runtimeURLs {
      guard FileManager.default.fileExists(atPath: runtimeURL.path) else {
        throw NSError(
          domain: "Driver",
          code: 1,
          userInfo: [NSLocalizedDescriptionKey: "Standard library runtime not found: \(runtimeURL.path)"]
        )
      }
    }
    // The runtime's own link requirements travel with its manifest: std's
    // main-module `platform` overlay (cffi-design.md §E). Read here rather
    // than from the program graph because the runtime links even under
    // `--no-std` -- it is the ABI base, not a package feature.
    let stdManifest = try loadPackageManifest(
      at: packageManifestPath(in: stdPath)
    )
    guard let stdMainModule = stdManifest.modules["."] else {
      throw NSError(
        domain: "Driver",
        code: 1,
        userInfo: [NSLocalizedDescriptionKey: "Standard library manifest declares no main module ('.')"]
      )
    }
    let runtimeLinks = effectiveLinksForOS(
      stdMainModule.links,
      platform: stdMainModule.platform,
      osAtom: hostOSAtom
    )

    debugPhase("\(phasePrefix): clang")
    let clangStart = DispatchTime.now()
    let clangPath = try findClang()
    #if os(macOS)
    let sdkPath = getSDKPath()
    #else
    let sdkPath: String? = nil
    #endif

    let runtimeCacheDirectory = cacheDirectory()
    let generatedObjectCacheDirectory = generatedCacheDirectory()
    var runtimeCacheDigest: String?
    if let runtimeCacheDirectory {
      do {
        runtimeCacheDigest = try runtimeCacheBaseDigest(
          stdPath: stdPath,
          clangPath: clangPath,
          optimizeArgs: optimizeArgs,
          sdkPath: sdkPath
        )
      } catch {
        writeStderr(
          "warning: object cache disabled: \(error.localizedDescription)"
        )
      }
    }

    // Stable link order is independent of cache and concurrency. Generated C
    // units, runtime misses and package C sources all compile concurrently;
    // cache publication happens only after every child has exited successfully.
    #if os(Windows)
    let useThinLTO = false
    #else
    let useThinLTO = envFlag("KORAL_ENABLE_THIN_LTO")
      && generatedSources.count > 1
      && !optimizeArgs.contains("-O0")
    #endif
    defer {
      for source in generatedSources where source.sourceURL != cFileURL {
        do {
          try FileManager.default.removeItem(at: source.sourceURL)
        } catch {
          writeStderr(
            "warning: could not remove generated C wrapper \(source.sourceURL.path): \(error.localizedDescription)"
          )
        }
      }
    }
    var generatedCacheHits = 0
    var generatedCacheMisses = 0
    var units: [NativeCompileUnit] = []
    let commonHeaderURL = cFileURL.deletingLastPathComponent()
      .appendingPathComponent("\(baseName)_common.h")
    var commonHeaderDigest: String?
    if generatedObjectCacheDirectory != nil,
       runtimeCacheDigest != nil,
       FileManager.default.fileExists(atPath: commonHeaderURL.path) {
      commonHeaderDigest = try cacheFileDigest(commonHeaderURL)
    }
    for source in generatedSources {
      let localObjectURL = outputDirectory.appendingPathComponent(source.objectStem + ".o")
      if let generatedObjectCacheDirectory, let runtimeCacheDigest {
        let key = try generatedCacheKey(
          baseDigest: runtimeCacheDigest,
          sourceURL: source.sourceURL,
          commonHeaderDigest: commonHeaderDigest
        )
        let cacheURL = generatedObjectCacheDirectory.appendingPathComponent(
          "\(source.objectStem)-\(key).o"
        )
        if isNonemptyFile(cacheURL) {
          generatedCacheHits += 1
          units.append(
            NativeCompileUnit(
              sourceURL: source.sourceURL,
              objectURL: cacheURL,
              cacheURL: nil,
              needsCompile: false,
              isRuntime: false,
              isGenerated: true
            )
          )
        } else {
          generatedCacheMisses += 1
          units.append(
            NativeCompileUnit(
              sourceURL: source.sourceURL,
              objectURL: outputDirectory.appendingPathComponent(
                ".\(source.objectStem)-\(ProcessInfo.processInfo.processIdentifier)-\(key).o"
              ),
              cacheURL: cacheURL,
              needsCompile: true,
              isRuntime: false,
              isGenerated: true
            )
          )
        }
      } else {
        units.append(
          NativeCompileUnit(
            sourceURL: source.sourceURL,
            objectURL: localObjectURL,
            cacheURL: nil,
            needsCompile: true,
            isRuntime: false,
            isGenerated: true
          )
        )
      }
    }
    if phaseTimingEnabled() {
      writeStderr("[tu] generated C units=\(generatedSources.count)")
    }
    var runtimeCacheHits = 0
    var runtimeCacheMisses = 0
    let pid = ProcessInfo.processInfo.processIdentifier
    var objectStems: [String: Int] = [:]
    for source in generatedSources {
      objectStems[source.objectStem] = 1
    }
    for runtimeURL in runtimeURLs {
      let stem = runtimeURL.deletingPathExtension().lastPathComponent
      let count = objectStems[stem, default: 0]
      objectStems[stem] = count + 1
      let uniqueStem = count == 0 ? stem : "\(stem)_\(count)"
      let localObjectURL = outputDirectory.appendingPathComponent(uniqueStem + ".o")
      if let runtimeCacheDirectory, let runtimeCacheDigest {
        let key = try runtimeCacheKey(
          baseDigest: runtimeCacheDigest,
          sourceURL: runtimeURL
        )
        let cacheURL = runtimeCacheDirectory.appendingPathComponent("\(stem)-\(key).o")
        if isNonemptyFile(cacheURL) {
          runtimeCacheHits += 1
          units.append(
            NativeCompileUnit(
              sourceURL: runtimeURL,
              objectURL: cacheURL,
              cacheURL: nil,
              needsCompile: false,
              isRuntime: true,
              isGenerated: false
            )
          )
        } else {
          runtimeCacheMisses += 1
          units.append(
            NativeCompileUnit(
              sourceURL: runtimeURL,
              objectURL: outputDirectory.appendingPathComponent(
                ".\(stem)-\(pid)-\(key).o"
              ),
              cacheURL: cacheURL,
              needsCompile: true,
              isRuntime: true,
              isGenerated: false
            )
          )
        }
      } else {
        units.append(
          NativeCompileUnit(
            sourceURL: runtimeURL,
            objectURL: localObjectURL,
            cacheURL: nil,
            needsCompile: true,
            isRuntime: true,
            isGenerated: false
          )
        )
      }
    }
    for source in extraCSources {
      let sourceURL = URL(fileURLWithPath: source)
      let stem = sourceURL.deletingPathExtension().lastPathComponent
      let count = objectStems[stem, default: 0]
      objectStems[stem] = count + 1
      let uniqueStem = count == 0 ? stem : "\(stem)_\(count)"
      units.append(
        NativeCompileUnit(
          sourceURL: sourceURL,
          objectURL: outputDirectory.appendingPathComponent(uniqueStem + ".o"),
          cacheURL: nil,
          needsCompile: true,
          isRuntime: false,
          isGenerated: false
        )
      )
    }

    func compileArguments(for unit: NativeCompileUnit) -> [String] {
      var args = [
        "-c", unit.sourceURL.path,
        "-o", unit.objectURL.path,
        "-I", stdPath,
      ]
      if !unit.isRuntime {
        args.append(contentsOf: ["-I", outputDirectory.path])
      }
      // The generated C compiles with full warnings on: real codegen mistakes
      // must not hide behind a blanket silence. The one known-benign artifact
      // (foreign declarations of C-library builtins) is silenced at its own
      // emission site with a scoped pragma.
      args.append(contentsOf: optimizeArgs)
      if unit.isGenerated && useThinLTO {
        args.append("-flto=thin")
      }
      #if os(macOS)
      if let sdkPath {
        args.append(contentsOf: ["-isysroot", sdkPath])
      }
      #endif
      return args
    }

    let compileJobs = units.filter(\.needsCompile)
    var compileProcesses: [Process] = []
    var compilationError: Error?
    let compileLimit = max(1, ProcessInfo.processInfo.activeProcessorCount - 1)
    var nextCompileJob = 0
    while nextCompileJob < compileJobs.count || !compileProcesses.isEmpty {
      while nextCompileJob < compileJobs.count,
            compileProcesses.count < compileLimit,
            compilationError == nil {
        do {
          compileProcesses.append(
            try startSubprocess(
              executable: clangPath,
              args: compileArguments(for: compileJobs[nextCompileJob])
            )
          )
          nextCompileJob += 1
        } catch {
          compilationError = error
        }
      }
      if compilationError != nil && compileProcesses.isEmpty {
        break
      }

      if let completedIndex = compileProcesses.firstIndex(where: { !$0.isRunning }) {
        let process = compileProcesses.remove(at: completedIndex)
        process.waitUntilExit()
        if subprocessExitStatus(process) != 0 && compilationError == nil {
          compilationError = NSError(
            domain: "Driver",
            code: 1,
            userInfo: [NSLocalizedDescriptionKey: "clang compilation failed"]
          )
        }
      } else if !compileProcesses.isEmpty {
        Thread.sleep(forTimeInterval: 0.005)
      }
    }
    if let compilationError {
      profilePhase("\(phasePrefix): total", start: totalStart)
      throw compilationError
    }

    let objectFiles = units.map { unit in
      if let cacheURL = unit.cacheURL {
        return installCachedObject(from: unit.objectURL, to: cacheURL)
      }
      return unit.objectURL
    }
    if phaseTimingEnabled() {
      writeStderr(
        "[cache] runtime objects hit=\(runtimeCacheHits) miss=\(runtimeCacheMisses)"
      )
      writeStderr(
        "[cache] generated objects hit=\(generatedCacheHits) miss=\(generatedCacheMisses)"
      )
    }

    var clangArgs = objectFiles.map { $0.path }
    clangArgs.append("-o")
    clangArgs.append(exeURL.path)
    clangArgs.append(contentsOf: optimizeArgs)
    if useThinLTO {
      clangArgs.append("-flto=thin")
    }
    // Windows defaults the main thread's stack to 1MB (PE header) while
    // macOS/Linux give 8MB: deep-but-legal nesting -- a long `else if` chain
    // in the source being compiled, say -- overflows the compiler on Windows
    // while passing elsewhere (deep_else_if_chain was exactly this). Smooth
    // the platform difference at the link: reserve the POSIX-sized stack on
    // Windows too. koralc's driver and verify.sh's hand-linked stages pass
    // the same flag. That fixes the OUTPUT binary's stack; the seed's own
    // driver stack is covered separately -- koralc/main.swift runs the
    // driver on a 64MB thread, matching the koralc driver's policy.
    #if os(Windows)
    clangArgs.append("-Wl,/STACK:8388608")
    #endif
    var seenLibs = Set<String>()
    for lib in extraLinkedLibraries + runtimeLinks where lib != "c" && seenLibs.insert(lib).inserted {
      clangArgs.append("-l\(lib)")
    }

    #if os(macOS)
    if let sdkPath {
      clangArgs.append(contentsOf: ["-isysroot", sdkPath])
    }
    #endif

    let clangResult = try runSubprocess(executable: clangPath, args: clangArgs)
    profilePhase("\(phasePrefix): clang", start: clangStart)
    if clangResult != 0 {
      profilePhase("\(phasePrefix): total", start: totalStart)
      throw NSError(
        domain: "Driver",
        code: 1,
        userInfo: [NSLocalizedDescriptionKey: "clang compilation failed"]
      )
    }

    if mode == .build {
      debugPhase("build: done")
      profilePhase("build: total", start: totalStart)
      writeStdout("Build successful: \(exeURL.path)")
      return
    }

    if mode == .test {
      debugPhase("test: done")
      profilePhase("test: total", start: totalStart)
      let testDefinitions = nodeSourceInfoList.compactMap { sourceInfo -> (String, TestMetadata)? in
        guard case .testDeclaration(let declaration, _, _, let metadata, _) = sourceInfo.node,
              case .globalFunctionDeclaration(let name, _, _, _, _, _, _, _, _) = declaration
        else {
          return nil
        }
        return (
          modulePathToUsingSpecifier(sourceInfo.modulePath) + "/" + name,
          metadata
        )
      }
      let testCases = testDefinitions.enumerated().map {
        (index: $0.offset, name: $0.element.0, metadata: $0.element.1)
      }
      let options = activeTestOptions ?? InvocationOptions()
      let selected = testCases.filter { options.selectsTest($0.name) }
      if selected.isEmpty {
        writeStdout("no tests discovered")
        return
      }

      var passed = 0
      var failed = 0
      let verbose = options.verboseTests ? "1" : "0"
      let needsProcesses = options.isolateTests || selected.contains { test in
        test.metadata.expectedPanic != nil
          || test.metadata.expectedExit != nil
          || (test.metadata.timeoutNanoseconds ?? 0) > 0
      }
      if !needsProcesses {
        let selectedIndexes = selected.map { String($0.index) }.joined(separator: ",")
        let status = try runSubprocess(
          executable: exeURL.path,
          args: ["all", verbose, "indexes:" + selectedIndexes],
          currentDirectory: activeTestWorkingDirectory
        )
        if status != 0 {
          exit(status)
        }
        return
      }
      for test in selected {
        let protocolDirectory = FileManager.default.temporaryDirectory
          .appendingPathComponent("koral-test-\(UUID().uuidString)", isDirectory: true)
        do {
          try FileManager.default.createDirectory(
            at: protocolDirectory, withIntermediateDirectories: true)
        } catch {
          writeStderr("FAIL \(test.name): test protocol setup failed: \(error.localizedDescription)")
          failed += 1
          continue
        }
        let protocolFile = protocolDirectory.appendingPathComponent("result.txt")
        let processResult = runTestSubprocess(
          executable: exeURL.path,
          args: [
            String(test.index),
            verbose,
            "",
            protocolFile.path,
            "isolated",
          ],
          currentDirectory: activeTestWorkingDirectory,
          timeoutNanoseconds: test.metadata.timeoutNanoseconds
        )
        if case .timeout = processResult {
          writeStderr("FAIL \(test.name): timed out")
          if let cleanupFailure = cleanupTestProtocol(protocolDirectory) {
            writeStderr("FAIL \(test.name): \(cleanupFailure)")
          }
          failed += 1
          continue
        }
        if case .launchFailed(let message) = processResult {
          writeStderr("FAIL \(test.name): failed to run: \(message)")
          if let cleanupFailure = cleanupTestProtocol(protocolDirectory) {
            writeStderr("FAIL \(test.name): \(cleanupFailure)")
          }
          failed += 1
          continue
        }
        guard case .exit(let status) = processResult else {
          writeStderr("FAIL \(test.name): failed to run test process")
          if let cleanupFailure = cleanupTestProtocol(protocolDirectory) {
            writeStderr("FAIL \(test.name): \(cleanupFailure)")
          }
          failed += 1
          continue
        }

        let record = (try? String(contentsOf: protocolFile, encoding: .utf8)) ?? "START\n"
        let cleanupFailure = cleanupTestProtocol(protocolDirectory)
        var accepted = false
        var failure = cleanupFailure
        if let expected = test.metadata.expectedPanic {
          if record.hasPrefix("PANIC\n") {
            let message = testProtocolPayload(record)
            if message.contains(expected) {
              accepted = true
            } else {
              failure =
                "panic message mismatch: expected '\(expected)', actual '\(message)'"
            }
          } else {
            failure = "expected panic containing '\(expected)'"
          }
        } else if let expected = test.metadata.expectedExit {
          if record == "START\n" && status == Int32(expected) {
            accepted = true
          } else {
            failure = "expected explicit exit \(expected), actual exit \(status)"
          }
        } else if record.hasPrefix("PASS\n") || record.hasPrefix("SKIP\n") {
          accepted = status == 0
          if !accepted {
            failure = "test completed but process exited with status \(status)"
          }
        } else if record.hasPrefix("FAIL\n") {
          // The child already rendered the normal test failure.
        } else if record.hasPrefix("PANIC\n") {
          failure = "unexpected panic: \(testProtocolPayload(record))"
        } else {
          failure = "test did not complete normally"
        }
        if let cleanupFailure {
          accepted = false
          failure = cleanupFailure
        }

        if accepted {
          passed += 1
          if options.verboseTests
            && (test.metadata.expectedPanic != nil || test.metadata.expectedExit != nil) {
            writeStdout("PASS \(test.name)")
          }
        } else {
          if let failure {
            writeStderr("FAIL \(test.name): \(failure)")
          } else if status != 1 {
            writeStderr("FAIL \(test.name): test process exited with status \(status)")
          }
          failed += 1
        }
      }
      writeStdout("\(passed)/\(passed + failed) test processes passed")
      if failed > 0 {
        exit(1)
      }
      return
    }

    if mode == .run {
      let runResult = try runSubprocess(executable: exeURL.path, args: [])
      profilePhase("run: total", start: totalStart)
      if runResult != 0 {
        exit(runResult)
      }
    }
  }

  func getCoreLibPath() -> String {
    if let stdManifestPath = getStdManifestPath() {
      let legacyEntry = URL(fileURLWithPath: stdManifestPath)
        .deletingLastPathComponent()
        .appendingPathComponent("std.koral")
        .path
      if FileManager.default.fileExists(atPath: legacyEntry) {
        return legacyEntry
      }
    }

    // Check KORAL_HOME environment variable first
    if let koralHome = ProcessInfo.processInfo.environment["KORAL_HOME"] {
        let path = URL(fileURLWithPath: koralHome).appendingPathComponent("std/std.koral").path
        if FileManager.default.fileExists(atPath: path) {
            return path
        }
    }

    // Fallback: Try common relative locations (package root, repo root, build dirs)
    let currentURL = URL(fileURLWithPath: FileManager.default.currentDirectoryPath)
    let candidatePaths = [
      currentURL.appendingPathComponent("std/std.koral").path,
      currentURL.deletingLastPathComponent().appendingPathComponent("std/std.koral").path,
      currentURL.deletingLastPathComponent().deletingLastPathComponent().appendingPathComponent("std/std.koral").path
    ]
    for path in candidatePaths {
      if FileManager.default.fileExists(atPath: path) {
        return path
      }
    }

    writeStderr("Error: Could not locate std/std.koral. Please set KORAL_HOME environment variable.")
    exit(1)
  }

  /// Search for `suffix` starting at `start` and walking up a few parents.
  ///
  /// Used to find the standard library relative to the running executable:
  /// `koralc` on PATH, invoked from a project outside the repository, cannot
  /// see the tree it was built in through the cwd.
  private func searchUpward(from start: URL, suffix: String) -> String? {
    var cursor = start
    for _ in 0..<5 {
      let candidate = cursor.appendingPathComponent(suffix).standardized.path
      if FileManager.default.fileExists(atPath: candidate) {
        return candidate
      }
      let parent = cursor.deletingLastPathComponent()
      if parent.path == cursor.path {
        break
      }
      cursor = parent
    }
    return nil
  }

  func getStdManifestPath() -> String? {
    // Installed and stage0 binaries bind to the std tree shipped beside the
    // executable. KORAL_HOME and cwd lookup remain development fallbacks.
    if let exePath = Bundle.main.executableURL ?? CommandLine.arguments.first.map({ URL(fileURLWithPath: $0) }) {
      if let found = searchUpward(from: exePath.deletingLastPathComponent(), suffix: "std/koral.toml")
        ?? searchUpward(from: exePath.deletingLastPathComponent(), suffix: "std/koral.json") {
        return found
      }
    }

    if let koralHome = ProcessInfo.processInfo.environment["KORAL_HOME"] {
      let stdPath = URL(fileURLWithPath: koralHome).appendingPathComponent("std")
      if let path = try? packageManifestPath(in: stdPath.path) {
        return path
      }
    }

    let currentURL = URL(fileURLWithPath: FileManager.default.currentDirectoryPath)
    let candidateDirectories = [
      currentURL.appendingPathComponent("std").path,
      currentURL.deletingLastPathComponent().appendingPathComponent("std").path,
      currentURL.deletingLastPathComponent().deletingLastPathComponent().appendingPathComponent("std").path
    ]
    for directory in candidateDirectories {
      if let path = try? packageManifestPath(in: directory) {
        return path
      }
    }

    return nil
  }
  
  /// Gets the standard library directory path
  func getStdLibPath() -> String? {
    getStdLibPath(manifestPath: getStdManifestPath())
  }

  func getStdLibPath(manifestPath: String?) -> String? {
    guard let manifestPath, FileManager.default.fileExists(atPath: manifestPath) else {
      return nil
    }
    return URL(fileURLWithPath: manifestPath).deletingLastPathComponent().path
  }
  
  /// Initializes the module resolver with appropriate paths
  private func initializeModuleResolver(stdManifestPath: String?) -> ModuleResolver {
    let stdLibPath = getStdLibPath(manifestPath: stdManifestPath)
    return ModuleResolver(stdLibPath: stdLibPath, externalPaths: [])
  }

  func getSDKPath() -> String? {
    let process = Process()
    process.executableURL = URL(fileURLWithPath: "/usr/bin/xcrun")
    process.arguments = ["--show-sdk-path"]
    
    let pipe = Pipe()
    process.standardOutput = pipe
    
    do {
        try process.run()
        process.waitUntilExit()
        
        let data = pipe.fileHandleForReading.readDataToEndOfFile()
        if let output = String(data: data, encoding: .utf8) {
            return output.trimmingCharacters(in: .whitespacesAndNewlines)
        }
    } catch {
        return nil
    }
    return nil
  }

  private func startSubprocess(
    executable: String,
    args: [String],
    currentDirectory: URL? = nil
  ) throws -> Process {
    let process = Process()
    process.executableURL = URL(fileURLWithPath: executable)
    process.arguments = args
    process.currentDirectoryURL = currentDirectory

    process.standardOutput = FileHandle.standardOutput
    process.standardError = FileHandle.standardError

    try process.run()
    return process
  }

  private func subprocessExitStatus(_ process: Process) -> Int32 {
    if process.terminationReason == .uncaughtSignal {
      return 128 + process.terminationStatus
    }
    return process.terminationStatus
  }

  func runSubprocess(
    executable: String,
    args: [String],
    currentDirectory: URL? = nil
  ) throws -> Int32 {
    let process = try startSubprocess(
      executable: executable,
      args: args,
      currentDirectory: currentDirectory
    )
    process.waitUntilExit()

    return subprocessExitStatus(process)
  }

  private func runTestSubprocess(
    executable: String,
    args: [String],
    currentDirectory: URL?,
    timeoutNanoseconds: Int64?
  ) -> TestProcessResult {
    let process = Process()
    process.executableURL = URL(fileURLWithPath: executable)
    process.arguments = args
    process.currentDirectoryURL = currentDirectory
    process.standardOutput = FileHandle.standardOutput
    process.standardError = FileHandle.standardError

    do {
      try process.run()
    } catch {
      return .launchFailed(error.localizedDescription)
    }

    if let timeoutNanoseconds, timeoutNanoseconds > 0 {
      let deadline = DispatchTime.now().uptimeNanoseconds
        + UInt64(timeoutNanoseconds)
      while process.isRunning && DispatchTime.now().uptimeNanoseconds < deadline {
        Thread.sleep(forTimeInterval: 0.005)
      }
      if process.isRunning {
        process.terminate()
        process.waitUntilExit()
        return .timeout
      }
    }

    process.waitUntilExit()
    if process.terminationReason == .uncaughtSignal {
      return .exit(128 + process.terminationStatus)
    }
    return .exit(process.terminationStatus)
  }

  private func testProtocolPayload(_ record: String) -> String {
    guard record.hasPrefix("PANIC\n") else { return "" }
    return String(record.dropFirst("PANIC\n".count))
  }

  private func cleanupTestProtocol(_ directory: URL) -> String? {
    do {
      try FileManager.default.removeItem(at: directory)
      return nil
    } catch {
      return "test protocol cleanup failed: \(error.localizedDescription)"
    }
  }

  func findExecutable(_ name: String) -> String? {
    #if os(Windows)
    let pathSeparator: Character = ";"
    // Only real executables. `CreateProcess` cannot run a `.cmd`/`.bat` shim
    // (it needs `cmd.exe /c`), and a shim sitting in an earlier PATH directory
    // would otherwise win over a real `clang.exe` further down and fail at
    // spawn with an opaque error.
    let extensions = [".exe", ""]
    // On Windows, environment variable names are case-insensitive but Swift may be case-sensitive
    let pathEnv = ProcessInfo.processInfo.environment["PATH"]
                  ?? ProcessInfo.processInfo.environment["Path"]
                  ?? ProcessInfo.processInfo.environment["path"]
                  ?? ""
    #else
    let pathSeparator: Character = ":"
    let extensions = [""]
    let pathEnv = ProcessInfo.processInfo.environment["PATH"] ?? ""
    #endif

    let paths = pathEnv.split(separator: pathSeparator).map(String.init)

    for path in paths {
        let dirURL = URL(fileURLWithPath: path)
        for ext in extensions {
            let exeURL = dirURL.appendingPathComponent(name + ext)
            if let executable = usableExecutablePath(exeURL.path) {
                return executable
            }
        }
    }
    return nil
  }

  private func usableExecutablePath(_ path: String) -> String? {
    let expanded = (path as NSString).expandingTildeInPath
    let url = URL(fileURLWithPath: expanded).standardizedFileURL
    var isDirectory: ObjCBool = false
    guard FileManager.default.fileExists(atPath: url.path, isDirectory: &isDirectory),
          !isDirectory.boolValue else {
      return nil
    }
    #if os(Windows)
    return url.path
    #else
    return FileManager.default.isExecutableFile(atPath: url.path)
      ? url.resolvingSymlinksInPath().path
      : nil
    #endif
  }

  private func findClang() throws -> String {
    let environment = ProcessInfo.processInfo.environment
    if let configured = environment["KORAL_CLANG"], !configured.isEmpty {
      if let executable = usableExecutablePath(configured)
          ?? findExecutable(configured) {
        return executable
      }
      throw NSError(
        domain: "Driver",
        code: 1,
        userInfo: [
          NSLocalizedDescriptionKey:
            "KORAL_CLANG does not name an executable: \(configured)"
        ]
      )
    }

    if let direct = findExecutable("clang") {
      return direct
    }

    #if os(Windows)
    let clangName = "clang.exe"
    #else
    let clangName = "clang"
    #endif

    for swiftTool in ["swift", "swiftc"] {
      guard let swiftPath = findExecutable(swiftTool) else { continue }
      let sibling = URL(fileURLWithPath: swiftPath)
        .deletingLastPathComponent()
        .appendingPathComponent(clangName)
      if let executable = usableExecutablePath(sibling.path) {
        return executable
      }
    }

    #if !os(Windows)
    let fallbackPaths = [
      "/usr/bin/clang",
      "/usr/local/bin/clang",
      "/opt/swift/usr/bin/clang",
      "/usr/local/swift/usr/bin/clang",
      "/opt/homebrew/opt/llvm/bin/clang",
      "/usr/local/opt/llvm/bin/clang",
    ]
    for fallback in fallbackPaths {
      if let executable = usableExecutablePath(fallback) {
        return executable
      }
    }
    #endif

    throw NSError(
      domain: "Driver",
      code: 1,
      userInfo: [
        NSLocalizedDescriptionKey:
          "Could not find clang. Set KORAL_CLANG, put clang on PATH, or install the Swift toolchain's clang."
      ]
    )
  }

  func printUsage() {
    writeStdout(
      """
      Usage: koralc [command] [--package-config <koral.toml|koral.json> | <file.koral>] [--target-module <module>] [options]

      Commands:
        help    Show this help text
        build   Compile to executable (default)
        check   Type-check only (no code generation)
        run     Compile and run
        test    Compile the root target in test mode
        emit-c  Generate C code only

      Options:
        -h, --help                Show this help text
        -o, --output <path>       Output directory for generated files
        --package-config <path>   Package manifest path for manifest-driven builds
        --target-module, --module <name>
                                  Target module full name, e.g. app::main
        --requires-root <path>        Root directory for resolved requires
        --std-config <path>       Standard library manifest path
        --no-std                  Compile without standard library
        --filter <pattern>        Test name filter (test mode)
        --exact                   Match --filter against the full test name
        --skip <pattern>          Exclude matching test names (repeatable)
        --list                    List tests (test mode)
        --verbose                 Verbose test reporting (test mode)
        --isolate                 Run each test in a separate process (test mode)

      Build mode (selects the clang flags used for the generated C):
        --debug                   -O0 -g   (unoptimized, debuggable)
        --release                 -O3      (optimized)
        --optimize <level>        Explicit clang level: 0, 1, 2, 3, s or fast
                                  Default: -O1

      Environment:
        KORAL_CACHE_DIR       Override the per-user build-object cache root
        KORAL_DISABLE_CACHE   Set to 1/true to compile without the runtime cache
        KORAL_DISABLE_MULTI_TU
                               Set to 1/true to compile generated C as one unit
        KORAL_ENABLE_THIN_LTO  Opt into ThinLTO; default multi-TU builds link normally
        KORAL_PROFILE_PHASES  Set to 1/true to print compiler phase timings
      """
    )
  }
}
