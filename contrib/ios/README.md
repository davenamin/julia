# Building Julia for iOS

This directory contains the build scripts, framework packager, embedding helper,
and test harnesses for cross-compiling Julia for iOS (arm64 device and arm64
simulator).

Related documents:

- [`CHANGES.md`](CHANGES.md) — technical inventory of every change relative to
  upstream `release-1.13`.
- [`APPSTORE.md`](APPSTORE.md) — App Store submission guidance (privacy
  manifests, dSYMs, export compliance, W^X/Jetsam guardrails, GPL exclusions,
  Accelerate, TLS, device capabilities).
- [`julia_ios_init.h`](julia_ios_init.h) — C embedding API used by iOS apps to
  initialize the runtime.
- [`SmokeApp/README.md`](SmokeApp/README.md) — minimal SwiftUI + XCTest harness
  for verifying a build on a physical iOS device.

## Prerequisites

- **Apple Silicon Mac** (macOS with Xcode and the `iphoneos` and
  `iphonesimulator` SDKs installed). The simulator slice is arm64 only.
- Standard Julia build prerequisites (`cmake`, `git`, `python3`, `xcrun`,
  `xcodebuild`).
- Disk space: ~25–40 GB if building both slices plus the host Julia.

## Quick Start

From the root of the Julia repository:

```bash
contrib/ios/build-xcframework.sh [output-dir]
```

If `[output-dir]` is omitted, output is written to `build-ios/`.

On the first run, `build-xcframework.sh`:

1. Builds an in-tree host `julia` (`usr/bin/julia`) if one does not already
   exist. Both iOS slices share this host binary to cross-emit the iOS
   sysimage via `--target=arm64-apple-ios<min>[-simulator]`.
2. Configures and builds each requested slice out-of-tree (`build-ios-device/`
   and `build-ios-sim/`).
3. Bundles every shared library (including `libjulia` and `sys.dylib`) into its
   own single-binary `.framework`, rewrites install names to `@rpath`, verifies
   Mach-O platforms and exclusions, extracts `.dSYM` bundles, strips DWARF
   debug info, and ad-hoc signs every framework.
4. Combines slices into `.xcframework` bundles under `<output-dir>/xcframeworks/`.
5. Stages `<output-dir>/julia-runtime-resources/` (stdlibs, `cert.pem`, and any
   extra project sources/artifacts) while rejecting any stray `.dylib`/`.so`
   files.
6. Generates a local Swift Package Manager manifest at `<output-dir>/Package.swift`
   wrapping `Sources/JuliaInit/` and every `.xcframework`.
7. Audits the shipped artifacts for leaked build-host paths via
   `check-host-paths.sh`.

### Output Layout

```text
<output-dir>/
├── Package.swift                 # Local SwiftPM package exposing product "Julia"
├── Sources/JuliaInit/            # Embedded copy of julia_ios_init.{c,h}
├── xcframeworks/                 # One .xcframework per library (29 with IOS_CODEGEN=0)
│   ├── Julia.xcframework         # libjulia loader + Headers/Modules
│   ├── JuliaSysimage.xcframework # Baked arm64 sysimage (sys.dylib)
│   ├── libjulia-internal.xcframework
│   └── ...                       # One framework per dependency library
└── julia-runtime-resources/      # Add to Xcode target as a folder reference
    ├── bin/                      # Empty anchor for JULIA_BINDIR
    └── share/julia/
        ├── cert.pem
        └── stdlib/v1.13/
```

## Build Scripts & Entry Points

