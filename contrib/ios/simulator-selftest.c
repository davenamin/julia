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
// genuinely iOS-only code paths execute: the Apple ARM64 ccall/@cfunction
// interpreter (src/interpreter-ccall.c), the sysctl-based CPU detection and
// the sysimage target match it feeds (src/processor_arm.cpp), the framework
// fallback in dlopen (src/dlload.c), Accelerate forwarding, and every JLL path
// computation.  What it cannot show is anything whose cause is a device
// *restriction* rather than iOS code: the simulator runs under macOS rules,
// so the JIT works, `fork`/`exec` succeed, and the bundle is writable.  A
// green run here means the port loads and computes correctly; it does not
// mean the app will run on a phone.

#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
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

#if defined(__APPLE__) && defined(__aarch64__)
// Real Apple Clang-compiled ARM64 C ABI callees and callers.  Testing
// interpreted `ccall` and `@cfunction` directly against Xcode Clang proves
// exact agreement with DarwinPCS on Float16, Int128 odd-reg/spill, NEON
// vectors/HVAs, mixed fixed stack packing, Apple varargs, empty structs,
// >512B sret, and foreign pthread adoption.

typedef struct { _Float16 a, b, c; } abi_hfa3f16_t;
typedef struct { float a, b; } abi_hfa2f32_t;
typedef struct { float a, b, c; } abi_hfa3f32_t;
typedef struct { int8_t a, b; } abi_small2_t;
typedef struct { int32_t a, b, c; } abi_small12_t;
typedef struct {} abi_empty_t;
typedef float abi_v2f32_t __attribute__((vector_size(8)));
typedef float abi_v4f32_t __attribute__((vector_size(16)));
typedef struct { abi_v4f32_t a, b; } abi_hva2v4_t;
typedef struct { int64_t data[128]; } abi_big1024_t;

static _Float16 abi_f16_add(_Float16 a, _Float16 b)
{
    return a + b;
}

static abi_hfa3f16_t abi_f16_hfa(abi_hfa3f16_t h)
{
    abi_hfa3f16_t out = { h.c, h.a + h.b, h.b * (_Float16)2.0 };
    return out;
}

static __int128 abi_i128_odd_and_spill(int64_t a0, __int128 odd_x12,
                                       int64_t a3, int64_t a4, int64_t a5,
                                       int64_t a6, int64_t a7,
                                       int8_t s0, __int128 stack_i128)
{
    return odd_x12 + stack_i128 + (__int128)(a0 + a3 + a4 + a5 + a6 + a7 + s0);
}

static __int128 abi_i128_reg7_spill(int64_t a0, int64_t a1, int64_t a2,
                                    int64_t a3, int64_t a4, int64_t a5,
                                    int64_t a6, __int128 spill, int8_t next)
{
    return spill + (__int128)(a0 + a1 + a2 + a3 + a4 + a5 + a6 + next);
}

static abi_v2f32_t abi_vec64_add(abi_v2f32_t a, abi_v2f32_t b)
{
    return a + b;
}

static abi_v4f32_t abi_vec128_add(abi_v4f32_t a, abi_v4f32_t b)
{
    return a + b;
}

static abi_v4f32_t abi_hva_sum(abi_hva2v4_t h)
{
    return h.a + h.b;
}

static double abi_mixed_stack(
    int64_t x0, int64_t x1, int64_t x2, int64_t x3,
    int64_t x4, int64_t x5, int64_t x6, int64_t x7,
    double d0, double d1, double d2, double d3,
    double d4, double d5, double d6, double d7,
    int8_t c0, abi_hfa3f16_t h1, int8_t c1, abi_small2_t s2,
    int8_t c2, abi_hfa2f32_t h2, int8_t c3, abi_small12_t s12, int8_t c4)
{
    double sum = (double)(x0 + x1 + x2 + x3 + x4 + x5 + x6 + x7);
    sum += d0 + d1 + d2 + d3 + d4 + d5 + d6 + d7;
    sum += (double)(c0 + c1 + c2 + c3 + c4);
    sum += (double)h1.a + (double)h1.b + (double)h1.c;
    sum += (double)(s2.a + s2.b);
    sum += (double)h2.a + (double)h2.b;
    sum += (double)(s12.a + s12.b + s12.c);
    return sum;
}

static int abi_empty_struct(int a, abi_empty_t e, int b)
{
    (void)e;
    return a * 10 + b;
}

static abi_big1024_t abi_big_sret(abi_big1024_t in, int64_t delta)
{
    abi_big1024_t out;
    for (int i = 0; i < 128; i++)
        out.data[i] = in.data[i] + delta;
    return out;
}

static double abi_varargs_mix(int tag, ...)
{
    va_list ap;
    va_start(ap, tag);
    double promoted_f16 = va_arg(ap, double);
    __int128 i128 = va_arg(ap, __int128);
    abi_hfa3f32_t hfa = va_arg(ap, abi_hfa3f32_t);
    va_end(ap);
    return (double)tag + promoted_f16 + (double)(int64_t)i128 +
           (double)(int64_t)(i128 >> 64) + (double)(hfa.a + hfa.b + hfa.c);
}

