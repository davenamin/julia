# The iOS port: what it changes, relative to `release-1.13`

This tree is upstream `JuliaLang/julia` `release-1.13` plus a port that
cross-compiles Julia for iOS (arm64, device and simulator) as a set of
frameworks an app can embed.  This file is the inventory of that delta, by
area, with the reason for each part, so the port can be understood — and
moved onto a later release — without reading the whole diff.

Related documents:

- `README.md` — how to build, every script and option, recipes, and Xcode integration.
- `build-xcframework.sh` — end-to-end build script; its header mirrors the build options.
- `julia_ios_init.h` — how an app starts the runtime.
- `APPSTORE.md` — what the build does for App Store submission, and what
  each app still has to answer or verify itself.

## How the port works

Three constraints shape everything else.

**Nothing built for iOS runs on the build machine.**  The build is a
cross-compile: `make IOS=1` in an out-of-tree directory builds the runtime and
its dependencies with the iOS SDK, and an ordinary host build in the source
tree supplies the tools that have to run — `flisp`, LLVM's tblgen, and the
`julia` that produces the sysimage.  The host julia loads Base and the stdlibs
as usual and then emits the image's native code for iOS instead of for
itself, using a `--target=<triple>` option the port adds (`sysimage-ios.mk`).

**An app bundle may contain no loose dynamic libraries.**  Each library
ships as its own single-binary framework, the sysimage included
(`contrib/ios/Makefile`), and the runtime maps the unix-style library names
Julia code opens (`libgmp`, `@rpath/libz.1.dylib`) onto that layout
(`src/dlload.c`).

