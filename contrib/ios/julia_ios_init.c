// julia_ios_init.c — see julia_ios_init.h.
//
// This file is intentionally minimal and depends only on libjulia's public
// API (julia.h).  Compile it as part of the iOS app target, alongside the
// embedded Julia.framework.

#include "julia_ios_init.h"

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#if defined(__APPLE__)
#include <TargetConditionals.h>
#if defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE && \
    defined(TARGET_OS_SIMULATOR) && !TARGET_OS_SIMULATOR
#include <os/proc.h>
#endif
#endif

// Locate julia.h wherever the app's build settings expose it.  When the app
// embeds Julia.xcframework, Xcode's framework search paths make the headers
// visible as <Julia/...> (Headers/julia/julia.h inside the framework, so the
// framework-style path is <Julia/julia/julia.h>; <Julia/Julia.h> is the
// umbrella header).  A plain <julia.h> works when HEADER_SEARCH_PATHS points
// directly at the framework's Headers/julia directory (or at a julia source
// tree's usr/include/julia).
#if defined(__has_include)
#  if __has_include(<julia.h>)
#    include <julia.h>
#  elif __has_include(<Julia/julia/julia.h>)
#    include <Julia/julia/julia.h>
#  elif __has_include(<Julia/Julia.h>)
#    include <Julia/Julia.h>
#  else
#    error "julia.h not found - embed Julia.xcframework (its Headers are found via FRAMEWORK_SEARCH_PATHS) or add the framework's Headers/julia directory to HEADER_SEARCH_PATHS"
#  endif
#else
#  include <julia.h>
#endif