typedef double (*cb_mixed_t)(
    int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t,
    double, double, double, double, double, double, double, double,
    int8_t, abi_hfa3f16_t, int8_t, abi_small2_t,
    int8_t, abi_hfa2f32_t, int8_t, abi_small12_t, int8_t);
typedef abi_big1024_t (*cb_big_t)(abi_big1024_t, int64_t);
typedef __int128 (*cb_i128_t)(int64_t, __int128, int8_t);
typedef abi_hfa3f16_t (*cb_hfa16_t)(abi_hfa3f16_t);
typedef abi_v4f32_t (*cb_v4_t)(abi_hva2v4_t);
typedef int8_t (*cb_i8_t)(int8_t);

static int abi_call_julia_callbacks(cb_mixed_t f_mixed, cb_big_t f_big,
                                    cb_i128_t f_i128, cb_hfa16_t f_hfa16,
                                    cb_v4_t f_v4, cb_i8_t f_i8)
{
    abi_hfa3f16_t h1 = { (_Float16)1.5, (_Float16)2.5, (_Float16)4.0 };
    abi_small2_t s2 = { -3, 10 };
    abi_hfa2f32_t h2 = { 0.5f, 1.5f };
    abi_small12_t s12 = { 100, 200, 300 };
    double r_mixed = f_mixed(1, 2, 3, 4, 5, 6, 7, 8,
                             0.25, 0.25, 0.25, 0.25, 0.5, 0.5, 0.5, 0.5,
                             -1, h1, 2, s2, -3, h2, 4, s12, -5);
    // Expected: 36 + 3 + (-3) + 8 + 7 + 2 + 600 = 653.0
    if (r_mixed != 653.0)
        return 1;

    abi_big1024_t inp;
    for (int i = 0; i < 128; i++)
        inp.data[i] = (int64_t)(i + 1);
    abi_big1024_t rb = f_big(inp, 50);
    if (rb.data[0] != 51 || rb.data[127] != 178)
        return 2;

    __int128 big = ((__int128)0x200000003LL << 64) | (unsigned long long)0x400000005ULL;
    __int128 r128 = f_i128(10, big, -4);
    if (r128 != big + 6)
        return 3;

    abi_hfa3f16_t rh = f_hfa16(h1);
    if (rh.a != (_Float16)4.0 || rh.b != (_Float16)4.0 || rh.c != (_Float16)5.0)
        return 4;

    abi_hva2v4_t hv = { { 1.0f, 2.0f, 3.0f, 4.0f }, { 10.0f, 20.0f, 30.0f, 40.0f } };
    abi_v4f32_t rv = f_v4(hv);
    if (rv[0] != 11.0f || rv[1] != 22.0f || rv[2] != 33.0f || rv[3] != 44.0f)
        return 5;

    // Verify negative int8 return is properly sign-extended in w0/x0.
    int signed_val = (int)f_i8(-5);
    if (signed_val != -10)
        return 6;

    return 0;
}

typedef struct {
    int (*cb)(int);
    int arg;
    int result;
} foreign_thread_ctx_t;

static void *foreign_thread_entry(void *p)
{
    foreign_thread_ctx_t *ctx = (foreign_thread_ctx_t*)p;
    ctx->result = ctx->cb(ctx->arg);
    return NULL;
}

static int abi_call_on_foreign_pthread(int (*cb)(int), int arg)
{
    foreign_thread_ctx_t ctx = { cb, arg, 0 };
    pthread_t th;
    if (pthread_create(&th, NULL, foreign_thread_entry, &ctx) != 0)
        return -9999;
    pthread_join(th, NULL);
    return ctx.result;
}