| Script / Makefile | Role | Usage |
|---|---|---|
| `contrib/ios/build-xcframework.sh` | End-to-end builder for device + simulator XCFrameworks, `julia-runtime-resources/`, and `Package.swift`. | `contrib/ios/build-xcframework.sh [output-dir]` |
| `contrib/ios/Makefile` | Packages a single built iOS slice into `Frameworks/`, extracts dSYMs, strips DWARF, and signs (`framework`, `xcframework`, `install-libs`, `install-headers`, `dsyms`, `codesign`, `clean`). | `make -C contrib/ios BUILDROOT=build-ios-device IOS=1 framework` |
| Top-level `Makefile` | Convenience wrappers `ios-framework` and `ios-xcframework`, plus standard `julia-release` / `julia-sysimg-ios-release` under `IOS=1`. | `make -C build-ios-device IOS=1 julia-release` |
| `sysimage-ios.mk` | 4-stage cross-targeted sysimage builder (`basecompiler.ji` → `sysbase.ji` → `sys-o.a` → `sys.dylib`). | Invoked automatically by `make IOS=1 julia-release` |
| `contrib/ios/check-host-paths.sh` | Audits shipped XCFrameworks and resources for build-machine absolute paths. | `contrib/ios/check-host-paths.sh <output-dir> [extra-prefix ...]` |
| `contrib/ios/ci-checks.sh` | Fast structural checks without building (patch application, `JLOptions` layout, iOS-only compile checks, workflow YAML/bash syntax, `sysimage-ios.mk` expansion). | `contrib/ios/ci-checks.sh [--offline]` |
| `contrib/ios/ci-build-slice.sh` | CI wrapper around `build-xcframework.sh` that tees the log and summarizes the first failing Make/compiler errors. | `contrib/ios/ci-build-slice.sh <output-dir> [log-file]` |

## Build Options Reference

All options can be passed as environment variables to `build-xcframework.sh` or
as Make variables to `make IOS=1 ...`.

### Slice & Build Control

| Option | Default | Scope | Description |
|---|---|---|---|
| `SLICES` | `iphoneos iphonesimulator` | `build-xcframework.sh` | Space-separated slices to build (`iphoneos`, `iphonesimulator`, or both). Use `SLICES=iphonesimulator` for fast local iteration. |
| `JOBS` | `$(sysctl -n hw.ncpu)` | `build-xcframework.sh` | Parallel Make jobs (`-j`). |
| `JULIA_SRC` | Auto-detected | `build-xcframework.sh` | Path to the Julia source checkout. |
| `DEVICE_BUILDDIR` | `$JULIA_SRC/build-ios-device` | `build-xcframework.sh` | Out-of-tree build directory for the `iphoneos` slice. |
| `SIM_BUILDDIR` | `$JULIA_SRC/build-ios-sim` | `build-xcframework.sh` | Out-of-tree build directory for the `iphonesimulator` slice. |
| `IOS` | `0` | `Make.inc` / `Makefile` | Set `IOS=1` to enable iOS cross-compilation (`OS=Darwin`, `ARCH=aarch64`, `FC=false`, `USE_BINARYBUILDER=0`). |
| `IOS_PLATFORM` | `iphoneos` | `Make.inc` / `contrib/ios/Makefile` | Target SDK: `iphoneos` (device) or `iphonesimulator`. |
| `IOS_VERSION_MIN` | `16.4` | `Make.inc` / `build-xcframework.sh` | Minimum iOS deployment target. `16.4` is the floor for Apple Accelerate's ILP64 BLAS/LAPACK interface (`$NEWLAPACK$ILP64`). |
| `IOS_CPU_TARGET` | `apple-a11` | `Make.inc` | Sets both `-mcpu` for C/C++ and `JULIA_CPU_TARGET` for the sysimage. Restrict the app to matching hardware or use `apple-a7` for older devices (see [`APPSTORE.md`](APPSTORE.md)). |
| `IOS_SYSIMAGE` | `1` | `Make.inc` / `Makefile` | Set `IOS_SYSIMAGE=0` for a faster libraries-only build without baking `sys.dylib`. |
| `REBUILD_SYSIMAGE` | *(unset)* | `build-xcframework.sh` | Set `REBUILD_SYSIMAGE=1` to delete stage-3/4 sysimage outputs (`sys-o.a`, `sys.dylib`) and rebake while keeping `sysbase.ji` and all compiled dependencies. |
| `IOS_SKIP_BUILD` | `0` | `contrib/ios/Makefile` | Set `IOS_SKIP_BUILD=1` when `julia-release` has already been built in `BUILDROOT` (used internally by `build-xcframework.sh`). |

### Runtime, Licensing & App Store Options

