// A command-line embedder for the iOS simulator, so CI can *run* the port
// instead of only compiling it.
//
// `xcrun simctl spawn` runs a plain Mach-O built for the simulator platform,
// with no app bundle and no Xcode project, which makes this the cheapest way
// to execute a real iOS-targeted libjulia + sysimage.  It calls the same
// embedding API an app would (contrib/ios/julia_ios_init.h) and exits non-zero
// on the first failure, so the CI step's status is the result.
//
// Build (see .github/workflows/ios.yml for the invocation CI uses):
//
//   xcrun --sdk iphonesimulator clang -arch arm64 \
//         -mios-simulator-version-min=16.4 \
//         -F <install>/Frameworks -framework Julia \
//         -Wl,-rpath,<install>/Frameworks \
//         contrib/ios/simulator-selftest.c -o selftest
//   xcrun simctl spawn booted ./selftest <install>/Frameworks/Julia.framework <resources> <depot>
//
// What running here does and does not prove is worth being precise about.
// The simulator defines TARGET_OS_IPHONE, so `_OS_IOS_` is on and the
// genuinely iOS-only code paths execute: the libffi ccall interpreter
// (src/interpreter-ccall.c), the sysctl-based CPU detection and the sysimage
// target match it feeds (src/processor_arm.cpp), the framework fallback in
// dlopen (src/dlload.c), Accelerate forwarding, and every JLL path
// computation.  What it cannot show is anything whose cause is a device
// *restriction* rather than iOS code: the simulator runs under macOS rules,
// so the JIT works, `fork`/`exec` succeed, and the bundle is writable.  A
// green run here means the port loads and computes correctly; it does not
// mean the app will run on a phone.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "julia_ios_init.h"

// Same lookup as julia_ios_init.c — see the comment there.
#if defined(__has_include)
#  if __has_include(<julia.h>)
#    include <julia.h>
#  elif __has_include(<Julia/julia/julia.h>)
#    include <Julia/julia/julia.h>
#  elif __has_include(<Julia/Julia.h>)
#    include <Julia/Julia.h>
#  else
#    error "julia.h not found - embed Julia.xcframework or add Headers/julia to HEADER_SEARCH_PATHS"
#  endif
#else
#  include <julia.h>
#endif

static int fail(const char *what)
{
    fprintf(stderr, "simulator-selftest: FAILED: %s\n", what);
    return 1;
}

static void report_exception(const char *what)
{
    JL_STREAM *out = jl_stderr_stream();
    jl_value_t *exc = jl_exception_occurred();
    if (exc == NULL) {
        jl_printf(out, "simulator-selftest: %s failed without raising\n", what);
        return;
    }
    jl_printf(out, "simulator-selftest: %s raised ", what);
    jl_static_show(out, exc);
    jl_printf(out, "\n");
}