static int run_arm64_clang_abi_selftest(void)
{
    char src[8192];
    int n = snprintf(src, sizeof(src),
        "let m = Module()\n"
        "  Core.eval(m, :(begin\n"
        "    struct HFA3f16; a::Float16; b::Float16; c::Float16; end\n"
        "    struct HFA2f32; a::Float32; b::Float32; end\n"
        "    struct HFA3f32; a::Float32; b::Float32; c::Float32; end\n"
        "    struct Small2; a::Int8; b::Int8; end\n"
        "    struct Small12; a::Int32; b::Int32; c::Int32; end\n"
        "    struct EmptyS end\n"
        "    const V2f32 = NTuple{2, VecElement{Float32}}\n"
        "    const V4f32 = NTuple{4, VecElement{Float32}}\n"
        "    const Big1024 = NTuple{128, Int64}\n"
        "    cb_mixed(x0::Int64, x1::Int64, x2::Int64, x3::Int64,\n"
        "             x4::Int64, x5::Int64, x6::Int64, x7::Int64,\n"
        "             d0::Float64, d1::Float64, d2::Float64, d3::Float64,\n"
        "             d4::Float64, d5::Float64, d6::Float64, d7::Float64,\n"
        "             c0::Int8, h1::HFA3f16, c1::Int8, s2::Small2,\n"
        "             c2::Int8, h2::HFA2f32, c3::Int8, s12::Small12, c4::Int8)::Float64 =\n"
        "        Float64(x0+x1+x2+x3+x4+x5+x6+x7) + (d0+d1+d2+d3+d4+d5+d6+d7) +\n"
        "        Float64(Int(c0)+Int(c1)+Int(c2)+Int(c3)+Int(c4)) +\n"
        "        Float64(h1.a) + Float64(h1.b) + Float64(h1.c) +\n"
        "        Float64(Int(s2.a)+Int(s2.b)) + Float64(h2.a) + Float64(h2.b) +\n"
        "        Float64(Int(s12.a)+Int(s12.b)+Int(s12.c))\n"
        "    cb_big(x::Big1024, d::Int64)::Big1024 = ntuple(i -> x[i] + d, 128)\n"
        "    cb_i128(a::Int64, b::Int128, c::Int8)::Int128 = b + Int128(a + Int(c))\n"
        "    cb_hfa16(h::HFA3f16)::HFA3f16 = HFA3f16(h.c, h.a + h.b, h.b * Float16(2))\n"
        "    cb_v4(h::Tuple{V4f32, V4f32})::V4f32 = ntuple(i -> VecElement(h[1][i].value + h[2][i].value), 4)\n"
        "    cb_i8(x::Int8)::Int8 = Int8(x * Int8(2))\n"
        "    cb_thread(x::Cint)::Cint = x * Cint(3) + Cint(1)\n"
        "  end))\n"
        "  fn = Core.eval(m, Meta.parse(\"\"\"(p_f16, p_hfa16, p_i128_odd, p_i128_r7, p_v2, p_v4, p_hva,\n"
        "                       p_mixed, p_empty, p_big, p_va, p_cbs, p_pth) -> begin\n"
        "    f = 0; n = 0\n"
        "    n += 1; ok = ccall(p_f16, Float16, (Float16, Float16), Float16(1.5), Float16(2.25)) === Float16(3.75); f += ok ? 0 : 1\n"
        "    println(stderr, \"  clang f16_add      -> \", ok ? \"ok\" : \"WRONG\")\n"
        "    n += 1; ok = ccall(p_hfa16, HFA3f16, (HFA3f16,), HFA3f16(Float16(1.0), Float16(2.0), Float16(4.5))) === HFA3f16(Float16(4.5), Float16(3.0), Float16(4.0)); f += ok ? 0 : 1\n"
        "    println(stderr, \"  clang f16_hfa      -> \", ok ? \"ok\" : \"WRONG\")\n"
        "    big1 = (Int128(0x11223344) << 64) | Int128(0x55667788)\n"
        "    big2 = (Int128(0x01020304) << 64) | Int128(0x05060708)\n"
        "    n += 1; ok = ccall(p_i128_odd, Int128, (Int64, Int128, Int64, Int64, Int64, Int64, Int64, Int8, Int128),\n"
        "                       1, big1, 2, 3, 4, 5, 6, Int8(-10), big2) === big1 + big2 + Int128(11); f += ok ? 0 : 1\n"
        "    println(stderr, \"  clang i128 odd+stk -> \", ok ? \"ok\" : \"WRONG\")\n"
        "    n += 1; ok = ccall(p_i128_r7, Int128, (Int64, Int64, Int64, Int64, Int64, Int64, Int64, Int128, Int8),\n"
        "                       1, 2, 3, 4, 5, 6, 7, big1, Int8(-8)) === big1 + Int128(20); f += ok ? 0 : 1\n"
        "    println(stderr, \"  clang i128 reg7    -> \", ok ? \"ok\" : \"WRONG\")\n"
        "    n += 1; ok = ccall(p_v2, V2f32, (V2f32, V2f32), (VecElement(1.0f0), VecElement(2.0f0)), (VecElement(3.5f0), VecElement(4.5f0))) === (VecElement(4.5f0), VecElement(6.5f0)); f += ok ? 0 : 1\n"
        "    println(stderr, \"  clang vec64        -> \", ok ? \"ok\" : \"WRONG\")\n"
        "    a4 = (VecElement(1.0f0), VecElement(2.0f0), VecElement(3.0f0), VecElement(4.0f0))\n"
        "    b4 = (VecElement(10.0f0), VecElement(20.0f0), VecElement(30.0f0), VecElement(40.0f0))\n"
        "    e4 = (VecElement(11.0f0), VecElement(22.0f0), VecElement(33.0f0), VecElement(44.0f0))\n"
        "    n += 1; ok = ccall(p_v4, V4f32, (V4f32, V4f32), a4, b4) === e4 && ccall(p_hva, V4f32, (Tuple{V4f32, V4f32},), (a4, b4)) === e4; f += ok ? 0 : 1\n"
        "    println(stderr, \"  clang vec128+HVA   -> \", ok ? \"ok\" : \"WRONG\")\n"
        "    n += 1; rm = ccall(p_mixed, Float64,\n"
        "                       (Int64, Int64, Int64, Int64, Int64, Int64, Int64, Int64,\n"
        "                        Float64, Float64, Float64, Float64, Float64, Float64, Float64, Float64,\n"
        "                        Int8, HFA3f16, Int8, Small2, Int8, HFA2f32, Int8, Small12, Int8),\n"
        "                       1, 2, 3, 4, 5, 6, 7, 8, 0.25, 0.25, 0.25, 0.25, 0.5, 0.5, 0.5, 0.5,\n"
        "                       Int8(-1), HFA3f16(Float16(1.5), Float16(2.5), Float16(4.0)), Int8(2),\n"
        "                       Small2(Int8(-3), Int8(10)), Int8(-3), HFA2f32(0.5f0, 1.5f0),\n"
        "                       Int8(4), Small12(Int32(100), Int32(200), Int32(300)), Int8(-5))\n"
        "    ok = rm == 653.0; f += ok ? 0 : 1\n"
        "    println(stderr, \"  clang mixed stack  -> \", rm, ok ? \"\" : \"  WRONG\")\n"
        "    n += 1; ok = ccall(p_empty, Cint, (Cint, EmptyS, Cint), Cint(4), EmptyS(), Cint(2)) == Cint(42); f += ok ? 0 : 1\n"
        "    println(stderr, \"  clang empty struct -> \", ok ? \"ok\" : \"WRONG\")\n"
        "    inp = ntuple(i -> Int64(i), 128)\n"
        "    n += 1; rb = ccall(p_big, Big1024, (Big1024, Int64), inp, Int64(50)); ok = rb[1] == 51 && rb[128] == 178; f += ok ? 0 : 1\n"
        "    println(stderr, \"  clang 1024B sret   -> \", ok ? \"ok\" : \"WRONG\")\n"
        "    va_i128 = (Int128(3) << 64) | Int128(7)\n"
        "    n += 1; rv = @ccall \\$p_va(Cint(10)::Cint; Float16(2.5)::Float16, va_i128::Int128, HFA3f32(1.0f0, 2.0f0, 3.0f0)::HFA3f32)::Float64\n"
        "    ok = rv == 28.5; f += ok ? 0 : 1\n"
        "    println(stderr, \"  clang varargs f16  -> \", rv, ok ? \"\" : \"  WRONG\")\n"
        "    cm = @cfunction(cb_mixed, Float64,\n"
        "                    (Int64, Int64, Int64, Int64, Int64, Int64, Int64, Int64,\n"
        "                     Float64, Float64, Float64, Float64, Float64, Float64, Float64, Float64,\n"
        "                     Int8, HFA3f16, Int8, Small2, Int8, HFA2f32, Int8, Small12, Int8))\n"
        "    cb = @cfunction(cb_big, Big1024, (Big1024, Int64))\n"
        "    ci = @cfunction(cb_i128, Int128, (Int64, Int128, Int8))\n"
        "    ch = @cfunction(cb_hfa16, HFA3f16, (HFA3f16,))\n"
        "    cv = @cfunction(cb_v4, V4f32, (Tuple{V4f32, V4f32},))\n"
        "    c8 = @cfunction(cb_i8, Int8, (Int8,))\n"
        "    n += 1; rc_cb = ccall(p_cbs, Cint, (Ptr{Cvoid}, Ptr{Cvoid}, Ptr{Cvoid}, Ptr{Cvoid}, Ptr{Cvoid}, Ptr{Cvoid}),\n"
        "                          cm, cb, ci, ch, cv, c8)\n"
        "    ok = rc_cb == Cint(0); f += ok ? 0 : 1\n"
        "    println(stderr, \"  clang->@cfunction  -> rc=\", rc_cb, ok ? \"\" : \"  WRONG\")\n"
        "    ct = @cfunction(cb_thread, Cint, (Cint,))\n"
        "    n += 1; rt = @ccall gc_safe=true \\$p_pth(ct::Ptr{Cvoid}, Cint(13)::Cint)::Cint\n"
        "    ok = rt == Cint(40); f += ok ? 0 : 1\n"
        "    println(stderr, \"  pthread @cfunction -> \", rt, ok ? \"\" : \"  WRONG\")\n"
        "    println(stderr, \"simulator-selftest clang-abi: \", n - f, \"/\", n, \" checks passed\")\n"
        "    f\n"
        "  end\"\"\"))\n"
        "  Base.invokelatest(fn,\n"
        "    Ptr{Cvoid}(0x%llx), Ptr{Cvoid}(0x%llx), Ptr{Cvoid}(0x%llx), Ptr{Cvoid}(0x%llx),\n"
        "    Ptr{Cvoid}(0x%llx), Ptr{Cvoid}(0x%llx), Ptr{Cvoid}(0x%llx), Ptr{Cvoid}(0x%llx),\n"
        "    Ptr{Cvoid}(0x%llx), Ptr{Cvoid}(0x%llx), Ptr{Cvoid}(0x%llx), Ptr{Cvoid}(0x%llx),\n"
        "    Ptr{Cvoid}(0x%llx))\n"
        "end",
        (unsigned long long)(uintptr_t)&abi_f16_add,
        (unsigned long long)(uintptr_t)&abi_f16_hfa,
        (unsigned long long)(uintptr_t)&abi_i128_odd_and_spill,
        (unsigned long long)(uintptr_t)&abi_i128_reg7_spill,
        (unsigned long long)(uintptr_t)&abi_vec64_add,
        (unsigned long long)(uintptr_t)&abi_vec128_add,
        (unsigned long long)(uintptr_t)&abi_hva_sum,
        (unsigned long long)(uintptr_t)&abi_mixed_stack,
        (unsigned long long)(uintptr_t)&abi_empty_struct,
        (unsigned long long)(uintptr_t)&abi_big_sret,
        (unsigned long long)(uintptr_t)&abi_varargs_mix,
        (unsigned long long)(uintptr_t)&abi_call_julia_callbacks,
        (unsigned long long)(uintptr_t)&abi_call_on_foreign_pthread);
    if (n <= 0 || (size_t)n >= sizeof(src)) {
        fprintf(stderr, "simulator-selftest: clang-abi test buffer too small\n");
        return -1;
    }
    jl_value_t *res = jl_eval_string(src);
    if (jl_exception_occurred() || res == NULL) {
        report_exception("run_arm64_clang_abi_selftest");
        return -1;
    }
    return (int)jl_unbox_long(res);
}
#else
static int run_arm64_clang_abi_selftest(void)
{
    return 0;
}
#endif