| Option | Default | Scope | Description |
|---|---|---|---|
| `IOS_CODEGEN` | `0` | `Make.inc` / `build-xcframework.sh` | `0` builds support-only static LLVM and omits `libLLVM` and `libjulia-codegen` (~243 MB total across 29 frameworks, saving ~110 MB and halving build time). Set `IOS_CODEGEN=1` only for simulator development requiring the JIT. Both slices combined into an XCFramework must use the same `IOS_CODEGEN` value. |
| `USE_GPL_LIBS` | `0` (when `IOS=1`) | `Make.inc` / `contrib/ios/Makefile` | Excludes GPL SuiteSparse components (`libcholmod`, `libklu_cholmod`, `librbio`, `libspqr`, `libumfpack`) for App Store compliance while keeping BSD-3/LGPL components (`amd`, `btf`, `camd`, `ccolamd`, `colamd`, `klu`, `ldl`). Set `USE_GPL_LIBS=1` for non-App-Store builds needing sparse factorizations. |
| `IOS_STRIP_DEBUG` | `1` | `contrib/ios/Makefile` | Runs `strip -S` on each framework binary after `dsymutil` extracts its `.dSYM` bundle (preserving `LC_UUID` and dynamic symbols). Set `0` to keep DWARF inside the binaries. |
| `IOS_ALLOW_RESOURCE_DYLIBS` | `0` | `build-xcframework.sh` | By default, packaging fails if any loose `.dylib`/`.so` is found under `julia-runtime-resources/`. Set `1` to override during development. |
| `IOS_STRICT_PATH_AUDIT` | `0` | `check-host-paths.sh` | By default, only runtime-openable build-host paths fail the audit. Set `1` to fail on all categories (including baked source paths once building from a neutral directory like `/opt/julia-ios`). |
| `DARWIN_CODESIGN_KEYCHAIN_IDENTITY` | `-` (ad-hoc) | `contrib/ios/Makefile` | Codesigning identity passed to `codesign -s`. Xcode re-signs embedded frameworks during archive/run regardless. |

### Framework Naming & Metadata

| Option | Default | Scope | Description |
|---|---|---|---|
| `FRAMEWORK_NAME` / `IOS_FRAMEWORK_NAME` | `Julia` | `build-xcframework.sh` / `contrib/ios/Makefile` | Name of the primary linkable framework (`Julia.framework` / `Julia.xcframework`) and SwiftPM library product. |
| `IOS_FRAMEWORK_BUNDLE_ID` | `org.julialang.julia` | `contrib/ios/Makefile` | `CFBundleIdentifier` for the primary framework. |
| `IOS_SYSIMAGE_FW` | `JuliaSysimage` | `sysimage-ios.mk` / `contrib/ios/Makefile` | Framework bundle name for the baked sysimage (`sys.dylib`). |
| `IOS_DEVICE_FRAMEWORKS`, `IOS_SIM_FRAMEWORKS` | *(empty)* | `contrib/ios/Makefile` | Pre-built per-slice `Frameworks/` directories for standalone `make -C contrib/ios IOS=1 xcframework`. |

### Custom Sysimage Baking & Test Staging

| Option | Default | Scope | Description |
|---|---|---|---|
| `IOS_SYSIMAGE_EXTRA_JL` | *(empty)* | `sysimage-ios.mk` / `build-xcframework.sh` | Space-separated `.jl` files loaded via `-L` during stage 3 to bake app code and precompile workloads into `sys.dylib`. |
| `IOS_SYSIMAGE_EXTRA_PROJECT` | *(empty)* | `sysimage-ios.mk` / `build-xcframework.sh` | Directory containing `Project.toml` (and `Manifest.toml`) whose pure-Julia packages are baked into `sys.dylib` and staged into `julia-runtime-resources/`. Run `julia --project=<dir> -e 'using Pkg; Pkg.instantiate()'` first. |
| `IOS_SYSIMAGE_COMPILE_ALL` | `0` | `sysimage-ios.mk` | Set `1` to pass `--compile=all` to stage 3 so unspecialized native entries are baked for every method (~5x faster for unspecialized calls at ~+57 MB framework size). Pass `REBUILD_SYSIMAGE=1` when toggling. |
| `IOS_STAGE_TESTS` | `0` | `build-xcframework.sh` | Set `1` to copy Julia's `test/` (also to `share/julia/test/`, where stdlib tests find their helpers), the `Compiler/` package and its tests, and `ios_runtests.jl` into `julia-runtime-resources/` for `simulator-runtests.c`. Off by default so shipping apps do not carry the test suite. |

### Runtime Environment Variables

These affect an embedded iOS process at runtime (set before calling
`julia_ios_init_with_paths` unless noted):

