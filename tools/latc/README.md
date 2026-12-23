# LAT AOT v2 for Linux x86-64 ELF

On a LoongArch Linux host, launch the original x86-64 program with
`latx-x86_64`. The runner executes cached translations where available and
uses JIT for uncovered paths. `latcd` collects the observed translation block
(TB) keys and invokes `latc` to build modules for subsequent loads.

## Build and install

Build the runner, compiler, daemon and runtime together from the repository
root. Use a writable prefix and install the GLib development files
along with the main LAT build dependencies.

```sh
prefix="$HOME/.local/lat-aot-v2"
mkdir -p build-aot-v2
(
    cd build-aot-v2
    ../configure --target-list=x86_64-linux-user --enable-latx \
        --optimize-O1 --disable-docs --prefix="$prefix" \
        --libdir="$prefix/lib" --libexecdir="$prefix/libexec"
    ninja
    meson install
)
export PATH="$prefix/bin:$PATH"
export LD_LIBRARY_PATH="$prefix/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
```

Keep `bin/latx-x86_64`, `bin/latc`, `bin/latcd`, `lib/liblat-aot-runtime.so.2`
and the helpers under `libexec/latc` from the same build. To diagnose a
mismatched installation, compare the output of `latx-x86_64 --latc-build-id`,
`latc build-id` and `latcd --build-id`.

## Run an application

Set `guest` to the x86-64 executable and `rootfs` to the guest filesystem
containing its dynamic loader and libraries. Omit `-L "$rootfs"` for a
self-contained static executable.

```sh
LATX_AOT=0 LATX_AOT_V2=1 LATX_AOT_V2_REPORT=1 \
    latx-x86_64 -L "$rootfs" "$guest"
```

The runner can start a matching per-user daemon on demand. Compilation may
continue after the guest exits. Repeat the workload after publication and
check the module's `aot_lookups` for actual hits. When `miss_tracking=1`,
`jit_fallbacks` counts dispatch misses, including repeated lookups of the same
guest PC. With `miss_tracking=0`, ignore the numeric miss fields. To count
newly generated JIT blocks, set `LATC_STATS_OUT` to a file path and read
`runtime_tb_gen_calls`. Newly exercised code can trigger another incremental
build.

| Setting | Effect |
| --- | --- |
| `LATX_AOT=0 LATX_AOT_V2=0` | Run a JIT baseline. Enabling both AOT modes is an error. |
| `LATX_AOT_V2_CACHE_DIR` | Select a private cache. The default is `${XDG_CACHE_HOME:-$HOME/.cache}/lat-aot-v2/<build-id>/live`. |
| `LATX_AOT_V2_AUTOSTART=0` | Disable automatic daemon startup. An existing daemon can still serve requests. |
| `LATX_AOT_V2_LATCD_SOCKET` | Use a manually managed daemon. Set the corresponding cache directory too. |
| `LATX_AOT_V2_MODULE` and `LATX_AOT_V2_SOURCE` | Load an explicit module for its matching guest ELF. |
| `LATX_AOT_V2_REPORT=1` | Report module lookups and compiler submissions on stderr. Also track dispatch misses in streaming mode. |
| `LATX_AOT_V2_TRACK_MISSES=1` | Enable dispatch miss accounting even in deferred mode. Combine with `LATX_AOT_V2_REPORT=1` to print counts. |
| `LATC_STRICT_PROGRAM_AOT=1` | Exit with status 125 on JIT generation in the main executable. JIT remains available to the interpreter and shared libraries. |

For a managed service, build into the repository's `build64` directory and
preview the deployment.

```sh
./deploy-aot-v2-local.sh --dry-run
sudo ./deploy-aot-v2-local.sh
source /etc/lat-aot-v2/client.env
```

The script uses deferred collection by default. The optional
`--streaming-keys` mode submits observed Linux x86-64 ELF keys during execution
and uses a separate cache. Source `client.env` for either policy to select the
service's cache and socket. See [Key delivery](#key-delivery).