// Runtime checks that run in interpreter mode (and in codegen-stub mode
// without libjulia-codegen / libLLVM): verify USE_GPL_LIBS=0 + SuiteSparse_jll,
// Zlib/Zstd and GMP/MPFR framework loading, LinearAlgebra BLAS/LAPACK +
// Accelerate ILP64, LibGit2 init & HTTPS/SSH, dlload framework fallback edge
// cases, sysctl CPU detection, and julia_ios_init_with_paths defaults.
// Expects SuiteSparse_jll, Zlib_jll, Zstd_jll, GMP_jll, MPFR_jll, LibGit2_jll,
// LibGit2, NetworkOptions, LinearAlgebra, Libdl, Downloads to be loaded in
// Main beforehand.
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
    "    ok = Sys.ARCH === :aarch64 && Sys.isapple() &&\n"
    "         !isempty(Sys.CPU_NAME) && Sys.CPU_NAME != \"generic\"\n"
    "    f += ok ? 0 : 1\n"
    "    println(stderr, \"  Sys.CPU_NAME (sysctl)      -> \", Sys.CPU_NAME,\n"
    "            ok ? \"\" : \"  WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  Sys.CPU_NAME (sysctl)      -> \", sprint(showerror, e))\n"
    "  end\n"

    "  n += 1\n"
    "  try\n"
    "    probe = joinpath(Base.DEPOT_PATH[1], \".ios-selftest-write\")\n"
    "    write(probe, \"ok\"); rm(probe)\n"
    "    ok = get(ENV, \"JULIA_PKG_OFFLINE\", \"\") == \"true\" &&\n"
    "         get(ENV, \"JULIA_PKG_PRECOMPILE_AUTO\", \"\") == \"0\" &&\n"
    "         Base.JLOptions().use_compiled_modules == 2 &&\n"
    "         isdir(Sys.STDLIB) && length(Base.DEPOT_PATH) >= 2 &&\n"
    /* After the writable depot, the depots an empty JULIA_DEPOT_PATH entry
       stands for, as in a stock julia: a child started with "$tmp:" (as
       Distributed's tests start one) sees the same bundled depots. */
    "         Base.DEPOT_PATH[2:end] == Base.append_bundled_depot_path!(String[]) &&\n"
    "         NetworkOptions.ca_roots() === nothing\n"
    "    f += ok ? 0 : 1\n"
    "    println(stderr, \"  init env/depot/stdlib/TLS  -> \", ok ? \"ok\" : \"WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  init env/depot/stdlib/TLS  -> \", sprint(showerror, e))\n"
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
    "    ok = !isempty(GMP_jll.libgmp_path) &&\n"
    "         !isempty(GMP_jll.libgmpxx_path) &&\n"
    "         !isempty(MPFR_jll.libmpfr_path) &&\n"
    "         big(2)^100 == parse(BigInt, \"1267650600228229401496703205376\") &&\n"
    "         isapprox(sin(BigFloat(0.5)), sin(0.5); atol=1e-15)\n"
    "    f += ok ? 0 : 1\n"
    "    println(stderr, \"  GMP_jll + MPFR_jll         -> \", ok ? \"ok\" : \"WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  GMP_jll + MPFR_jll         -> \", sprint(showerror, e))\n"
    "  end\n"

    "  n += 1\n"
    "  try\n"
    "    A = [4.0 3.0; 6.0 3.0]\n"
    "    B = A * A\n"
    "    F = LinearAlgebra.lu(A)\n"
    "    cfg = LinearAlgebra.BLAS.get_config()\n"
    "    acc = any(l -> occursin(\"Accelerate\", l.libname) && l.interface === :ilp64,\n"
    "              cfg.loaded_libs)\n"
    "    lv = LinearAlgebra.LAPACK.version()\n"
    "    ok = B == [34.0 21.0; 42.0 27.0] && isapprox(F.L * F.U, A[F.p, :]) &&\n"
    "         acc && lv >= v\"3.0\"\n"
    "    f += ok ? 0 : 1\n"
    "    println(stderr, \"  LinearAlgebra + Accelerate -> LAPACK \", lv,\n"
    "            acc ? \" (Accelerate ILP64)\" : \" (NO Accelerate)\",\n"
    "            ok ? \"\" : \"  WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  LinearAlgebra + Accelerate -> \", sprint(showerror, e))\n"
    "  end\n"

    "  n += 1\n"
    "  try\n"
    "    feats = ccall((:git_libgit2_features, LibGit2_jll.libgit2), Cint, ())\n"
    "    tmp = mktempdir()\n"
    "    repo = LibGit2.init(tmp)\n"
    "    is_repo = isdir(joinpath(tmp, \".git\"))\n"
    "    close(repo)\n"
    "    ok = (feats & Cint(2)) != 0 && (feats & Cint(4)) != 0 && is_repo\n"
    "    f += ok ? 0 : 1\n"
    "    println(stderr, \"  LibGit2 init + HTTPS/SSH   -> features=\", feats,\n"
    "            ok ? \"\" : \"  WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  LibGit2 init + HTTPS/SSH   -> \", sprint(showerror, e))\n"
    "  end\n"

    "  n += 1\n"
    "  try\n"
    "    h1 = Libdl.dlopen(\"libjulia-internal\"; throw_error=false)\n"
    "    h2 = Libdl.dlopen(\"libz.1.dylib\"; throw_error=false)\n"
    "    h3 = Libdl.dlopen(\"@rpath/libgit2.1.9.dylib\"; throw_error=false)\n"
    "    h4 = Libdl.dlopen(\"libopenblas64_.dylib\"; throw_error=false)\n"
    "    h_abs = Libdl.dlopen(\"/nonexistent/libz.1.dylib\"; throw_error=false)\n"
    "    ok = h1 !== nothing && h2 !== nothing && h3 !== nothing &&\n"
    "         h4 !== nothing && h_abs === nothing\n"
    "    f += ok ? 0 : 1\n"
    "    println(stderr, \"  dlopen framework fallback  -> \", ok ? \"ok\" : \"WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  dlopen framework fallback  -> \", sprint(showerror, e))\n"
    "  end\n"

    "  n += 1\n"
    "  try\n"
    "    tmp = mktempdir()\n"
    "    src_p = joinpath(tmp, \"dl_src.txt\")\n"
    "    dst_p = joinpath(tmp, \"dl_dst.txt\")\n"
    "    payload = \"hello from iOS libcurl + @cfunction\\n\"\n"
    "    write(src_p, payload)\n"
    "    Downloads.download(\"file://\" * src_p, dst_p)\n"
    "    ok = read(dst_p, String) == payload\n"
    "    f += ok ? 0 : 1\n"
    "    println(stderr, \"  Downloads file:// (libcurl)-> \", ok ? \"ok\" : \"WRONG\")\n"
    "  catch e\n"
    "    f += 1; println(stderr, \"  Downloads file:// (libcurl)-> \", sprint(showerror, e))\n"
    "  end\n"

    "  println(stderr, \"simulator-selftest runtime: \", n - f, \"/\", n, \" checks passed\")\n"
    "  f\n"
    "end";