**A device cannot map executable memory or spawn a process.**  So there is
no JIT and no subprocess.  Code baked into the sysimage runs natively;
everything else is type-inferred and its optimized form run in the
interpreter, which the port
teaches to perform foreign calls (`ccall`) and C callbacks (`@cfunction`)
through a self-contained Apple ARM64 ABI dispatcher and static trampoline pool
(`src/interpreter-ccall.c`).
The one place the stdlibs depend on a subprocess for ordinary use — Pkg
decompressing archives — gets an in-process implementation.  The simulator
has neither restriction, which matters for what its test results mean; see
[Testing](#testing).

Almost every change is conditional on `IOS=1` in the build or on the
`Base.IOS` constant it bakes.  The exceptions are listed under
[Changes that are not iOS-gated](#changes-that-are-not-ios-gated).

## New files

| Path | Purpose |
|---|---|
| `sysimage-ios.mk` | The cross-targeted sysimage build: the host julia emits an iOS arm64 object via `--target`, which is then linked with the iOS SDK. |
| `src/interpreter-ccall.c` | Apple ARM64 `ccall` dispatcher, named `llvmcall` intrinsic table, and 512-slot static `@cfunction` trampoline pool for interpreted code (no libffi, no writable-executable memory). |
| `deps/patches/llvm-libunwind-ios-public-dyld-api.patch` | Replaces a private dyld call in libunwind with public API. |
| `deps/patches/libgit2-ios-openssl-sectrust.patch` | Verifies libgit2 OpenSSL TLS peer certificates with Apple `SecTrustEvaluateWithError` on iOS (replacing deprecated SecureTransport). |
| `deps/patches/libuv-ios-kqueue-dir-entries.patch` | Names the entry that changed in a directory watched on iOS, where libuv has no FSEvents and kqueue names only the directory. |
| `deps/tools/objconv-fix-alignment.sh` | Wrapper for the OpenBLAS ILP64 symbol-suffixing step; restores the archive member alignment Apple's linker requires. |
| `stdlib/patches/Downloads-ios-precompile-guard.patch` | Guards `Downloads.jl`'s top-level precompile workload with `Base.generating_output()` so `using Pkg` / `using Downloads` avoids unnecessary load-time work when loaded from source. |
| `stdlib/patches/Pkg-spawn-free-gzip.patch` | In-process gzip and zstd decompression for Pkg; its precompile workloads run only where it can spawn. |
| `stdlib/patches/LinearAlgebra-ios-accelerate.patch` | Forwards Apple's Accelerate over OpenBLAS on iOS. |
| `stdlib/patches/LinearAlgebra-lapack-min-workspace.patch` | Clamps every LAPACK workspace size queried by the wrappers to at least 1. |
| `stdlib/patches/Distributed-concurrent-fetch.patch` | Keeps one of several concurrent `fetch`es of a `Future` from waiting forever on the value's owner. |
| `contrib/ios/README.md` | Build guide documenting all scripts, options, recipes, Xcode integration, and testing. |
| `contrib/ios/Makefile` | Bundles each built library as its own framework, verifies load commands/platforms/exclusions, generates dSYMs, strips DWARF, and signs them. |
| `contrib/ios/build-xcframework.sh` | Builds both slices, combines them into xcframeworks, stages `julia-runtime-resources/` (rejecting stray dylibs), and emits a local SwiftPM `Package.swift`. |
| `contrib/ios/ci-build-slice.sh` | CI wrapper around `build-xcframework.sh` with collapsible failure summaries. |
| `contrib/ios/julia_ios_init.{c,h}` | Embedding helper compiled into the app: sets depot/load paths, selects interpreter fallback (`--compile=min`) on a device that has codegen and leaves inference on where there is none, seeds Jetsam heap hint, locates the sysimage, initializes the runtime. |
| `contrib/ios/sysimage_env_init.jl` | Preamble for sysimage builds that bake extra code or packages. |
| `contrib/ios/check-host-paths.sh` | Audits shipped artifacts for build-machine paths. |
| `contrib/ios/ci-checks.sh` | Structural checks that need no build; see [Testing](#testing). |
| `contrib/ios/simulator-selftest.c` | Command-line embedder run in the simulator; exercises interpreted foreign calls, BLAS/LAPACK, SuiteSparse_jll (no GPL), Zlib/Zstd, LibGit2_jll HTTPS/SSH, and Pkg in-process decompression. |
| `contrib/ios/simulator-runtests.c`, `ios_runtests.jl` | Run Julia's own test suite in the simulator. |
| `contrib/ios/ci-testsuite.py` | Lists, shards, runs (one simulator process per test set) and reports Julia's test suite for CI. |
| `contrib/ios/testsuite-known-failures.tsv` | The places the test suite is known to fail in the simulator, and why. |
| `contrib/ios/SmokeApp/` | Minimal SwiftUI + XCTest physical-device smoke test app verifying W^X, read-only bundle, Jetsam heap hint, CPU detection, Accelerate, and stdlibs on real hardware. |
| `contrib/ios/test-gzip-inflate.jl`, `test-accelerate.jl` | Host-side tests of the two stdlib patches. |
| `.github/workflows/ios.yml` | CI. |

## Build system

- `Make.inc` — the `IOS=1` configuration: SDK, architecture and
  deployment-target selection through `xcrun`; `FC := false` and
  `USE_BINARYBUILDER := 0`, since there is no Fortran compiler and there are
  no prebuilt binaries for iOS; host compiler variables (`HOSTCC`,
  `HOST_CFLAGS`, and a `BUILDING_HOST_TOOLS` mode) for the pieces that must
  run on the build machine; `PKG_CONFIG_PATH` pointed at the iOS build
  prefix; a framework-relative `LOADER_BUILD_DEP_LIBS`.  It also sets four
  defaults that are shipping decisions rather than mechanics:
  - `IOS_VERSION_MIN ?= 16.4`, the first release with Accelerate's ILP64
    interface.
  - `USE_GPL_LIBS ?= 0`, which builds only the BSD-3 and LGPL parts of
    SuiteSparse and excludes all five GPL libraries.
  - `IOS_CODEGEN ?= 0`, which builds a minimal support-only LLVM and omits
    `libLLVM` and `libjulia-codegen` (`cli/loader_lib.c` falls back to
    `src/codegen-stubs.c`).  Set `IOS_CODEGEN=1` for simulator builds that
    want the JIT.
  - `IOS_CPU_TARGET ?= apple-a11`, used for both `-mcpu` and
    `JULIA_CPU_TARGET`.  A cross-build has no host CPU to infer a target
    from, and naming a core lets the compiler emit instructions that older
    devices trap on.  **The app must restrict itself to matching devices**;
    `APPSTORE.md` explains the choice and how to declare it.
- `Makefile` — under `IOS=1`, `julia-release` builds the libraries and then
  the sysimage through `sysimage-ios.mk` (`IOS_SYSIMAGE=0` skips it), and
  builds host-native libuv and utf8proc for the host `flisp`.  Adds
  `ios-framework` / `ios-xcframework` convenience targets.
- `base/Makefile` — writes `const IOS = true|false` into `build_h.jl`.
- `cli/Makefile` — builds the loader library only; iOS has no `julia`
  executable.
- `src/Makefile` — compiles `interpreter-ccall.c`; skips `libjulia-codegen`
  when `IOS_CODEGEN=0`; names the LLVM link libraries directly, because the
  `llvm-config` built for iOS cannot be run to ask; omits the linker flags
  that reference private dyld symbols.
- `sysimage-ios.mk` — described in the next section.

### The sysimage build

`sysimage-ios.mk` is the iOS counterpart of `sysimage.mk`.  Its stages run
the host julia with the iOS build tree's `build_h.jl`, so the image is built
with `Base.IOS == true`:

1. `basecompiler.ji` and 2. `sysbase.ji` — the compiler, then Base and the
   sysimage stdlibs, as serialized IR.  These stay `.ji` files where
   `sysimage.mk` links native libraries, because a native link in this tree
   is an iOS one and the host julia has to load what it just produced.
3. `sys-o.a` — `--output-o --target=arm64-apple-ios<min>[-simulator]`.
4. `sys.dylib` — linked with the iOS SDK; `contrib/ios/Makefile` ships it as
   `JuliaSysimage.framework`.

The first two include the Compiler through the host's `usr/share`, not the
iOS build tree's.  Base records the Compiler's sources relative to
`Sys.BINDIR/../share`, which is the host's while baking, so the build
tree's path came out as `../../<builddir>/usr/share/julia/Compiler/...`,
naming no file in an install.  With the right paths, the `Compiler`
package can stand in for the sysimage's copy as it does in an install.
Both share directories link to the same `Compiler/`.

Options:

- `IOS_SYSIMAGE_EXTRA_JL`, `IOS_SYSIMAGE_EXTRA_PROJECT` — bake an app's own
  code and (pure-Julia) packages into the image, which is the only way to
  have them run natively on a device.  Such builds load
  `sysimage_env_init.jl` first: an `--output-o` process skips `Base.__init__`
  and defers every module's `__init__`, so the preamble sets up the loading
  environment and runs the initializers the baked code needs at load time.
- `IOS_SYSIMAGE_COMPILE_ALL=1` — also bake a generic, unspecialized compiled
  entry for every method.  A method called with types no baked
  specialization covers then runs native code instead of the interpreter, at
  a substantial cost in image size.  Off by default.

### Dependencies

All dependencies build from source.  The changes are cross-compilation
fixes:

- Host tools are built with the host compiler: objconv, libwhich, GMP's
  `CC_FOR_BUILD`, OpenBLAS's `getarch`, LLVM's native tools, and host-native
  `libuv` (`deps/libuv.mk`) and `utf8proc` (`deps/utf8proc.mk`) staged under
  `$(build_prefix)/host` for the host `flisp`.
- CMake dependencies get `CMAKE_SYSTEM_NAME=iOS` and the matching
  `CMAKE_OSX_*` settings (`deps/tools/common.mk`).  LLVM uses its own iOS
  toolchain file and the host build's tblgen, disables `sancov` (whose
  source does not compile against current iPhoneOS SDKs), builds only
  `AArch64` when `IOS_CODEGEN=1`, and builds/installs only the static
  support libraries (`LLVMDemangle`, `LLVMSupport`, `LLVMTargetParser`) and
  headers when `IOS_CODEGEN=0` (default).
- LLVM's `HandleLLVMOptions.cmake` passes `-Wl,-z,defs` unless the system
  name is `Darwin`; an iOS build reports `iOS`, and Apple's linker has no
  `-z`.  `llvm-ios-no-z-defs` in `deps/tools/common.mk` adds `iOS` to that
  list in both llvm-project checkouts the build uses — LLVM's own and the one
  libunwind configures through — as an in-place edit, because the line
  differs between their versions.
- libunwind: `llvm-libunwind-ios-public-dyld-api.patch` reimplements
  `_dyld_find_unwind_sections` on `dladdr` and `getsectiondata` for iOS
  targets, because App Store validation rejects references to private
  symbols (ITMS-90338).
- SuiteSparse (`deps/libsuitesparse.mk`): under `USE_GPL_LIBS=0`, builds
  only the BSD-3 and LGPL components (`suitesparse_config`, `amd`, `btf`,
  `camd`, `ccolamd`, `colamd`, `klu`, `ldl`) with `-DKLU_USE_CHOLMOD=OFF`
  and removes any GPL libraries from `$(build_shlibdir)`.
- OpenBLAS builds only its `shared` target (the tests cannot link when
  cross-compiling) and, with no Fortran compiler, uses its C LAPACK sources.
- PCRE2 is built without its JIT.
- zstd (`deps/zstd.mk`) is built as a shared library (`libzstd`) for iOS
  using the cross toolchain.
- curl is told `pipe2` is unavailable: the SDK's library stub has the symbol,
  but the header only declares it for newer deployment targets.
- libgit2 uses the bundled OpenSSL (`-DUSE_HTTPS=OpenSSL`) instead of Apple's
  deprecated `SecureTransport`, paired with
  `deps/patches/libgit2-ios-openssl-sectrust.patch` (linking `Security` and
  `CoreFoundation`) so peer certificate and hostname verification delegates to
  Apple's `SecTrustEvaluateWithError` against the device/MDM trust store.  It
  is also told `getentropy` is unavailable, since the SDK has the symbol but
  not `<sys/random.h>`.
- `CompilerSupportLibraries` is skipped: iOS has no GCC runtime libraries,
  and the rule would copy the host's.
- libuv watches a directory on iOS with kqueue, as iOS has no FSEvents, and a
  kqueue event says only that the directory changed: libuv named every event
  for the directory itself, so `watch_folder` and `FolderMonitor` never said
  which file had appeared or gone.
  `deps/patches/libuv-ios-kqueue-dir-entries.patch` keeps a list of a watched
  directory's entries, reads it again on each change, and reports each entry
  that appeared, went or was replaced, as FSEvents and inotify do.  Only an
  iOS build compiles it (`TARGET_OS_IPHONE`).

`deps/tools/stdlib-external.mk` gains a `source-patched` step that applies
`stdlib/patches/<Name>-*.patch` to an external stdlib after extraction.  The
directory is separate from `deps/patches/` because the two namespaces overlap
(`SuiteSparse` is both a dependency and a stdlib).

## Runtime (`src/`)

- `support/platform.h` — defines `_OS_IOS_`, a subset of `_OS_DARWIN_`, from
  `TARGET_OS_IPHONE`.  It is defined for the simulator too.
- `jloptions.{c,h}`, `aotcompile.cpp`, `base/options.jl` — the
  `--target=<triple>` option.  With it, `--output-o` emits its object for
  that triple instead of the host's.  The sysimage build rests on this.
- `dlload.c` — when `dlopen` of a relative library name fails, retry at
  `@loader_path/../<base>.framework/<base>`, where `<base>` is the name with
  `.dylib` and trailing version components removed — the rule
  `contrib/ios/Makefile` names frameworks by.  Absolute paths are not
  remapped.  `libjulia`, the loader, is the one framework named for the app
  (`IOS_FRAMEWORK_NAME`) rather than for its library, so it is opened where
  it was loaded from.
- `interpreter-ccall.c`, `interpreter.c`, `toplevel.c`, `julia_internal.h` —
  perform `:foreigncall` (`ccall`, `cdecl`, and named `llvmcall` intrinsics)
  and `:cfunction` (`@cfunction`) in the interpreter using a self-contained
  Apple ARM64 (DarwinPCS) dispatcher, a C intrinsic dispatch table, and a
  512-slot static trampoline pool in `__TEXT,__text`, requiring neither libffi
  nor executable-memory allocation.  Julia otherwise forces compilation of any
  code containing `ccall` or `@cfunction`; on iOS only raw-IR
  `Core.Intrinsics.llvmcall` still forces codegen.  Types are passed the way
  codegen passes them: integers up to `Int128`/`UInt128` (including Apple
  odd-register placement), `Float16`/`Float32`/`Float64`, 64- and 128-bit
  `VecElement` NEON vectors, HFAs/HVAs, empty structs, concrete non-opaque
  structs (immutable or mutable) at any size (registers, stack, pass-by-ref,
  `x8` `sret`), `Ref{T}`, boxed values, `ccall` and `cdecl`, named
  `ccall("llvm.*", llvmcall, ...)` scalar/vector intrinsics and
  `ccall("extern <sym>", llvmcall, ...)`, static-parameter substitution,
  variadic callees with Apple stack slots and C default promotions, trailing
  `:foreigncall` GC roots, `gc_safe` calls, permanent deduplicated
  `@cfunction(f, ...)` pointers, GC-finalized `@cfunction($closure, ...)`
  handles, and automatic foreign-thread adoption (`jl_adopt_thread`).
  Non-pointerfree struct returns, atomic fields, unsupported `llvm.*`
  intrinsics, and non-C calling conventions raise a descriptive error; a null function pointer raises `UndefRefError`, as
  compiled code does.  Other platforms keep the original behaviour, including
  raising before any argument is evaluated.
- `jitlayers.cpp` — on device builds with `IOS_CODEGEN=1`, raise a Julia
  error naming the method (`JL_NORETURN`) when code generation is attempted,
  instead of faulting on memory that cannot be made executable.  (With the
  default `IOS_CODEGEN=0`, `libjulia-codegen` is omitted altogether and
  `src/codegen-stubs.c` handles the fallback.)
- `processor_arm.cpp` — on iOS, detect CPU features from the
  `hw.optional.arm.FEAT_*` sysctls.  The macOS path assumes at least an M1,
  which is wrong on a phone.  The detected set gates sysimage loading as well
  as multiversioned dispatch, so it includes the architecture-level features
  LLVM models and derives them from the extensions each level mandates
  (including `apple-a15`).
- `signals-mach.c` — on iOS, the private keymgr and dyld hooks are replaced
  by no-op stand-ins, so the binary references no private symbols.  (Caveat:
  because `_dyld_atfork_*` locks are unavailable, avoid using Julia's
  sampling profiler concurrently with `dlopen` on iOS.)
- `sys.c` — does not include `<sys/ptrace.h>`, which the iOS SDK lacks.
- `jlapi.c` — `jl_init_with_image_file` and `jl_init_with_image_handle` hand
  libuv a private copy of the process arguments (`_NSGetArgv`).  An app
  never runs `jl_repl_entrypoint`, which is where libuv is otherwise given
  them, and without them `Sys.get_process_title` fails with `ENOBUFS`.  libuv
  writes a new title over the strings it holds, so they are not the app's
  own `argv`.
- `gf.c` — under `--compile=min`, a method's baked unspecialized code is used
  in preference to interpreting it; scan `unspecmi->cache` for an entry with
  `owner == jl_nothing` valid in the current world and propagate its
  `[min_world, max_world]` range.  An image built with `--compile=all`
  carries entries inferred during bootstrap that have since expired, and
  running one ends in a trap.  This is what makes `IOS_SYSIMAGE_COMPILE_ALL=1`
  usable.
- `julia.h` — includes `julia_version.h` with quotes, so the header resolves
  beside `julia.h` inside a framework's `Headers/`.

## Base

- `base/initdefs.jl` — on iOS the bundled depot is the resources directory,
  the parent of `Sys.BINDIR`, which is where `julia_ios_init` puts the depot
  and where its artifacts and caches are.  Stock Julia's is `share/julia`,
  which on iOS holds only sources, after a site depot, `local/share/julia`,
  which an app's signed bundle doesn't have.  The bundled depot is what an empty entry
  in `JULIA_DEPOT_PATH` stands for (`"$tmp:"` is `tmp` and then the bundled
  depot) and where `Base.require_stdlib`, which REPL uses to load Pkg's REPL
  mode, looks for stdlib caches.
- `base/process.jl` — on iOS a child given an environment of its own
  (`setenv`, `addenv(…; inherit=false)`, `Cmd(…; env)`) keeps this process's
  `DYLD_*` and `SIMULATOR_*` variables that the environment does not set.  A
  process in the simulator does not start without the simulator's
  `DYLD_ROOT_PATH`, and is killed as it starts without `SIMULATOR_ROOT` and
  `SIMULATOR_SHARED_RESOURCES_DIRECTORY`, so without this a test that runs
  `bin/julia` with a replaced environment could not start it.  An app on a
  device cannot spawn and has neither kind of variable, so nothing changes
  there.

## Standard library

- `CompilerSupportLibraries_jll`, `OpenBLAS_jll` — do not load the GCC
  runtime libraries or libgfortran on iOS, which has neither.
- `Profile` prints the directory Julia's frameworks are in as `@julialib` on
  iOS, as it prints `lib` elsewhere: each of Julia's libraries ships there as
  a framework of its own, and none is under `lib`.
- `InteractiveUtils` — `clipboard` copies to and pastes from UIKit's general
  pasteboard on iOS, through the Objective-C runtime.  It ran `pbcopy` and
  `pbpaste`, as on macOS, which iOS does not have.  The pasteboard serves
  apps and their extensions: in a process whose main bundle has no
  identifier, such as the simulator test harness, UIPasteboard blocks rather
  than answering, so `clipboard` raises an error there without loading UIKit,
  and `has_system_clipboard` is `false`.
- `stdlib/patches/Downloads-ios-precompile-guard.patch` — guards `Downloads.jl`'s
  top-level precompile workload with `if Base.generating_output()` so loading
  `Downloads` (and therefore `Pkg`) from source in interpreter-only /
  `IOS_CODEGEN=0` builds does not invoke `Curl.Easy()` / `@cfunction`.
- `stdlib/patches/Pkg-spawn-free-gzip.patch` — Pkg decompresses every archive
  by piping it through a bundled executable.  The patch routes all archive
  reads (`unpack`, `download_verify_unpack`, `verify_archive_tree_hash`,
  `Registry.uncompress_registry`) through one function, `open_tarball`, which
  decompresses gzip (zlib via `Zlib_jll`) and zstd (libzstd via `Zstd_jll`)
  in-process when no process can be spawned.  Creating archives, and reading
  other formats (`xz`, `bzip2`, `lz4`), still need a subprocess and fail with
  an error that says so.  Pkg's precompile workload and its REPL extension's
  pack a registry with `7z`, so they run only where Pkg can spawn; elsewhere
  caching Pkg failed with "could not spawn `7z`".
- `stdlib/patches/LinearAlgebra-ios-accelerate.patch` — adds
  `BLAS.forward_accelerate!` and `BLAS.report`, and forwards Accelerate over
  OpenBLAS when LinearAlgebra loads on iOS.  OpenBLAS remains the complete
  fallback; `APPSTORE.md` covers the details.
- `stdlib/patches/Distributed-concurrent-fetch.patch` — `fetch` of a `Future`
  whose value another process holds caches the value and has the owner delete
  its reference.  Concurrent fetches of one `Future` each found the cache
  empty and asked the owner, and the first answer, and the delete, could come
  back while a later request was still being sent; the owner answered that
  request with a new, empty reference, which nothing fills, and that fetch
  waited forever.  Distributed's own test of it (issue #23109, "should not
  hang") hangs on stock 1.13.5 under `--compile=min --pkgimages=no`, on its
  third run in a loop, and the `Distributed` test set ran past the
  simulator's 150-minute limit with no output.  The fetches asking the owner
  are now counted, each from before it looks at the cache, and the last of
  them to finish sends the delete.

These are patches because Downloads, Pkg, LinearAlgebra, and Distributed are
external stdlibs pinned to an upstream commit.

## Changes that are not iOS-gated

These take effect on every platform, and are the part of the port an upstream
merge has to look at even if it never builds for iOS:

- `--target`, an added command-line option and `JLOptions` field.
- The `gf.c` world check.
- `codegen-stubs.c`'s `jl_emit_codeinst_to_jit` fallback returns when given
  no source, which is how `new_opaque_closure` asks for an OpaqueClosure
  wrapper.  It dereferenced the missing source, so any build without
  `libjulia-codegen` segfaulted making a compiled opaque closure; the closure
  is now interpreted instead.
- `codegen-stubs.c`'s `jl_register_fptrs` and `jl_getFunctionInfo` fallbacks
  keep each image's function table and name a native frame from it: the
  method whose body starts closest below the address, with its file and the
  line it is defined on, and its CodeInstance.  jlcall wrappers and code no
  method owns stay C frames, and addresses outside an image are named by
  `dladdr`.  Without codegen there is no debug-info reader, and these
  fallbacks did nothing, so every frame of compiled image code (`error`,
  say) was dropped from backtraces and Profile output, and crash reports
  printed no native frames at all.
- `codegen-stubs.c`'s `jl_init_codegen` fallback checks the command line's
  CPU targets as the code generator does when it sets up its target machine
  (`jl_check_cpu_target`, `processor.cpp`): more than one target, or
  `clone_all`, `opt_size` or `min_size`, only in a process writing output.
  Without it nothing checked them, and a julia given two targets started.
  The code generator also asks LLVM about a CPU name the runtime's own
  table does not have; without LLVM nothing can say, and the runtime's table
  lacks names LLVM takes (`x86-64-v3`), so such a name is taken, as before,
  for the features it lists.
- The interpreter (`interpreter.c`) counts `--code-coverage` and
  `--track-allocation` as codegen's instrumentation does (`emit_function`),
  into the same counters (`coverage.cpp`).  A method's body, an opaque
  closure's, and a top-level thunk codegen would have compiled (one with
  loops) count their definition line when they start, each frame of a
  statement whose line information differs from the one emitted before it
  (in the order codegen emits statements), and, after such a statement, the
  bytes allocated since the last count.  Plain top-level code is not
  counted, as stock Julia, which interprets it, does not count it.  The
  interpreter counted nothing, so without codegen neither option wrote a
  file, and under `--compile=min` only compiled code was counted.
  `cmdlineargs` reads the `.mem` file outside `@test`, which ended the
  top-level `let` holding the 440 lines of tests after it.  An interpreted
  frame boxes a value where it makes it, not where it returns it, so its
  allocations fall on other lines than compiled code's.
- An interpreted frame lets go of a local once nothing after can read it, as
  compiled code does (`interp_live_build`, `interpreter.c`).  Liveness
  analysis of the frame's code (its statements, phi and PhiC nodes, and the
  catch blocks their `try` regions reach) finds, for each statement, the
  locals nothing after it reads, and, for each block, those its predecessors
  held that nothing in it reads; the frame clears them there.  A `try`
  region keeps what its catch block reads until its `leave`, and
  `GC.@preserve` keeps what it names until its region ends.  The plan for a
  method's or a code instance's code is made the first time it runs and
  freed when the code is (a weak reference, kept by a root scanner, tells);
  a thread finds it, without a lock, in its own cache of recent plans,
  which holds until the next GC.
  The interpreter kept every value a frame set until it returned, so the GC
  could not free one, or run its finalizer, while the frame ran
  (JuliaLang/julia#52533 and JuliaLang/julia#54275, which `core` and `gc`
  check).
