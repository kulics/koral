# KMI cache

Status: v3 is an exact generated-C cache with a conservative module-semantic fast path. It is versioned and fail-closed; it does not yet promise a stable cross-graph semantic-module ABI.

## 1. Boundary

A KMI v3 entry represents one resolved compilation graph, not one mutable compiler-internal object. The key includes:

- KMI schema and compiler/runtime ABI identity;
- host OS and architecture, optimization and multi-TU settings;
- every source path and source content in the resolved graph;
- every module path, module symbol key, and resolved import edge;
- linked libraries, C source content, and the standard-library manifest;
- the executable version, path, size, modification time, and content digest.

The cached payload is the exact generated C/header module closure plus the checked semantic identities needed for incremental reuse (concrete specialization keys and DefId-to-C-name records). An exact hit restores that closure and enters the existing object-cache/clang pipeline. No KMI hit bypasses clang or link verification.

When only the target root module's implementation changes, KMI may reuse unchanged dependency modules. The root interface fingerprint must be unchanged and every dependency module fingerprint must match. Cached modules still run name/signature collection but skip body checking; their previously checked C units and canonical identities are restored. Interface changes, dependency changes, corruption, or an unknown specialization fall back to the ordinary full pipeline.

## 2. Module records

Each `.kmi` manifest records:

- `module`: module path plus derived module symbol key;
- `source`: canonical source path plus content digest;
- `dependency`: resolved import edge, including module identity, import kind, source file, and filter shape;
- `module` also carries the module symbol identity, source closure digest, and body-independent interface digest;
- `file`: cached generated artifact name plus content digest;
- `module-artifact`: generated module C/header ownership;
- `specialization`: concrete generic instantiation key;
- `cname`: stable DefId-to-C identity for the checked module graph;
- `boundary=closed-graph-exact`;
- `generic=module-graph-keyed`.

Paths are file-local to the cache entry. Artifact names containing path separators are rejected. Publication receives the exact generated artifact list from Codegen; scanning an output directory for arbitrary `.c`/`.h`/`.txt` files is not allowed.

## 3. Generic code generation

v3 records every concrete generic instantiation produced by Mono. A root-only implementation change may reuse a cached generic implementation only when that exact instantiation key is present in the baseline. A new type argument is detected after incremental monomorphization and triggers a full semantic rebuild before Codegen, never a declaration-only link failure.

Cross-graph reuse of checked generic templates is reserved for a later semantic KMI version. It must carry DefId remapping tables, checked parameter symbols, checked return types, checked bodies, trait requirement identities, and source/import provenance.

## 4. Validation and fallback

Every KMI hit validates the magic, schema, graph key, compiler identity, target identity, advertised module/source/specialization/C-name/module-artifact/file counts, artifact names, and artifact digests. Missing, truncated, modified, version-mismatched, or corrupted entries are cache misses. Compilation falls back to the ordinary typecheck/Mono/MIR/Codegen pipeline and republishes only after clang succeeds.

Restore first validates the advertised artifact count, uniqueness, and every digest, then copies the validated set. Publication stages all generated C/header artifacts before clang can delete multi-TU wrappers, commits atomically only after clang succeeds, and discards staging on failure. KMI never stores user executable output and is not a source of correctness. The ordinary pipeline remains the authority.

## 5. Acceptance

The maintained gates are:

1. identical graph: KMI hit;
2. root implementation-only source change: dependency module semantic hit and one root C translation unit regenerated;
3. changed interface/module/dependency/compiler/target: full miss;
4. damaged manifest or artifact: miss without bad output;
5. new generic specialization: full fallback and correct new specialization;
6. full fixed-point compiler-case suite;
7. fixed point, runtime/std pins, and 519 capability tests;
8. on the macOS/aarch64 warm-build reference environment, a no-change or root-implementation-only hello-world rebuild is below one second.

## 6. Rejected alternatives

- **Name-only invalidation:** rejected because same-spelled modules can have different identities.
- **Blindly reusing cached generic C by template name:** rejected because receiver bindings, trait identities, argument instantiations, and their concrete KMI request keys are part of correctness.
- **Trusting stale output when a digest is unavailable:** rejected; v3 fails closed and rebuilds.
- **Calling this a stable semantic ABI:** rejected. KMI v3 is deliberately a closed-graph optimization with conservative module reuse.