// Exercises Pkg.PlatformEngines in-process gzip + zstd decompression, Tar
// unpack, verify_archive_tree_hash, format refusal, and package refusal
// purely under the interpreter (no JIT, works under IOS_CODEGEN=0).
// Expects `using Pkg, Tar, Zstd_jll` to have run at top level beforehand.
static const char *pkg_decompress_selftest_src =
    "let\n"
    "  PE = Pkg.PlatformEngines\n"
    "  PE.can_spawn() && error(\"expected can_spawn() == false on iOS\")\n"
    "  Base.JLOptions().compile_enabled == 3 || ccall(:jl_get_LLVM_VERSION, UInt32, ()) == 0 ||\n"
    "      error(\"expected the interpreter: --compile=min, or no codegen\")\n"
    "  gz = UInt8[0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x03,\n"
    "             0xcb, 0x48, 0xcd, 0xc9, 0xc9, 0x57, 0xc8, 0xcc, 0x2f, 0x56,\n"
    "             0x48, 0xaf, 0xca, 0x2c, 0xe0, 0x02, 0x00, 0x4f, 0x89, 0x21,\n"
    "             0xe3, 0x0f, 0x00, 0x00, 0x00]\n"
    "  zst = UInt8[0x28, 0xb5, 0x2f, 0xfd, 0x20, 0x0f, 0x79, 0x00, 0x00, 0x68,\n"
    "              0x65, 0x6c, 0x6c, 0x6f, 0x20, 0x69, 0x6f, 0x73, 0x20, 0x7a,\n"
    "              0x73, 0x74, 0x64, 0x0a]\n"
    "  # Valid USTAR tar containing hello.txt = \"hello ios tar\\n\", gzipped.\n"
    "  tar_gz = UInt8[0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x03,\n"
    "                 0xed, 0xd1, 0x31, 0x0a, 0xc2, 0x40, 0x10, 0x05, 0xd0, 0xa9,\n"
    "                 0x3d, 0xc5, 0x9e, 0x20, 0x8c, 0x10, 0x36, 0xe7, 0xb1, 0x10,\n"
    "                 0x22, 0x04, 0x02, 0x66, 0x05, 0x8f, 0xef, 0x9a, 0x46, 0xb0,\n"
    "                 0x57, 0x10, 0xdf, 0x6b, 0xfe, 0xf0, 0x9b, 0x81, 0x99, 0xf9,\n"
    "                 0xbc, 0x2c, 0xeb, 0xd0, 0xee, 0x2d, 0x3e, 0x27, 0xbb, 0x3a,\n"
    "                 0x8e, 0x7b, 0x76, 0xef, 0x99, 0x79, 0xac, 0xaf, 0x79, 0xef,\n"
    "                 0xa7, 0x9a, 0x35, 0x4a, 0xc6, 0x17, 0xdc, 0xb6, 0x76, 0xba,\n"
    "                 0xf6, 0x95, 0xf1, 0x9f, 0xe6, 0xe7, 0xff, 0xcb, 0x65, 0xdd,\n"
    "                 0x4a, 0x3f, 0xc3, 0x21, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,\n"
    "                 0x00, 0x00, 0x00, 0xf8, 0x11, 0x0f, 0xa2, 0x54, 0x06, 0xce,\n"
    "                 0x00, 0x28, 0x00, 0x00]\n"
    "  tmp = mktempdir()\n"
    "  gzp = joinpath(tmp, \"t.gz\"); write(gzp, vcat(gz, gz))\n"
    "  zstp = joinpath(tmp, \"t.zst\"); write(zstp, vcat(zst, zst))\n"
    "  PE.detect_archive_format(gzp) == \"gzip\" || error(\"gzip format not detected\")\n"
    "  PE.detect_archive_format(zstp) == \"zstd\" || error(\"zstd format not detected\")\n"
    "  s_gz = String(PE.open_tarball(read, gzp))\n"
    "  s_gz == \"hello ios gzip\\nhello ios gzip\\n\" || error(\"bad gzip output: $(repr(s_gz))\")\n"
    "  s_zst = String(PE.open_tarball(read, zstp))\n"
    "  s_zst == \"hello ios zstd\\nhello ios zstd\\n\" || error(\"bad zstd output: $(repr(s_zst))\")\n"
    "  targzp = joinpath(tmp, \"a.tar.gz\"); write(targzp, tar_gz)\n"
    "  raw_tar = PE.open_tarball(read, targzp)\n"
    "  bound = ccall((:ZSTD_compressBound, Zstd_jll.libzstd), Csize_t, (Csize_t,), length(raw_tar))\n"
    "  zbuf = Vector{UInt8}(undef, bound)\n"
    "  zlen = ccall((:ZSTD_compress, Zstd_jll.libzstd), Csize_t,\n"
    "               (Ptr{UInt8}, Csize_t, Ptr{UInt8}, Csize_t, Cint),\n"
    "               zbuf, length(zbuf), raw_tar, length(raw_tar), Cint(1))\n"
    "  tarzstp = joinpath(tmp, \"a.tar.zst\"); write(tarzstp, @view zbuf[1:zlen])\n"
    "  out_gz = joinpath(tmp, \"out-gz\"); out_zst = joinpath(tmp, \"out-zst\")\n"
    "  PE.unpack(targzp, out_gz)\n"
    "  PE.unpack(tarzstp, out_zst)\n"
    "  read(joinpath(out_gz, \"hello.txt\"), String) == \"hello ios tar\\n\" || error(\"bad tar.gz unpack\")\n"
    "  read(joinpath(out_zst, \"hello.txt\"), String) == \"hello ios tar\\n\" || error(\"bad tar.zst unpack\")\n"
    "  th = Base.SHA1(Tar.tree_hash(IOBuffer(raw_tar)))\n"
    "  PE.verify_archive_tree_hash(targzp, th) || error(\"tar.gz tree hash mismatch\")\n"
    "  PE.verify_archive_tree_hash(tarzstp, th) || error(\"tar.zst tree hash mismatch\")\n"
    "  PE.verify_archive_tree_hash(targzp, Base.SHA1(\"0\"^40)) && error(\"wrong hash accepted\")\n"
    "  for (fmt, magic) in ((\"xz\", UInt8[0xfd, 0x37, 0x7a, 0x58, 0x5a, 0x00, 0x00]),\n"
    "                       (\"bzip2\", UInt8[0x42, 0x5a, 0x68, 0x39, 0x31, 0x41, 0x59]),\n"
    "                       (\"lz4\", UInt8[0x04, 0x22, 0x4d, 0x18, 0x64, 0x40, 0xa7]))\n"
    "    p = joinpath(tmp, \"bad.$fmt\"); write(p, magic)\n"
    "    rejected = try PE.open_tarball(read, p); false catch e; occursin(\"$fmt archive\", sprint(showerror, e)) end\n"
    "    rejected || error(\"expected $fmt archive to be refused by name\")\n"
    "  end\n"
    "  pkg_rejected = try PE.package(out_gz, joinpath(tmp, \"nope.tar.gz\")); false\n"
    "                 catch e; occursin(\"cannot create compressed archives\", sprint(showerror, e)) end\n"
    "  pkg_rejected || error(\"expected PE.package to be refused without subprocess\")\n"
    "  println(stderr, \"simulator-selftest pkg-decompress: gzip + zstd + unpack + hash + refusals OK (interp)\")\n"
    "  0\n"
    "end";