- An interpreted call takes less C stack (`interpreter.c`): `eval_body` no
  longer holds a `try`'s handler (`eval_enter` does, for the frames that run
  one), and a statement's call goes to `do_call` or `do_invoke` without
  passing through `eval_value`.  On x86-64 an interpreted call took about
  1250 bytes of stack and takes about 690, so recursion nearly twice as deep
  fits in a stack.  The 10000-deep recursions of `errorshow`'s long-trace
  tests overflowed the simulator's 8 MiB main thread.
- `eval_phi` (`interpreter.c`), which runs after every statement, looks for
  phi nodes inline and calls the function that evaluates them
  (`eval_phi_block`) only where some follow.  That function's entry, with
  its GC frame, cost more than the rest of most statements: on a loop of
  arithmetic under `--compile=min` the interpreter is 13% faster.
- On SIGQUIT (`jl_fprint_critical_error`, `signal-handling.c`) the
  backtrace of the task the signal stopped names its interpreted frames, as
  those of the other tasks do.  It gave up the task's GC frame chain, where
  an interpreted frame is found, before printing them, so it showed only the
  interpreter's own C frames.  On iOS, where a test that runs out of time is
  stopped with SIGQUIT, that is nearly every frame.
- `base/timing.jl` precompiles `gc_bytes(::RefValue{Int64})`, the reading
  `@allocated` takes on each side of what it measures.  It inlined, so no
  image compiled it; a JIT compiles it on first use, as it does any method
  with a `ccall` even under `--compile=min`.  Without one it was
  interpreted, or inlined into the inferred code of `allocated` that the
  interpreter runs, and the pointer its `ccall` is passed was boxed between
  the two readings, so every `@allocated` came out 16 or 32 bytes high
  (`intfuncs`' check that `exponent(::BigInt)` does not allocate failed on
  that alone).  Without codegen the inliner calls it instead (see below).
  Compiled code still inlines it: marked `@noinline`, its `Ref`s escaped
  to the call and were allocated, and compiled `@allocated` counted 32
  bytes for code that allocates nothing (`Compiler/codegen`).
