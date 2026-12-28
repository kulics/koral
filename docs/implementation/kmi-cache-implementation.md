# KMI cache

Status: v2 is a closed-graph generated-C cache. It is exact, versioned, and fail-closed; it does not yet promise a stable cross-graph semantic-module ABI.

## 1. Boundary

A KMI v2 entry represents one resolved compilation graph, not one mutable compiler-internal object. The key includes:

- KMI schema and compiler/runtime ABI identity;
- host OS and architecture, optimization and multi-TU settings;
- every source path and source content in the resolved graph;
- every module path, module symbol key, and resolved import edge;
- linked libraries, C source content, and the standard-library manifest;
- the executable version, path, size, modification time, and content digest.

The cached payload is the exact generated C/header module closure. A hit restores that closure and enters the existing object-cache/clang pipeline. No KMI hit bypasses clang or link verification.

## 2. Module records

Each `.kmi` manifest records:

- `module`: module path plus derived module symbol key;
- `source`: canonical source path plus content digest;
- `dependency`: resolved import edge, including module identity, import kind, source file, and filter shape;
- `file`: cached generated artifact name plus content digest;
- `boundary=closed-graph-exact`;
- `generic=graph-keyed`.

Paths are file-local to the cache entry. Artifact names containing path separators are rejected. Publication receives the exact generated artifact list from Codegen; scanning an output directory for arbitrary `.c`/`.h`/`.txt` files is not allowed.

## 3. Generic code generation

v2 deliberately keys generic instantiations by the complete graph. A changed type argument, call site, generic definition, or dependency changes the graph key and causes a full rebuild. This avoids accepting stale generic specializations while the semantic interface format is still evolving.

Cross-graph reuse of checked generic templates is reserved for a later semantic KMI version. It must carry DefId remapping tables, checked parameter symbols, checked return types, checked bodies, trait requirement identities, and source/import provenance.

## 4. Validation and fallback

Every KMI hit validates the magic, schema, graph key, compiler identity, target identity, artifact names, and artifact digests. Missing, truncated, modified, version-mismatched, or corrupted entries are cache misses. Compilation falls back to the ordinary typecheck/Mono/MIR/Codegen pipeline and republishes only after clang succeeds.

Restore first validates the advertised artifact count, uniqueness, and every digest, then copies the validated set. Publication stages all generated C/header artifacts before clang can delete multi-TU wrappers, commits atomically only after clang succeeds, and discards staging on failure. KMI never stores user executable output and is not a source of correctness. The ordinary pipeline remains the authority.

## 5. Acceptance

The maintained gates are:

1. identical graph: KMI hit;
2. changed source/module/dependency/compiler/target: miss;
3. damaged manifest or artifact: miss without bad output;
4. generic call change: miss and correct new specialization;
5. full 1496-case suite and compat diff;
6. fixed point, runtime/std pins, and 519 capability tests;
7. on the macOS/aarch64 warm-build reference environment, a no-change hello-world build is below one second.

## 6. Rejected alternatives

- **Name-only invalidation:** rejected because same-spelled modules can have different identities.
- **Blindly reusing cached generic C by template name:** rejected because receiver bindings, trait identities, and argument instantiations are part of correctness.
- **Trusting stale output when a digest is unavailable:** rejected; v2 fails closed and rebuilds.
- **Calling this a stable semantic ABI:** rejected. KMI v2 is deliberately a closed-graph optimization.