// Runtime checks that run in interpreter mode (and in codegen-stub mode
// without libjulia-codegen / libLLVM): verify USE_GPL_LIBS=0 + SuiteSparse_jll,
// Zlib/Zstd framework loading, LinearAlgebra BLAS/LAPACK, and init env defaults.
// Expects SuiteSparse_jll, Zlib_jll, Zstd_jll, LinearAlgebra, Libdl to be
// loaded in Main beforehand (top-level `using`, so world ages are current and
// no closures are needed under the interpreter).
static const char *runtime_selftest_src =
    "let f = 0, n = 0\n"
    "  n += 1\n"
    "  try\n"
    "    ok = Base.IOS === true && Base.USE_GPL_LIBS === false\n"
    "    f += ok ? 0 : 1\n"
    "    println(stderr, \"  Base.IOS && !USE_GPL_LIBS  -> \", ok ? \"ok\" : \"WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  Base.IOS && !USE_GPL_LIBS  -> \", sprint(showerror, e))\n"
    "  end\n"

    "  n += 1\n"
    "  try\n"
    "    ok = get(ENV, \"JULIA_PKG_OFFLINE\", \"\") == \"true\" &&\n"
    "         get(ENV, \"JULIA_PKG_PRECOMPILE_AUTO\", \"\") == \"0\"\n"
    "    f += ok ? 0 : 1\n"
    "    println(stderr, \"  init env defaults          -> \", ok ? \"ok\" : \"WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  init env defaults          -> \", sprint(showerror, e))\n"
    "  end\n"

    "  n += 1\n"
    "  try\n"
    "    ok = !isempty(SuiteSparse_jll.libamd_path) &&\n"
    "         !isempty(SuiteSparse_jll.libklu_path) &&\n"
    "         !isempty(SuiteSparse_jll.libsuitesparseconfig_path) &&\n"
    "         Libdl.dlopen(\"libcholmod\"; throw_error=false) === nothing &&\n"
    "         Libdl.dlopen(\"libumfpack\"; throw_error=false) === nothing\n"
    "    f += ok ? 0 : 1\n"
    "    println(stderr, \"  SuiteSparse_jll (no GPL)   -> \", ok ? \"ok\" : \"WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  SuiteSparse_jll (no GPL)   -> \", sprint(showerror, e))\n"
    "  end\n"

    "  n += 1\n"
    "  try\n"
    "    zv = unsafe_string(ccall((:zlibVersion, Zlib_jll.libz), Cstring, ()))\n"
    "    sv = ccall((:ZSTD_versionNumber, Zstd_jll.libzstd), Cuint, ())\n"
    "    ok = !isempty(zv) && sv > 0\n"
    "    f += ok ? 0 : 1\n"
    "    println(stderr, \"  Zlib_jll + Zstd_jll        -> zlib=\", zv, \" zstd=\", sv,\n"
    "            ok ? \"\" : \"  WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  Zlib_jll + Zstd_jll        -> \", sprint(showerror, e))\n"
    "  end\n"

    "  n += 1\n"
    "  try\n"
    "    A = [4.0 3.0; 6.0 3.0]\n"
    "    B = A * A\n"
    "    F = LinearAlgebra.lu(A)\n"
    "    ok = B == [34.0 21.0; 42.0 27.0] && isapprox(F.L * F.U, A[F.p, :])\n"
    "    f += ok ? 0 : 1\n"
    "    println(stderr, \"  LinearAlgebra BLAS+LAPACK  -> \", ok ? \"ok\" : \"WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  LinearAlgebra BLAS+LAPACK  -> \", sprint(showerror, e))\n"
    "  end\n"

    "  n += 1\n"
    "  try\n"
    "    feats = ccall((:git_libgit2_features, LibGit2_jll.libgit2), Cint, ())\n"
    "    ok = (feats & Cint(2)) != 0 && (feats & Cint(4)) != 0\n"
    "    f += ok ? 0 : 1\n"
    "    println(stderr, \"  LibGit2_jll HTTPS+SSH      -> features=\", feats,\n"
    "            ok ? \"\" : \"  WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  LibGit2_jll HTTPS+SSH      -> \", sprint(showerror, e))\n"
    "  end\n"

    "  n += 1\n"
    "  try\n"
    "    h = Libdl.dlopen(\"libjulia-internal\"; throw_error=false)\n"
    "    ok = h !== nothing\n"
    "    f += ok ? 0 : 1\n"
    "    println(stderr, \"  dlopen framework fallback  -> \", ok ? \"ok\" : \"WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  dlopen framework fallback  -> \", sprint(showerror, e))\n"
    "  end\n"

    "  println(stderr, \"simulator-selftest runtime: \", n - f, \"/\", n, \" checks passed\")\n"
    "  f\n"
    "end";

// Exercises Pkg.PlatformEngines in-process gzip + zstd decompression inside the
// iOS simulator (requires JIT when Pkg/Downloads is loaded from source).
// Expects `using Pkg` to have run at top level beforehand.
static const char *pkg_decompress_selftest_src =
    "let\n"
    "  PE = Pkg.PlatformEngines\n"
    "  PE.can_spawn() && error(\"expected can_spawn() == false on iOS\")\n"
    "  gz = UInt8[0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x03,\n"
    "             0xcb, 0x48, 0xcd, 0xc9, 0xc9, 0x57, 0xc8, 0xcc, 0x2f, 0x56,\n"
    "             0x48, 0xaf, 0xca, 0x2c, 0xe0, 0x02, 0x00, 0x4f, 0x89, 0x21,\n"
    "             0xe3, 0x0f, 0x00, 0x00, 0x00]\n"
    "  zst = UInt8[0x28, 0xb5, 0x2f, 0xfd, 0x20, 0x0f, 0x79, 0x00, 0x00, 0x68,\n"
    "              0x65, 0x6c, 0x6c, 0x6f, 0x20, 0x69, 0x6f, 0x73, 0x20, 0x7a,\n"
    "              0x73, 0x74, 0x64, 0x0a]\n"
    "  tmp = mktempdir()\n"
    "  gzp = joinpath(tmp, \"t.gz\"); write(gzp, vcat(gz, gz))\n"
    "  zstp = joinpath(tmp, \"t.zst\"); write(zstp, vcat(zst, zst))\n"
    "  xzp = joinpath(tmp, \"t.xz\"); write(xzp, UInt8[0xfd, 0x37, 0x7a, 0x58, 0x5a, 0x00, 0x00])\n"
    "  PE.detect_archive_format(gzp) == \"gzip\" || error(\"gzip format not detected\")\n"
    "  PE.detect_archive_format(zstp) == \"zstd\" || error(\"zstd format not detected\")\n"
    "  s_gz = String(PE.open_tarball(read, gzp))\n"
    "  s_gz == \"hello ios gzip\\nhello ios gzip\\n\" || error(\"bad gzip output: $(repr(s_gz))\")\n"
    "  s_zst = String(PE.open_tarball(read, zstp))\n"
    "  s_zst == \"hello ios zstd\\nhello ios zstd\\n\" || error(\"bad zstd output: $(repr(s_zst))\")\n"
    "  xz_rejected = try\n"
    "    PE.open_tarball(read, xzp)\n"
    "    false\n"
    "  catch e\n"
    "    occursin(\"xz archive\", sprint(showerror, e))\n"
    "  end\n"
    "  xz_rejected || error(\"expected xz archive to be refused by name\")\n"
    "  println(stderr, \"simulator-selftest pkg-decompress: gzip + zstd + xz-refusal OK\")\n"
    "  0\n"
    "end";