- The interpreter runs an opaque closure built from optimized IR
  (`OpaqueClosure(::IRCode)`, or from a typed `CodeInfo`) where nothing is
  compiled.  Such a closure's method has no source, only the optimized code
  in its one specialization, and `jl_compile_method_internal` went looking
  for a generator it does not have and segfaulted: stock Julia does the same
  under `--compile=min`.  Now that code instance is marked to run in the
  interpreter, which `jl_interpret_opaque_closure` already could.  The
  interpreter's frame for it carries that method instance and code
  instance, as a compiled closure's frame does, so a backtrace names the
  closure's method rather than top-level code (`opaque_closure` checks it).
- The interpreter (`interpreter.c`) calls a builtin's or intrinsic's C
  function directly, as compiled code does, and passes other calls to
  `jl_apply_generic_at` (`gf.c`) with the call expression as the call site.
  `jl_apply_generic`'s call-site cache is keyed by the native return
  address, the same one for every interpreted call, and never holds a
  builtin's method, whose signature ends in `Vararg`; so nearly every
  interpreted call hashed its argument types and searched the method cache.
  Interpreted code runs a third to a half faster for it, and an `@test`,
  whose two `ScopedValue` reads are interpreted on iOS, about 40%.
- A top-level thunk that `jl_toplevel_eval_flex` sends to be compiled, as it
  does one with a loop unless run with `--compile=min`, is interpreted as
  top-level code when there is no codegen (`jl_fptr_interpret_call`).  It
  was run as a function body, where the `latestworld` that lowering puts
  after an `@eval`, and other top-level-only statements, are misplaced; so a
  julia without codegen and without `--compile=min` could not run Dates'
  `for ... @eval @doc ...` loop and could not precompile Dates ("unsupported
  or misplaced expression latestworld").  Codegen compiles such a thunk
  with both as statements.
- `exec_options` (`base/client.jl`) looks up `Distributed.process_opts`, and
  the other functions it calls in a module it has just loaded, with
  `@invokelatest`, in the world that defined them.  It looked them up in its
  own older world, which only works when the module comes from a package
  image: loaded from source, as on iOS, every `-p`/`--worker` start warned
  of an access before the binding's definition world, and failed outright
  under `--depwarn=error`, so no Distributed worker could start.  Stock Julia
  fails the same way with `--compiled-modules=no --depwarn=error -p 1`.
- A julia without codegen (`IOS_CODEGEN=0`, or stock run with
  `JULIA_LOAD_CODEGEN_LIB=0`) takes `--pkgimages=yes`, the default, as
  `--pkgimages=existing` (`src/init.c`): it loads package images but makes
  `.ji` caches, having no codegen to write the native code of an image.
  `Base.compilecache` asked for an image, and the process compiling it died
  writing the object file (`jl_create_native_fallback: not available`), so
  no package could be precompiled; tests that make a cache all failed.
  Writing the `.ji` then asks `jl_get_function_id` about each code instance
  it saves, and `codegen-stubs.c`'s fallback threw where codegen, given no
  native code, answers that none was generated; it now does the same, so a
  package with `precompile` statements (Base64, StyledStrings, the packages
  of `test/precompile.jl`) can be cached.
- `jl_get_method_inferred` (`gf.c`) gives the code instance it makes empty
  edges when its caller gives none.  Where compiling a method instance yields
  no code, which without codegen is every time, `jl_compile_method_internal`
  falls back to one for the unspecialized method instance, valid in every
  world and made with no edges.  A package cache saves it when the method is
  the package's, and validating the cache on loading (`verify_method` in
  `Compiler/src/reinfer.jl`) reads every saved code instance's edges, so the
  load threw `UndefRefError` for any package that ran its own code while it
  was precompiled: REPL's dependencies, so no REPL could be loaded from a
  fresh depot.  Given the `jl_get_function_id` fallback above, stock Julia
  does the same with `JULIA_LOAD_CODEGEN_LIB=0 --pkgimages=no`.