| Variable | Default on iOS | Description |
|---|---|---|
| `JULIA_PKG_OFFLINE` | `true` (set by `julia_ios_set_paths`) | App Store Guideline 2.5.2 guardrail preventing network package downloads. Set `false` beforehand in dev builds to opt out. |
| `JULIA_PKG_PRECOMPILE_AUTO` | `0` (set by `julia_ios_set_paths`) | Prevents Pkg from attempting to spawn precompilation subprocesses. |
| `JULIA_NO_ACCELERATE` | *(unset)* | Set `1` to disable Apple Accelerate BLAS/LAPACK forwarding and fall back to OpenBLAS (useful for A/B benchmarking). |
| `JULIA_BLAS_REPORT` | *(unset)* | Set `1` to print `LinearAlgebra.BLAS.report()` at startup. |
| `JULIA_PKG_NO_SUBPROCESS` | *(unset)* | Forces Pkg's in-process gzip/zstd decompression path on non-iOS hosts (used by `test-gzip-inflate.jl`). On iOS, in-process decompression is always active. |

## Common Build Recipes

### 1. Full App Store XCFramework set + SwiftPM package (device + simulator)

```bash
contrib/ios/build-xcframework.sh ./ios-out
```

Produces `ios-out/xcframeworks/` (29 `.xcframework` bundles, `IOS_CODEGEN=0`,
`USE_GPL_LIBS=0`), `ios-out/Package.swift`, and `ios-out/julia-runtime-resources/`.

### 2. Fast single-slice simulator build

Non-codegen (matches physical devices — fastest build):

```bash
SLICES=iphonesimulator contrib/ios/build-xcframework.sh ./ios-sim-out
```

With JIT enabled (simulator development or static analysis of codegen):

```bash
SLICES=iphonesimulator IOS_CODEGEN=1 contrib/ios/build-xcframework.sh ./ios-sim-jit-out
```

### 3. Baking app code and pure-Julia packages into the sysimage

```bash
# 1. Instantiate the project so sources exist in your host depot
./usr/bin/julia --project=/path/to/MyAppJulia -e 'using Pkg; Pkg.instantiate()'

# 2. Build both slices with your project and warmup script baked in
IOS_SYSIMAGE_EXTRA_PROJECT=/path/to/MyAppJulia \
IOS_SYSIMAGE_EXTRA_JL=/path/to/MyAppJulia/warmup.jl \
  contrib/ios/build-xcframework.sh ./ios-out
```

After changing flags like `IOS_SYSIMAGE_COMPILE_ALL=1` or removing an extra
`.jl` file, rebake only stages 3–4 without rebuilding dependencies:

```bash
REBUILD_SYSIMAGE=1 \
IOS_SYSIMAGE_COMPILE_ALL=1 \
IOS_SYSIMAGE_EXTRA_PROJECT=/path/to/MyAppJulia \
IOS_SYSIMAGE_EXTRA_JL=/path/to/MyAppJulia/warmup.jl \
  contrib/ios/build-xcframework.sh ./ios-out
```

### 4. Supporting older A7–A10 devices

```bash
IOS_CPU_TARGET=apple-a7 contrib/ios/build-xcframework.sh ./ios-out
```

### 5. Manual per-slice build (without `build-xcframework.sh`)

```bash
make -j                                         # host julia (once)
make O=build-ios-device configure               # out-of-tree buildroot
make -C build-ios-device IOS=1 -j julia-release # libs + sysimage
make -C contrib/ios BUILDROOT=$PWD/build-ios-device \
     prefix=$PWD/build-ios-device/install \
     IOS=1 IOS_SKIP_BUILD=1 framework
```

## Integrating into Xcode

1. **Recommended (SwiftPM):** In Xcode, choose **File → Add Package
   Dependencies → Add Local…**, select `<output-dir>` (containing
   `Package.swift`), and link the **`Julia`** product to your app target. This
   automatically embeds all 29+ frameworks and exposes both `import Julia` and
   `import JuliaInit`.
   - *Manual alternative:* Drag every `.xcframework` in
     `<output-dir>/xcframeworks/` into **Frameworks, Libraries, and Embedded
     Content** with **Embed & Sign**, compile `contrib/ios/julia_ios_init.c`
     into the app target, and link `Julia.xcframework`.
2. **Resources:** Drag `<output-dir>/julia-runtime-resources` into your project
   as a **folder reference** (blue folder icon) added to **Copy Bundle
   Resources**.