int main(int argc, char **argv)
{
    int pkg_decompress = 0;
    int default_mode = 0;
    int argi = 1;
    if (argi < argc && strcmp(argv[argi], "--pkg-decompress") == 0) {
        pkg_decompress = 1;
        argi++;
    }
    else if (argi < argc && strcmp(argv[argi], "--default-mode") == 0) {
        default_mode = 1;
        argi++;
    }
    if (argc - argi < 2) {
        fprintf(stderr,
                "usage: %s [--pkg-decompress|--default-mode] <Julia.framework-path> <resources-dir> [writable-depot]\n",
                argv[0]);
        return 2;
    }
    const char *framework = argv[argi];
    const char *resources = argv[argi + 1];
    const char *depot     = (argc - argi > 2) ? argv[argi + 2] : NULL;

    if (pkg_decompress) {
        julia_ios_enable_jit();
    }
    else if (!default_mode) {
        // Mirrors an app launching on a device: the interpreter is the only
        // execution mode a device has, so select it here too rather than letting
        // the simulator's working JIT paper over a method the bake missed.
        julia_ios_set_interpreter_fallback();
    }

    if (julia_ios_init_with_paths(framework, resources, depot) != 0)
        return fail("julia_ios_init_with_paths");

    printf("simulator-selftest: runtime initialized\n");
    fflush(stdout);

    int rc = 0;

    if (pkg_decompress) {
        jl_eval_string("using Pkg");
        if (jl_exception_occurred()) {
            report_exception("using Pkg");
            rc = fail("using Pkg");
        }
        else {
            jl_value_t *res = jl_eval_string(pkg_decompress_selftest_src);
            if (jl_exception_occurred() || res == NULL || jl_unbox_long(res) != 0) {
                report_exception("pkg_decompress_selftest");
                rc = fail("pkg_decompress_selftest");
            }
        }
    }
    else {
        if (default_mode) {
            jl_value_t *ce = jl_eval_string("Base.JLOptions().compile_enabled == 3");
            if (jl_exception_occurred() || ce == NULL || !jl_unbox_bool(ce)) {
                fprintf(stderr,
                        "simulator-selftest: expected compile_enabled==3 (min) in --default-mode without codegen\n");
                rc = fail("default_mode compile_enabled check");
            }
        }
        // Which library ended up behind each BLAS/LAPACK symbol.  Informational:
        // Accelerate is present in the simulator, but a failure to forward it is
        // a warning on device rather than a fatal error, so it is not fatal here.
        if (julia_ios_blas_report() != 0)
            fprintf(stderr, "simulator-selftest: WARNING: BLAS report raised\n");

        // The real test.  Every case is a `ccall` executed by the interpreter
        // through libffi, which is the part of this port with no equivalent
        // upstream and the part a host build cannot compile at all.  The return
        // is a failure count, or negative if the check could not run at all.
        int failures = julia_ios_ccall_selftest();
        if (failures != 0) {
            fprintf(stderr, "simulator-selftest: ccall self-test reported %d\n", failures);
            rc = fail("julia_ios_ccall_selftest");
        }

        jl_eval_string("using SuiteSparse_jll, Zlib_jll, Zstd_jll, LibGit2_jll, LinearAlgebra, Libdl");
        if (jl_exception_occurred()) {
            report_exception("loading runtime stdlibs");
            rc = fail("loading runtime stdlibs");
        }
        else {
            jl_value_t *rt_res = jl_eval_string(runtime_selftest_src);
            if (jl_exception_occurred() || rt_res == NULL || jl_unbox_long(rt_res) != 0) {
                if (jl_exception_occurred())
                    report_exception("runtime_selftest");
                rc = fail("runtime_selftest");
            }
        }
    }

    julia_ios_atexit();

    if (rc == 0)
        printf("simulator-selftest: OK\n");
    return rc;
}