- An interpreted macro with no static parameters runs its unspecialized code
  instance, as a compiled one runs its unspecialized native code
  (`jl_compile_method_internal`, `gf.c`).  A macro is never inferred, and
  without codegen that fallback made and cached a code instance for every
  signature a macro was called with, since the interpreter takes the static
  parameters' values from the method instance it runs; the unspecialized one
  has none, so a macro with static parameters still gets its own.  Its frame
  in a backtrace is now the unspecialized method instance, as a compiled
  macro's is.
- `test/precompile.jl` asks whether `use_pkgimages` is `1` where it read it
  as a `Bool`, which throws `InexactError` for `existing` (`2`): the setting
  a julia without codegen runs with, as above.  Stock Julia fails the same
  way with `--pkgimages=existing`.
- `test/threads_exec.jl` takes upstream master's fix (58bed0a372) for a race
  in the test itself: an inner function assigned the outer one's `task`, so
  the outer could fetch the wrong task and fail its `::Bool` assertion.
  Interpreted, the window is wide enough to lose.
- `stdlib/LibGit2/test/bad_ca_roots.jl` takes iOS for a platform where the
  CA roots path can be set: iOS's libgit2 uses OpenSSL, which reads the
  path, and checks against the system's roots only when none is set (the
  libgit2 patch above).  The test took every Apple platform to use the
  system's TLS, which ignores the path, and so expected a CA roots file of
  `/dev/null` to be accepted (`LibGit2/online`).
- Without codegen, a code instance whose source was given to the JIT
  (`jl_add_codeinst_to_jit`, whose `codegen-stubs.c` fallback keeps it as
  the code instance's `inferred`) runs that source in the interpreter: the
  inferred, optimized code that compiling it would have run.
  `codegen-stubs.c`'s `jl_compile_codeinst` fallback gives it
  `jl_fptr_interpret_call` as its `invoke`, and `jl_fptr_interpret_call`
  takes a code instance's own source over its method's.  The fallback did
  nothing.  A julia without codegen therefore inferred each method it called
  and then interpreted the method's lowered code instead, which is why iOS
  ran under `--compile=min`: interpreted lowered code makes every call
  through dispatch and keeps every value boxed, and no code instance records
  what it was inferred from, so nothing is invalidated when a method is
  redefined.  Code the interpreter cannot run (an inlined `llvmcall`, or a
  `ccall` on a platform whose interpreter makes no foreign calls; see
  `jl_code_requires_compiler`) is still left without an `invoke`, for the
  caller to interpret the method instance's lowered code.  An external
  `AbstractInterpreter`'s code instance has no such fallback: its own source
  is the only code it was made from (an ABI override even takes other
  arguments), and `invoke` with one, or an `:invoke` of one in its
  interpreter's code, threw "Failed to invoke or compile external codeinst":
  `Compiler/abioverride`, `Compiler/AbstractInterpreter`'s `InvokeInterp`,
  and CompilerDevTools, whose interpreter runs everything this way, all
  failed on it.
- A package cache made without codegen saves that source compressed, as
  compiled Julia saves a code instance's source (`jl_compress_precompile_inferred`,
  `staticdata_utils.c`).  It saved the live `CodeInfo`, which made the cache
  larger (59 KB, now 39 KB, for a package that runs one `push!` while it is
  precompiled) and left out the roots that compressing it adds to another
  module's method, tagged with the package: the cache saves those only with
  compressed code (`precompile`).  Loading the cache decompresses the source
  when the code instance is first called.  Code that compresses to IR that
  is not relocatable, which a cache drops, is saved as before; and in the
  process making the cache, code saved compressed runs its lowered code from
  then on (in `atexit` hooks, say).
- Before it is saved, a package cache made without codegen infers the code a
  package image would compile (`jl_infer_precompile_worklist`,
  `staticdata_utils.c`, which runs `compile_and_emit_native` and drops the
  code it lists).  A package image does that inference as it compiles, and so
  infers again the code that the package invalidated while it was
  precompiled: a method it redefines after calling code that uses it, or a
  method of another package's function that it adds.  A cache without
  native code kept that code invalid, so loading it inferred the code again
  at its first call (`precompile`).  In a package that adds a `+` method that
  300 small functions of its dependency call, the first call took 112 to 136
  ms, and now takes 1 ms; the cache grew from 1.0 to 1.6 MB and took 0.15 s
  longer to make.  Stock Julia with `--pkgimages=no` also keeps the code
  invalid; this is done only without codegen.
- Without codegen, `--trace-compile` and `@trace_compile` leave out code
  that an image, a package cache included, was loaded with (`gf.c`).  The
  first call to such code "compiles" it by handing its precompiled source to
  the interpreter, with nothing inferred, and each call was reported as a
  `precompile` statement that would have added nothing.  A julia started
  interactively listed each method its REPL ran from REPL's cache (`REPL`'s
  `precompilation.jl`, which expects none); a package image's code is compiled
  and is not reported either.
- For that optimized code: the interpreter raises an error at a `ReturnNode`
  without a value, which marks code inference found unreachable and where
  compiled code traps, rather than dereference the missing value; and
  `jl_code_requires_compiler` (`toplevel.c`) recognizes an `llvmcall` whose
  call holds the intrinsic itself, as optimized code can, not only a
  reference to it.  It does only without codegen: with it, top-level code
  that holds the intrinsic is interpreted, as in stock Julia, so that its
  `llvmcall` reports that it must be compiled (`llvmcall`).  Inference rewrites a top-level thunk in place (one with a
  loop, or `@force_compile`); without codegen the thunk's lowered code is
  copied first and run instead if the optimized code needs the code
  generator.
- And without codegen the inliner (`Compiler/src/ssair/inlining.jl`) calls a
  callee that has native code, compiled into an image, rather than inline it,
  unless its body is at most 32 statements.  An inlined body runs in the
  interpreter what the image runs compiled: `floatfuncs`' loops over `x^n`
  took twice as long inferred as lowered.  Small callees, array indexing
  among them, are still inlined: called, they cost more than they save (a
  limit of four statements made tests built on indexing up to 70% slower).
  It also keeps an image's `llvmcall`s out of interpreted callers, which they
  would send back to their lowered code.  A callee with a `ccall` is called
  whatever its size: an interpreted `ccall` boxes the values it converts,
  and `@allocated`'s reading of the allocation counter (`gc_bytes`) counted
  its own pointer.  Reflection shows the same code,
  so `Compiler/inline`'s check that `UInt32(::Char)` is inlined fails.  Under
  `--code-coverage` or `--track-allocation` it inlines as codegen would, so
  that the interpreter counts the code compiled Julia would run.
- Lowering (`ast.scm`, `jlfrontend.scm`) keeps a generated function body's
  gensyms clear of its argument names.  Gensyms are reused from one top-level
  expression to the next, and an unnamed argument of a method with optional
  arguments is named with one, so a local the body declares — the state of a
  destructuring assignment, say — could take the argument's name and fail
  with "local variable name ... conflicts with an argument".  It shows when
  the defining package was lowered in the same process and the body is
  expanded outside inference: stock Julia fails the same way on
  `Dates.parse(DateTime, "02/15/1996 25:00", dateformat"mm/dd/yyyy HH:MM")`
  with `--compiled-modules=no --compile=min`, which is how Dates loads on
  iOS.