static int is_dir(const char *path)
{
    struct stat st;
    return path && stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

// Set by julia_ios_enable_jit() to suppress the device-default interpreter
// fallback in julia_ios_init_with_paths.
static int jit_requested = 0;

// Whether libjulia-codegen.framework was loaded.  Without it (the default
// IOS_CODEGEN=0) the loader binds codegen-stubs in its place when libjulia is
// loaded, before any app code runs, and their jl_get_LLVM_VERSION returns 0.
extern uint32_t jl_get_LLVM_VERSION(void);
static int codegen_loaded(void)
{
    return jl_get_LLVM_VERSION() != 0;
}

// Directory of the Julia framework instance ACTUALLY LOADED into this
// process, per dyld.  This can differ from the app-bundle framework path:
// in simulator Debug builds, Xcode's rpath resolves the app's framework
// link against the Build/Products (DerivedData) copy, not the embedded
// one.  The sysimage must be opened from the same framework SET the
// runtime was loaded from — opening the embedded copy would drag in a
// SECOND set of Julia dylibs (dyld dedupes by path, not content) and
// jl_init then dies with "System image file failed consistency check".
static int loaded_framework_dir(char *out, size_t outsize)
{
    Dl_info info;
    if (!dladdr((void *)&jl_init_with_image_file, &info) || !info.dli_fname)
        return -1;
    const char *slash = strrchr(info.dli_fname, '/');
    if (!slash)
        return -1;
    size_t len = (size_t)(slash - info.dli_fname);
    if (len + 1 > outsize)
        return -1;
    memcpy(out, info.dli_fname, len);
    out[len] = '\0';
    return 0;
}

void julia_ios_set_paths(const char *resources_path,
                         const char *writable_depot_path)
{
    if (!resources_path)
        return;

    // JULIA_BINDIR is the anchor Julia resolves everything path-relative
    // from: Base computes Sys.STDLIB as BINDIR/../share/julia/stdlib/vX.Y
    // (base/sysinfo.jl), MozillaCACerts_jll computes cert.pem as
    // BINDIR/../share/julia/cert.pem, and Pkg derives its stdlib directory
    // the same way.  We ship all of those under <resources>/share/julia/,
    // so pointing BINDIR at <resources>/bin makes every one of those
    // lookups resolve correctly with no post-init patching.  The bin/
    // directory itself need not contain anything (there is no julia
    // executable on iOS); build-xcframework.sh creates it so BINDIR names
    // a real path.  The sysimage and the dependency libraries are NOT found
    // via BINDIR — they load from the embedded frameworks through dyld
    // @rpath / dladdr — so BINDIR pointing away from the frameworks is safe.
    char bindir[2048];
    int n = snprintf(bindir, sizeof(bindir), "%s/bin", resources_path);
    if (n > 0 && (size_t)n < sizeof(bindir))
        setenv("JULIA_BINDIR", bindir, 1);

    // Depot = where Pkg looks for packages/<Name>/<HASH7>/ and
    // artifacts/<sha>/.  The bundled depot lives at the resources root (not
    // under share/julia); on iOS that is also what Base appends for an empty
    // entry in JULIA_DEPOT_PATH (base/initdefs.jl).  It is set explicitly,
    // with no trailing ':', because an unset JULIA_DEPOT_PATH would also
    // search ~/.julia, which doesn't exist on iOS.
    //
    // The app bundle is READ-ONLY on device.  Julia treats the FIRST depot
    // entry as the writable one — Scratch.jl spaces (<depot>/scratchspaces),
    // logs, compiled caches, and Pkg mutations all go there — and a package
    // whose __init__ touches a scratch space dies with
    // InitError(... mkdir(".../<app-bundle>/scratchspaces") ... EPERM)
    // when the bundle depot comes first.  So when the caller supplies a
    // writable location, put it FIRST and the bundled depot second: reads
    // (packages/, artifacts/) search every entry, so the baked packages
    // still resolve from the bundle.
    if (writable_depot_path && writable_depot_path[0]) {
        // Best-effort creation: Julia lazily mkpath()s depot subdirs, so the
        // directory itself need not exist as long as its parent is writable.
        // EEXIST and other failures are deliberately not fatal here.
        mkdir(writable_depot_path, 0755);
        char depot[4096];
        int d = snprintf(depot, sizeof(depot), "%s:%s",
                         writable_depot_path, resources_path);
        if (d > 0 && (size_t)d < sizeof(depot))
            setenv("JULIA_DEPOT_PATH", depot, 1);
        else
            setenv("JULIA_DEPOT_PATH", resources_path, 1);
    }
    else {
        setenv("JULIA_DEPOT_PATH", resources_path, 1);
    }
    // LOAD_PATH = `@` (active project) + `@stdlib`.  `@stdlib` expands to
    // Sys.STDLIB, which is now correct by virtue of JULIA_BINDIR above.
    setenv("JULIA_LOAD_PATH", "@:@stdlib", 1);
    setenv("JULIA_PROJECT", resources_path, 1);

    // App Store Guideline 2.5.2 guardrail: apps may not download and execute
    // code.  With Pkg's networking stack shipped and a writable depot, a
    // stray `Pkg.add`/`Pkg.update` in app code would fetch packages the
    // interpreter then runs.  Default Pkg to offline mode — resolve /
    // instantiate keep working against the bundled depot.  Also disable Pkg's
    // automatic precompilation, which would otherwise try to spawn worker
    // subprocesses.  overwrite=0: a value the app already set before this
    // call wins.
    setenv("JULIA_PKG_OFFLINE", "true", 0);
    setenv("JULIA_PKG_PRECOMPILE_AUTO", "0", 0);
}

int julia_ios_init_with_paths(const char *framework_path,
                              const char *resources_path,
                              const char *writable_depot_path)
{
    if (!is_dir(framework_path)) {
        fprintf(stderr, "julia_ios_init: framework_path is not a directory: %s\n",
                framework_path ? framework_path : "(null)");
        return -1;
    }
    if (!is_dir(resources_path)) {
        fprintf(stderr, "julia_ios_init: resources_path is not a directory: %s\n",
                resources_path ? resources_path : "(null)");
        return -1;
    }
    if (writable_depot_path && writable_depot_path[0] && !is_dir(writable_depot_path)) {
        // julia_ios_set_paths() will attempt to create it; only reject when
        // the PARENT can't take a mkdir, since then nothing at runtime could
        // write there either and package InitErrors would follow.
        if (mkdir(writable_depot_path, 0755) != 0 && !is_dir(writable_depot_path)) {
            fprintf(stderr,
                    "julia_ios_init: writable_depot_path cannot be created: %s\n",
                    writable_depot_path);
            return -1;
        }
    }

    // Locate the sysimage relative to the framework directory dyld actually
    // loaded libjulia from (see loaded_framework_dir()); the caller-supplied
    // framework_path is only the fallback if dladdr fails.  This is a
    // separate concern from JULIA_BINDIR: the sysimage must come from the
    // loaded framework set, but BINDIR points at the resources tree.
    char fw_dir[2048];
    if (loaded_framework_dir(fw_dir, sizeof(fw_dir)) != 0) {
        int m = snprintf(fw_dir, sizeof(fw_dir), "%s", framework_path);
        if (m < 0 || (size_t)m >= sizeof(fw_dir)) {
            fprintf(stderr, "julia_ios_init: framework path too long\n");
            return -1;
        }
    }
    else if (strcmp(fw_dir, framework_path) != 0) {
        fprintf(stderr,
                "julia_ios_init: note: libjulia was loaded from\n"
                "  %s\n"
                "which differs from the supplied framework_path\n"
                "  %s\n"
                "— using the loaded location for the sysimage to keep the "
                "runtime and sysimage in the same framework set.\n",
                fw_dir, framework_path);
    }

    // Set JULIA_BINDIR / depot / project / load-path from the resources
    // tree (+ the writable depot, when given).  Must happen before jl_init:
    // Base reads these env vars and computes Sys.STDLIB during sysimage load.
    julia_ios_set_paths(resources_path, writable_depot_path);

    // Point the bindir argument at the same <resources>/bin.  jl_init_with_image_file
    // assigns it straight into jl_options.julia_bindir (src/jlapi.c), and it
    // takes precedence over the JULIA_BINDIR env var, so pass it explicitly
    // to be unambiguous.
    char bindir[2048];
    int b = snprintf(bindir, sizeof(bindir), "%s/bin", resources_path);
    if (b < 0 || (size_t)b >= sizeof(bindir)) {
        fprintf(stderr, "julia_ios_init: resources path too long\n");
        return -1;
    }

    // The sysimage ships as its own single-binary framework (App Store rule:
    // no loose dylibs) named JuliaSysimage.framework, a SIBLING of
    // Julia.framework in the app's Frameworks/ directory.  fw_dir is the
    // Julia.framework directory, so hop up one level and into the sysimage
    // framework.  Pass the absolute path so jl_init_with_image_file doesn't
    // derive it from bindir.
    char image[2048];
    int n = snprintf(image, sizeof(image),
                     "%s/../JuliaSysimage.framework/JuliaSysimage", fw_dir);
    if (n < 0 || (size_t)n >= sizeof(image)) {
        fprintf(stderr, "julia_ios_init: framework path too long\n");
        return -1;
    }

    // When built with the default IOS_CODEGEN=0, libjulia-codegen.framework is
    // omitted on both device and simulator, and codegen-stubs take its place:
    // they run the inferred, optimized code of each method that the sysimage
    // does not hold in the interpreter, no JIT involved.  Compilation therefore
    // stays enabled, so that type inference runs; --compile=min would make the
    // interpreter run lowered code instead.

#if defined(__APPLE__) && defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE && \
    defined(TARGET_OS_SIMULATOR) && !TARGET_OS_SIMULATOR
    // Physical device with libjulia-codegen.framework (IOS_CODEGEN=1): iOS
    // forbids third-party apps from mapping executable memory, so the JIT
    // cannot work — the first compilation attempt for a method not baked into
    // the sysimage kills the app with EXC_BAD_ACCESS.  A crash during App Store
    // review is a Guideline 2.1 rejection no matter the cause, so interpreter
    // fallback is the DEFAULT on device and JIT is the explicit opt-out
    // (julia_ios_enable_jit, for e.g. side-loaded development scenarios).  The
    // simulator runs under macOS rules where the JIT works when
    // libjulia-codegen.framework is present.
    if (codegen_loaded() && !jit_requested)
        jl_options.compile_enabled = JL_OPTIONS_COMPILE_MIN;

    // Seed Julia's GC heap hint from the iOS Jetsam per-process memory limit
    // so GC triggers before Jetsam terminates the app.  Leave any caller-set
    // value untouched.
    if (jl_options.heap_size_hint == 0) {
        size_t avail = os_proc_available_memory();
        if (avail > 0)
            jl_options.heap_size_hint = (uint64_t)(avail / 4 * 3);
    }
#endif

    // Never let `using` reach the precompiler.  The default
    // (USE_COMPILED_MODULES_YES) makes `Base.require` compile a missing cache
    // file, and that runs `Base.julia_cmd()` in a subprocess — there is no
    // julia executable in an app bundle, and a device forbids fork/exec
    // outright, so the failure is a confusing `IOError` deep inside loading.jl
    // rather than anything an app author can act on.
    //
    // EXISTING keeps the useful half: a cache file shipped in the resources
    // tree is still loaded, and a package with no cache is included from
    // source instead of triggering a compile.  Only the sysimage's own
    // stdlibs are baked (base/sysimg.jl bakes seven of them), so every other
    // stdlib — Test, Dates, Printf — takes the source path.
    //
    // An app that has arranged for a working precompiler can opt back in by
    // setting jl_options.use_compiled_modules itself before this call; only
    // the untouched default is lowered.
    if (jl_options.use_compiled_modules == JL_OPTIONS_USE_COMPILED_MODULES_YES)
        jl_options.use_compiled_modules = JL_OPTIONS_USE_COMPILED_MODULES_EXISTING;

    jl_init_with_image_file(bindir, image);
    return jl_exception_occurred() ? -1 : 0;
}

void julia_ios_set_interpreter_fallback(void)
{
    // jl_options is initialized by libjulia's load-time constructor
    // (before any app code runs) precisely so embedders can adjust it
    // between load and jl_init; see cli/loader_lib.c.  Without
    // libjulia-codegen there is no JIT to fall back from: code the sysimage
    // does not hold is interpreted already, inferred.
    if (codegen_loaded())
        jl_options.compile_enabled = JL_OPTIONS_COMPILE_MIN;
}

void julia_ios_enable_jit(void)
{
    jit_requested = 1;
}

// Print whatever Julia raised, not just its type name: for an interpreted
// `ccall` the message names the reason (unsupported argument class, missing
// symbol, ...), which is the only thing worth having from a device log.
//
// The stream comes from jl_stderr_stream(), not the JL_STDERR macro.  That
// macro expands to the `jl_uv_stderr` variable, which libjulia-internal
// defines but does not re-export through libjulia — the only library an app
// links against — so using it here fails the app link with
// "Undefined symbol: _jl_uv_stderr".  jl_stderr_stream() is an exported
// accessor for the same stream.
static void report_julia_exception(const char *what)
{
    JL_STREAM *out = jl_stderr_stream();
    jl_value_t *exc = jl_exception_occurred();
    if (exc == NULL) {
        jl_printf(out, "%s: failed without raising\n", what);
        return;
    }
    jl_printf(out, "%s: raised ", what);
    jl_static_show(out, exc);
    jl_printf(out, "\n");
}

int julia_ios_blas_report(void)
{
    // LinearAlgebra is already in the sysimage, so `using` here only binds the
    // name — it does not go near the depot or trigger precompilation.
    // `LAPACK.version()` reports whichever library the trampoline resolved
    // ilaver_ to, which on iOS is Accelerate shadowing OpenBLAS — worth having
    // next to the per-symbol map when a factorization result is in question.
    jl_eval_string("using LinearAlgebra: BLAS, LAPACK; BLAS.report(); "
                   "println(stderr, \"  LAPACK version   = \", LAPACK.version())");
    if (jl_exception_occurred()) {
        report_julia_exception("julia_ios_blas_report");
        return -1;
    }
    return 0;
}

// The cases are written as source and evaluated here rather than baked, so
// their top-level thunks are interpreted — which is the whole point, since a
// baked `ccall` would be a compiled one and prove nothing.  No closures and no
// generic containers, to keep the snippet itself within what the interpreter
// handles comfortably.
//
// Each case carries its own try/catch so one unsupported signature reports its
// reason and the rest still run: the interpreter raises a descriptive error for
// anything it cannot marshal (see src/interpreter-ccall.c), and that message is
// the useful part of a device run.
static const char *ccall_selftest_src =
    "let f = 0, n = 0\n"
    "  println(stderr, \"julia_ios_ccall_selftest: compile_enabled=\",\n"
    "          Base.JLOptions().compile_enabled,\n"
    "          \" (3 = min: lowered code interpreted; 1 without codegen: inferred code interpreted)\")\n"

    "  n += 1\n"
    "  try\n"
    "    r = ccall(:abs, Cint, (Cint,), -5)\n"
    "    ok = r == Cint(5); f += ok ? 0 : 1\n"
    "    println(stderr, \"  abs(-5)            -> \", r, ok ? \"\" : \"  WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  abs(-5)            -> \", sprint(showerror, e))\n"
    "  end\n"

    "  n += 1\n"
    "  try\n"
    "    r = ccall(:strlen, Csize_t, (Cstring,), \"hello\")\n"
    "    ok = r == Csize_t(5); f += ok ? 0 : 1\n"
    "    println(stderr, \"  strlen(hello)      -> \", r, ok ? \"\" : \"  WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  strlen(hello)      -> \", sprint(showerror, e))\n"
    "  end\n"

    "  n += 1\n"
    "  try\n"
    "    r = ccall(:sqrt, Cdouble, (Cdouble,), 2.0)\n"
    "    ok = r == sqrt(2.0); f += ok ? 0 : 1\n"
    "    println(stderr, \"  sqrt(2.0)          -> \", r, ok ? \"\" : \"  WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  sqrt(2.0)          -> \", sprint(showerror, e))\n"
    "  end\n"

    "  n += 1\n"
    "  try\n"
    "    r = ccall(:ldexp, Cdouble, (Cdouble, Cint), 1.5, 3)\n"
    "    ok = r == 12.0; f += ok ? 0 : 1\n"
    "    println(stderr, \"  ldexp(1.5, 3)      -> \", r, ok ? \"\" : \"  WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  ldexp(1.5, 3)      -> \", sprint(showerror, e))\n"
    "  end\n"

    "  n += 1\n"
    "  try\n"
    "    r = ccall(:fabsf, Cfloat, (Cfloat,), -2.5f0)\n"
    "    ok = r == 2.5f0; f += ok ? 0 : 1\n"
    "    println(stderr, \"  fabsf(-2.5f0)      -> \", r, ok ? \"\" : \"  WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  fabsf(-2.5f0)      -> \", sprint(showerror, e))\n"
    "  end\n"

    "  n += 1\n"
    "  try\n"
    "    s = \"abcdef\"\n"
    "    p = ccall(:memchr, Ptr{Cvoid}, (Ptr{Cvoid}, Cint, Csize_t),\n"
    "              pointer(s), Int32('c'), sizeof(s))\n"
    "    d = Int(p - pointer(s))\n"
    "    ok = d == 2; f += ok ? 0 : 1\n"
    "    println(stderr, \"  memchr(abcdef, c)  -> offset \", d, ok ? \"\" : \"  WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  memchr(abcdef, c)  -> \", sprint(showerror, e))\n"
    "  end\n"

    "  n += 1\n"
    "  try\n"
    "    ccall(:free, Cvoid, (Ptr{Cvoid},), C_NULL)\n"
    "    println(stderr, \"  free(C_NULL)       -> returned\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  free(C_NULL)       -> \", sprint(showerror, e))\n"
    "  end\n"

    // A boxed argument and a boxed return: both travel as a bare jl_value_t*.
    "  n += 1\n"
    "  try\n"
    "    r = ccall(:jl_box_int64, Any, (Int64,), 7)\n"
    "    ok = r === 7; f += ok ? 0 : 1\n"
    "    println(stderr, \"  jl_box_int64(7)    -> \", r, ok ? \"\" : \"  WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  jl_box_int64(7)    -> \", sprint(showerror, e))\n"
    "  end\n"

    "  n += 1\n"
    "  try\n"
    "    v = ccall(:jl_alloc_array_1d, Vector{Float64}, (Any, Csize_t),\n"
    "              Vector{Float64}, 3)\n"
    "    ok = v isa Vector{Float64} && length(v) == 3; f += ok ? 0 : 1\n"
    "    println(stderr, \"  alloc Vector{F64}  -> \", typeof(v), \" length \", length(v),\n"
    "            ok ? \"\" : \"  WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  alloc Vector{F64}  -> \", sprint(showerror, e))\n"
    "  end\n"

    // An isbits struct by value.  ComplexF64 is two Float64s, which AAPCS64
    // passes as a homogeneous float aggregate in v0/v1 rather than in GPRs.
    "  n += 1\n"
    "  try\n"
    "    r = ccall(:cabs, Cdouble, (ComplexF64,), 3.0 + 4.0im)\n"
    "    ok = r == 5.0; f += ok ? 0 : 1\n"
    "    println(stderr, \"  cabs(3+4im)        -> \", r, ok ? \"\" : \"  WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  cabs(3+4im)        -> \", sprint(showerror, e))\n"
    "  end\n"

    // A struct returned by value.
    "  n += 1\n"
    "  try\n"
    "    r = ccall(:ldiv, Tuple{Clong,Clong}, (Clong, Clong), 17, 5)\n"
    "    ok = r === (Clong(3), Clong(2)); f += ok ? 0 : 1\n"
    "    println(stderr, \"  ldiv(17, 5)        -> \", r, ok ? \"\" : \"  WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  ldiv(17, 5)        -> \", sprint(showerror, e))\n"
    "  end\n"

    // Concrete non-opaque mutable structs travel by value in C's struct ABI,
    // both as arguments and as return values (matching `_julia_struct_to_llvm`).
    "  n += 1\n"
    "  try\n"
    "    r = ccall(:cabs, Cdouble, (Base.RefValue{ComplexF64},), Ref(3.0 + 4.0im))\n"
    "    ok = r == 5.0; f += ok ? 0 : 1\n"
    "    println(stderr, \"  cabs(mut struct)   -> \", r, ok ? \"\" : \"  WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  cabs(mut struct)   -> \", sprint(showerror, e))\n"
    "  end\n"

    "  n += 1\n"
    "  try\n"
    "    r = ccall(:ldiv, Base.RefValue{Tuple{Clong,Clong}}, (Clong, Clong), 17, 5)\n"
    "    ok = r isa Base.RefValue{Tuple{Clong,Clong}} && r[] === (Clong(3), Clong(2))\n"
    "    f += ok ? 0 : 1\n"
    "    println(stderr, \"  ldiv(mut return)   -> \", r[], ok ? \"\" : \"  WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  ldiv(mut return)   -> \", sprint(showerror, e))\n"
    "  end\n"

    // `Ref{T}` as a return type: the callee returns a bare jl_value_t*, which
    // codegen types as `Any` rather than checking it against `T`.  This is how
    // Base spells `current_task()`, so it is on the path of anything that
    // touches tasks or locks.
    "  n += 1\n"
    "  try\n"
    "    t = ccall(:jl_get_current_task, Ref{Task}, ())\n"
    "    ok = t === current_task(); f += ok ? 0 : 1\n"
    "    println(stderr, \"  Ref{Task} return   -> \", typeof(t), ok ? \"\" : \"  WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  Ref{Task} return   -> \", sprint(showerror, e))\n"
    "  end\n"

    // `Ref{T}` as an argument type: by this point the ccall lowering has run
    // `unsafe_convert`, so the value is a pointer and C is handed the pointer,
    // not the box holding it.
    "  n += 1\n"
    "  try\n"
    "    ip = Ref(Cdouble(0))\n"
    "    fr = ccall(:modf, Cdouble, (Cdouble, Ref{Cdouble}), 3.75, ip)\n"
    "    ok = fr == 0.75 && ip[] == 3.0; f += ok ? 0 : 1\n"
    "    println(stderr, \"  modf(3.75) [Ref arg]-> frac \", fr, \" int \", ip[],\n"
    "            ok ? \"\" : \"  WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  modf(3.75) [Ref arg]-> \", sprint(showerror, e))\n"
    "  end\n"

    // A variadic callee.  The `;` is load-bearing: it sets `nreq` (the count
    // of fixed arguments), which routes variadic arguments onto the stack per
    // Apple's ARM64 ABI.
    "  n += 1\n"
    "  try\n"
    "    b = Vector{UInt8}(undef, 64)\n"
    "    m = @ccall snprintf(b::Ptr{UInt8}, length(b)::Csize_t,\n"
    "                        \"%d %.2f\"::Cstring; 42::Cint, 2.5::Cdouble)::Cint\n"
    "    s = unsafe_string(pointer(b))\n"
    "    ok = m == 7 && s == \"42 2.50\"; f += ok ? 0 : 1\n"
    "    println(stderr, \"  snprintf varargs   -> \", repr(s), ok ? \"\" : \"  WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  snprintf varargs   -> \", sprint(showerror, e))\n"
    "  end\n"

    // Variadic default argument promotions: Int8 -> Cint and Cfloat -> Cdouble.
    "  n += 1\n"
    "  try\n"
    "    b = Vector{UInt8}(undef, 64)\n"
    "    m = @ccall snprintf(b::Ptr{UInt8}, length(b)::Csize_t,\n"
    "                        \"%d %.2f\"::Cstring; Int8(-7)::Int8, 1.25f0::Cfloat)::Cint\n"
    "    s = unsafe_string(pointer(b))\n"
    "    ok = m == 7 && s == \"-7 1.25\"; f += ok ? 0 : 1\n"
    "    println(stderr, \"  snprintf promote   -> \", repr(s), ok ? \"\" : \"  WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  snprintf promote   -> \", sprint(showerror, e))\n"
    "  end\n"

    // Variadic promotions for UInt8/Int16/UInt16 plus >8 arguments spilling
    // onto the stack (3 fixed + 9 variadic = 12 arguments total).
    "  n += 1\n"
    "  try\n"
    "    b = Vector{UInt8}(undef, 96)\n"
    "    m = @ccall snprintf(b::Ptr{UInt8}, length(b)::Csize_t,\n"
    "                        \"%u %d %u %d %d %d %d %d %d\"::Cstring;\n"
    "                        UInt8(250)::UInt8, Int16(-300)::Int16, UInt16(60000)::UInt16,\n"
    "                        4::Cint, 5::Cint, 6::Cint, 7::Cint, 8::Cint, 9::Cint)::Cint\n"
    "    s = unsafe_string(pointer(b))\n"
    "    ok = m == length(s) && s == \"250 -300 60000 4 5 6 7 8 9\"; f += ok ? 0 : 1\n"
    "    println(stderr, \"  snprintf 12 args   -> \", repr(s), ok ? \"\" : \"  WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  snprintf 12 args   -> \", sprint(showerror, e))\n"
    "  end\n"

    // Function-pointer callee (`ccall(fptr, ...)`) plus versioned library
    // framework fallback (`libz.1.dylib` -> `libz.framework/libz`).
    "  n += 1\n"
    "  try\n"
    "    h = Base.Libc.Libdl.dlopen(\"libz.1.dylib\")\n"
    "    fp = Base.Libc.Libdl.dlsym(h, :zlibVersion)\n"
    "    s = unsafe_string(ccall(fp, Cstring, ()))\n"
    "    Base.Libc.Libdl.dlclose(h)\n"
    "    ok = !isempty(s); f += ok ? 0 : 1\n"
    "    println(stderr, \"  ccall(fptr) [zlib] -> \", s, ok ? \"\" : \"  WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  ccall(fptr) [zlib] -> \", sprint(showerror, e))\n"
    "  end\n"

    // Explicit `(sym, lib)` tuple callee.
    "  n += 1\n"
    "  try\n"
    "    s = unsafe_string(ccall((:zlibVersion, \"libz.1.dylib\"), Cstring, ()))\n"
    "    ok = !isempty(s); f += ok ? 0 : 1\n"
    "    println(stderr, \"  ccall((sym, lib))  -> \", s, ok ? \"\" : \"  WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  ccall((sym, lib))  -> \", sprint(showerror, e))\n"
    "  end\n"

    // `gc_safe=true` foreign call (`jl_gc_safe_enter` / `jl_gc_safe_leave`).
    "  n += 1\n"
    "  try\n"
    "    r = @ccall gc_safe=true abs((-9)::Cint)::Cint\n"
    "    ok = r == Cint(9); f += ok ? 0 : 1\n"
    "    println(stderr, \"  gc_safe abs(-9)    -> \", r, ok ? \"\" : \"  WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  gc_safe abs(-9)    -> \", sprint(showerror, e))\n"
    "  end\n"

    // Static-parameter substitution (`where {T}`) in `:foreigncall` return type
    // (`src/interpreter.c` sparam instantiation + GC rooting).
    "  n += 1\n"
    "  try\n"
    "    m = Module()\n"
    "    fn = Core.eval(m, :(alloc1(::Type{T}, k::Int) where {T} =\n"
    "        ccall(:jl_alloc_array_1d, Vector{T}, (Any, Csize_t), Vector{T}, k)))\n"
    "    v = Base.invokelatest(fn, Int32, 4)\n"
    "    ok = v isa Vector{Int32} && length(v) == 4; f += ok ? 0 : 1\n"
    "    println(stderr, \"  where {T} sparam   -> \", typeof(v), \" length \", length(v),\n"
    "            ok ? \"\" : \"  WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  where {T} sparam   -> \", sprint(showerror, e))\n"
    "  end\n"

    // `cdecl` calling convention (alias for C ABI).
    "  n += 1\n"
    "  try\n"
    "    r = ccall(:abs, cdecl, Cint, (Cint,), -11)\n"
    "    ok = r == Cint(11); f += ok ? 0 : 1\n"
    "    println(stderr, \"  cdecl abs(-11)     -> \", r, ok ? \"\" : \"  WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  cdecl abs(-11)     -> \", sprint(showerror, e))\n"
    "  end\n"

    // `@cfunction(fn, ...)` with libc `qsort`: tests permanent static stub,
    // deduplication, and `Ref{Cdouble}` unmarshaling from C.
    "  n += 1\n"
    "  try\n"
    "    m = Module()\n"
    "    Core.eval(m, :(cmp_f64(a::Cdouble, b::Cdouble)::Cint = a < b ? Cint(-1) : (a > b ? Cint(1) : Cint(0))))\n"
    "    fn = Core.eval(m, :(() -> begin\n"
    "      p1 = @cfunction(cmp_f64, Cint, (Ref{Cdouble}, Ref{Cdouble}))\n"
    "      p2 = @cfunction(cmp_f64, Cint, (Ref{Cdouble}, Ref{Cdouble}))\n"
    "      xs = Cdouble[3.5, -1.0, 2.25, 0.0, -4.5]\n"
    "      ccall(:qsort, Cvoid, (Ptr{Cvoid}, Csize_t, Csize_t, Ptr{Cvoid}),\n"
    "            xs, length(xs), sizeof(Cdouble), p1)\n"
    "      (p1 === p2 && p1 != C_NULL && xs == Cdouble[-4.5, -1.0, 0.0, 2.25, 3.5])\n"
    "    end))\n"
    "    ok = Base.invokelatest(fn); f += ok ? 0 : 1\n"
    "    println(stderr, \"  @cfunction qsort   -> \", ok ? \"ok\" : \"WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  @cfunction qsort   -> \", sprint(showerror, e))\n"
    "  end\n"

    // `@cfunction($closure, ...)` returning a GC-finalized `Base.CFunction`
    // plus recycling > 512 ephemeral closures to prove pool reclamation.
    "  n += 1\n"
    "  try\n"
    "    m = Module()\n"
    "    fn = Core.eval(m, Meta.parse(\"\"\"() -> begin\n"
    "      scale = Int32(7)\n"
    "      cb = (x::Int32) -> x * scale\n"
    "      cf = @cfunction(\\$cb, Int32, (Int32,))\n"
    "      r1 = GC.@preserve cf ccall(Base.unsafe_convert(Ptr{Cvoid}, cf), Int32, (Int32,), Int32(6))\n"
    "      last_r = Int32(0)\n"
    "      for k in Int32(1):Int32(600)\n"
    "        c = (x::Int32) -> x + k\n"
    "        h = @cfunction(\\$c, Int32, (Int32,))\n"
    "        if k == Int32(600)\n"
    "          last_r = GC.@preserve h ccall(Base.unsafe_convert(Ptr{Cvoid}, h), Int32, (Int32,), Int32(1))\n"
    "        end\n"
    "      end\n"
    "      (cf isa Base.CFunction && r1 == Int32(42) && last_r == Int32(601))\n"
    "    end\"\"\"))\n"
    "    ok = Base.invokelatest(fn); f += ok ? 0 : 1\n"
    "    println(stderr, \"  @cfunction closure -> \", ok ? \"ok\" : \"WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  @cfunction closure -> \", sprint(showerror, e))\n"
    "  end\n"

    // Float16 scalar & Float16 HFA round-trip through Apple ARM64 ccall + @cfunction.
    "  n += 1\n"
    "  try\n"
    "    m = Module()\n"
    "    Core.eval(m, :(struct _F16x3; a::Float16; b::Float16; c::Float16; end))\n"
    "    Core.eval(m, :(f16_add(a::Float16, b::Float16)::Float16 = a + b))\n"
    "    Core.eval(m, :(f16_hfa(s::_F16x3)::_F16x3 = _F16x3(s.c, s.a + s.b, s.b * Float16(2))))\n"
    "    fn = Core.eval(m, :(() -> begin\n"
    "      p1 = @cfunction(f16_add, Float16, (Float16, Float16))\n"
    "      p2 = @cfunction(f16_hfa, _F16x3, (_F16x3,))\n"
    "      r1 = ccall(p1, Float16, (Float16, Float16), Float16(1.5), Float16(2.25))\n"
    "      r2 = ccall(p2, _F16x3, (_F16x3,), _F16x3(Float16(1.0), Float16(2.0), Float16(4.5)))\n"
    "      (r1 === Float16(3.75) && r2 === _F16x3(Float16(4.5), Float16(3.0), Float16(4.0)))\n"
    "    end))\n"
    "    ok = Base.invokelatest(fn); f += ok ? 0 : 1\n"
    "    println(stderr, \"  Float16 + HFA      -> \", ok ? \"ok\" : \"WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  Float16 + HFA      -> \", sprint(showerror, e))\n"
    "  end\n"

    // Int128 / UInt128 (odd reg, stack spill past 8 GP regs, and return).
    "  n += 1\n"
    "  try\n"
    "    m = Module()\n"
    "    Core.eval(m, :(i128_fn(a::Int64, b::Int128, c::Int64, d::Int64, e::Int64,\n"
    "                           g::Int64, h::Int64, s::Int8, u::UInt128)::Int128 =\n"
    "                           b + Int128(a + c + d + e + g + h + s) + Int128(u)))\n"
    "    fn = Core.eval(m, :(() -> begin\n"
    "      p = @cfunction(i128_fn, Int128, (Int64, Int128, Int64, Int64, Int64, Int64, Int64, Int8, UInt128))\n"
    "      big1 = (Int128(0x12345678) << 64) | Int128(0x9abcdef0)\n"
    "      big2 = (UInt128(1) << 64) | UInt128(5)\n"
    "      r = ccall(p, Int128, (Int64, Int128, Int64, Int64, Int64, Int64, Int64, Int8, UInt128),\n"
    "                1, big1, 2, 3, 4, 5, 6, Int8(-10), big2)\n"
    "      r === big1 + Int128(11) + Int128(big2)\n"
    "    end))\n"
    "    ok = Base.invokelatest(fn); f += ok ? 0 : 1\n"
    "    println(stderr, \"  Int128 odd+spill   -> \", ok ? \"ok\" : \"WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  Int128 odd+spill   -> \", sprint(showerror, e))\n"
    "  end\n"

    // VecElement 64-bit / 128-bit SIMD vectors and HVA.
    "  n += 1\n"
    "  try\n"
    "    m = Module()\n"
    "    Core.eval(m, :(const _V2 = NTuple{2, VecElement{Float32}}))\n"
    "    Core.eval(m, :(const _V4 = NTuple{4, VecElement{Float32}}))\n"
    "    Core.eval(m, :(v2_add(a::_V2, b::_V2)::_V2 = (VecElement(a[1].value + b[1].value), VecElement(a[2].value + b[2].value))))\n"
    "    Core.eval(m, :(hva_sum(h::Tuple{_V4, _V4})::_V4 = ntuple(i -> VecElement(h[1][i].value + h[2][i].value), 4)))\n"
    "    fn = Core.eval(m, :(() -> begin\n"
    "      p2 = @cfunction(v2_add, _V2, (_V2, _V2))\n"
    "      p4 = @cfunction(hva_sum, _V4, (Tuple{_V4, _V4},))\n"
    "      r2 = ccall(p2, _V2, (_V2, _V2), (VecElement(1.0f0), VecElement(2.0f0)), (VecElement(3.5f0), VecElement(4.5f0)))\n"
    "      a4 = (VecElement(1.0f0), VecElement(2.0f0), VecElement(3.0f0), VecElement(4.0f0))\n"
    "      b4 = (VecElement(10.0f0), VecElement(20.0f0), VecElement(30.0f0), VecElement(40.0f0))\n"
    "      r4 = ccall(p4, _V4, (Tuple{_V4, _V4},), (a4, b4))\n"
    "      (r2 === (VecElement(4.5f0), VecElement(6.5f0)) &&\n"
    "       r4 === (VecElement(11.0f0), VecElement(22.0f0), VecElement(33.0f0), VecElement(44.0f0)))\n"
    "    end))\n"
    "    ok = Base.invokelatest(fn); f += ok ? 0 : 1\n"
    "    println(stderr, \"  VecElement + HVA   -> \", ok ? \"ok\" : \"WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  VecElement + HVA   -> \", sprint(showerror, e))\n"
    "  end\n"

    // Empty struct (ignored as arg, singleton on return) + >512B sret struct (1024B).
    "  n += 1\n"
    "  try\n"
    "    m = Module()\n"
    "    Core.eval(m, :(struct _EmptyS end))\n"
    "    Core.eval(m, :(const _Big1024 = NTuple{128, Int64}))\n"
    "    Core.eval(m, :(empty_fn(a::Cint, ::_EmptyS, b::Cint)::Cint = a + b))\n"
    "    Core.eval(m, :(empty_ret()::_EmptyS = _EmptyS()))\n"
    "    Core.eval(m, :(big_fn(x::_Big1024, d::Int64)::_Big1024 = ntuple(i -> x[i] + d, 128)))\n"
    "    fn = Core.eval(m, :(() -> begin\n"
    "      pe1 = @cfunction(empty_fn, Cint, (Cint, _EmptyS, Cint))\n"
    "      pe2 = @cfunction(empty_ret, _EmptyS, ())\n"
    "      pb  = @cfunction(big_fn, _Big1024, (_Big1024, Int64))\n"
    "      r1 = ccall(pe1, Cint, (Cint, _EmptyS, Cint), Cint(19), _EmptyS(), Cint(23))\n"
    "      r2 = ccall(pe2, _EmptyS, ())\n"
    "      inp = ntuple(i -> Int64(i), 128)\n"
    "      rb = ccall(pb, _Big1024, (_Big1024, Int64), inp, Int64(100))\n"
    "      (r1 == Cint(42) && r2 === _EmptyS() && rb[1] == 101 && rb[128] == 228)\n"
    "    end))\n"
    "    ok = Base.invokelatest(fn); f += ok ? 0 : 1\n"
    "    println(stderr, \"  empty + 1024B sret -> \", ok ? \"ok\" : \"WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  empty + 1024B sret -> \", sprint(showerror, e))\n"
    "  end\n"

    // `@cfunction` Ref{T}, Ref{Any}, Tuple{Int,String}, gc_safe callback, where {T} sparam.
    "  n += 1\n"
    "  try\n"
    "    m = Module()\n"
    "    Core.eval(m, :(echo_any(x) = x))\n"
    "    Core.eval(m, :(mk_ref_cb(::Type{T}) where {T} = @cfunction(echo_any, Ref{T}, (Ref{T},))))\n"
    "    Core.eval(m, :(add1_safe(x::Cint)::Cint = x + Cint(1)))\n"
    "    fn = Core.eval(m, Meta.parse(\"\"\"() -> begin\n"
    "      p_last = @cfunction(Base.last, String, (Tuple{Int, String},))\n"
    "      s = \"hello-cfunc\"\n"
    "      r_str = ccall(p_last, Ref{String}, (Tuple{Int, String},), (7, s))\n"
    "      p_any = @cfunction(echo_any, Any, (Ref{Any},))\n"
    "      r_any = ccall(p_any, Any, (Ref{Any},), s)\n"
    "      p_sp = mk_ref_cb(Vector{Int})\n"
    "      v = [1, 2, 3]\n"
    "      r_v = ccall(p_sp, Ref{Vector{Int}}, (Ref{Vector{Int}},), v)\n"
    "      p_safe = @cfunction(add1_safe, Cint, (Cint,))\n"
    "      r_safe = @ccall gc_safe=true \\$p_safe(Cint(41)::Cint)::Cint\n"
    "      (r_str === s && r_any === s && r_v === v && r_safe == Cint(42))\n"
    "    end\"\"\"))\n"
    "    ok = Base.invokelatest(fn); f += ok ? 0 : 1\n"
    "    println(stderr, \"  @cfunction Ref/safe-> \", ok ? \"ok\" : \"WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  @cfunction Ref/safe-> \", sprint(showerror, e))\n"
    "  end\n"

    // Negative / error-reporting cases: each unsupported signature must raise
    // a descriptive error rather than silently corrupting arguments or memory.
    "  n += 1\n"
    "  try\n"
    "    ccall(:jl_get_current_task, Ref{Any}, ())\n"
    "    f += 1; println(stderr, \"  reject Ref{Any}    -> did not throw  WRONG\")\n"
    "  catch e\n"
    "    msg = sprint(showerror, e)\n"
    "    ok = occursin(\"Ref{Any}\", msg); f += ok ? 0 : 1\n"
    "    println(stderr, \"  reject Ref{Any}    -> \", ok ? \"ok\" : msg)\n"
    "  end\n"

    "  n += 1\n"
    "  try\n"
    "    s = \"abc\"\n"
    "    ccall(:memchr, Any, (Ptr{Cvoid}, Cint, Csize_t), pointer(s), Int32('z'), Csize_t(3))\n"
    "    f += 1; println(stderr, \"  reject NULL boxed  -> did not throw  WRONG\")\n"
    "  catch e\n"
    "    msg = sprint(showerror, e)\n"
    "    ok = occursin(\"returned NULL\", msg); f += ok ? 0 : 1\n"
    "    println(stderr, \"  reject NULL boxed  -> \", ok ? \"ok\" : msg)\n"
    "  end\n"

    "  n += 1\n"
    "  try\n"
    "    ccall(:jl_box_int64, String, (Int64,), 7)\n"
    "    f += 1; println(stderr, \"  reject TypeError   -> did not throw  WRONG\")\n"
    "  catch e\n"
    "    ok = e isa TypeError; f += ok ? 0 : 1\n"
    "    println(stderr, \"  reject TypeError   -> \", ok ? \"ok\" : sprint(showerror, e))\n"
    "  end\n"

    "  n += 1\n"
    "  try\n"
    "    m = Module()\n"
    "    Core.eval(m, :(bad_ret(x::Cint) = \"not an int\"))\n"
    "    fn = Core.eval(m, :(() -> begin\n"
    "      p = @cfunction(bad_ret, Cint, (Cint,))\n"
    "      ccall(p, Cint, (Cint,), Cint(1))\n"
    "    end))\n"
    "    Base.invokelatest(fn)\n"
    "    f += 1; println(stderr, \"  @cfunc TypeError   -> did not throw  WRONG\")\n"
    "  catch e\n"
    "    ok = e isa TypeError; f += ok ? 0 : 1\n"
    "    println(stderr, \"  @cfunc TypeError   -> \", ok ? \"ok\" : sprint(showerror, e))\n"
    "  end\n"

    "  n += 1\n"
    "  try\n"
    "    m = Module()\n"
    "    fn = Core.eval(m, :(begin; struct _PtrBox; x::Any; end;\n"
    "                        f() = ccall(:abs, _PtrBox, (Cint,), 1); end))\n"
    "    Base.invokelatest(fn)\n"
    "    f += 1; println(stderr, \"  reject ptr struct  -> did not throw  WRONG\")\n"
    "  catch e\n"
    "    msg = sprint(showerror, e)\n"
    "    ok = occursin(\"cannot contain a reference\", msg); f += ok ? 0 : 1\n"
    "    println(stderr, \"  reject ptr struct  -> \", ok ? \"ok\" : msg)\n"
    "  end\n"

    // A struct with an inline Union field is plain bytes, its storage and
    // selector, and travels by value as codegen passes it (ccall.jl #46786):
    // both members must come back with their selector.
    "  n += 1\n"
    "  try\n"
    "    m = Module()\n"
    "    fn = Core.eval(m, :(begin; struct _UnionBox; x::Union{Int16, NTuple{3, UInt8}}; end;\n"
    "                        f() = begin\n"
    "                          p = @cfunction(identity, _UnionBox, (_UnionBox,))\n"
    "                          a = _UnionBox((0x01, 0x02, 0x03)); b = _UnionBox(Int16(-7))\n"
    "                          (ccall(p, _UnionBox, (_UnionBox,), a) === a &&\n"
    "                           ccall(p, _UnionBox, (_UnionBox,), b) === b)\n"
    "                        end; end))\n"
    "    ok = Base.invokelatest(fn); f += ok ? 0 : 1\n"
    "    println(stderr, \"  inline Union byval-> \", ok ? \"ok\" : \"WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  inline Union byval-> \", sprint(showerror, e))\n"
    "  end\n"

    "  n += 1\n"
    "  try\n"
    "    m = Module()\n"
    "    fn = Core.eval(m, :(begin; mutable struct _AtomBox; @atomic x::Int64; end;\n"
    "                        f() = ccall(:abs, Cint, (_AtomBox,), _AtomBox(1)); end))\n"
    "    Base.invokelatest(fn)\n"
    "    f += 1; println(stderr, \"  reject atomic fld  -> did not throw  WRONG\")\n"
    "  catch e\n"
    "    msg = sprint(showerror, e)\n"
    "    ok = occursin(\"atomic\", msg) || occursin(\"doesn't correspond to a C type\", msg)\n"
    "    f += ok ? 0 : 1\n"
    "    println(stderr, \"  reject atomic fld  -> \", ok ? \"ok\" : msg)\n"
    "  end\n"

    // Named `ccall("llvm.*", llvmcall, ...)` and `ccall("extern <sym>", llvmcall, ...)`
    // intrinsic dispatch (`abi_interpret_llvmcall`).
    "  n += 1\n"
    "  try\n"
    "    r1 = ccall(\"llvm.powi\", llvmcall, Float64, (Float64, Int32), 2.0, Int32(-3))\n"
    "    r2 = ccall(\"llvm.powi.f32.i32\", llvmcall, Float32, (Float32, Int32), 3.0f0, Int32(4))\n"
    "    r3 = ccall(\"llvm.powi.f16.i32\", llvmcall, Float16, (Float16, Int32), Float16(1.5), Int32(2))\n"
    "    r4 = ccall(\"llvm.powi\", llvmcall, Float64, (Float64, Int32), 5.0, Int32(0))\n"
    "    ok = (r1 === 0.125 && r2 === 81.0f0 && r3 === Float16(2.25) && r4 === 1.0)\n"
    "    f += ok ? 0 : 1\n"
    "    println(stderr, \"  llvm.powi f16/32/64-> \", ok ? \"ok\" : \"WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  llvm.powi f16/32/64-> \", sprint(showerror, e))\n"
    "  end\n"

    "  n += 1\n"
    "  try\n"
    "    rfma = ccall(\"llvm.fma.f64\", llvmcall, Float64, (Float64, Float64, Float64),\n"
    "                 1.0 + 2.0^-52, 1.0 - 2.0^-52, -1.0)\n"
    "    rsq  = ccall(\"llvm.sqrt.f16\", llvmcall, Float16, (Float16,), Float16(6.25))\n"
    "    re1  = ccall(\"llvm.roundeven.f64\", llvmcall, Float64, (Float64,), 2.5)\n"
    "    re2  = ccall(\"llvm.roundeven.f64\", llvmcall, Float64, (Float64,), 3.5)\n"
    "    re3  = ccall(\"llvm.roundeven.f64\", llvmcall, Float64, (Float64,), -0.5)\n"
    "    rmn1 = ccall(\"llvm.minimum.f64\", llvmcall, Float64, (Float64, Float64), 0.0, -0.0)\n"
    "    rmn2 = ccall(\"llvm.minimum.f64\", llvmcall, Float64, (Float64, Float64), NaN, 1.0)\n"
    "    rmx1 = ccall(\"llvm.maximum.f64\", llvmcall, Float64, (Float64, Float64), -0.0, 0.0)\n"
    "    rmx2 = ccall(\"llvm.maximum.f64\", llvmcall, Float64, (Float64, Float64), 1.0, NaN)\n"
    "    v2   = (VecElement(1.7f0), VecElement(-1.2f0))\n"
    "    rv   = ccall(\"llvm.floor.v2f32\", llvmcall, NTuple{2, VecElement{Float32}},\n"
    "                 (NTuple{2, VecElement{Float32}},), v2)\n"
    "    ok = (rfma === -2.0^-104 && rsq === Float16(2.5) &&\n"
    "          re1 === 2.0 && re2 === 4.0 && re3 === -0.0 && signbit(re3) &&\n"
    "          rmn1 === -0.0 && signbit(rmn1) && isnan(rmn2) &&\n"
    "          rmx1 === 0.0 && !signbit(rmx1) && isnan(rmx2) &&\n"
    "          rv === (VecElement(1.0f0), VecElement(-2.0f0)))\n"
    "    f += ok ? 0 : 1\n"
    "    println(stderr, \"  llvm FP scalar/vec -> \", ok ? \"ok\" : \"WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  llvm FP scalar/vec -> \", sprint(showerror, e))\n"
    "  end\n"

    "  n += 1\n"
    "  try\n"
    "    x = (VecElement(UInt64(0x0123456789abcdef)), VecElement(UInt64(1)),\n"
    "         VecElement(UInt64(0x8000000000000000)), VecElement(UInt64(0)))\n"
    "    s = (VecElement(UInt64(45)), VecElement(UInt64(45)),\n"
    "         VecElement(UInt64(45)), VecElement(UInt64(45)))\n"
    "    r = ccall(\"llvm.fshl.v4i64\", llvmcall, NTuple{4, VecElement{UInt64}},\n"
    "              (NTuple{4, VecElement{UInt64}}, NTuple{4, VecElement{UInt64}}, NTuple{4, VecElement{UInt64}}),\n"
    "              x, x, s)\n"
    "    ok_v = all(i -> r[i].value === bitrotate(x[i].value, 45), 1:4)\n"
    "    r_shr = ccall(\"llvm.fshr.i32\", llvmcall, UInt32, (UInt32, UInt32, UInt32),\n"
    "                  UInt32(0x12345678), UInt32(0x9abcdef0), UInt32(8))\n"
    "    ok = ok_v && r_shr === UInt32(0x789abcde)\n"
    "    f += ok ? 0 : 1\n"
    "    println(stderr, \"  llvm.fshl/fshr     -> \", ok ? \"ok\" : \"WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  llvm.fshl/fshr     -> \", sprint(showerror, e))\n"
    "  end\n"

    "  n += 1\n"
    "  try\n"
    "    r_bs  = ccall(\"llvm.bswap.i32\", llvmcall, UInt32, (UInt32,), UInt32(0x12345678))\n"
    "    r_br  = ccall(\"llvm.bitreverse.i8\", llvmcall, UInt8, (UInt8,), UInt8(0b11010000))\n"
    "    r_pop = ccall(\"llvm.ctpop.i128\", llvmcall, UInt128, (UInt128,), (UInt128(0xf) << 120) | UInt128(0x7))\n"
    "    r_lz  = ccall(\"llvm.ctlz.i128\", llvmcall, UInt128, (UInt128, Bool), UInt128(1) << 10, false)\n"
    "    r_tz  = ccall(\"llvm.cttz.i128\", llvmcall, UInt128, (UInt128, Bool), UInt128(1) << 70, false)\n"
    "    r_abs = ccall(\"llvm.abs.i32\", llvmcall, Int32, (Int32, Bool), Int32(-42), false)\n"
    "    ok = (r_bs === UInt32(0x78563412) && r_br === UInt8(0b00001011) &&\n"
    "          r_pop === UInt128(7) && r_lz === UInt128(117) && r_tz === UInt128(70) &&\n"
    "          r_abs === Int32(42))\n"
    "    f += ok ? 0 : 1\n"
    "    println(stderr, \"  llvm bit/128b ops  -> \", ok ? \"ok\" : \"WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  llvm bit/128b ops  -> \", sprint(showerror, e))\n"
    "  end\n"

    "  n += 1\n"
    "  try\n"
    "    s1 = ccall(\"llvm.sadd.sat.i8\", llvmcall, Int8, (Int8, Int8), Int8(100), Int8(50))\n"
    "    s2 = ccall(\"llvm.ssub.sat.i8\", llvmcall, Int8, (Int8, Int8), Int8(-100), Int8(50))\n"
    "    s3 = ccall(\"llvm.uadd.sat.i8\", llvmcall, UInt8, (UInt8, UInt8), UInt8(200), UInt8(100))\n"
    "    s4 = ccall(\"llvm.usub.sat.i8\", llvmcall, UInt8, (UInt8, UInt8), UInt8(10), UInt8(20))\n"
    "    o1 = ccall(\"llvm.sadd.with.overflow.i64\", llvmcall, Tuple{Int64, Bool},\n"
    "               (Int64, Int64), typemax(Int64), Int64(1))\n"
    "    o2 = ccall(\"llvm.smul.with.overflow.i128\", llvmcall, Tuple{Int128, Bool},\n"
    "               (Int128, Int128), typemin(Int128), Int128(-1))\n"
    "    o3 = ccall(\"llvm.smul.with.overflow.i128\", llvmcall, Tuple{Int128, Bool},\n"
    "               (Int128, Int128), Int128(1) << 60, Int128(1) << 60)\n"
    "    va = (VecElement(typemin(Int64)), VecElement(Int64(0)),\n"
    "          VecElement(typemax(Int64)), VecElement(typemax(Int64)))\n"
    "    vb = (VecElement(Int64(-1)), VecElement(typemax(Int64)),\n"
    "          VecElement(Int64(-1)), VecElement(Int64(1)))\n"
    "    ov = ccall(\"llvm.sadd.with.overflow\", llvmcall,\n"
    "               Pair{NTuple{4, VecElement{Int64}}, NTuple{4, VecElement{Bool}}},\n"
    "               (NTuple{4, VecElement{Int64}}, NTuple{4, VecElement{Int64}}), va, vb)\n"
    "    ok = (s1 === Int8(127) && s2 === Int8(-128) && s3 === UInt8(255) && s4 === UInt8(0) &&\n"
    "          o1 === (typemin(Int64), true) && o2 === (typemin(Int128), true) &&\n"
    "          o3 === (Int128(1) << 120, false) &&\n"
    "          ov === ((VecElement(typemax(Int64)), VecElement(typemax(Int64)),\n"
    "                   VecElement(typemax(Int64) - 1), VecElement(typemin(Int64))) =>\n"
    "                  (VecElement(true), VecElement(false), VecElement(false), VecElement(true))))\n"
    "    f += ok ? 0 : 1\n"
    "    println(stderr, \"  llvm sat/overflow  -> \", ok ? \"ok\" : \"WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  llvm sat/overflow  -> \", sprint(showerror, e))\n"
    "  end\n"

    "  n += 1\n"
    "  try\n"
    "    b1 = zeros(UInt8, 16)\n"
    "    b2 = zeros(UInt8, 16)\n"
    "    ccall(\"llvm.memset.p0.i64\", llvmcall, Cvoid, (Ptr{UInt8}, UInt8, Int64, Bool), b1, 0xab, Int64(8), false)\n"
    "    ccall(\"llvm.memcpy.p0.p0.i64\", llvmcall, Cvoid, (Ptr{UInt8}, Ptr{UInt8}, Int64, Bool), b2, b1, Int64(8), false)\n"
    "    b2[1] = 0x11; b2[2] = 0x22; b2[3] = 0x33\n"
    "    GC.@preserve b2 ccall(\"llvm.memmove.p0.p0.i64\", llvmcall, Cvoid, (Ptr{UInt8}, Ptr{UInt8}, Int64, Bool),\n"
    "                          pointer(b2) + 1, pointer(b2), Int64(3), false)\n"
    "    ccall(\"llvm.assume\", llvmcall, Cvoid, (Bool,), true)\n"
    "    ex1 = ccall(\"llvm.expect.i1\", llvmcall, Bool, (Bool, Bool), true, false)\n"
    "    ex2 = ccall(\"llvm.expect.i64\", llvmcall, Int64, (Int64, Int64), Int64(99), Int64(0))\n"
    "    ea  = ccall(\"extern abs\", llvmcall, Cint, (Cint,), Cint(-13))\n"
    "    ok = (all(==(0xab), b1[1:8]) && all(==(0x00), b1[9:16]) &&\n"
    "          b2[1:4] == UInt8[0x11, 0x11, 0x22, 0x33] && b2[8] == 0xab && b2[9] == 0x00 &&\n"
    "          ex1 === true && ex2 === Int64(99) && ea === Cint(13))\n"
    "    f += ok ? 0 : 1\n"
    "    println(stderr, \"  llvm mem/extern    -> \", ok ? \"ok\" : \"WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  llvm mem/extern    -> \", sprint(showerror, e))\n"
    "  end\n"

    "  n += 1\n"
    "  try\n"
    "    ok_unk = false\n"
    "    try\n"
    "      ccall(\"llvm.x86.sse2.pause\", llvmcall, Cvoid, ())\n"
    "    catch e\n"
    "      ok_unk = occursin(\"llvm.x86.sse2.pause\", sprint(showerror, e))\n"
    "    end\n"
    "    ok_suf = false\n"
    "    try\n"
    "      ccall(\"llvm.floor.f64\", llvmcall, Float32, (Float32,), 1.0f0)\n"
    "    catch\n"
    "      ok_suf = true\n"
    "    end\n"
    "    ok_ext = false\n"
    "    try\n"
    "      ccall(\"extern llvm.floor\", llvmcall, Float64, (Float64,), 0.0)\n"
    "    catch\n"
    "      ok_ext = true\n"
    "    end\n"
    "    ok = ok_unk && ok_suf && ok_ext\n"
    "    f += ok ? 0 : 1\n"
    "    println(stderr, \"  reject bad llvmcall-> \", ok ? \"ok\" : \"WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  reject bad llvmcall-> \", sprint(showerror, e))\n"
    "  end\n"

    "  println(stderr, \"julia_ios_ccall_selftest: \", n - f, \"/\", n, \" cases passed\")\n"
    "  f\n"
    "end";

int julia_ios_ccall_selftest(void)
{
    jl_value_t *res = jl_eval_string(ccall_selftest_src);
    if (jl_exception_occurred() || res == NULL) {
        report_julia_exception("julia_ios_ccall_selftest");
        return -1;
    }
    return (int)jl_unbox_long(res);
}

void julia_ios_atexit(void)
{
    jl_atexit_hook(0);
}