int main(int argc, char **argv)
{
    int pkg_decompress = 0;
    int default_mode = 0;
    int argi = 1;
    while (argi < argc && strncmp(argv[argi], "--", 2) == 0) {
        if (strcmp(argv[argi], "--pkg-decompress") == 0) {
            pkg_decompress = 1;
        }
        else if (strcmp(argv[argi], "--default-mode") == 0) {
            default_mode = 1;
        }
        else {
            fprintf(stderr, "unknown option: %s\n", argv[argi]);
            return 2;
        }
        argi++;
    }
    if (argc - argi < 2) {
        fprintf(stderr,
                "usage: %s [--pkg-decompress] [--default-mode] <Julia.framework-path> <resources-dir> [writable-depot]\n",
                argv[0]);
        return 2;
    }
    const char *framework = argv[argi];
    const char *resources = argv[argi + 1];
    const char *depot     = (argc - argi > 2) ? argv[argi + 2] : NULL;

    // Verify pre-init error handling before touching jl_init.
    if (julia_ios_init_with_paths("/nonexistent/Julia.framework", resources, depot) != -1)
        return fail("expected invalid framework_path to return -1");
    if (julia_ios_init_with_paths(framework, "/nonexistent/julia-runtime-resources", depot) != -1)
        return fail("expected invalid resources_path to return -1");

    if (!default_mode) {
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

    if (default_mode) {
        // Without codegen, a method the sysimage does not hold is inferred and
        // its optimized code interpreted (an interpreted code instance whose
        // source is a CodeInfo); --compile=min would leave inference off.
        jl_value_t *ce = jl_eval_string(
            "let m = Module()\n"
            "  f = Core.eval(m, :(f(x) = x + 1))\n"
            "  Base.invokelatest(f, 1) == 2 || error(\"f(1) != 2\")\n"
            "  mi = only(Base.specializations(only(methods(f))))\n"
            "  ci = isdefined(mi, :cache) ? mi.cache : nothing\n"
            "  ok = false\n"
            "  while ci !== nothing\n"
            "    ok |= ci.owner === nothing && Core.Compiler.invoke_api(ci) == 4 &&\n"
            "          ci.inferred isa Core.CodeInfo\n"
            "    ci = isdefined(ci, :next) ? ci.next : nothing\n"
            "  end\n"
            "  Base.JLOptions().compile_enabled == 1 && ok\n"
            "end");
        if (jl_exception_occurred() || ce == NULL || !jl_unbox_bool(ce)) {
            report_exception("default_mode inference check");
            fprintf(stderr,
                    "simulator-selftest: expected --default-mode without codegen to interpret inferred code\n");
            rc = fail("default_mode inference check");
        }
    }

    if (pkg_decompress) {
        jl_eval_string("using Pkg, Tar, Zstd_jll");
        if (jl_exception_occurred()) {
            report_exception("using Pkg, Tar, Zstd_jll");
            rc = fail("using Pkg, Tar, Zstd_jll");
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
            // Even without libjulia-codegen, `@cfunction` works through the
            // static ARM64 trampoline pool without needing executable memory.
            jl_value_t *cf_ok = jl_eval_string(
                "let m = Module()\n"
                "  fn = Core.eval(m, :(f() = begin\n"
                "    p = @cfunction(identity, Any, (Any,))\n"
                "    ccall(p, Any, (Any,), \"nocodegen-ok\") == \"nocodegen-ok\"\n"
                "  end))\n"
                "  Base.invokelatest(fn)\n"
                "end");
            if (jl_exception_occurred() || cf_ok == NULL || !jl_unbox_bool(cf_ok)) {
                report_exception("@cfunction without codegen check");
                rc = fail("@cfunction without codegen check");
            }
        }
        // Which library ended up behind each BLAS/LAPACK symbol.
        if (julia_ios_blas_report() != 0)
            fprintf(stderr, "simulator-selftest: WARNING: BLAS report raised\n");

        // The real test: every `ccall` and `@cfunction` runs through the
        // Apple ARM64 interpreter (`src/interpreter-ccall.c`).  The return is
        // a failure count, or negative if the check could not run at all.
        int failures = julia_ios_ccall_selftest();
        if (failures != 0) {
            fprintf(stderr, "simulator-selftest: ccall self-test reported %d\n", failures);
            rc = fail("julia_ios_ccall_selftest");
        }

        int abi_failures = run_arm64_clang_abi_selftest();
        if (abi_failures != 0) {
            fprintf(stderr, "simulator-selftest: clang-abi self-test reported %d\n", abi_failures);
            rc = fail("run_arm64_clang_abi_selftest");
        }

        jl_eval_string("using SuiteSparse_jll, Zlib_jll, Zstd_jll, GMP_jll, MPFR_jll, LibGit2_jll, LibGit2, NetworkOptions, LinearAlgebra, Libdl, Downloads");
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