- Lowering (`jlfrontend.scm`) keeps a top-level macro call's expansion
  inside the line of the call.  Lowered on its own, as `include` lowers each
  statement, the expansion was spliced into the thunk's body, so its first
  line, from the file that defines the macro, took the place of the call's:
  a trace through a failing top-level `@test` read `top-level scope @
  file.jl:539`, the line of the `quote` in `Test.jl`, whatever line the test
  was on.  Stock 1.13 does the same.  A call inside a block or a function
  was not affected, since its expansion is lowered as a nested block,
  inlined into the line it is on; a top-level one now is too.
- `StackTraces.lookup(::InterpreterIP)` gives an interpreted method's frame
  its `MethodInstance` as `linfo`, as upstream's later rewrite of it does.
  It gave the method's `CodeInfo`, which `show_spec_linfo` prints as
  "top-level scope", so every interpreted method frame printed as top-level
  code.  This is stock Julia's behaviour under `--compile=min`, and iOS
  interprets everything not baked into the sysimage.  It also lists the
  frames of functions inlined into interpreted optimized code innermost
  first, the frame's own function last and not marked inlined, as compiled
  frames are listed; it listed them outermost first, so a trace read as if
  the frame's own function had been called by the functions inlined into
  it.  Upstream reaches that only for opaque closures built from optimized
  code and external `AbstractInterpreter`s' code instances.  And a top-level
  thunk inferred to be run (one with a loop, without codegen) gets no
  `linfo`, as a compiled thunk's frame has none, rather than its method
  instance, which printed as "Toplevel MethodInstance thunk" and was not a
  top-level frame to `StackTraces.is_top_level_frame`.
- `jl_subtype` (`subtype.c`) answers at once that a tuple type is a subtype
  of `Tuple`.  Dispatch asks this of each tuple passed to a method that takes
  `::Tuple` or a `@nospecialize`d tuple, `iterate(::Tuple, ::Int)` among them,
  where no cache keyed by concrete types holds the method.  The general
  algorithm compared each of the tuple's elements with `Any`, so a call took
  time in proportion to the tuple's length.  Compiled code seldom makes such
  calls, having inferred them, but interpreted code makes every call through
  dispatch.  An interpreted loop over a long tuple was quadratic: `core`'s
  `vcat` of 2·10⁶ splatted arguments took hours, and takes 15 seconds.
- The sampling profiler records interpreted frames (`stackwalk.c`,
  `signals-unix.c`, `signals-mach.c`, and `Profile`).  It unwound a stopped
  thread with no GC frame chain, the only place an interpreted frame is
  found, so a profile of interpreted code showed only the interpreter's own
  C frames: on iOS, every function not in the sysimage.  A sample now reads
  the chain of the task the thread runs, if the thread is on that task's
  stack, as an error backtrace reads its own.  Samples are unrooted and
  read long after, so a frame keeps its code only if that code lasts the
  session: a method's specialization, or a code instance cached for one.  It
  records top-level code, an opaque closure's code and modules as `nothing`.
  `Profile.fetch` gives each interpreted frame and statement an instruction
  pointer of its own: the address of an object made to hold it, which no
  code can have.  `getdict` and `print` look that pointer up like any
  other.  Windows samples are unchanged.
- The interpreter (`interpreter.c`) finds the PhiC node of an Upsilon node
  that runs before its `try`.  It learned where each Upsilon stores only on
  entering the `try`, so an Upsilon that gives the catch block a value from
  before the `try` dereferenced NULL.  Lowered code has no such nodes, but
  optimized code does: an opaque closure built from `IRCode`, or an external
  `AbstractInterpreter`'s code.  Interpreted, any such code with a `try`
  that reads such a value segfaulted, as it does in stock Julia under
  `--compile=min`.  Entering the `try` also no longer clears its catch
  block's PhiC nodes (codegen never did): slot2ssa puts an Upsilon just
  ahead of each `enter` for that value, and a catch block that read it, as
  `catch; error("n==$n")` does, got NULL.
- The interpreter (`interpreter.c`) runs an optional generator (`if
  @generated ... else ... end`) on concrete argument types, as compiled
  code does wherever `may_invoke_generator` allows, rather than always its
  fallback; if the generator throws, it runs the fallback, as inference
  does.  The two bodies of one method may differ in what they do, and code
  compiled into the image ran the generator, so interpreted and compiled
  calls disagreed.