Reinstalling the same build keeps its cache. A different build ID selects a
fresh cache domain or reuses an existing compatible domain for that build ID.
The most recent previous build cache is recorded for later removal. Once a
cold run has published its keys, a warm run has confirmed actual AOT hits, and
old clients have stopped, preview and explicitly remove that previous domain.

```sh
./deploy-aot-v2-local.sh --dry-run --prune-previous-cache
sudo ./deploy-aot-v2-local.sh --prune-previous-cache
```

Older retained domains stay untouched by this command. The deployment script
does not migrate legacy cache layouts.

## Inspect a translation

Given a TB set for this exact ELF, build and check a module with the matching
installed tools. Each key supplies an ELF-relative address and translation
flags. The compiler translates only the requested keys.

```sh
latc compile-module "$guest" -o guest.so --tbset "$tbset" \
    --runner "$prefix/bin/latx-x86_64" --runtime-dir "$prefix/lib"
latc inspect-module --json guest.so
latc validate-module-tbset guest.so "$tbset"
```

See the [runtime and test guide](aot-v2/README.md) for regression targets
and the [native image notes](native/README.md) for intermediate data.

## Runtime design

### From execution to a reusable module

1. The x86-64 guest loader maps the executable and its shared libraries.
   The runner tracks executable ranges and load biases for each mapped ELF.
   A cached module can serve several mappings of the same source.
2. The dispatcher looks up the guest PC and semantic translation flags in
   an active mapping. A miss can proceed through JIT. The runner records
   observed file-backed keys as `(RVA, flags)` pairs, independent of the
   process load address. Execution counts are unnecessary for coverage.
3. `latcd` combines requests for the same source. It verifies the source
   snapshot and effective translation configuration before scheduling work.
   Different sources can compile concurrently. A later request for the same
   source can add work while an earlier snapshot is being compiled.
4. `latc` uses the main-tree LAT provider to translate the requested keys.
   Workers emit [native images](native/README.md). The packer and linker
   produce a LoongArch `ET_DYN` module containing code, relocation data,
   a TB index and a host-to-guest PC map.
5. After validation, the daemon publishes the generation. A subsequent
   compatible load can use it. Active mappings keep their own lifetime
   and dispatch state.

### Key delivery

**Streaming.** The runner submits observed keys over a Unix socket. A
successful send only establishes transport. To wait for accepted work on
a manually managed daemon, run `latcd --flush-all --socket "$socket"`.
Check the result and the published key set. A later request must not extend
that barrier indefinitely.

**Deferred.** Producers record observed keys in local bitmaps. The daemon
consumes journal data after the producers release their leases. With
`--auto-deferred-keys` it collects automatically. With manual deferred
collection, wait for the guest and its children to exit before flushing.
The daemon verifies the recorded source before using it. A cache's ownership
marker identifies its collection policy.

### Incremental compilation and publication

The required set is the union of the previous generation's actual keys and
new requests. With the same effective configuration, a covered request is
a cache hit. Missing keys are compiled and merged with the existing image.

When translation options change, the migration planner checks translation
unit (TU) dependencies and relocation targets. It retains compatible units
and rebuilds affected units and missing keys. If no unit can safely be
reused, the compiler can rebuild the entire required set. Both paths must
produce a module covering every required key under the target configuration.

A source's `.current` manifest identifies the module, native image, TB set,
build and effective configuration. Current formats use version 8 for raw
native images and version 9 for compressed images. The daemon verifies the
candidate, synchronizes the files and atomically replaces the manifest.
Failed compilation or validation leaves the previous generation selected.
A runner with incompatible settings falls back to JIT.

### Loading and invalidation

The runtime validates the ELF, module identity, host features and mapped
ranges before exposing translated entry points. The original guest dynamic
linker handles guest symbols, TLS and library initialization. The runtime
uses the module PC map for signal recovery.

A cached dispatch target is valid only for its active mapping, generation
and translation flags. Mapping changes invalidate stale targets. Registry
readers can finish using an earlier snapshot before reclamation. See the
[runtime guide](aot-v2/README.md) for implementation files and tests.