3. **Initialize:** Call `julia_ios_init_with_paths(fwPath, resPath, depotPath)`
   once on a dedicated thread with at least an 8 MiB stack (see
   [`julia_ios_init.h`](julia_ios_init.h) and [`SmokeApp/`](SmokeApp/README.md)).

## Testing & Verification

| Check | Command | What it covers |
|---|---|---|
| Structural checks (Linux/macOS, seconds) | `contrib/ios/ci-checks.sh` (`--offline` to skip GitHub patch fetches) | Fork-local patches apply cleanly, `JLOptions` layout, iOS-only C/C++ compilation, workflow YAML/bash syntax, `sysimage-ios.mk` expansion (on macOS). |
| Host stdlib patch tests | `./usr/bin/julia --startup-file=no contrib/ios/test-gzip-inflate.jl`<br>`./usr/bin/julia --startup-file=no contrib/ios/test-accelerate.jl` | Spawn-free gzip + zstd decompression vs subprocess `7z`/`zstd`; Accelerate ILP64 forwarding & numerics vs OpenBLAS. |
| Simulator self-test | Build `contrib/ios/simulator-selftest.c` + `julia_ios_init.c` against `build-ios-sim/install/Frameworks` and run via `xcrun simctl spawn` | Interpreted Apple ARM64 `ccall` & static `@cfunction` trampolines (including Clang-verified ABI tests for `Float16`, `Int128`, `VecElement`/HVA, mixed stack packing, >512B `sret`, foreign pthread callbacks), `Downloads.download("file://...")`, `dlload.c` framework fallback, `Sys.CPU_NAME`, `SuiteSparse_jll` (no GPL), `Zlib_jll`/`Zstd_jll`, `GMP_jll`/`MPFR_jll`, `LibGit2_jll` HTTPS/SSH, Accelerate ILP64, init defaults, and `--pkg-decompress` (in-process gzip/zstd/Tar without JIT). |
| Simulator Julia test suite | Build `contrib/ios/simulator-runtests.c` with `IOS_STAGE_TESTS=1` and run `runtests jit ...` or `ios interp ...`; `contrib/ios/ci-testsuite.py` runs a whole selection one process per test set | Upstream Julia test sets under both JIT (Tier 1) and single-process interpreter mode (Tier 2: `--compile=min` with codegen, type-inferred code without), and in CI the full default selection against the `IOS_CODEGEN=0` build. |
| Physical-device verification | Open [`contrib/ios/SmokeApp/`](SmokeApp/README.md) in Xcode and run on an iPhone/iPad | Real W^X enforcement, read-only app bundle, Jetsam `heap_size_hint`, A-series CPU detection, and on-device Accelerate timings. |
| GitHub Actions CI | Run `.github/workflows/ios.yml` via Actions (**Run workflow** with `run_ios_sim` / `run_ios_build`) or include `[run-ios]` in a commit message / PR title. A run started by hand can also take `tests` (only those test sets, one shard), `reuse_build_from` (an earlier run's ID: run its suite, or its `shards`, with no build) and `retry_wait_minutes`, and no push cancels it | Full pipeline: `checks`, `macos-checks`, `host-build`, `ios-sim`, `ios-sim-nocodegen` (`IOS_CODEGEN=0`), `ios-sim-nocodegen-suite` (Julia's test suite, sharded) with `ios-sim-nocodegen-report`, and `ios-build`. |

## Debugging a Failed Build

Under parallel `-j` builds, top-level Make runs quietly (`-s`) and interleaves
output. To isolate a dependency failure without restarting from scratch, re-run
the failing stage serially with `VERBOSE=1`:

```bash
make -C build-ios-device \
     IOS=1 IOS_PLATFORM=iphoneos IOS_VERSION_MIN=16.4 \
     VERBOSE=1 -j1 julia-deps 2>&1 | tee /tmp/ios-deps.log
grep -n -iE 'error|\*\*\*' /tmp/ios-deps.log | tail -40
```

- **CMake configure failures** (LLVM, libunwind, libgit2, libssh2, SuiteSparse):
  inspect `CMakeFiles/CMakeError.log` under `build-ios-<slice>/deps/<dep>/`.
- **Autoconf configure failures** (GMP, MPFR, curl): inspect
  `config.log` in the same directory.
- **Download timeouts** (`Error 28` on a tarball in `deps/srccache/`): re-run
  or place the tarball in `deps/srccache/` and verify with
  `make -C deps checksum-<name>`.