- The interpreter (`interpreter.c`) ends a block of phi nodes at an
  EnterNode.  Looking ahead for phi nodes after a jump, it took any
  statement that is not an expression or a jump for a constant, and an
  EnterNode followed by phi nodes (in optimized code, a `try` whose body
  starts with a loop, as in `print(io, xs...)`) was evaluated as one: its
  handler was never pushed, and its `:leave` unwound to the caller's
  `catch` with no exception, so the call "threw" `nothing`.  Lowered code
  has no phi nodes; upstream's interpreter scans the same way.  It also
  evaluates the phi nodes that start a `try` body (a loop's, taking a value
  from the `enter`'s block) and those after a `:leave`, which ends a block:
  it ran on from either without evaluating them, so the first such phi node
  was "executed" as a statement and gave itself as its value.  The same
  goes for a catch block that is nothing but PhiC nodes and falls through
  to a loop's phi nodes, as when the `catch` starts with a loop: the rest of
  them were left undefined, and the loop's first step read NULL (a segfault
  in `===`, for one, in 1.13.6's `undef_phic_loop` test of `core.jl`).
  And since 1.13.6 (JuliaLang/julia#65323) a catch block that is also a
  loop's header gives the loop's values only PhiC nodes, which Upsilons at
  the end of the back edge's block feed: the back edge jumps to the PhiC
  nodes, and each was evaluated as a statement and gave itself as its value
  (`catch_loop_header` in `Compiler/test/ssair.jl` crashed on it).
- The interpreter (`interpreter.c`) evaluates `Expr(:boundscheck)` as codegen
  does: `true` under `--check-bounds=yes`, `false` under `--check-bounds=no`,
  and otherwise `false` where inlining under `@inbounds` gave it a `false`
  argument.  It gave `true` for every one, so interpreted code ran every
  `@boundscheck` block: on iOS `@inbounds` and `--check-bounds=no` changed
  nothing (`boundscheck_exec.jl`), and an `@inbounds` loop still checked
  each index.  Stock Julia interprets only lowered code, which has no such
  argument, but ran the `@boundscheck` blocks of top-level code under
  `--check-bounds=no`.
- The memoryref builtins (`builtins.c`) honor their `boundscheck` argument
  as the code generator does for the intrinsics
  (`memoryref_bounds_check_enabled`): a `false`, the caller's assertion that
  it checked the index, and `--check-bounds=no` skip the check of the index
  (`memoryrefnew`) or of empty memory (`memoryrefget`, `memoryrefset!`,
  `memoryref_isassigned` and the atomic ones).  They checked whatever the
  argument said, so called rather than emitted inline, by interpreted code
  or by compiled code that cannot inline them, they disagreed with compiled
  code: `@inbounds isassigned(Int[], 2)` was a `BoundsError` interpreted and
  `true` compiled (`boundscheck_exec.jl`).  As in compiled code, an index
  that `@inbounds` wrongly lets through now reads or writes past the memory
  rather than raising a `BoundsError`.
- `in(::Integer, ::LinearIndices)` (`base/indices.jl`) compares the integer
  with the first and last index.  It fell back to the generic `in`, which
  iterates the indices: compiled, LLVM folds that loop away, but interpreted
  it is a linear search.  `copyto!(dest, dstart, src, sstart, n)` asks it
  twice, so `push!(v, a, b)`, or `append!` of a tuple, took time in
  proportion to the vector's length, and filling a vector that way took
  quadratic time: `rounding.jl` spent its 150 minutes building its 82680
  samples.
- `copyto!(dest, dstart, src, sstart, n)` (`base/abstractarray.jl`) indexes
  a tuple `src`, with the errors it gave.  It iterated the tuple from its
  first element up to `sstart`, and then through iterators that hold the
  tuple: compiled, that is as fast, but interpreted, each call walked the
  tuple's head again, and each element copied the whole tuple out of its
  iterator.  `SHA.update!` copies a tuple 64 bytes at a time, so hashing
  `SHA`'s test tuple of a million bytes never finished in its 150 minutes;
  `sha256` of it now takes 23 seconds under `--compile=min`.
- A `ccall` thunk (`emit_plt_thunk`, `ccall.cpp`) built for AArch64 Darwin
  marks its call `tail`.  Elsewhere the call is `musttail`, which LLVM
  rejected there (JuliaLang/julia#44107), so the thunk kept a frame of its
  own the first time it was called, before it fills in its slot.
  `backtrace()` skips its own frame by count, and so on Apple silicon (macOS
  as much as iOS) the first `backtrace()` in a process skipped the thunk
  instead and listed itself.  `tail` is a hint LLVM may ignore; on AArch64 it
  makes the thunk end in a branch.
- `BinaryPlatforms.detect_libgfortran_version` returns `nothing` when no
  libgfortran is loaded, as documented, instead of passing `nothing` on to
  `parse_dl_name_version`.  That path is reached only when the build triplet
  has no libgfortran tag, as a build without a Fortran compiler's does, and
  there it made `HostPlatform()` throw.
- `Artifacts` looks for `LazyArtifacts.ensure_artifact_installed` in the
  latest world.  The lookup runs in the world `Artifacts` was initialized
  in, which predates a `LazyArtifacts` loaded from source rather than from a
  package image, so every lazy artifact failed with "package developers
  must call `using LazyArtifacts`".  Stock Julia fails the same way with
  `--compiled-modules=no`; iOS has no package images for it.
- The `julia.h` include form.
- The `deps/libsuitesparse.mk` `USE_GPL_LIBS=0` project subset and
  `$(build_shlibdir)` cleanup fix.
- The external-stdlib patch step, and so the patches themselves: the Downloads
  `Base.generating_output()` guard preserves precompilation everywhere while
  allowing source loads without codegen; the Pkg in-process path exists
  everywhere and is selected by `Base.IOS` or `JULIA_PKG_NO_SUBPROCESS=1`;
  `BLAS.forward_accelerate!` and `BLAS.report` are defined everywhere and
  called automatically only under `Base.IOS`; the LAPACK wrappers' workspace
  sizes are clamped to at least 1 everywhere, which changes nothing against
  the LAPACK Julia ships and makes empty problems work against Accelerate's
  older one, whose `dsytrd` and others report 0 and then reject it; and
  Distributed's concurrent `fetch` of a `Future` is fixed everywhere.
- Dependency build robustness: `deps/tools/jldownload` retries and removes a
  partial download; GMP is fetched from ftp.gnu.org before gmplib.org; the
  objconv alignment wrapper; host-compiler flags in `CC_FOR_BUILD`-style
  variables, which are empty off iOS.
- The edits to LLVM's, libunwind's, and libgit2's sources described above,
  which are applied whenever those are built from source and are inert off iOS.

## Testing

CI is `.github/workflows/ios.yml`, a pipeline rather than independent jobs
because the expensive pieces are shared:

1. **`checks`** runs `contrib/ios/ci-checks.sh` on Linux in seconds, and is
   the thing to run locally before anything else.  It verifies that each
   patch applies to the revision it is pinned to, type-checks the iOS-only
   code (which no other build compiles), and compares the places where the
   iOS build restates something the ordinary build computes.  `macos-checks`
   runs the part that needs the iOS SDK.
2. **`host-build`** builds the host julia on macOS, runs the tests that need
   an executable — the two stdlib patches (gzip + zstd and Accelerate), the
   single-process test driver, and a `--compile=all` image under
   `--compile=min` for the `gf.c` change — and publishes `usr/` (plus the
   clang static analyzer plugins) for the iOS jobs.
3. **`ios-sim`** builds the simulator slice (`IOS_CODEGEN=1`) once the test
   suite (5.) is done, so as not to compete with it for macOS runners,
   verifies no GPL SuiteSparse frameworks were emitted, validates the generated
   `Package.swift` manifest and `libgit2`'s OpenSSL + SecTrust linkage, runs
   `simulator-selftest` (44 interpreted `ccall`/`@cfunction`/`llvmcall`
   positive + error-reporting cases, 13 Apple Clang-compiled ARM64 ABI
   cross-checks including foreign-thread `@cfunction`, `dlload.c` fallback edge
   cases, `Sys.CPU_NAME`, Accelerate ILP64, `SuiteSparse_jll`, `Zlib_jll`/
   `Zstd_jll`, `GMP_jll`/`MPFR_jll`, `Downloads.download`, `LibGit2` init +
   HTTPS/SSH, and interpreter-mode Pkg gzip+zstd+Tar decompression), runs Tier 1 (JIT) and
   Tier 2 (interpreter), verifies **codegen-stub mode** (running default-mode
   `selftest` including `@cfunction` callbacks and Tier 2 with
   `libjulia-codegen.framework` and `libLLVM.framework` removed), and runs
   `make -C src analyze` over the iOS configuration.
4. **`ios-sim-nocodegen`** builds the simulator slice directly with the
   default `IOS_CODEGEN=0` (minimal LLVM, no `libjulia-codegen` or `libLLVM`),
   verifies the outputs (`Package.swift`, `libgit2` OpenSSL + SecTrust, no
   GPL/codegen frameworks), and runs default-mode `simulator-selftest`,
   no-JIT/no-codegen `--pkg-decompress`, and Tier 2 in the simulator.  It
   also lists the full default test selection inside the simulator, splits
   it into shards, and publishes the build for them.
5. **`ios-sim-nocodegen-suite`** runs Julia's test suite against that one
   build, one shard per runner and one simulator process per test set, so a
   crash or hang costs only that set.  A shard GitHub drops before it starts
   (no macOS runner to be had) is run twice more, by
   **`ios-sim-nocodegen-suite-retry`** and **`-retry-twice`**, as a dropped
   build is.  Re-run failed jobs keeps every build and shard any attempt
   ran, and tries the rest at once.  **`ios-sim-nocodegen-report`** merges
   the shards into one job summary.  Nothing is skipped: a set that fails,
   errors, crashes, times out, or never starts because its shard ran out of
   time or was never run fails the run and is listed.
6. **`ios-build`** builds the device slice with the default `IOS_CODEGEN=0`,
   also after the test suite, and verifies the artifacts (arm64 `IOS`
   platform, `Package.swift`, `libgit2` OpenSSL + SecTrust, no GPL
   SuiteSparse, no `libjulia-codegen`/`libLLVM`).

The iOS jobs take hours and are opt-in: start them from the Actions tab,
put `[run-ios]` in a PR title, or put `[run-ios]` in the commit message of a
push.  A run started by hand, which no push cancels, can do less: run only
some tests as one shard (`tests`), run an earlier run's suite on its build
with none of its own (`reuse_build_from`, with `shards` to pick some), or
wait less than three hours for a dropped job's last try
(`retry_wait_minutes`).  Only such a run names `Pkg` and `LibGit2/online`,
the suites that use the network, as `make test` leaves them out; they run
with `JULIA_PKG_OFFLINE=false`, as a development build opts out of the
offline default that `julia_ios_init` gives an app.  Offline, Pkg installs no
registry, and nearly every Pkg test failed to find a package.

The simulator is the only place iOS-targeted code executes in CI, and what
it shows has a boundary.  It defines `TARGET_OS_IPHONE`, so everything behind
`_OS_IOS_` is live: the Apple ARM64 `ccall`/`@cfunction`/`llvmcall`
interpreter, the sysctl CPU detection, the framework `dlopen` fallback,
Accelerate forwarding.  But it runs under macOS
rules — the JIT works, `fork`/`exec` succeed, the bundle is writable — so it
cannot show anything caused by a device *restriction*.  For physical-device
verification on real iOS hardware (W^X, read-only bundle, Jetsam
`heap_size_hint`, real A-series CPU detection, Accelerate timings), see
`contrib/ios/SmokeApp/`.

Julia's own test suite runs there through `simulator-runtests.c`, which uses
the same embedding API as an app.  There is no command line, so the harness
sets what `test/Makefile` would pass (`--check-bounds=yes`,
`--depwarn=error`, `--startup-file=no`) in `jl_options` and hands the test
selection to `test/choosetests.jl` through `ARGS`.  The resources tree
carries `test/` only when built with `IOS_STAGE_TESTS=1`.  Two drivers:

- **`runtests`** — upstream's `test/runtests.jl`, unmodified, with the JIT
  on.  It spawns worker processes for any selection of more than one test
  set, so it is run once per test name.  Its value is fidelity: the staged
  tree is exercised by the runner upstream ships.
- **`ios`** — `ios_runtests.jl`: one process, every test set in sequence, no
  worker processes, in the interpreter (`--compile=min` with codegen;
  without it, interpreting inferred code).  This is the only shape a device
  could run, and it puts every `ccall` in the selected tests through the
  interpreter.  The tier steps keep its selection small; the sharded suite
  runs the whole default selection through it, one test set per process.  It
  reuses `choosetests.jl` for selection and mirrors
  `testdefs.jl`'s per-test isolation, SharedArrays running in `Main` as it
  does upstream; where upstream discards a worker
  process after each test set, this driver restores `DEPOT_PATH`,
  `LOAD_PATH`, `ENV` and the active project itself.  Like upstream's runner
  and its workers, it has `using Distributed` in `Main`, which some tests
  rely on; with no workers added, every `remotecall` runs in-process.  It
  drops the `JULIA_PROJECT` that `julia_ios_init` sets, which would otherwise
  give every julia a test starts the app's resources as its project.
  It evaluates a test file one top-level statement at a time, and a
  statement that throws outside any `@test` or `@testset` is recorded as an
  error at its line, and the file goes on.  Upstream's runner includes the
  file whole, and there the first such error (a `code_llvm`, say) ends the
  file; on iOS that hid everything after it, including whatever else fails.
  The statements of a module the file is, or defines, are taken one at a
  time in the same way, and then its `__init__` runs, as it would have had
  it been evaluated whole.  So are those of a file named in a top-level
  `include("...")`, which is how TOML's `runtests.jl` holds its tests.

The staged test tree runs SparseArrays as one test set per file, as
LinearAlgebra already is, through the same `testgroups` file in the
package's `test/` that `choosetests.jl` reads for LinearAlgebra.  The list
is the `testfiles` in SparseArrays' own `runtests.jl`, which is complete
only without GPL libraries, as an iOS build is; it is not made otherwise.
Whole, SparseArrays takes longer than a shard's time limit to interpret.

Test sets that need a subprocess (`spawn`, `cmdlineargs`, `precompile`, most
of `loading`) cannot run on a device.  The tier steps leave them out.  The
sharded suite runs them, and since the simulator runs under macOS rules it
gives them what a Unix host would: a `julia` at `<resources>/bin/julia`, the
stock `cli/loader_exe.c` linked against `Julia.framework` and built only into
that job's test resources; the host's `/usr/bin:/bin` at the front of
`PATH`, where the simulator's own names only its runtime root (the simulator
sets `PATH` over one passed to `simctl spawn`, so they arrive as
`IOS_HOST_PATH` and `ios_runtests.jl` puts them there); and a short `TMPDIR`,
since the simulator's is too long for a Unix socket path.  That `TMPDIR` and
the tests' depots are on a case-sensitive volume the job mounts: the
simulator looks paths up case-sensitively, as a device does, on the runner's
case-insensitive disk, so a test that makes `foo.jl` beside `Foo.jl` found
it already there.

`julia_ios_init` lowers `--compiled-modules` to `existing`, since the
precompiler runs a `julia` an app does not have, and the tests expect
`using` to precompile.  A package cannot be precompiled against a stdlib
loaded from source, so, as stock Julia ships a cache of every stdlib
(`pkgimage.mk`), the job makes them in its test resources with the
interpreter (`Base.Precompilation.precompilepkgs`).  Where the test tree has
its `julia` and those caches, `simulator-runtests` turns precompilation back
on.  An app's resources carry neither, and the job takes both out again for
the self-test and tier steps that follow.

Two more things an install has and an app does not go only into that test
tree, and come out again with the rest.  One is the sources of Base and of
the sysimage's Compiler, at `share/julia/base` and `share/julia/Compiler`.
Base names a method's file there (`functionloc`, the method links in
`methods`, the `@Base` short paths `Profile` prints), and tests read the files
it names.  `share/julia/Compiler` is hard links to the `Compiler/` the
Compiler tests use, so they are the same files, as in an install: the
Compiler package stands in for the sysimage's copy only when it is that
file, which `Compiler/special_loading` checks.  The other is the C
libraries that `test/ccall.jl` and Libdl's tests call (`libccalltest`,
`libccalllazyfoo`, `libccalllazybar`).  They are built for the simulator
as `src/Makefile` builds them and put beside `libjulia-internal`, where an
install keeps them and where Libdl's tests look.  The harness and the test `julia` have that directory as an rpath, as
`libjulia-internal` has in an install, so a bare `"libccalltest"` opens it.

Whatever still fails is reported, so the list of what does not work stays
visible rather than implied.  That list is
`contrib/ios/testsuite-known-failures.tsv`.  It names each place a test is
known to fail (the file and line of the `@test`), what kind of limit it
meets, and the evidence.  The kinds are needing codegen or package images,
interpreting rather than compiling, a library iOS does not ship, iOS
itself, the simulator's environment, and time.  A test that fails only at
listed places does not fail the job.  One that fails anywhere else does,
and the report prints each new place in the list's own form.  A listed
place a test gets past is reported too, so the list shrinks as the port
improves.  Every test still runs.

## Known limitations

- Simulator slices are arm64 only (Apple-silicon hosts).
- Code outside the sysimage is interpreted on a device.  It can perform full
  Apple ARM64 `ccall`s, named `ccall("llvm.*", llvmcall, ...)` /
  `ccall("extern <sym>", llvmcall, ...)` intrinsics, and `@cfunction` callbacks
  (up to 512 simultaneously live trampoline slots), but raw-IR
  `Core.Intrinsics.llvmcall(...)`, unsupported/arch-specific `llvm.*`
  intrinsics, and non-C calling conventions require compilation into the
  sysimage.
- Only pure-Julia packages can be baked into the sysimage.  A package with a
  binary (`_jll`) dependency needs that library built for iOS and shipped as
  a framework, which nothing here automates.
- Packages outside the sysimage load from source.  Writing a precompile
  cache needs a subprocess, so `julia_ios_init_with_paths` restricts loading
  to cache files that already exist; none are shipped, and the stdlibs
  outside the sysimage (Test, Printf, Dates, …) load from source too.
- Pkg can read gzip and zstd archives in-process, but other formats (`xz`,
  `bzip2`, `lz4`) and archive creation (`PlatformEngines.package`) still
  require a subprocess.
- Sparse factorizations (CHOLMOD, UMFPACK, SPQR) are absent, following
  `USE_GPL_LIBS = 0` (the non-GPL SuiteSparse libraries — AMD, KLU, LDL, etc.
  — remain available).
- Sampling profiling (`Profile`) concurrently with `dlopen` is unsafe on iOS
  because the private `_dyld_atfork_*` locks are stubbed out to satisfy App
  Store symbol checks.
- The sysimage contains the build tree's absolute paths for the source files
  it was built from; Julia records those by design and rewrites them only
  for display.  Build from a directory with no username in it if that
  matters; `check-host-paths.sh` reports what is there.

## Moving to a later release

The port is a short series of commits on top of the upstream branch, one per
area in the order of this file.  To move it:

1. Rebase onto the new base and run `contrib/ios/ci-checks.sh`.  It reports
   patches that no longer apply and iOS-only code that no longer compiles,
   which are the two things a rebase does not flag as conflicts.
2. Re-anchor a failing stdlib patch against the commit the new base pins in
   `stdlib/<Name>.version`.
3. Compare `sysimage-ios.mk` with the new `sysimage.mk` for added stages or
   flags, and `LOADER_BUILD_DEP_LIBS` in `Make.inc` with the generic
   definition above it.
4. Push with `[run-ios]` (or trigger via Actions): the dependency builds are
   cached on the contents of `deps/` and `Make.inc`, so the first run after
   a rebase rebuilds LLVM for both slices.
