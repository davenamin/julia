// This file is a part of Julia. License is MIT: https://julialang.org/license

/*
  interpreted foreign calls and `@cfunction` callbacks

  `ccall` and `@cfunction` normally require codegen: the compiler emits a call
  in the target's C calling convention or generates a C-callable wrapper
  function.  Platforms that forbid mapping executable memory — iOS being the
  case this exists for — run everything outside the sysimage in the
  interpreter, where JIT compilation is unavailable.

  Rather than linking libffi (which lacks Float16, Int128/UInt128, SIMD
  vectors, and cannot provide `@cfunction` closures without writable+executable
  memory), iOS uses a self-contained Apple ARM64 (DarwinPCS) ABI dispatcher and
  a static pool of compile-time `@cfunction` trampoline stubs right here in
  `__TEXT,__text`.  Both directions require zero writable-executable memory.

  This is deliberately limited to iOS.  Elsewhere the compiler is available,
  `--compile=min` is a diagnostic mode rather than the only way to run, and
  changing what it accepts would alter behaviour on platforms that have no need
  of it.  Non-iOS builds keep the original errors, raised before evaluating any
  argument, exactly as before.

  Apple ARM64 (DarwinPCS) rules handled here (matching Apple's "Writing ARM64
  Code for Apple Platforms" and `src/abi_aarch64.cpp`):
    - void (`Nothing` / `Union{}`) and empty concrete structs (ignored as args,
      constructed as singleton/empty on return)
    - integers up to 128 bits (`Bool`, `Int8`..`Int128`, `UInt8`..`UInt128`,
      `Char`, `Ptr`, `Cstring`): `<32`-bit values are sign/zero-extended in
      registers by the caller/callee; 128-bit integers may start in an odd `xN`
      register on Apple platforms (`NGRN <= 6`), spilling to a 16-byte aligned
      stack slot when `NGRN == 7`
    - floats (`Float16`, `Float32`, `Float64`, 16-byte floats) in `v0`..`v7`
    - NEON short vectors (`NTuple{N, VecElement{T}}` of 8 or 16 bytes) in
      `v0`..`v7`
    - HFAs and HVAs (1..4 homogeneous FP or short-vector elements) in
      consecutive `v` registers, spilling contiguously at element alignment
    - non-HFA/HVA concrete structs (immutable and mutable): `<= 16` bytes in
      1..2 `x` registers (spilling to 8-byte-multiple stack slots aligned to
      `max(8, align)`); `> 16` bytes passed by pointer to a caller copy and
      returned via the indirect result pointer `x8` (`sret`)
    - boxed Julia values (`Any`, abstract, `Union`, `Array`, `GenericMemory`,
      opaque types like `String`/`Symbol`) and `Ref{T}`
    - fixed stack packing at natural alignment/size for scalars and HFAs/HVAs;
      Apple variadic convention (all variadic args on the stack aligned to
      `max(8, align)` in 8-byte-multiple slots, with C default promotions
      including `Float16`/`Float32` -> `double` and `<32`-bit ints -> `int32`)
    - `ccall`, `cdecl`, and named `llvmcall` intrinsics (`ccall("llvm.*",
      llvmcall, ...)` for common scalar/vector math, bit-manipulation,
      overflow, and memory intrinsics, plus `ccall("extern <sym>", llvmcall, ...)`)
    - `@cfunction(f, rt, at)` returning deduplicated permanent `Ptr{Cvoid}`
      slots and `@cfunction($closure, rt, at)` returning GC-finalized
      `Base.CFunction` handles backed by a 512-slot static trampoline pool
*/

#include "julia.h"
#include "julia_internal.h"

// Only iOS routes foreign calls and `@cfunction` through the interpreter;
// see the note above.
#if defined(_OS_IOS_)
#  define JL_CCALL_IOS 1
#  include <math.h>
#  include <pthread.h>
#  include <stddef.h>
#  include <stdint.h>
#  include <stdio.h>
#  include <string.h>
#else
#  define JL_CCALL_IOS 0
#endif

#ifdef __cplusplus
extern "C" {
#endif

int jl_foreigncall_interpretable(void) JL_NOTSAFEPOINT
{
    return JL_CCALL_IOS;
}

// Report why a call could not be made, naming the reason so the message points
// at something actionable.
static JL_NORETURN void ccall_unsupported(const char *what)
{
    jl_errorf("ccall: %s is not supported by the interpreter; "
              "this method must be compiled into the system image to call it", what);
}

#if JL_CCALL_IOS

// Fast-path inline capacities on the C stack.  Calls that exceed any of these
// spill into a single temporary heap allocation freed via JL_TRY/JL_CATCH so
// large structs (> 512 B) and high-arity signatures work without leaking on
// exceptions.
#define JL_CCALL_INLINE_ARGS   32
#define JL_CCALL_INLINE_STACK  512
#define JL_CCALL_INLINE_BYREF  512
#define JL_CCALL_INLINE_RET    512

// Static `@cfunction` trampoline pool size (512 * 8 B = 4 KiB in __TEXT).
#define JL_CFUNC_POOL_SIZE     512
#define JL_CFUNC_STUB_BYTES    8
#define JL_CFUNC_MAX_ARGS      64

typedef struct {
    uint64_t lo;
    uint64_t hi;
} jl_arm64_vreg_t;

// Register and stack snapshot shared between C and the ARM64 assembly
// trampolines.  Layout is fixed and verified below.
typedef struct {
    uint64_t        x[8];       // offset   0 ..  63: x0..x7
    uint64_t        x8;         // offset  64 ..  71: indirect sret pointer
    const void     *stack_ptr;  // offset  72 ..  79: caller SP (cfunction only)
    jl_arm64_vreg_t v[8];       // offset  80 .. 207: q0..q7
} jl_arm64_frame_t;

_Static_assert(offsetof(jl_arm64_frame_t, x) == 0, "jl_arm64_frame_t.x offset");
_Static_assert(offsetof(jl_arm64_frame_t, x8) == 64, "jl_arm64_frame_t.x8 offset");
_Static_assert(offsetof(jl_arm64_frame_t, stack_ptr) == 72, "jl_arm64_frame_t.stack_ptr offset");
_Static_assert(offsetof(jl_arm64_frame_t, v) == 80, "jl_arm64_frame_t.v offset");
_Static_assert(sizeof(jl_arm64_frame_t) == 208, "jl_arm64_frame_t size");

// Forward-declare the C dispatcher invoked by the assembly cfunction stubs.
__attribute__((used, visibility("hidden")))
void jl_ios_cfunc_dispatch(uint32_t slot, jl_arm64_frame_t *frame) JL_NOTSAFEPOINT_ENTER;

#if defined(_CPU_AARCH64_)

__attribute__((visibility("hidden")))
extern void jl_ios_arm64_call(void (*fn)(void), jl_arm64_frame_t *regs,
                              const void *stack_args, size_t stack_bytes) JL_NOTSAFEPOINT;

__attribute__((visibility("hidden")))
extern const char jl_ios_cfunc_stubs[];

__attribute__((visibility("hidden")))
extern void jl_ios_cfunc_common(void);

#ifdef __APPLE__
#  define JL_ASM_SYM(name) "_" #name
#  define JL_ASM_TEXT ".section __TEXT,__text,regular,pure_instructions\n"
#  define JL_ASM_HIDDEN(name) ".private_extern " JL_ASM_SYM(name) "\n"
#  define JL_ASM_LOCAL(name) "L_" #name
#else
#  define JL_ASM_SYM(name) #name
#  define JL_ASM_TEXT ".text\n"
#  define JL_ASM_HIDDEN(name) ".hidden " JL_ASM_SYM(name) "\n"
#  define JL_ASM_LOCAL(name) ".L_" #name
#endif

// Stringify helper for JL_CFUNC_POOL_SIZE in inline asm.
#define JL_ASM_STR1(x) #x
#define JL_ASM_STR(x) JL_ASM_STR1(x)

__asm__(
    JL_ASM_TEXT
    JL_ASM_HIDDEN(jl_ios_arm64_call)
    ".p2align 2\n"
    JL_ASM_SYM(jl_ios_arm64_call) ":\n"
    "    .cfi_startproc\n"
    "    stp x29, x30, [sp, #-32]!\n"
    "    .cfi_def_cfa_offset 32\n"
    "    .cfi_offset x30, -24\n"
    "    .cfi_offset x29, -32\n"
    "    stp x19, x20, [sp, #16]\n"
    "    .cfi_offset x20, -8\n"
    "    .cfi_offset x19, -16\n"
    "    mov x29, sp\n"
    "    .cfi_def_cfa_register x29\n"
    "    mov x9, x0\n"
    "    mov x19, x1\n"
    "    cbz x3, " JL_ASM_LOCAL(arm64_call_load_regs) "\n"
    "    add x10, x3, #15\n"
    "    and x10, x10, #-16\n"
    "    sub sp, sp, x10\n"
    "    mov x11, sp\n"
    "    mov x12, x2\n"
    JL_ASM_LOCAL(arm64_call_copy) ":\n"
    "    ldp x13, x14, [x12], #16\n"
    "    stp x13, x14, [x11], #16\n"
    "    subs x10, x10, #16\n"
    "    b.ne " JL_ASM_LOCAL(arm64_call_copy) "\n"
    JL_ASM_LOCAL(arm64_call_load_regs) ":\n"
    "    ldp q0, q1, [x19, #80]\n"
    "    ldp q2, q3, [x19, #112]\n"
    "    ldp q4, q5, [x19, #144]\n"
    "    ldp q6, q7, [x19, #176]\n"
    "    ldr x8, [x19, #64]\n"
    "    ldp x0, x1, [x19, #0]\n"
    "    ldp x2, x3, [x19, #16]\n"
    "    ldp x4, x5, [x19, #32]\n"
    "    ldp x6, x7, [x19, #48]\n"
    "    blr x9\n"
    "    stp x0, x1, [x19, #0]\n"
    "    stp q0, q1, [x19, #80]\n"
    "    stp q2, q3, [x19, #112]\n"
    "    mov sp, x29\n"
    "    .cfi_def_cfa_register sp\n"
    "    ldp x19, x20, [sp, #16]\n"
    "    ldp x29, x30, [sp], #32\n"
    "    .cfi_def_cfa_offset 0\n"
    "    .cfi_restore x30\n"
    "    .cfi_restore x29\n"
    "    .cfi_restore x20\n"
    "    .cfi_restore x19\n"
    "    ret\n"
    "    .cfi_endproc\n"
    "\n"
    JL_ASM_HIDDEN(jl_ios_cfunc_stubs)
    ".p2align 4\n"
    JL_ASM_SYM(jl_ios_cfunc_stubs) ":\n"
    "    .set " JL_ASM_LOCAL(cfunc_idx) ", 0\n"
    "    .rept " JL_ASM_STR(JL_CFUNC_POOL_SIZE) "\n"
    "    mov x16, #" JL_ASM_LOCAL(cfunc_idx) "\n"
    "    b " JL_ASM_SYM(jl_ios_cfunc_common) "\n"
    "    .set " JL_ASM_LOCAL(cfunc_idx) ", " JL_ASM_LOCAL(cfunc_idx) " + 1\n"
    "    .endr\n"
    "\n"
    JL_ASM_HIDDEN(jl_ios_cfunc_common)
    ".p2align 2\n"
    JL_ASM_SYM(jl_ios_cfunc_common) ":\n"
    "    .cfi_startproc\n"
    "    stp x29, x30, [sp, #-224]!\n"
    "    .cfi_def_cfa_offset 224\n"
    "    .cfi_offset x30, -216\n"
    "    .cfi_offset x29, -224\n"
    "    mov x29, sp\n"
    "    .cfi_def_cfa_register x29\n"
    "    stp x0, x1, [sp, #16]\n"
    "    stp x2, x3, [sp, #32]\n"
    "    stp x4, x5, [sp, #48]\n"
    "    stp x6, x7, [sp, #64]\n"
    "    add x9, sp, #224\n"
    "    stp x8, x9, [sp, #80]\n"
    "    stp q0, q1, [sp, #96]\n"
    "    stp q2, q3, [sp, #128]\n"
    "    stp q4, q5, [sp, #160]\n"
    "    stp q6, q7, [sp, #192]\n"
    "    mov w0, w16\n"
    "    add x1, sp, #16\n"
    "    bl " JL_ASM_SYM(jl_ios_cfunc_dispatch) "\n"
    "    ldp x0, x1, [sp, #16]\n"
    "    ldp q0, q1, [sp, #96]\n"
    "    ldp q2, q3, [sp, #128]\n"
    "    ldp x29, x30, [sp], #224\n"
    "    .cfi_def_cfa sp, 0\n"
    "    .cfi_restore x30\n"
    "    .cfi_restore x29\n"
    "    ret\n"
    "    .cfi_endproc\n"
);

static inline void *jl_ios_cfunc_stub_addr(uint32_t slot) JL_NOTSAFEPOINT
{
    return (void*)(uintptr_t)(jl_ios_cfunc_stubs + (size_t)slot * JL_CFUNC_STUB_BYTES);
}

#else

// Non-AArch64 compile-check stubs (e.g. Linux x86_64 syntax checking with
// `-D_OS_IOS_`).  Real iOS device and simulator targets are always AArch64.
static void jl_ios_arm64_call(void (*fn)(void), jl_arm64_frame_t *regs,
                              const void *stack_args, size_t stack_bytes) JL_NOTSAFEPOINT
{
    (void)fn; (void)regs; (void)stack_args; (void)stack_bytes;
    abort();
}

static void *jl_ios_cfunc_stub_addr(uint32_t slot) JL_NOTSAFEPOINT
{
    (void)slot;
    abort();
}

#endif // _CPU_AARCH64_

// --- Apple ARM64 (DarwinPCS) type classification ---

typedef enum {
    ABI_VOID = 0,
    ABI_EMPTY,
    ABI_INT_S,
    ABI_INT_U,
    ABI_BOXED,
    ABI_INT128,
    ABI_FP,
    ABI_VEC,
    ABI_HFA_HVA,
    ABI_STRUCT_REG,
    ABI_STRUCT_INDIRECT
} jl_arm64_kind_t;

typedef struct {
    jl_arm64_kind_t kind;
    uint32_t        size;       // exact Julia datatype size in bytes
    uint32_t        align;      // ABI alignment in bytes
    uint32_t        elem_size;  // for ABI_HFA_HVA: 2, 4, 8, or 16
    uint8_t         nelem;      // for ABI_HFA_HVA (1..4), ABI_STRUCT_REG (1..2), ABI_INT128 (2)
} jl_arm64_type_t;

static inline size_t abi_align_up(size_t n, size_t align) JL_NOTSAFEPOINT
{
    if (align <= 1)
        return n;
    return (n + align - 1) & ~(align - 1);
}

// IEEE-754 binary16 -> binary64 promotion for variadic Float16 arguments.
static double f16_bits_to_f64(uint16_t h) JL_NOTSAFEPOINT
{
    uint64_t sign = (uint64_t)(h >> 15) << 63;
    uint32_t exp  = (h >> 10) & 0x1Fu;
    uint32_t frac = h & 0x3FFu;
    uint64_t bits;
    if (exp == 0) {
        if (frac == 0) {
            bits = sign;
        }
        else {
            int shift = 0;
            while ((frac & 0x400u) == 0) {
                frac <<= 1;
                shift++;
            }
            frac &= 0x3FFu;
            uint64_t e64 = (uint64_t)(1023 - 14 - shift);
            bits = sign | (e64 << 52) | ((uint64_t)frac << 42);
        }
    }
    else if (exp == 31) {
        uint64_t qnan = frac ? (1ULL << 51) : 0;
        bits = sign | (0x7FFULL << 52) | qnan | ((uint64_t)frac << 42);
    }
    else {
        uint64_t e64 = (uint64_t)(exp + (1023 - 15));
        bits = sign | (e64 << 52) | ((uint64_t)frac << 42);
    }
    double d;
    memcpy(&d, &bits, sizeof(d));
    return d;
}

// Whether codegen hands this type to or from C as a bare `jl_value_t*`.
// Mirrors `_julia_struct_to_llvm` in cgutils.cpp and `verify_ccall_sig` in
// ccall.cpp: abstract types, Union/UnionAll, Array, GenericMemory, and
// opaque-layout types (`String`, `Symbol`, `SimpleVector`) travel as a
// `jl_value_t*`, needing no conversion in either direction.  Concrete
// non-opaque structs (both immutable and mutable) travel by value in the C
// struct ABI.
static int ccall_boxed(jl_value_t *ty) JL_NOTSAFEPOINT
{
    if (!jl_is_datatype(ty))
        return 1;
    jl_datatype_t *dt = (jl_datatype_t*)ty;
    if (!dt->isconcretetype || dt->layout == NULL)
        return 1;
    if (jl_is_array_type(ty) || jl_is_genericmemory_type(ty))
        return 1;
    return jl_is_layout_opaque(dt->layout);
}

// Mirrors `ABI_AArch64Layout::get_llvm_vectype` in `src/abi_aarch64.cpp`.
// Returns 8 or 16 if `dt` is a short vector (`NTuple{N, VecElement{T}}` or
// homogeneous immutable composite of >= 2 `VecElement{T}` with primitive `T`),
// otherwise 0.
static uint32_t abi_short_vec_size(jl_datatype_t *dt) JL_NOTSAFEPOINT
{
    if (!dt->isconcretetype || dt->types == NULL || dt->name->mutabl ||
            dt->layout == NULL || jl_is_layout_opaque(dt->layout))
        return 0;
    if (dt->layout->npointers || !dt->layout->flags.isbitsegal || dt->layout->flags.haspadding)
        return 0;
    size_t nf = dt->layout->nfields;
    if (nf < 2)
        return 0;
    uint32_t sz = jl_datatype_size(dt);
    if (sz != 8 && sz != 16)
        return 0;
    jl_value_t *ft0 = jl_field_type_concrete(dt, 0);
    if (!jl_is_datatype(ft0) || ((jl_datatype_t*)ft0)->name != jl_vecelement_typename ||
            ((jl_datatype_t*)ft0)->types == NULL)
        return 0;
    jl_value_t *ft00 = jl_field_type_concrete((jl_datatype_t*)ft0, 0);
    if (!jl_is_datatype(ft00) || ((jl_datatype_t*)ft00)->layout == NULL ||
            ((jl_datatype_t*)ft00)->layout->nfields != 0)
        return 0;
    for (size_t i = 1; i < nf; i++) {
        if (jl_field_type_concrete(dt, i) != ft0)
            return 0;
    }
    return sz;
}

// Fundamental floating-point kind: distinct tags for 2/4/8/16-byte FP vs
// 8/16-byte vectors so e.g. `{Float64, NTuple{2,VecElement{Float32}}}` is not
// misclassified as homogeneous.
enum {
    HFA_ELEM_NONE = 0,
    HFA_ELEM_F16  = 1,
    HFA_ELEM_F32  = 2,
    HFA_ELEM_F64  = 3,
    HFA_ELEM_F128 = 4,
    HFA_ELEM_V8   = 5,
    HFA_ELEM_V16  = 6
};

static int abi_fp_elem_kind(jl_datatype_t *dt, uint32_t *out_sz)
{
    if (dt->layout == NULL || dt->layout->nfields != 0)
        return HFA_ELEM_NONE;
    uint32_t sz = jl_datatype_size(dt);
    int kind = HFA_ELEM_NONE;
    switch (sz) {
    case 2:  kind = HFA_ELEM_F16;  break;
    case 4:  kind = HFA_ELEM_F32;  break;
    case 8:  kind = HFA_ELEM_F64;  break;
    case 16: kind = HFA_ELEM_F128; break;
    default: return HFA_ELEM_NONE;
    }
    if (jl_floatingpoint_type == NULL || !jl_subtype((jl_value_t*)dt, (jl_value_t*)jl_floatingpoint_type))
        return HFA_ELEM_NONE;
    *out_sz = sz;
    return kind;
}

// Recursive HFA/HVA matcher mirroring `ABI_AArch64Layout::isHFAorHVA` in
// `src/abi_aarch64.cpp`.  Zero-sized fields are ignored; single-field wrappers
// (including mutable wrappers such as `Base.RefValue{ComplexF64}`) unwrap.
static int abi_walk_hfa_hva(jl_datatype_t *dt, uint32_t dsz,
                            uint8_t *nele, int *elem_kind, uint32_t *elem_sz,
                            int depth)
{
    if (depth > 64)
        return 0;
    while (jl_datatype_nfields(dt) > 0) {
        size_t nf = jl_datatype_nfields(dt);
        size_t i = 0;
        uint32_t fieldsz = 0;
        for (; i < nf; i++) {
            fieldsz = jl_field_size(dt, (int)i);
            if (fieldsz != 0)
                break;
        }
        if (i >= nf)
            return 0;
        if (fieldsz == dsz) {
            jl_value_t *ft = jl_field_type(dt, i);
            if (!jl_is_datatype(ft))
                return 0;
            dt = (jl_datatype_t*)ft;
            continue;
        }
        uint32_t vsz = abi_short_vec_size(dt);
        if (vsz != 0) {
            int vk = (vsz == 8) ? HFA_ELEM_V8 : HFA_ELEM_V16;
            if (*elem_kind != HFA_ELEM_NONE && *elem_kind != vk)
                return 0;
            if (*nele >= 4)
                return 0;
            *elem_kind = vk;
            *elem_sz = vsz;
            (*nele)++;
            return 1;
        }
        for (; i < nf; i++) {
            uint32_t fsz = jl_field_size(dt, (int)i);
            if (fsz == 0)
                continue;
            jl_value_t *ft = jl_field_type(dt, i);
            if (!jl_is_datatype(ft))
                return 0;
            if (*nele >= 4 || !abi_walk_hfa_hva((jl_datatype_t*)ft, fsz, nele, elem_kind, elem_sz, depth + 1))
                return 0;
        }
        return 1;
    }
    uint32_t fsz = 0;
    int fk = abi_fp_elem_kind(dt, &fsz);
    if (fk == HFA_ELEM_NONE)
        return 0;
    if (*elem_kind != HFA_ELEM_NONE && *elem_kind != fk)
        return 0;
    if (*nele >= 4)
        return 0;
    *elem_kind = fk;
    *elem_sz = fsz;
    (*nele)++;
    return 1;
}

static int abi_is_hfa_hva(jl_datatype_t *dt, uint32_t *out_elem_sz, uint8_t *out_nele)
{
    uint32_t dsz = jl_datatype_size(dt);
    if (dsz == 0 || dsz > 64 || dt->layout == NULL ||
            dt->layout->npointers != 0 ||
            !dt->layout->flags.isbitsegal ||
            dt->layout->flags.haspadding)
        return 0;
    uint8_t nele = 0;
    int elem_kind = HFA_ELEM_NONE;
    uint32_t elem_sz = 0;
    if (!abi_walk_hfa_hva(dt, dsz, &nele, &elem_kind, &elem_sz, 0) || nele == 0)
        return 0;
    if ((uint32_t)nele * elem_sz != dsz)
        return 0;
    *out_elem_sz = elem_sz;
    *out_nele = nele;
    return 1;
}

// Validate that a concrete composite has no atomic fields and (for return
// values) no GC pointer fields.  An inline Union field is plain bytes, its
// storage and selector, as in codegen's struct type, so such a struct travels
// as an ordinary composite: neither the HFA/HVA nor the short-vector match
// takes a Union field.
static void abi_validate_aggregate(jl_datatype_t *dt, int is_return,
                                   const char *ctx_name, int depth)
{
    if (depth > 64)
        ccall_unsupported("a struct nested deeper than this build handles");
    if (dt->name->atomicfields != NULL)
        ccall_unsupported("a struct with atomic fields");
    if (is_return && dt->layout->npointers != 0)
        jl_errorf("%s return type struct fields cannot contain a reference", ctx_name);
    size_t nf = jl_datatype_nfields(dt);
    for (size_t i = 0; i < nf; i++) {
        if (jl_field_size(dt, (int)i) == 0)
            continue;
        if (jl_field_isptr(dt, (int)i))
            continue;
        jl_value_t *ft = jl_field_type(dt, i);
        if (jl_is_datatype(ft) && !jl_is_primitivetype(ft) && !ccall_boxed(ft))
            abi_validate_aggregate((jl_datatype_t*)ft, is_return, ctx_name, depth + 1);
    }
}

// Classify a Julia C-ABI type (with `Ref{T}` already handled by caller).
static jl_arm64_type_t abi_classify_type(jl_value_t *ty, int is_return, const char *ctx_name)
{
    jl_arm64_type_t r;
    memset(&r, 0, sizeof(r));

    if (ty == (jl_value_t*)jl_nothing_type || ty == (jl_value_t*)jl_bottom_type) {
        r.kind = ABI_VOID;
        r.align = 1;
        return r;
    }
    if (jl_is_cpointer_type(ty)) {
        if (is_return && !jl_is_concrete_type(ty))
            jl_errorf("%s return type Ptr should have an element type (not Ptr{<:T})", ctx_name);
        r.kind = ABI_INT_U;
        r.size = sizeof(void*);
        r.align = sizeof(void*);
        return r;
    }
    if (is_return && !jl_is_concrete_type(ty) && jl_is_cpointer_type(jl_unwrap_unionall(ty)))
        jl_errorf("%s return type Ptr should have an element type (not Ptr{<:T})", ctx_name);

    if (ccall_boxed(ty)) {
        r.kind = ABI_BOXED;
        r.size = sizeof(void*);
        r.align = sizeof(void*);
        return r;
    }

    jl_datatype_t *dt = (jl_datatype_t*)ty;
    uint32_t sz = jl_datatype_size(dt);
    uint32_t al = jl_datatype_align(dt);
    if (al == 0)
        al = 1;

    if (jl_is_primitivetype(ty)) {
        uint32_t fsz = 0;
        if (abi_fp_elem_kind(dt, &fsz) != HFA_ELEM_NONE) {
            r.kind = ABI_FP;
            r.size = fsz;
            r.align = fsz;
            return r;
        }
        int is_signed = jl_signed_type != NULL && jl_subtype(ty, (jl_value_t*)jl_signed_type);
        if (sz == 1 || sz == 2 || sz == 4 || sz == 8) {
            r.kind = is_signed ? ABI_INT_S : ABI_INT_U;
            r.size = sz;
            r.align = sz;
            return r;
        }
        if (sz == 16) {
            r.kind = ABI_INT128;
            r.size = 16;
            r.align = 16;
            r.nelem = 2;
            return r;
        }
        // Unusual primitive bit-widths behave as composites, matching abi_aarch64.cpp.
        if (sz <= 16) {
            r.kind = ABI_STRUCT_REG;
            r.size = sz;
            r.align = al;
            r.nelem = (uint8_t)((sz + 7) / 8);
            return r;
        }
        r.kind = ABI_STRUCT_INDIRECT;
        r.size = sz;
        r.align = al;
        return r;
    }

    // Concrete non-opaque composite (struct or tuple).
    abi_validate_aggregate(dt, is_return, ctx_name, 0);

    if (sz == 0) {
        r.kind = ABI_EMPTY;
        r.size = 0;
        r.align = 1;
        return r;
    }

    uint32_t vsz = abi_short_vec_size(dt);
    if (vsz != 0) {
        r.kind = ABI_VEC;
        r.size = vsz;
        r.align = vsz;
        return r;
    }

    uint32_t hfa_esz = 0;
    uint8_t hfa_nele = 0;
    if (abi_is_hfa_hva(dt, &hfa_esz, &hfa_nele)) {
        r.kind = ABI_HFA_HVA;
        r.size = sz;
        r.align = hfa_esz;
        r.elem_size = hfa_esz;
        r.nelem = hfa_nele;
        return r;
    }

    if (sz <= 16) {
        r.kind = ABI_STRUCT_REG;
        r.size = sz;
        r.align = al;
        r.nelem = (uint8_t)((sz + 7) / 8);
        return r;
    }

    r.kind = ABI_STRUCT_INDIRECT;
    r.size = sz;
    r.align = al;
    return r;
}

// `Ref{T}` substitution for `ccall` returns: matches `ccall.cpp`.
static jl_value_t *ccall_deref_return(jl_value_t *rt)
{
    if (!jl_is_abstract_ref_type(rt))
        return rt;
    jl_value_t *param = jl_tparam0(rt);
    if (param == (jl_value_t*)jl_any_type)
        jl_error("ccall return type Ref{Any} is invalid. Use Any or Ptr{Any} instead.");
    if (jl_is_typevar(param))
        jl_error("ccall return type Ref should have an element type, not Ref{<:T}.");
    return (jl_value_t*)jl_any_type;
}

// Resolve the callee: either a `Ptr`, or a name to look up in `lib` (or the
// current process).
static void *ccall_resolve(jl_value_t *callee, jl_value_t *lib)
{
    if (jl_is_cpointer(callee))
        return jl_unbox_voidpointer(callee);
    return jl_lazy_load_and_lookup(lib, callee);
}

// Compute outgoing stack_args and byref sizes for a `ccall` signature.
static void abi_measure_call_buffers(const jl_arm64_type_t *atypes, size_t nargs, size_t nreq,
                                     size_t *out_stack_bytes, size_t *out_byref_bytes) JL_NOTSAFEPOINT
{
    unsigned ngrn = 0;
    unsigned nsrn = 0;
    size_t nsaa = 0;
    size_t byref = 0;

    for (size_t i = 0; i < nargs; i++) {
        const jl_arm64_type_t *t = &atypes[i];
        int is_va = (nreq > 0 && i >= nreq);
        if (is_va) {
            ngrn = 8;
            nsrn = 8;
        }
        switch (t->kind) {
        case ABI_VOID:
        case ABI_EMPTY:
            break;
        case ABI_INT_S:
        case ABI_INT_U:
        case ABI_BOXED:
            if (ngrn < 8) {
                ngrn++;
            }
            else if (is_va) {
                nsaa = abi_align_up(nsaa, 8) + 8;
            }
            else {
                nsaa = abi_align_up(nsaa, t->align) + t->size;
            }
            break;
        case ABI_INT128:
            if (ngrn + 2 <= 8) {
                ngrn += 2;
            }
            else {
                ngrn = 8;
                nsaa = abi_align_up(nsaa, 16) + 16;
            }
            break;
        case ABI_FP:
        case ABI_VEC:
            if (nsrn < 8) {
                nsrn++;
            }
            else if (is_va) {
                size_t sz = (t->kind == ABI_FP && t->size < 8) ? 8 : t->size;
                size_t al = t->align < 8 ? 8 : t->align;
                nsaa = abi_align_up(nsaa, al) + abi_align_up(sz, 8);
            }
            else {
                nsaa = abi_align_up(nsaa, t->align) + t->size;
            }
            break;
        case ABI_HFA_HVA:
            if (nsrn + t->nelem <= 8) {
                nsrn += t->nelem;
            }
            else {
                nsrn = 8;
                if (is_va) {
                    size_t al = t->elem_size < 8 ? 8 : t->elem_size;
                    nsaa = abi_align_up(nsaa, al) + abi_align_up(t->size, 8);
                }
                else {
                    nsaa = abi_align_up(nsaa, t->elem_size) + t->size;
                }
            }
            break;
        case ABI_STRUCT_REG:
            if (ngrn + t->nelem <= 8) {
                ngrn += t->nelem;
            }
            else {
                ngrn = 8;
                size_t al = t->align < 8 ? 8 : t->align;
                nsaa = abi_align_up(nsaa, al) + abi_align_up(t->size, 8);
            }
            break;
        case ABI_STRUCT_INDIRECT:
            byref = abi_align_up(byref, t->align) + t->size;
            if (ngrn < 8)
                ngrn++;
            else
                nsaa = abi_align_up(nsaa, 8) + 8;
            break;
        }
    }

    *out_stack_bytes = abi_align_up(nsaa, 16);
    *out_byref_bytes = abi_align_up(byref, 16);
}

// Marshal `ccall` arguments into `frame`, `stack_buf`, and `byref_buf`.
static void abi_pack_call_args(const jl_arm64_type_t *atypes, jl_value_t **argv,
                               size_t nargs, size_t nreq,
                               jl_arm64_frame_t *frame,
                               char *stack_buf, char *byref_buf) JL_NOTSAFEPOINT
{
    unsigned ngrn = 0;
    unsigned nsrn = 0;
    size_t nsaa = 0;
    size_t byref_off = 0;

    for (size_t i = 0; i < nargs; i++) {
        const jl_arm64_type_t *t = &atypes[i];
        jl_value_t *v = argv[i];
        int is_va = (nreq > 0 && i >= nreq);
        if (is_va) {
            ngrn = 8;
            nsrn = 8;
        }
        switch (t->kind) {
        case ABI_VOID:
        case ABI_EMPTY:
            break;
        case ABI_BOXED: {
            uint64_t ptr = (uint64_t)(uintptr_t)v;
            if (ngrn < 8) {
                frame->x[ngrn++] = ptr;
            }
            else {
                nsaa = abi_align_up(nsaa, 8);
                memcpy(stack_buf + nsaa, &ptr, 8);
                nsaa += 8;
            }
            break;
        }
        case ABI_INT_S: {
            const void *src = jl_data_ptr(v);
            int64_t sv = 0;
            switch (t->size) {
            case 1: sv = (int64_t)(*(const int8_t*)src);  break;
            case 2: sv = (int64_t)(*(const int16_t*)src); break;
            case 4: sv = (int64_t)(*(const int32_t*)src); break;
            case 8: memcpy(&sv, src, 8);                  break;
            default: break;
            }
            if (ngrn < 8) {
                frame->x[ngrn++] = (uint64_t)sv;
            }
            else if (is_va) {
                // C default promotion (< int -> int32) in an 8-byte Darwin vararg slot.
                nsaa = abi_align_up(nsaa, 8);
                memcpy(stack_buf + nsaa, &sv, 8);
                nsaa += 8;
            }
            else {
                nsaa = abi_align_up(nsaa, t->align);
                memcpy(stack_buf + nsaa, src, t->size);
                nsaa += t->size;
            }
            break;
        }
        case ABI_INT_U: {
            const void *src = jl_data_ptr(v);
            uint64_t uv = 0;
            switch (t->size) {
            case 1: uv = (uint64_t)(*(const uint8_t*)src);  break;
            case 2: uv = (uint64_t)(*(const uint16_t*)src); break;
            case 4: uv = (uint64_t)(*(const uint32_t*)src); break;
            case 8: memcpy(&uv, src, 8);                    break;
            default: break;
            }
            if (ngrn < 8) {
                frame->x[ngrn++] = uv;
            }
            else if (is_va) {
                nsaa = abi_align_up(nsaa, 8);
                memcpy(stack_buf + nsaa, &uv, 8);
                nsaa += 8;
            }
            else {
                nsaa = abi_align_up(nsaa, t->align);
                memcpy(stack_buf + nsaa, src, t->size);
                nsaa += t->size;
            }
            break;
        }
        case ABI_INT128: {
            const void *src = jl_data_ptr(v);
            if (ngrn + 2 <= 8) {
                memcpy(&frame->x[ngrn], src, 16);
                ngrn += 2;
            }
            else {
                ngrn = 8;
                nsaa = abi_align_up(nsaa, 16);
                memcpy(stack_buf + nsaa, src, 16);
                nsaa += 16;
            }
            break;
        }
        case ABI_FP:
        case ABI_VEC: {
            const void *src = jl_data_ptr(v);
            if (nsrn < 8) {
                memcpy(&frame->v[nsrn], src, t->size);
                nsrn++;
            }
            else if (is_va) {
                if (t->kind == ABI_FP && t->size == 2) {
                    uint16_t hbits = 0;
                    memcpy(&hbits, src, 2);
                    double d = f16_bits_to_f64(hbits);
                    nsaa = abi_align_up(nsaa, 8);
                    memcpy(stack_buf + nsaa, &d, 8);
                    nsaa += 8;
                }
                else if (t->kind == ABI_FP && t->size == 4) {
                    float fv = 0.0f;
                    memcpy(&fv, src, 4);
                    double d = (double)fv;
                    nsaa = abi_align_up(nsaa, 8);
                    memcpy(stack_buf + nsaa, &d, 8);
                    nsaa += 8;
                }
                else {
                    size_t al = t->align < 8 ? 8 : t->align;
                    nsaa = abi_align_up(nsaa, al);
                    memcpy(stack_buf + nsaa, src, t->size);
                    nsaa += abi_align_up(t->size, 8);
                }
            }
            else {
                nsaa = abi_align_up(nsaa, t->align);
                memcpy(stack_buf + nsaa, src, t->size);
                nsaa += t->size;
            }
            break;
        }
        case ABI_HFA_HVA: {
            const char *src = (const char*)jl_data_ptr(v);
            if (nsrn + t->nelem <= 8) {
                for (uint8_t k = 0; k < t->nelem; k++) {
                    memcpy(&frame->v[nsrn + k], src + (size_t)k * t->elem_size, t->elem_size);
                }
                nsrn += t->nelem;
            }
            else {
                nsrn = 8;
                if (is_va) {
                    size_t al = t->elem_size < 8 ? 8 : t->elem_size;
                    nsaa = abi_align_up(nsaa, al);
                    memcpy(stack_buf + nsaa, src, t->size);
                    nsaa += abi_align_up(t->size, 8);
                }
                else {
                    nsaa = abi_align_up(nsaa, t->elem_size);
                    memcpy(stack_buf + nsaa, src, t->size);
                    nsaa += t->size;
                }
            }
            break;
        }
        case ABI_STRUCT_REG: {
            const void *src = jl_data_ptr(v);
            if (ngrn + t->nelem <= 8) {
                memcpy(&frame->x[ngrn], src, t->size);
                ngrn += t->nelem;
            }
            else {
                ngrn = 8;
                size_t al = t->align < 8 ? 8 : t->align;
                nsaa = abi_align_up(nsaa, al);
                memcpy(stack_buf + nsaa, src, t->size);
                nsaa += abi_align_up(t->size, 8);
            }
            break;
        }
        case ABI_STRUCT_INDIRECT: {
            byref_off = abi_align_up(byref_off, t->align);
            char *copy = byref_buf + byref_off;
            memcpy(copy, jl_data_ptr(v), t->size);
            byref_off += t->size;
            uint64_t ptr = (uint64_t)(uintptr_t)copy;
            if (ngrn < 8) {
                frame->x[ngrn++] = ptr;
            }
            else {
                nsaa = abi_align_up(nsaa, 8);
                memcpy(stack_buf + nsaa, &ptr, 8);
                nsaa += 8;
            }
            break;
        }
        }
    }
}

static jl_value_t *abi_box_call_return(jl_value_t *rt, const jl_arm64_type_t *rt_abi,
                                       const jl_arm64_frame_t *frame, const void *rbuf)
{
    if (rt == (jl_value_t*)jl_bottom_type)
        jl_error("ccall: function declared to return Union{} returned");
    switch (rt_abi->kind) {
    case ABI_VOID:
        return jl_nothing;
    case ABI_EMPTY:
        return jl_new_bits(rt, NULL);
    case ABI_BOXED: {
        // The callee returned the object itself; root it before `jl_isa`,
        // which may allocate.
        jl_value_t *v = (jl_value_t*)(uintptr_t)frame->x[0];
        if (v == NULL)
            jl_error("ccall: returned NULL where a Julia value was declared; "
                     "declare the return type as a `Ptr` if the callee can return NULL");
        JL_GC_PROMISE_ROOTED(v);
        JL_GC_PUSH1(&v);
        if (!jl_isa(v, rt))
            jl_type_error("ccall return value", rt, v);
        JL_GC_POP();
        return v;
    }
    case ABI_INT_S:
    case ABI_INT_U:
    case ABI_INT128:
    case ABI_STRUCT_REG:
        return jl_new_bits(rt, &frame->x[0]);
    case ABI_FP:
    case ABI_VEC:
        return jl_new_bits(rt, &frame->v[0]);
    case ABI_HFA_HVA: {
        char hfa_buf[64];
        for (uint8_t k = 0; k < rt_abi->nelem; k++)
            memcpy(hfa_buf + (size_t)k * rt_abi->elem_size, &frame->v[k], rt_abi->elem_size);
        return jl_new_bits(rt, hfa_buf);
    }
    case ABI_STRUCT_INDIRECT:
        return jl_new_bits(rt, rbuf);
    }
    ccall_unsupported("this return type");
}

// --- Static `@cfunction` trampoline pool ---

typedef struct {
    uint8_t  used;        // 0 = free, 1 = permanent (Ptr{Cvoid}), 2 = closure (Base.CFunction)
    uint8_t  ret_is_ref;  // 1 if declared return type was Ref{T}
    uint16_t nargs;
} jl_ios_cfunc_slot_t;

static pthread_mutex_t cfunc_lock = PTHREAD_MUTEX_INITIALIZER;
static jl_ios_cfunc_slot_t cfunc_slots[JL_CFUNC_POOL_SIZE];
// Single `Vector{Any}` of length `JL_CFUNC_POOL_SIZE * 4` registered in
// `jl_global_roots_list` via `jl_as_global_root`, holding `[fobj, declrt,
// c_rt, at]` for each active slot without modifying the GC.
static jl_array_t *cfunc_roots JL_GLOBALLY_ROOTED = NULL;

static void cfunc_ensure_roots(void)
{
    pthread_mutex_lock(&cfunc_lock);
    int ready = (cfunc_roots != NULL);
    pthread_mutex_unlock(&cfunc_lock);
    if (ready)
        return;

    jl_array_t *arr = jl_alloc_vec_any(JL_CFUNC_POOL_SIZE * 4);
    JL_GC_PUSH1(&arr);
    jl_as_global_root((jl_value_t*)arr, 1);
    pthread_mutex_lock(&cfunc_lock);
    if (cfunc_roots == NULL)
        cfunc_roots = arr;
    pthread_mutex_unlock(&cfunc_lock);
    JL_GC_POP();
}

static int cfunc_svec_same(jl_value_t *a, jl_value_t *b) JL_NOTSAFEPOINT
{
    if (a == b)
        return 1;
    if (!jl_is_svec(a) || !jl_is_svec(b))
        return 0;
    size_t n = jl_svec_len(a);
    if (n != jl_svec_len(b))
        return 0;
    for (size_t i = 0; i < n; i++) {
        if (jl_svecref(a, i) != jl_svecref(b, i))
            return 0;
    }
    return 1;
}

static void cfunc_slot_finalizer(void *obj) JL_NOTSAFEPOINT
{
    void **fields = (void**)obj;
    uintptr_t slot_plus_1 = (uintptr_t)fields[2];
    fields[0] = NULL;
    fields[2] = NULL;
    if (slot_plus_1 == 0 || slot_plus_1 > JL_CFUNC_POOL_SIZE)
        return;
    uint32_t slot = (uint32_t)(slot_plus_1 - 1);
    pthread_mutex_lock(&cfunc_lock);
    if (cfunc_slots[slot].used == 2) {
        cfunc_slots[slot].used = 0;
        cfunc_slots[slot].ret_is_ref = 0;
        cfunc_slots[slot].nargs = 0;
        if (cfunc_roots != NULL) {
            size_t base = (size_t)slot * 4;
            jl_array_ptr_set(cfunc_roots, base + 0, NULL);
            jl_array_ptr_set(cfunc_roots, base + 1, NULL);
            jl_array_ptr_set(cfunc_roots, base + 2, NULL);
            jl_array_ptr_set(cfunc_roots, base + 3, NULL);
        }
    }
    pthread_mutex_unlock(&cfunc_lock);
}

// Per-argument parsed location in the incoming C call frame (no GC pointers
// stored here; Pass 2 re-reads the type from the rooted `at` svec).
typedef struct {
    const void *src;            // direct source pointer (in frame or caller stack), or NULL
    uint8_t     needs_box;      // 1 if Pass 2 must box via jl_new_bits
    uint8_t     hfa_in_regs;    // 1 if HFA/HVA sits in frame->v[hfa_vreg .. hfa_vreg + hfa_nelem - 1]
    uint8_t     hfa_vreg;
    uint8_t     hfa_nelem;
    uint32_t    hfa_elem_size;
} cfunc_arg_loc_t;

// Separated into a NOINLINE helper so Clang cannot CSE the `JL_CONST_FUNC`
// `jl_get_pgcstack()` inside `jl_current_task` / `JL_GC_PUSH` with the NULL
// check performed before `jl_adopt_thread()` in `jl_ios_cfunc_dispatch`.
static NOINLINE void jl_ios_cfunc_dispatch_adopted(uint32_t slot, jl_arm64_frame_t *frame,
                                                   int adopted)
    JL_NOTSAFEPOINT_LEAVE JL_NOTSAFEPOINT_ENTER
{
    jl_task_t *ct = jl_current_task;
    jl_ptls_t ptls = ct->ptls;
    int8_t gc_state = jl_gc_unsafe_enter(ptls);
    // Match `src/llvm-ptls.cpp`: a freshly adopted foreign OS thread must
    // return to C in `JL_GC_STATE_SAFE` so GC on Julia threads never deadlocks.
    if (adopted)
        gc_state = JL_GC_STATE_SAFE;

    jl_value_t *fobj = NULL;
    jl_value_t *declrt = NULL;
    jl_value_t *c_rt = NULL;
    jl_value_t *at_val = NULL;
    jl_value_t *res = NULL;
    JL_GC_PUSH5(&fobj, &declrt, &c_rt, &at_val, &res);

    int active = 0;
    pthread_mutex_lock(&cfunc_lock);
    if (slot < JL_CFUNC_POOL_SIZE && cfunc_slots[slot].used != 0 && cfunc_roots != NULL) {
        size_t base = (size_t)slot * 4;
        fobj   = jl_array_ptr_ref(cfunc_roots, base + 0);
        declrt = jl_array_ptr_ref(cfunc_roots, base + 1);
        c_rt   = jl_array_ptr_ref(cfunc_roots, base + 2);
        at_val = jl_array_ptr_ref(cfunc_roots, base + 3);
        active = 1;
    }
    pthread_mutex_unlock(&cfunc_lock);

    if (!active || fobj == NULL || declrt == NULL || c_rt == NULL || !jl_is_svec(at_val))
        jl_error("cfunction: attempted to invoke an inactive or garbage-collected callback");

    jl_svec_t *at = (jl_svec_t*)at_val;
    size_t nargs = jl_svec_len(at);
    if (nargs > JL_CFUNC_MAX_ARGS)
        jl_error("cfunction: too many arguments");

    jl_arm64_type_t rt_abi = abi_classify_type(c_rt, 1, "cfunction");
    jl_arm64_type_t atypes[JL_CFUNC_MAX_ARGS];
    uint8_t is_ref[JL_CFUNC_MAX_ARGS];
    for (size_t i = 0; i < nargs; i++) {
        jl_value_t *ty = jl_svecref(at, i);
        if (jl_is_abstract_ref_type(ty)) {
            is_ref[i] = 1;
            memset(&atypes[i], 0, sizeof(atypes[i]));
            atypes[i].kind = ABI_INT_U;
            atypes[i].size = sizeof(void*);
            atypes[i].align = sizeof(void*);
        }
        else {
            is_ref[i] = 0;
            atypes[i] = abi_classify_type(ty, 0, "cfunction");
        }
    }

    jl_value_t **call_argv;
    JL_GC_PUSHARGS(call_argv, nargs + 1);
    call_argv[0] = fobj;

    cfunc_arg_loc_t locs[JL_CFUNC_MAX_ARGS];
    if (nargs > 0)
        memset(locs, 0, nargs * sizeof(cfunc_arg_loc_t));

    // Pass 1 (no allocations): resolve every argument's register/stack slot
    // and immediately root all incoming boxed `jl_value_t*` arguments in
    // `call_argv` before Pass 2 performs any GC allocations.
    unsigned ngrn = 0;
    unsigned nsrn = 0;
    size_t nsaa = 0;
    const char *sp = (const char*)frame->stack_ptr;

    for (size_t i = 0; i < nargs; i++) {
        jl_value_t *ty = jl_svecref(at, i);
        const jl_arm64_type_t *t = &atypes[i];

        if (is_ref[i]) {
            void *ptr = NULL;
            if (ngrn < 8) {
                ptr = (void*)(uintptr_t)frame->x[ngrn++];
            }
            else {
                nsaa = abi_align_up(nsaa, 8);
                memcpy(&ptr, sp + nsaa, 8);
                nsaa += 8;
            }
            jl_value_t *elem = jl_tparam0(ty);
            if (elem == (jl_value_t*)jl_any_type) {
                if (ptr == NULL)
                    jl_error("cfunction: NULL pointer passed for Ref{Any}");
                jl_value_t *v = *(jl_value_t**)ptr;
                JL_GC_PROMISE_ROOTED(v);
                call_argv[1 + i] = v;
            }
            else if (!ccall_boxed(elem) && jl_is_datatype(elem) && !((jl_datatype_t*)elem)->name->mutabl) {
                // Concrete immutable passed by C pointer `T*`: box in Pass 2
                // (without dereferencing for 0-byte types like `Ref{Tuple{}}`).
                if (jl_datatype_size(elem) != 0 && ptr == NULL)
                    jl_error("cfunction: NULL pointer passed for Ref{T}");
                locs[i].src = ptr;
                locs[i].needs_box = 1;
            }
            else {
                // Mutable, abstract, or opaque type: pointer is `jl_value_t*`.
                if (ptr == NULL)
                    jl_error("cfunction: NULL pointer passed for Ref{T}");
                jl_value_t *v = (jl_value_t*)ptr;
                JL_GC_PROMISE_ROOTED(v);
                call_argv[1 + i] = v;
            }
            continue;
        }

        switch (t->kind) {
        case ABI_VOID:
        case ABI_EMPTY:
            locs[i].needs_box = 1;
            locs[i].src = NULL;
            break;
        case ABI_BOXED: {
            void *ptr = NULL;
            if (ngrn < 8) {
                ptr = (void*)(uintptr_t)frame->x[ngrn++];
            }
            else {
                nsaa = abi_align_up(nsaa, 8);
                memcpy(&ptr, sp + nsaa, 8);
                nsaa += 8;
            }
            if (ptr == NULL)
                jl_error("cfunction: NULL pointer passed for boxed Julia argument");
            jl_value_t *v = (jl_value_t*)ptr;
            JL_GC_PROMISE_ROOTED(v);
            call_argv[1 + i] = v;
            break;
        }
        case ABI_INT_S:
        case ABI_INT_U:
            if (ngrn < 8) {
                locs[i].src = &frame->x[ngrn++];
            }
            else {
                nsaa = abi_align_up(nsaa, t->align);
                locs[i].src = sp + nsaa;
                nsaa += t->size;
            }
            locs[i].needs_box = 1;
            break;
        case ABI_INT128:
            if (ngrn + 2 <= 8) {
                locs[i].src = &frame->x[ngrn];
                ngrn += 2;
            }
            else {
                ngrn = 8;
                nsaa = abi_align_up(nsaa, 16);
                locs[i].src = sp + nsaa;
                nsaa += 16;
            }
            locs[i].needs_box = 1;
            break;
        case ABI_FP:
        case ABI_VEC:
            if (nsrn < 8) {
                locs[i].src = &frame->v[nsrn++];
            }
            else {
                nsaa = abi_align_up(nsaa, t->align);
                locs[i].src = sp + nsaa;
                nsaa += t->size;
            }
            locs[i].needs_box = 1;
            break;
        case ABI_HFA_HVA:
            if (nsrn + t->nelem <= 8) {
                locs[i].hfa_in_regs = 1;
                locs[i].hfa_vreg = (uint8_t)nsrn;
                locs[i].hfa_nelem = t->nelem;
                locs[i].hfa_elem_size = t->elem_size;
                nsrn += t->nelem;
            }
            else {
                nsrn = 8;
                nsaa = abi_align_up(nsaa, t->elem_size);
                locs[i].src = sp + nsaa;
                nsaa += t->size;
            }
            locs[i].needs_box = 1;
            break;
        case ABI_STRUCT_REG:
            if (ngrn + t->nelem <= 8) {
                locs[i].src = &frame->x[ngrn];
                ngrn += t->nelem;
            }
            else {
                ngrn = 8;
                size_t al = t->align < 8 ? 8 : t->align;
                nsaa = abi_align_up(nsaa, al);
                locs[i].src = sp + nsaa;
                nsaa += abi_align_up(t->size, 8);
            }
            locs[i].needs_box = 1;
            break;
        case ABI_STRUCT_INDIRECT: {
            void *ptr = NULL;
            if (ngrn < 8) {
                ptr = (void*)(uintptr_t)frame->x[ngrn++];
            }
            else {
                nsaa = abi_align_up(nsaa, 8);
                memcpy(&ptr, sp + nsaa, 8);
                nsaa += 8;
            }
            if (ptr == NULL)
                jl_error("cfunction: NULL pointer passed for indirect struct argument");
            locs[i].src = ptr;
            locs[i].needs_box = 1;
            break;
        }
        }
    }

    // Pass 2: box unboxed value arguments into `call_argv`.
    for (size_t i = 0; i < nargs; i++) {
        if (!locs[i].needs_box)
            continue;
        jl_value_t *box_ty = jl_svecref(at, i);
        if (is_ref[i])
            box_ty = jl_tparam0(box_ty);
        if (locs[i].hfa_in_regs) {
            char hfa_buf[64];
            for (uint8_t k = 0; k < locs[i].hfa_nelem; k++) {
                memcpy(hfa_buf + (size_t)k * locs[i].hfa_elem_size,
                       &frame->v[locs[i].hfa_vreg + k], locs[i].hfa_elem_size);
            }
            call_argv[1 + i] = jl_new_bits(box_ty, hfa_buf);
        }
        else {
            call_argv[1 + i] = jl_new_bits(box_ty, locs[i].src);
        }
    }

    // Invoke Julia callable with the latest world age, matching `emit_abi_call`.
    size_t last_age = ct->world_age;
    ct->world_age = jl_atomic_load_acquire(&jl_world_counter);
    res = jl_apply(call_argv, (uint32_t)(nargs + 1));
    ct->world_age = last_age;

    if (!jl_isa(res, declrt))
        jl_type_error("cfunction", declrt, res);

    // Clear return register slots before storing the C return value.
    frame->x[0] = 0;
    frame->x[1] = 0;
    memset(&frame->v[0], 0, 4 * sizeof(jl_arm64_vreg_t));

    switch (rt_abi.kind) {
    case ABI_VOID:
    case ABI_EMPTY:
        break;
    case ABI_BOXED:
        frame->x[0] = (uint64_t)(uintptr_t)res;
        break;
    case ABI_INT_S: {
        const void *src = jl_data_ptr(res);
        switch (rt_abi.size) {
        case 1: frame->x[0] = (uint64_t)(int64_t)(*(const int8_t*)src);  break;
        case 2: frame->x[0] = (uint64_t)(int64_t)(*(const int16_t*)src); break;
        case 4: frame->x[0] = (uint64_t)(int64_t)(*(const int32_t*)src); break;
        case 8: memcpy(&frame->x[0], src, 8);                            break;
        default: break;
        }
        break;
    }
    case ABI_INT_U: {
        const void *src = jl_data_ptr(res);
        switch (rt_abi.size) {
        case 1: frame->x[0] = (uint64_t)(*(const uint8_t*)src);  break;
        case 2: frame->x[0] = (uint64_t)(*(const uint16_t*)src); break;
        case 4: frame->x[0] = (uint64_t)(*(const uint32_t*)src); break;
        case 8: memcpy(&frame->x[0], src, 8);                    break;
        default: break;
        }
        break;
    }
    case ABI_INT128:
    case ABI_STRUCT_REG:
        memcpy(&frame->x[0], jl_data_ptr(res), rt_abi.size);
        break;
    case ABI_FP:
    case ABI_VEC:
        memcpy(&frame->v[0], jl_data_ptr(res), rt_abi.size);
        break;
    case ABI_HFA_HVA: {
        const char *src = (const char*)jl_data_ptr(res);
        for (uint8_t k = 0; k < rt_abi.nelem; k++)
            memcpy(&frame->v[k], src + (size_t)k * rt_abi.elem_size, rt_abi.elem_size);
        break;
    }
    case ABI_STRUCT_INDIRECT: {
        void *dst = (void*)(uintptr_t)frame->x8;
        if (dst == NULL)
            jl_error("cfunction: NULL indirect return pointer (x8)");
        memcpy(dst, jl_data_ptr(res), rt_abi.size);
        break;
    }
    }

    JL_GC_POP(); // call_argv
    JL_GC_POP(); // fobj, declrt, c_rt, at_val, res
    jl_gc_unsafe_leave(ptls, gc_state);
}

__attribute__((used, visibility("hidden")))
void jl_ios_cfunc_dispatch(uint32_t slot, jl_arm64_frame_t *frame) JL_NOTSAFEPOINT_ENTER
{
    int adopted = 0;
    if (jl_get_pgcstack() == NULL) {
        jl_adopt_thread();
        adopted = 1;
    }
    jl_ios_cfunc_dispatch_adopted(slot, frame, adopted);
}

static void abi_prepare_call_args(jl_svec_t *at, jl_value_t **argv, size_t nargs,
                                  jl_arm64_type_t *atypes)
{
    for (size_t i = 0; i < nargs; i++) {
        jl_value_t *ty = jl_svecref(at, i);
        jl_value_t *v = argv[i];
        // codegen's messages, from function_sig_t and verify_ref_type
        if (ty == (jl_value_t*)jl_nothing_type || ty == (jl_value_t*)jl_bottom_type)
            jl_errorf("ccall argument %zu type doesn't correspond to a C type", i + 1);
        if (jl_is_abstract_ref_type(ty)) {
            if (jl_is_typevar(jl_tparam0(ty)))
                jl_errorf("ccall argument %zu type Ref should have an element type, not Ref{<:T}.", i + 1);
            if (!jl_is_cpointer(v))
                jl_error("ccall: argument to Ref{T} is not a pointer");
            ty = (jl_value_t*)jl_voidpointer_type;
        }
        else if (ty == (jl_value_t*)jl_voidpointer_type) {
            if (!jl_is_cpointer(v))
                jl_type_error("ccall argument", ty, v);
        }
        else if (!jl_isa(v, ty)) {
            jl_type_error("ccall argument", ty, v);
        }
        atypes[i] = abi_classify_type(ty, 0, "ccall");
    }
}

static jl_value_t *abi_invoke_foreigncall(void *fptr, jl_value_t *rt,
                                          const jl_arm64_type_t *rt_abi,
                                          const jl_arm64_type_t *atypes,
                                          jl_value_t **argv, size_t nargs, size_t nreq,
                                          int gc_safe)
{
    size_t stack_bytes = 0;
    size_t byref_bytes = 0;
    abi_measure_call_buffers(atypes, nargs, nreq, &stack_bytes, &byref_bytes);
    size_t ret_bytes = (rt_abi->kind == ABI_STRUCT_INDIRECT) ? abi_align_up(rt_abi->size, 16) : 0;

    _Alignas(16) char inline_stack[JL_CCALL_INLINE_STACK];
    _Alignas(16) char inline_byref[JL_CCALL_INLINE_BYREF];
    _Alignas(16) char inline_ret[JL_CCALL_INLINE_RET];

    size_t heap_total = 0;
    size_t stack_off = 0, byref_off = 0, ret_off = 0;
    int stack_on_heap = (stack_bytes > JL_CCALL_INLINE_STACK);
    int byref_on_heap = (byref_bytes > JL_CCALL_INLINE_BYREF);
    int ret_on_heap   = (ret_bytes   > JL_CCALL_INLINE_RET);
    if (stack_on_heap) {
        stack_off = heap_total;
        heap_total += stack_bytes;
    }
    if (byref_on_heap) {
        byref_off = heap_total;
        heap_total += byref_bytes;
    }
    if (ret_on_heap) {
        ret_off = heap_total;
        heap_total += ret_bytes;
    }

    char *heap_buf = NULL;
    char *stack_buf = inline_stack;
    char *byref_buf = inline_byref;
    char *rbuf      = inline_ret;
    if (stack_on_heap || byref_on_heap || ret_on_heap) {
        if (heap_total == 0 || heap_total < stack_bytes ||
                heap_total < byref_bytes || heap_total < ret_bytes)
            jl_error("ccall: argument buffer size overflow");
        heap_buf = (char*)malloc_s(heap_total);
        if (heap_buf == NULL)
            jl_throw(jl_memory_exception);
        if (stack_on_heap)
            stack_buf = heap_buf + stack_off;
        if (byref_on_heap)
            byref_buf = heap_buf + byref_off;
        if (ret_on_heap)
            rbuf = heap_buf + ret_off;
    }
    if (stack_bytes > 0)
        memset(stack_buf, 0, stack_bytes);

    jl_arm64_frame_t frame;
    memset(&frame, 0, sizeof(frame));
    if (rt_abi->kind == ABI_STRUCT_INDIRECT)
        frame.x8 = (uint64_t)(uintptr_t)rbuf;

    abi_pack_call_args(atypes, argv, nargs, nreq, &frame, stack_buf, byref_buf);

    if (heap_buf != NULL) {
        jl_value_t *result = NULL;
        JL_GC_PUSH1(&result);
        JL_TRY {
            if (gc_safe) {
                jl_ptls_t ptls = jl_current_task->ptls;
                int8_t gc_state = jl_gc_safe_enter(ptls);
                jl_ios_arm64_call((void (*)(void))fptr, &frame, stack_buf, stack_bytes);
                jl_gc_safe_leave(ptls, gc_state);
            }
            else {
                jl_ios_arm64_call((void (*)(void))fptr, &frame, stack_buf, stack_bytes);
            }
            result = abi_box_call_return(rt, rt_abi, &frame, rbuf);
        }
        JL_CATCH {
            free(heap_buf);
            jl_rethrow();
        }
        free(heap_buf);
        JL_GC_POP();
        return result;
    }

    if (gc_safe) {
        jl_ptls_t ptls = jl_current_task->ptls;
        int8_t gc_state = jl_gc_safe_enter(ptls);
        jl_ios_arm64_call((void (*)(void))fptr, &frame, stack_buf, stack_bytes);
        jl_gc_safe_leave(ptls, gc_state);
    }
    else {
        jl_ios_arm64_call((void (*)(void))fptr, &frame, stack_buf, stack_bytes);
    }
    return abi_box_call_return(rt, rt_abi, &frame, rbuf);
}

// --- Interpreted `ccall("llvm.*", llvmcall, ...)` intrinsic dispatch ---

__extension__ typedef unsigned __int128 abi_u128_t;
__extension__ typedef __int128          abi_i128_t;

// IEEE-754 binary64 -> binary16 conversion (round-to-nearest-even).
static uint16_t f64_to_f16_bits(double d) JL_NOTSAFEPOINT
{
    uint64_t bits;
    memcpy(&bits, &d, sizeof(bits));
    uint16_t sign = (uint16_t)((bits >> 48) & 0x8000u);
    int64_t exp = (int64_t)((bits >> 52) & 0x7FFu) - 1023;
    uint64_t frac = bits & 0xFFFFFFFFFFFFFULL;

    if (exp == 1024) {
        if (frac == 0)
            return (uint16_t)(sign | 0x7C00u);
        uint16_t payload = (uint16_t)(frac >> 42);
        return (uint16_t)(sign | 0x7E00u | (payload ? payload : 1u));
    }
    if (exp > 15)
        return (uint16_t)(sign | 0x7C00u);
    if (exp >= -14) {
        uint64_t mant = frac >> 42;
        uint64_t rem  = frac & ((1ULL << 42) - 1);
        uint64_t half = 1ULL << 41;
        if (rem > half || (rem == half && (mant & 1ULL))) {
            mant++;
            if (mant == 0x400ULL) {
                mant = 0;
                exp++;
                if (exp > 15)
                    return (uint16_t)(sign | 0x7C00u);
            }
        }
        return (uint16_t)(sign | ((uint16_t)(exp + 15) << 10) | (uint16_t)mant);
    }
    if (exp >= -25) {
        uint64_t sig = (1ULL << 52) | frac;
        unsigned shift = (unsigned)(-14 - exp) + 42;
        uint64_t mant = sig >> shift;
        uint64_t mask = (1ULL << shift) - 1;
        uint64_t rem  = sig & mask;
        uint64_t half = 1ULL << (shift - 1);
        if (rem > half || (rem == half && (mant & 1ULL)))
            mant++;
        return (uint16_t)(sign | (uint16_t)mant);
    }
    return sign;
}

static double abi_powi_f64(double x, int64_t n) JL_NOTSAFEPOINT
{
    if (n == 0)
        return 1.0;
    int neg = (n < 0);
    uint64_t exp = neg ? (uint64_t)(-(n + 1)) + 1ULL : (uint64_t)n;
    double res = 1.0;
    double base = x;
    while (exp > 0) {
        if (exp & 1ULL)
            res *= base;
        exp >>= 1;
        if (exp > 0)
            base *= base;
    }
    return neg ? (1.0 / res) : res;
}

static float abi_powi_f32(float x, int64_t n) JL_NOTSAFEPOINT
{
    if (n == 0)
        return 1.0f;
    int neg = (n < 0);
    uint64_t exp = neg ? (uint64_t)(-(n + 1)) + 1ULL : (uint64_t)n;
    float res = 1.0f;
    float base = x;
    while (exp > 0) {
        if (exp & 1ULL)
            res *= base;
        exp >>= 1;
        if (exp > 0)
            base *= base;
    }
    return neg ? (1.0f / res) : res;
}

static double abi_roundeven(double x) JL_NOTSAFEPOINT
{
    if (!isfinite(x))
        return x;
    double r = round(x);
    if (fabs(x - r) == 0.5) {
        double half = r * 0.5;
        if (half != trunc(half))
            r = (r > 0.0) ? (r - 1.0) : (r + 1.0);
    }
    return copysign(r, x);
}

static double abi_fp_minimum(double a, double b) JL_NOTSAFEPOINT
{
    if (isnan(a)) return a;
    if (isnan(b)) return b;
    if (a == 0.0 && b == 0.0)
        return signbit(a) ? a : b;
    return a < b ? a : b;
}

static double abi_fp_maximum(double a, double b) JL_NOTSAFEPOINT
{
    if (isnan(a)) return a;
    if (isnan(b)) return b;
    if (a == 0.0 && b == 0.0)
        return signbit(a) ? b : a;
    return a > b ? a : b;
}

// Return pointer to the type suffix following `base` ("" if exact name with
// no suffix, or text after '.' if explicitly suffixed), or NULL on mismatch.
static const char *llvm_intr_suffix(const char *name, const char *base) JL_NOTSAFEPOINT
{
    size_t blen = strlen(base);
    if (strncmp(name, base, blen) != 0)
        return NULL;
    if (name[blen] == '\0')
        return name + blen;
    if (name[blen] == '.')
        return name + blen + 1;
    return NULL;
}

// Describe either a scalar primitive or a homogeneous `NTuple{N, VecElement{T}}`
// vector (for arbitrary lane count N >= 1) used by LLVM intrinsics.
typedef struct {
    uint32_t nlanes;
    uint32_t elem_sz;   // 1, 2, 4, 8, or 16
    int      is_fp;     // 1 for Float16/Float32/Float64
} llvm_vec_info_t;

static int llvm_type_suffix_eq(const char *suffix, size_t slen, const llvm_vec_info_t *info) JL_NOTSAFEPOINT
{
    char expected[32];
    int n;
    if (info->nlanes == 1)
        n = snprintf(expected, sizeof(expected), "%c%u", info->is_fp ? 'f' : 'i', info->elem_sz * 8);
    else
        n = snprintf(expected, sizeof(expected), "v%u%c%u", info->nlanes, info->is_fp ? 'f' : 'i', info->elem_sz * 8);
    return n > 0 && (size_t)n == slen && memcmp(suffix, expected, slen) == 0;
}

// Match an LLVM intrinsic whose single overloaded type (if explicitly suffixed)
// must match `info`.
static int llvm_intr_match1(const char *name, const char *base, const llvm_vec_info_t *info) JL_NOTSAFEPOINT
{
    const char *suf = llvm_intr_suffix(name, base);
    if (suf == NULL)
        return 0;
    if (suf[0] == '\0')
        return 1;
    return llvm_type_suffix_eq(suf, strlen(suf), info);
}

static int llvm_is_bool_vec(jl_value_t *ty, uint32_t nlanes) JL_NOTSAFEPOINT
{
    if (nlanes == 1)
        return ty == (jl_value_t*)jl_bool_type;
    if (!jl_is_datatype(ty))
        return 0;
    jl_datatype_t *dt = (jl_datatype_t*)ty;
    if (!dt->isconcretetype || dt->types == NULL || dt->name->mutabl || dt->layout == NULL ||
            jl_is_layout_opaque(dt->layout) || dt->layout->npointers != 0 ||
            !dt->layout->flags.isbitsegal || dt->layout->flags.haspadding)
        return 0;
    if (dt->layout->nfields != nlanes || jl_datatype_size(dt) != nlanes)
        return 0;
    jl_value_t *ft0 = jl_field_type_concrete(dt, 0);
    if (!jl_is_datatype(ft0) || ((jl_datatype_t*)ft0)->name != jl_vecelement_typename ||
            ((jl_datatype_t*)ft0)->types == NULL)
        return 0;
    if (jl_field_type_concrete((jl_datatype_t*)ft0, 0) != (jl_value_t*)jl_bool_type)
        return 0;
    for (size_t i = 1; i < nlanes; i++) {
        if (jl_field_type_concrete(dt, i) != ft0)
            return 0;
    }
    return 1;
}

static int llvm_classify_elem(jl_value_t *ty, llvm_vec_info_t *out)
{
    if (!jl_is_datatype(ty))
        return 0;
    jl_datatype_t *dt = (jl_datatype_t*)ty;
    if (!dt->isconcretetype || dt->layout == NULL || jl_is_layout_opaque(dt->layout))
        return 0;

    jl_datatype_t *elem = dt;
    uint32_t nlanes = 1;
    if (!jl_is_primitivetype(ty)) {
        if (dt->name->mutabl || dt->layout->npointers != 0 ||
                !dt->layout->flags.isbitsegal || dt->layout->flags.haspadding)
            return 0;
        size_t nf = dt->layout->nfields;
        if (nf == 0 || nf > 64)
            return 0;
        jl_value_t *ft0 = jl_field_type(dt, 0);
        if (!jl_is_datatype(ft0) || ((jl_datatype_t*)ft0)->name != jl_vecelement_typename)
            return 0;
        for (size_t i = 1; i < nf; i++) {
            if (jl_field_type(dt, i) != ft0)
                return 0;
        }
        jl_value_t *inner = jl_field_type((jl_datatype_t*)ft0, 0);
        if (!jl_is_primitivetype(inner))
            return 0;
        elem = (jl_datatype_t*)inner;
        nlanes = (uint32_t)nf;
    }

    uint32_t esz = jl_datatype_size(elem);
    if (esz != 1 && esz != 2 && esz != 4 && esz != 8 && esz != 16)
        return 0;
    if (jl_datatype_size(dt) != (size_t)nlanes * esz)
        return 0;

    // `Bool` is LLVM `i1` (not `i8`), and pointers / `BFloat16` / custom
    // `AbstractFloat` subtypes cannot be safely treated as standard IEEE FP
    // or signless integer lanes.
    if (elem == jl_bool_type || elem == jl_bfloat16_type ||
            jl_is_cpointer_type((jl_value_t*)elem))
        return 0;

    int is_fp = (elem == jl_float16_type || elem == jl_float32_type || elem == jl_float64_type);
    if (!is_fp &&
            elem != jl_int8_type && elem != jl_uint8_type &&
            elem != jl_int16_type && elem != jl_uint16_type &&
            elem != jl_int32_type && elem != jl_uint32_type &&
            elem != jl_int64_type && elem != jl_uint64_type) {
        JL_GC_PUSH1(&elem);
        int bad_fp = (jl_floatingpoint_type != NULL &&
                      jl_subtype((jl_value_t*)elem, (jl_value_t*)jl_floatingpoint_type));
        JL_GC_POP();
        if (bad_fp)
            return 0;
    }

    out->nlanes = nlanes;
    out->elem_sz = esz;
    out->is_fp = is_fp;
    return 1;
}

static abi_u128_t llvm_read_uint(const char *p, uint32_t sz) JL_NOTSAFEPOINT
{
    switch (sz) {
    case 1: { uint8_t v = 0; memcpy(&v, p, 1); return v; }
    case 2: { uint16_t v = 0; memcpy(&v, p, 2); return v; }
    case 4: { uint32_t v = 0; memcpy(&v, p, 4); return v; }
    case 8: { uint64_t v = 0; memcpy(&v, p, 8); return v; }
    case 16: { abi_u128_t v = 0; memcpy(&v, p, 16); return v; }
    default: return 0;
    }
}

static abi_i128_t llvm_read_sint(const char *p, uint32_t sz) JL_NOTSAFEPOINT
{
    switch (sz) {
    case 1: { int8_t v = 0; memcpy(&v, p, 1); return v; }
    case 2: { int16_t v = 0; memcpy(&v, p, 2); return v; }
    case 4: { int32_t v = 0; memcpy(&v, p, 4); return v; }
    case 8: { int64_t v = 0; memcpy(&v, p, 8); return v; }
    case 16: { abi_i128_t v = 0; memcpy(&v, p, 16); return v; }
    default: return 0;
    }
}

static void llvm_write_uint(char *p, uint32_t sz, abi_u128_t v) JL_NOTSAFEPOINT
{
    switch (sz) {
    case 1: { uint8_t x = (uint8_t)v; memcpy(p, &x, 1); break; }
    case 2: { uint16_t x = (uint16_t)v; memcpy(p, &x, 2); break; }
    case 4: { uint32_t x = (uint32_t)v; memcpy(p, &x, 4); break; }
    case 8: { uint64_t x = (uint64_t)v; memcpy(p, &x, 8); break; }
    case 16: memcpy(p, &v, 16); break;
    default: break;
    }
}

static double llvm_read_fp(const char *p, uint32_t sz) JL_NOTSAFEPOINT
{
    if (sz == 2) {
        uint16_t h = 0;
        memcpy(&h, p, 2);
        return f16_bits_to_f64(h);
    }
    if (sz == 4) {
        float f = 0.0f;
        memcpy(&f, p, 4);
        return (double)f;
    }
    double d = 0.0;
    memcpy(&d, p, 8);
    return d;
}

static void llvm_write_fp(char *p, uint32_t sz, double d) JL_NOTSAFEPOINT
{
    if (sz == 2) {
        uint16_t h = f64_to_f16_bits(d);
        memcpy(p, &h, 2);
    }
    else if (sz == 4) {
        float f = (float)d;
        memcpy(p, &f, 4);
    }
    else {
        memcpy(p, &d, 8);
    }
}

static abi_u128_t llvm_mask_bits(uint32_t bits) JL_NOTSAFEPOINT
{
    return (bits >= 128) ? ~(abi_u128_t)0 : (((abi_u128_t)1 << bits) - 1);
}

static abi_u128_t llvm_bswap_u128(abi_u128_t x, uint32_t sz) JL_NOTSAFEPOINT
{
    uint8_t in[16], out[16];
    memcpy(in, &x, 16);
    memset(out, 0, 16);
    for (uint32_t i = 0; i < sz; i++)
        out[i] = in[sz - 1 - i];
    abi_u128_t r = 0;
    memcpy(&r, out, 16);
    return r;
}

static abi_u128_t llvm_bitreverse_u128(abi_u128_t x, uint32_t bits) JL_NOTSAFEPOINT
{
    abi_u128_t r = 0;
    for (uint32_t i = 0; i < bits; i++) {
        if ((x >> i) & 1)
            r |= ((abi_u128_t)1 << (bits - 1 - i));
    }
    return r;
}

static uint32_t llvm_ctpop_u128(abi_u128_t x) JL_NOTSAFEPOINT
{
    uint64_t lo = (uint64_t)x;
    uint64_t hi = (uint64_t)(x >> 64);
    return (uint32_t)(__builtin_popcountll(lo) + __builtin_popcountll(hi));
}

static uint32_t llvm_ctlz_u128(abi_u128_t x, uint32_t bits) JL_NOTSAFEPOINT
{
    if (x == 0)
        return bits;
    uint64_t hi = (uint64_t)(x >> 64);
    uint64_t lo = (uint64_t)x;
    uint32_t lz128 = hi ? (uint32_t)__builtin_clzll(hi) : (64u + (uint32_t)__builtin_clzll(lo));
    return lz128 - (128u - bits);
}

static uint32_t llvm_cttz_u128(abi_u128_t x, uint32_t bits) JL_NOTSAFEPOINT
{
    if (x == 0)
        return bits;
    uint64_t lo = (uint64_t)x;
    uint64_t hi = (uint64_t)(x >> 64);
    return lo ? (uint32_t)__builtin_ctzll(lo) : (64u + (uint32_t)__builtin_ctzll(hi));
}

static jl_value_t *abi_interpret_llvmcall(jl_value_t *callee, jl_value_t *lib,
                                          jl_value_t *rt, jl_svec_t *at, size_t nreq,
                                          int gc_safe, jl_value_t **argv, size_t nargs)
{
    if (lib != NULL)
        jl_error("llvmcall doesn't support dynamic libraries");
    if (nreq != 0)
        ccall_unsupported("variadic llvmcall");

    const char *name = NULL;
    if (jl_is_string(callee))
        name = jl_string_data(callee);
    else if (jl_is_symbol(callee))
        name = jl_symbol_name((jl_sym_t*)callee);
    else
        jl_error("llvmcall doesn't support dynamic names");

    // `ccall("extern <sym>", llvmcall, ...)` calls a C symbol directly
    // (rejecting `extern llvm.*`, matching `src/ccall.cpp`).
    if (strncmp(name, "extern ", 7) == 0) {
        const char *sym_name = name + 7;
        if (sym_name[0] == '\0' || strncmp(sym_name, "llvm.", 5) == 0)
            jl_error("llvmcall only supports intrinsic calls");
        jl_sym_t *sym = jl_symbol(sym_name);
        return jl_interpret_foreigncall((jl_value_t*)sym, NULL, rt, at, 0,
                                        jl_symbol("ccall"), gc_safe, argv, nargs);
    }

    // Type-check every argument against `at` first.
    for (size_t i = 0; i < nargs; i++) {
        jl_value_t *ty = jl_svecref(at, i);
        jl_value_t *v = argv[i];
        if (jl_is_abstract_ref_type(ty)) {
            if (!jl_is_cpointer(v))
                jl_error("ccall: argument to Ref{T} is not a pointer");
        }
        else if (ty == (jl_value_t*)jl_voidpointer_type) {
            if (!jl_is_cpointer(v))
                jl_type_error("ccall argument", ty, v);
        }
        else if (!jl_isa(v, ty)) {
            jl_type_error("ccall argument", jl_svecref(at, i), argv[i]);
        }
    }

    if (strncmp(name, "llvm.", 5) != 0) {
        jl_errorf("ccall: llvmcall target '%s' is not supported by the interpreter; "
                  "this method must be compiled into the system image to call it", name);
    }

    // No-op / optimizer hint intrinsics.
    if (strcmp(name, "llvm.assume") == 0 &&
            rt == (jl_value_t*)jl_nothing_type && nargs == 1 &&
            jl_svecref(at, 0) == (jl_value_t*)jl_bool_type) {
        return jl_nothing;
    }
    if (rt == (jl_value_t*)jl_nothing_type &&
            (llvm_intr_suffix(name, "llvm.prefetch") != NULL ||
             llvm_intr_suffix(name, "llvm.lifetime.start") != NULL ||
             llvm_intr_suffix(name, "llvm.lifetime.end") != NULL ||
             llvm_intr_suffix(name, "llvm.invariant.end") != NULL)) {
        return jl_nothing;
    }
    if (llvm_intr_suffix(name, "llvm.invariant.start") != NULL &&
            rt == (jl_value_t*)jl_voidpointer_type) {
        return jl_box_voidpointer(NULL);
    }
    if (llvm_intr_suffix(name, "llvm.expect") != NULL &&
            nargs == 2 && jl_svecref(at, 0) == rt && jl_svecref(at, 1) == rt) {
        const char *suf = llvm_intr_suffix(name, "llvm.expect");
        if (rt == (jl_value_t*)jl_bool_type) {
            if (suf[0] == '\0' || strcmp(suf, "i1") == 0)
                return argv[0];
        }
        else {
            llvm_vec_info_t vi;
            if (llvm_classify_elem(rt, &vi) && vi.nlanes == 1 && !vi.is_fp &&
                    llvm_intr_match1(name, "llvm.expect", &vi))
                return argv[0];
        }
    }

    // Memory intrinsics: memcpy / memmove / memset.
    if ((llvm_intr_suffix(name, "llvm.memcpy") != NULL ||
         llvm_intr_suffix(name, "llvm.memmove") != NULL) &&
            rt == (jl_value_t*)jl_nothing_type && nargs == 4 &&
            jl_is_cpointer(argv[0]) && jl_is_cpointer(argv[1]) &&
            jl_svecref(at, 3) == (jl_value_t*)jl_bool_type) {
        llvm_vec_info_t len_info;
        if (llvm_classify_elem(jl_svecref(at, 2), &len_info) &&
                len_info.nlanes == 1 && !len_info.is_fp && len_info.elem_sz <= 8) {
            const char *suf = llvm_intr_suffix(name, "llvm.memcpy");
            int is_cpy = (suf != NULL);
            if (!is_cpy)
                suf = llvm_intr_suffix(name, "llvm.memmove");
            const char *last_dot = (suf != NULL && suf[0] != '\0') ? strrchr(suf, '.') : NULL;
            const char *len_suf = last_dot ? (last_dot + 1) : suf;
            if (suf != NULL && (suf[0] == '\0' ||
                    llvm_type_suffix_eq(len_suf, strlen(len_suf), &len_info))) {
                void *dst = jl_unbox_voidpointer(argv[0]);
                const void *src = jl_unbox_voidpointer(argv[1]);
                size_t len = (size_t)llvm_read_uint((const char*)jl_data_ptr(argv[2]), len_info.elem_sz);
                if (len > 0) {
                    if (dst == NULL || src == NULL)
                        jl_error("ccall: null pointer passed to llvm memory intrinsic");
                    if (is_cpy)
                        memcpy(dst, src, len);
                    else
                        memmove(dst, src, len);
                }
                return jl_nothing;
            }
        }
    }
    if (llvm_intr_suffix(name, "llvm.memset") != NULL &&
            rt == (jl_value_t*)jl_nothing_type && nargs == 4 &&
            jl_is_cpointer(argv[0]) &&
            jl_svecref(at, 3) == (jl_value_t*)jl_bool_type) {
        llvm_vec_info_t val_info, len_info;
        if (llvm_classify_elem(jl_svecref(at, 1), &val_info) &&
                val_info.nlanes == 1 && !val_info.is_fp && val_info.elem_sz == 1 &&
                llvm_classify_elem(jl_svecref(at, 2), &len_info) &&
                len_info.nlanes == 1 && !len_info.is_fp && len_info.elem_sz <= 8) {
            const char *suf = llvm_intr_suffix(name, "llvm.memset");
            const char *last_dot = (suf[0] != '\0') ? strrchr(suf, '.') : NULL;
            const char *len_suf = last_dot ? (last_dot + 1) : suf;
            if (suf[0] == '\0' || llvm_type_suffix_eq(len_suf, strlen(len_suf), &len_info)) {
                void *dst = jl_unbox_voidpointer(argv[0]);
                uint8_t val = (uint8_t)llvm_read_uint((const char*)jl_data_ptr(argv[1]), 1);
                size_t len = (size_t)llvm_read_uint((const char*)jl_data_ptr(argv[2]), len_info.elem_sz);
                if (len > 0) {
                    if (dst == NULL)
                        jl_error("ccall: null pointer passed to llvm memory intrinsic");
                    memset(dst, val, len);
                }
                return jl_nothing;
            }
        }
    }

    // Overflow intrinsics returning a 2-field immutable struct such as
    // `Tuple{T, Bool}` or `Pair{NTuple{N, VecElement{T}}, NTuple{N, VecElement{Bool}}}`.
    if ((llvm_intr_suffix(name, "llvm.sadd.with.overflow") != NULL ||
         llvm_intr_suffix(name, "llvm.uadd.with.overflow") != NULL ||
         llvm_intr_suffix(name, "llvm.ssub.with.overflow") != NULL ||
         llvm_intr_suffix(name, "llvm.usub.with.overflow") != NULL ||
         llvm_intr_suffix(name, "llvm.smul.with.overflow") != NULL ||
         llvm_intr_suffix(name, "llvm.umul.with.overflow") != NULL) &&
            nargs == 2 && jl_is_datatype(rt)) {
        jl_datatype_t *rdt = (jl_datatype_t*)rt;
        if (rdt->isconcretetype && !rdt->name->mutabl && rdt->layout != NULL &&
                !jl_is_layout_opaque(rdt->layout) && rdt->layout->npointers == 0 &&
                jl_datatype_nfields(rdt) == 2) {
            jl_value_t *ft0 = jl_field_type(rdt, 0);
            llvm_vec_info_t vi;
            if (ft0 == jl_svecref(at, 0) && ft0 == jl_svecref(at, 1) &&
                    llvm_classify_elem(ft0, &vi) && !vi.is_fp &&
                    llvm_is_bool_vec(jl_field_type(rdt, 1), vi.nlanes)) {
                int op = -1;
                if      (llvm_intr_match1(name, "llvm.uadd.with.overflow", &vi)) op = 0;
                else if (llvm_intr_match1(name, "llvm.usub.with.overflow", &vi)) op = 1;
                else if (llvm_intr_match1(name, "llvm.sadd.with.overflow", &vi)) op = 2;
                else if (llvm_intr_match1(name, "llvm.ssub.with.overflow", &vi)) op = 3;
                else if (llvm_intr_match1(name, "llvm.umul.with.overflow", &vi)) op = 4;
                else if (llvm_intr_match1(name, "llvm.smul.with.overflow", &vi)) op = 5;

                size_t off0 = jl_field_offset(rdt, 0);
                size_t off1 = jl_field_offset(rdt, 1);
                size_t val_bytes = (size_t)vi.nlanes * vi.elem_sz;
                char out[1280];
                if (op >= 0 && jl_datatype_size(rdt) <= sizeof(out) &&
                        off0 + val_bytes <= sizeof(out) && off1 + vi.nlanes <= sizeof(out)) {
                    memset(out, 0, jl_datatype_size(rdt));
                    uint32_t bits = vi.elem_sz * 8;
                    abi_u128_t mask = llvm_mask_bits(bits);
                    abi_u128_t signbit_m = (abi_u128_t)1 << (bits - 1);
                    const char *a0 = (const char*)jl_data_ptr(argv[0]);
                    const char *a1 = (const char*)jl_data_ptr(argv[1]);
                    for (uint32_t lane = 0; lane < vi.nlanes; lane++) {
                        size_t loff = (size_t)lane * vi.elem_sz;
                        abi_u128_t ua = llvm_read_uint(a0 + loff, vi.elem_sz);
                        abi_u128_t ub = llvm_read_uint(a1 + loff, vi.elem_sz);
                        abi_i128_t sa = llvm_read_sint(a0 + loff, vi.elem_sz);
                        abi_i128_t sb = llvm_read_sint(a1 + loff, vi.elem_sz);
                        abi_u128_t res = 0;
                        int ovf = 0;
                        switch (op) {
                        case 0: // uadd
                            res = (ua + ub) & mask;
                            ovf = (res < ua);
                            break;
                        case 1: // usub
                            res = (ua - ub) & mask;
                            ovf = (ua < ub);
                            break;
                        case 2: // sadd
                            res = (ua + ub) & mask;
                            ovf = (((ua ^ res) & (ub ^ res) & signbit_m) != 0);
                            break;
                        case 3: // ssub
                            res = (ua - ub) & mask;
                            ovf = (((ua ^ ub) & (ua ^ res) & signbit_m) != 0);
                            break;
                        case 4: // umul
                            res = (ua * ub) & mask;
                            if (bits < 128) {
                                ovf = ((ua * ub) > mask);
                            }
                            else {
                                uint64_t alo = (uint64_t)ua, ahi = (uint64_t)(ua >> 64);
                                uint64_t blo = (uint64_t)ub, bhi = (uint64_t)(ub >> 64);
                                abi_u128_t p0 = (abi_u128_t)alo * blo;
                                abi_u128_t p1 = (abi_u128_t)alo * bhi;
                                abi_u128_t p2 = (abi_u128_t)ahi * blo;
                                abi_u128_t hi = (p0 >> 64) + (uint64_t)p1 + (uint64_t)p2;
                                ovf = ((ahi != 0 && bhi != 0) || (p1 >> 64) != 0 ||
                                       (p2 >> 64) != 0 || (hi >> 64) != 0);
                            }
                            break;
                        default: // smul
                            res = (ua * ub) & mask;
                            if (bits < 128) {
                                abi_i128_t prod = sa * sb;
                                abi_i128_t lo = -((abi_i128_t)1 << (bits - 1));
                                abi_i128_t hi = ((abi_i128_t)1 << (bits - 1)) - 1;
                                ovf = (prod < lo || prod > hi);
                            }
                            else {
                                int neg = (sa < 0) ^ (sb < 0);
                                abi_u128_t ma = (sa < 0) ? (~ua + 1) : ua;
                                abi_u128_t mb = (sb < 0) ? (~ub + 1) : ub;
                                uint64_t alo = (uint64_t)ma, ahi = (uint64_t)(ma >> 64);
                                uint64_t blo = (uint64_t)mb, bhi = (uint64_t)(mb >> 64);
                                abi_u128_t p0 = (abi_u128_t)alo * blo;
                                abi_u128_t p1 = (abi_u128_t)alo * bhi;
                                abi_u128_t p2 = (abi_u128_t)ahi * blo;
                                abi_u128_t hi = (p0 >> 64) + (uint64_t)p1 + (uint64_t)p2;
                                int uovf = ((ahi != 0 && bhi != 0) || (p1 >> 64) != 0 ||
                                            (p2 >> 64) != 0 || (hi >> 64) != 0);
                                abi_u128_t uprod = ma * mb;
                                abi_u128_t max_mag = neg ? ((abi_u128_t)1 << 127)
                                                         : (((abi_u128_t)1 << 127) - 1);
                                ovf = uovf || (uprod > max_mag);
                            }
                            break;
                        }
                        llvm_write_uint(out + off0 + loff, vi.elem_sz, res);
                        out[off1 + lane] = (char)(ovf ? 1 : 0);
                    }
                    return jl_new_bits(rt, out);
                }
            }
        }
    }

    // Scalar & vector FP and integer elementwise intrinsics returning `rt`.
    llvm_vec_info_t rinfo;
    if (!llvm_classify_elem(rt, &rinfo)) {
        jl_errorf("ccall: llvmcall intrinsic '%s' is not supported by the interpreter; "
                  "this method must be compiled into the system image to call it", name);
    }

    size_t out_bytes = (size_t)rinfo.nlanes * rinfo.elem_sz;
    if (out_bytes > 1024) {
        jl_errorf("ccall: llvmcall intrinsic '%s' vector width exceeds interpreter limit", name);
    }
    char outbuf[1024];
    memset(outbuf, 0, out_bytes);

    if (rinfo.is_fp) {
        // `llvm.powi`: (F, Int32/Int64) -> F
        const char *powi_suf = llvm_intr_suffix(name, "llvm.powi");
        if (powi_suf != NULL && nargs == 2 && jl_svecref(at, 0) == rt) {
            llvm_vec_info_t einfo;
            if (llvm_classify_elem(jl_svecref(at, 1), &einfo) && einfo.nlanes == 1 && !einfo.is_fp && einfo.elem_sz <= 8) {
                int suf_ok = 0;
                if (powi_suf[0] == '\0') {
                    suf_ok = 1;
                }
                else {
                    const char *dot = strchr(powi_suf, '.');
                    if (dot == NULL)
                        suf_ok = llvm_type_suffix_eq(powi_suf, strlen(powi_suf), &rinfo);
                    else
                        suf_ok = llvm_type_suffix_eq(powi_suf, (size_t)(dot - powi_suf), &rinfo) &&
                                 llvm_type_suffix_eq(dot + 1, strlen(dot + 1), &einfo);
                }
                if (suf_ok) {
                    int64_t exp = (int64_t)llvm_read_sint((const char*)jl_data_ptr(argv[1]), einfo.elem_sz);
                    const char *a0 = (const char*)jl_data_ptr(argv[0]);
                    for (uint32_t lane = 0; lane < rinfo.nlanes; lane++) {
                        size_t off = (size_t)lane * rinfo.elem_sz;
                        if (rinfo.elem_sz == 4) {
                            float fv = 0.0f;
                            memcpy(&fv, a0 + off, 4);
                            float rv = abi_powi_f32(fv, exp);
                            memcpy(outbuf + off, &rv, 4);
                        }
                        else {
                            double dv = llvm_read_fp(a0 + off, rinfo.elem_sz);
                            llvm_write_fp(outbuf + off, rinfo.elem_sz, abi_powi_f64(dv, exp));
                        }
                    }
                    return jl_new_bits(rt, outbuf);
                }
            }
        }
        // Unary FP intrinsics: (F) -> F
        if (nargs == 1 && jl_svecref(at, 0) == rt) {
            int matched = 1;
            const char *a0 = (const char*)jl_data_ptr(argv[0]);
            for (uint32_t lane = 0; lane < rinfo.nlanes; lane++) {
                size_t off = (size_t)lane * rinfo.elem_sz;
                double x = llvm_read_fp(a0 + off, rinfo.elem_sz);
                double y = 0.0;
                if      (llvm_intr_match1(name, "llvm.sqrt", &rinfo))      y = (rinfo.elem_sz == 4) ? (double)sqrtf((float)x) : sqrt(x);
                else if (llvm_intr_match1(name, "llvm.fabs", &rinfo))      y = fabs(x);
                else if (llvm_intr_match1(name, "llvm.floor", &rinfo))     y = floor(x);
                else if (llvm_intr_match1(name, "llvm.ceil", &rinfo))      y = ceil(x);
                else if (llvm_intr_match1(name, "llvm.trunc", &rinfo))     y = trunc(x);
                else if (llvm_intr_match1(name, "llvm.rint", &rinfo))      y = rint(x);
                else if (llvm_intr_match1(name, "llvm.nearbyint", &rinfo)) y = nearbyint(x);
                else if (llvm_intr_match1(name, "llvm.round", &rinfo))     y = round(x);
                else if (llvm_intr_match1(name, "llvm.roundeven", &rinfo)) y = abi_roundeven(x);
                else if (llvm_intr_match1(name, "llvm.sin", &rinfo))       y = (rinfo.elem_sz == 4) ? (double)sinf((float)x) : sin(x);
                else if (llvm_intr_match1(name, "llvm.cos", &rinfo))       y = (rinfo.elem_sz == 4) ? (double)cosf((float)x) : cos(x);
                else if (llvm_intr_match1(name, "llvm.exp", &rinfo))       y = (rinfo.elem_sz == 4) ? (double)expf((float)x) : exp(x);
                else if (llvm_intr_match1(name, "llvm.exp2", &rinfo))      y = (rinfo.elem_sz == 4) ? (double)exp2f((float)x) : exp2(x);
                else if (llvm_intr_match1(name, "llvm.log", &rinfo))       y = (rinfo.elem_sz == 4) ? (double)logf((float)x) : log(x);
                else if (llvm_intr_match1(name, "llvm.log10", &rinfo))     y = (rinfo.elem_sz == 4) ? (double)log10f((float)x) : log10(x);
                else if (llvm_intr_match1(name, "llvm.log2", &rinfo))      y = (rinfo.elem_sz == 4) ? (double)log2f((float)x) : log2(x);
                else { matched = 0; break; }
                llvm_write_fp(outbuf + off, rinfo.elem_sz, y);
            }
            if (matched)
                return jl_new_bits(rt, outbuf);
        }
        // Binary FP intrinsics: (F, F) -> F
        if (nargs == 2 && jl_svecref(at, 0) == rt && jl_svecref(at, 1) == rt) {
            int matched = 1;
            const char *a0 = (const char*)jl_data_ptr(argv[0]);
            const char *a1 = (const char*)jl_data_ptr(argv[1]);
            for (uint32_t lane = 0; lane < rinfo.nlanes; lane++) {
                size_t off = (size_t)lane * rinfo.elem_sz;
                double x = llvm_read_fp(a0 + off, rinfo.elem_sz);
                double y = llvm_read_fp(a1 + off, rinfo.elem_sz);
                double z = 0.0;
                if      (llvm_intr_match1(name, "llvm.copysign", &rinfo)) z = copysign(x, y);
                else if (llvm_intr_match1(name, "llvm.minnum", &rinfo))   z = fmin(x, y);
                else if (llvm_intr_match1(name, "llvm.maxnum", &rinfo))   z = fmax(x, y);
                else if (llvm_intr_match1(name, "llvm.minimum", &rinfo))  z = abi_fp_minimum(x, y);
                else if (llvm_intr_match1(name, "llvm.maximum", &rinfo))  z = abi_fp_maximum(x, y);
                else if (llvm_intr_match1(name, "llvm.pow", &rinfo))      z = (rinfo.elem_sz == 4) ? (double)powf((float)x, (float)y) : pow(x, y);
                else { matched = 0; break; }
                llvm_write_fp(outbuf + off, rinfo.elem_sz, z);
            }
            if (matched)
                return jl_new_bits(rt, outbuf);
        }
        // Ternary FP intrinsics: fma / fmuladd
        if ((llvm_intr_match1(name, "llvm.fma", &rinfo) ||
             llvm_intr_match1(name, "llvm.fmuladd", &rinfo)) &&
                nargs == 3 && jl_svecref(at, 0) == rt && jl_svecref(at, 1) == rt && jl_svecref(at, 2) == rt) {
            const char *a0 = (const char*)jl_data_ptr(argv[0]);
            const char *a1 = (const char*)jl_data_ptr(argv[1]);
            const char *a2 = (const char*)jl_data_ptr(argv[2]);
            for (uint32_t lane = 0; lane < rinfo.nlanes; lane++) {
                size_t off = (size_t)lane * rinfo.elem_sz;
                double x = llvm_read_fp(a0 + off, rinfo.elem_sz);
                double y = llvm_read_fp(a1 + off, rinfo.elem_sz);
                double z = llvm_read_fp(a2 + off, rinfo.elem_sz);
                double r = (rinfo.elem_sz == 4) ? (double)fmaf((float)x, (float)y, (float)z) : fma(x, y, z);
                llvm_write_fp(outbuf + off, rinfo.elem_sz, r);
            }
            return jl_new_bits(rt, outbuf);
        }
    }
    else {
        uint32_t bits = rinfo.elem_sz * 8;
        abi_u128_t mask = llvm_mask_bits(bits);

        // Funnel shifts: `llvm.fshl` / `llvm.fshr` (3 args: a, b, shift)
        if ((llvm_intr_match1(name, "llvm.fshl", &rinfo) ||
             llvm_intr_match1(name, "llvm.fshr", &rinfo)) &&
                nargs == 3 && jl_svecref(at, 0) == rt && jl_svecref(at, 1) == rt && jl_svecref(at, 2) == rt) {
            int is_left = llvm_intr_match1(name, "llvm.fshl", &rinfo);
            const char *a0 = (const char*)jl_data_ptr(argv[0]);
            const char *a1 = (const char*)jl_data_ptr(argv[1]);
            const char *a2 = (const char*)jl_data_ptr(argv[2]);
            for (uint32_t lane = 0; lane < rinfo.nlanes; lane++) {
                size_t off = (size_t)lane * rinfo.elem_sz;
                abi_u128_t hi = llvm_read_uint(a0 + off, rinfo.elem_sz);
                abi_u128_t lo = llvm_read_uint(a1 + off, rinfo.elem_sz);
                uint32_t sh = (uint32_t)(llvm_read_uint(a2 + off, rinfo.elem_sz) % bits);
                abi_u128_t res;
                if (sh == 0)
                    res = is_left ? hi : lo;
                else if (is_left)
                    res = ((hi << sh) | (lo >> (bits - sh))) & mask;
                else
                    res = ((hi << (bits - sh)) | (lo >> sh)) & mask;
                llvm_write_uint(outbuf + off, rinfo.elem_sz, res);
            }
            return jl_new_bits(rt, outbuf);
        }

        // Unary integer intrinsics: bswap, bitreverse, ctpop
        if (nargs == 1 && jl_svecref(at, 0) == rt) {
            int matched = 1;
            const char *a0 = (const char*)jl_data_ptr(argv[0]);
            for (uint32_t lane = 0; lane < rinfo.nlanes; lane++) {
                size_t off = (size_t)lane * rinfo.elem_sz;
                abi_u128_t x = llvm_read_uint(a0 + off, rinfo.elem_sz);
                abi_u128_t res = 0;
                if      (llvm_intr_match1(name, "llvm.bswap", &rinfo) && rinfo.elem_sz >= 2) res = llvm_bswap_u128(x, rinfo.elem_sz);
                else if (llvm_intr_match1(name, "llvm.bitreverse", &rinfo))                  res = llvm_bitreverse_u128(x, bits);
                else if (llvm_intr_match1(name, "llvm.ctpop", &rinfo))                       res = llvm_ctpop_u128(x);
                else { matched = 0; break; }
                llvm_write_uint(outbuf + off, rinfo.elem_sz, res);
            }
            if (matched)
                return jl_new_bits(rt, outbuf);
        }

        // (T, Bool) integer intrinsics: ctlz, cttz, abs
        if (nargs == 2 && jl_svecref(at, 0) == rt && jl_svecref(at, 1) == (jl_value_t*)jl_bool_type) {
            int matched = 1;
            const char *a0 = (const char*)jl_data_ptr(argv[0]);
            for (uint32_t lane = 0; lane < rinfo.nlanes; lane++) {
                size_t off = (size_t)lane * rinfo.elem_sz;
                abi_u128_t x = llvm_read_uint(a0 + off, rinfo.elem_sz);
                abi_u128_t res = 0;
                if      (llvm_intr_match1(name, "llvm.ctlz", &rinfo)) res = llvm_ctlz_u128(x, bits);
                else if (llvm_intr_match1(name, "llvm.cttz", &rinfo)) res = llvm_cttz_u128(x, bits);
                else if (llvm_intr_match1(name, "llvm.abs", &rinfo)) {
                    abi_i128_t sx = llvm_read_sint(a0 + off, rinfo.elem_sz);
                    res = (sx < 0) ? ((~x + 1) & mask) : x;
                }
                else { matched = 0; break; }
                llvm_write_uint(outbuf + off, rinfo.elem_sz, res);
            }
            if (matched)
                return jl_new_bits(rt, outbuf);
        }

        // Binary integer intrinsics: smin, smax, umin, umax, saturating add/sub
        if (nargs == 2 && jl_svecref(at, 0) == rt && jl_svecref(at, 1) == rt) {
            int matched = 1;
            const char *a0 = (const char*)jl_data_ptr(argv[0]);
            const char *a1 = (const char*)jl_data_ptr(argv[1]);
            abi_u128_t signbit_m = (abi_u128_t)1 << (bits - 1);
            abi_u128_t smin_u = signbit_m;
            abi_u128_t smax_u = signbit_m - 1;
            for (uint32_t lane = 0; lane < rinfo.nlanes; lane++) {
                size_t off = (size_t)lane * rinfo.elem_sz;
                abi_u128_t ua = llvm_read_uint(a0 + off, rinfo.elem_sz);
                abi_u128_t ub = llvm_read_uint(a1 + off, rinfo.elem_sz);
                abi_i128_t sa = llvm_read_sint(a0 + off, rinfo.elem_sz);
                abi_i128_t sb = llvm_read_sint(a1 + off, rinfo.elem_sz);
                abi_u128_t res = 0;
                if      (llvm_intr_match1(name, "llvm.smin", &rinfo)) res = (sa < sb) ? ua : ub;
                else if (llvm_intr_match1(name, "llvm.smax", &rinfo)) res = (sa > sb) ? ua : ub;
                else if (llvm_intr_match1(name, "llvm.umin", &rinfo)) res = (ua < ub) ? ua : ub;
                else if (llvm_intr_match1(name, "llvm.umax", &rinfo)) res = (ua > ub) ? ua : ub;
                else if (llvm_intr_match1(name, "llvm.uadd.sat", &rinfo)) {
                    res = (ua + ub) & mask;
                    if (res < ua) res = mask;
                }
                else if (llvm_intr_match1(name, "llvm.usub.sat", &rinfo)) {
                    res = (ua < ub) ? 0 : ((ua - ub) & mask);
                }
                else if (llvm_intr_match1(name, "llvm.sadd.sat", &rinfo)) {
                    res = (ua + ub) & mask;
                    if (((ua ^ res) & (ub ^ res) & signbit_m) != 0)
                        res = (sa < 0) ? smin_u : smax_u;
                }
                else if (llvm_intr_match1(name, "llvm.ssub.sat", &rinfo)) {
                    res = (ua - ub) & mask;
                    if (((ua ^ ub) & (ua ^ res) & signbit_m) != 0)
                        res = (sa < 0) ? smin_u : smax_u;
                }
                else { matched = 0; break; }
                llvm_write_uint(outbuf + off, rinfo.elem_sz, res);
            }
            if (matched)
                return jl_new_bits(rt, outbuf);
        }
    }

    jl_errorf("ccall: llvmcall intrinsic '%s' is not supported by the interpreter; "
              "this method must be compiled into the system image to call it", name);
}

#endif // JL_CCALL_IOS

jl_value_t *jl_interpret_foreigncall(jl_value_t *callee, jl_value_t *lib,
                                     jl_value_t *rt, jl_svec_t *at, size_t nreq,
                                     jl_sym_t *cc, int gc_safe,
                                     jl_value_t **argv, size_t nargs)
{
#if !JL_CCALL_IOS
    (void)callee; (void)lib; (void)rt; (void)at;
    (void)nreq; (void)cc; (void)gc_safe; (void)argv; (void)nargs;
    ccall_unsupported("this build");
#else
    if (!jl_is_svec((jl_value_t*)at))
        ccall_unsupported("an unresolved argument-type list");
    if (nargs != jl_svec_len(at))
        ccall_unsupported("an argument count that disagrees with the type list");
    if (nreq > nargs)
        ccall_unsupported("more fixed arguments than total arguments");

    if (cc == jl_symbol("llvmcall"))
        return abi_interpret_llvmcall(callee, lib, rt, at, nreq, gc_safe, argv, nargs);
    if (cc != jl_symbol("ccall") && cc != jl_symbol("cdecl"))
        ccall_unsupported("a non-C calling convention");

    rt = ccall_deref_return(rt);
    jl_arm64_type_t rt_abi = abi_classify_type(rt, 1, "ccall");

    if (nargs <= JL_CCALL_INLINE_ARGS) {
        jl_arm64_type_t atypes[JL_CCALL_INLINE_ARGS];
        abi_prepare_call_args(at, argv, nargs, atypes);
        void *fptr = ccall_resolve(callee, lib);
        if (fptr == NULL) // as compiled code does: see null_pointer_check in codegen
            jl_throw(jl_undefref_exception);
        return abi_invoke_foreigncall(fptr, rt, &rt_abi, atypes, argv, nargs, nreq, gc_safe);
    }

    jl_arm64_type_t *atypes = (jl_arm64_type_t*)malloc_s(nargs * sizeof(jl_arm64_type_t));
    jl_value_t *result = NULL;
    JL_GC_PUSH1(&result);
    JL_TRY {
        abi_prepare_call_args(at, argv, nargs, atypes);
        void *fptr = ccall_resolve(callee, lib);
        if (fptr == NULL)
            jl_throw(jl_undefref_exception);
        result = abi_invoke_foreigncall(fptr, rt, &rt_abi, atypes, argv, nargs, nreq, gc_safe);
    }
    JL_CATCH {
        free(atypes);
        jl_rethrow();
    }
    free(atypes);
    JL_GC_POP();
    return result;
#endif
}

jl_value_t *jl_interpret_cfunction(jl_value_t *output_type, jl_value_t *fobj,
                                   jl_value_t *rt, jl_svec_t *at, jl_sym_t *cc)
{
#if !JL_CCALL_IOS
    (void)output_type; (void)fobj; (void)rt; (void)at; (void)cc;
    jl_error("`cfunction` requires the compiler");
#else
    if (cc != jl_symbol("ccall") && cc != jl_symbol("cdecl"))
        jl_error("cfunction: non-C calling convention is not supported by the interpreter");
    if (!jl_is_datatype(output_type))
        jl_error("cfunction: invalid output type");
    if (!jl_is_svec((jl_value_t*)at))
        jl_error("cfunction: unresolved argument-type list");

    int is_ptr = (output_type == (jl_value_t*)jl_voidpointer_type);
    if (!is_ptr && jl_datatype_size(output_type) != sizeof(void*) * 4)
        jl_error("cfunction: unexpected CFunction layout");

    size_t nargs = jl_svec_len(at);
    if (nargs > JL_CFUNC_MAX_ARGS)
        jl_error("cfunction: more arguments than this build handles");

    // Validate return type and Ref{T} unwrapping at `@cfunction` creation time.
    jl_value_t *declrt = rt;
    jl_value_t *c_rt = rt;
    jl_value_t *result = NULL;
    JL_GC_PUSH3(&declrt, &c_rt, &result);

    uint8_t ret_is_ref = 0;
    if (jl_is_abstract_ref_type(rt)) {
        declrt = jl_tparam0(rt);
        if (declrt == (jl_value_t*)jl_any_type)
            jl_error("cfunction return type Ref{Any} is invalid. Use Any or Ptr{Any} instead.");
        if (jl_is_typevar(declrt))
            jl_error("cfunction return type Ref should have an element type, not Ref{<:T}.");
        c_rt = (jl_value_t*)jl_any_type;
        ret_is_ref = 1;
    }
    (void)abi_classify_type(c_rt, 1, "cfunction");

    for (size_t i = 0; i < nargs; i++) {
        jl_value_t *ty = jl_svecref(at, i);
        if (jl_is_vararg(ty))
            jl_error("cfunction: Vararg not allowed for argument list");
        if (ty == (jl_value_t*)jl_nothing_type || ty == (jl_value_t*)jl_bottom_type)
            jl_errorf("cfunction argument %zu type doesn't correspond to a C type", i + 1);
        if (jl_is_abstract_ref_type(ty)) {
            if (jl_is_typevar(jl_tparam0(ty)))
                jl_errorf("cfunction argument %zu type Ref should have an element type, not Ref{<:T}.", i + 1);
        }
        else {
            (void)abi_classify_type(ty, 0, "cfunction");
        }
    }

    cfunc_ensure_roots();

    if (is_ptr) {
        for (int attempt = 0; attempt < 2; attempt++) {
            int found = -1;
            int free_slot = -1;
            int has_closures = 0;
            pthread_mutex_lock(&cfunc_lock);
            for (int i = 0; i < JL_CFUNC_POOL_SIZE; i++) {
                if (cfunc_slots[i].used == 1) {
                    size_t base = (size_t)i * 4;
                    if (jl_array_ptr_ref(cfunc_roots, base + 0) == fobj &&
                            jl_array_ptr_ref(cfunc_roots, base + 1) == declrt &&
                            jl_array_ptr_ref(cfunc_roots, base + 2) == c_rt &&
                            cfunc_svec_same(jl_array_ptr_ref(cfunc_roots, base + 3), (jl_value_t*)at)) {
                        found = i;
                        break;
                    }
                }
                else if (cfunc_slots[i].used == 0) {
                    if (free_slot < 0)
                        free_slot = i;
                }
                else if (cfunc_slots[i].used == 2) {
                    has_closures = 1;
                }
            }
            if (found >= 0) {
                pthread_mutex_unlock(&cfunc_lock);
                result = jl_box_voidpointer(jl_ios_cfunc_stub_addr((uint32_t)found));
                JL_GC_POP();
                return result;
            }
            if (free_slot >= 0) {
                size_t base = (size_t)free_slot * 4;
                cfunc_slots[free_slot].used = 1;
                cfunc_slots[free_slot].ret_is_ref = ret_is_ref;
                cfunc_slots[free_slot].nargs = (uint16_t)nargs;
                jl_array_ptr_set(cfunc_roots, base + 0, fobj);
                jl_array_ptr_set(cfunc_roots, base + 1, declrt);
                jl_array_ptr_set(cfunc_roots, base + 2, c_rt);
                jl_array_ptr_set(cfunc_roots, base + 3, (jl_value_t*)at);
                pthread_mutex_unlock(&cfunc_lock);
                result = jl_box_voidpointer(jl_ios_cfunc_stub_addr((uint32_t)free_slot));
                JL_GC_POP();
                return result;
            }
            pthread_mutex_unlock(&cfunc_lock);
            if (attempt == 0 && has_closures) {
                // Reclaim any unreachable `Base.CFunction` closure slots before failing.
                jl_gc_collect(JL_GC_FULL);
                jl_gc_collect(JL_GC_INCREMENTAL);
                continue;
            }
            break;
        }
        jl_errorf("cfunction: static trampoline pool exhausted (%d slots in use)", JL_CFUNC_POOL_SIZE);
    }

    // Closure form: `@cfunction($f, rt, at)` returning a GC-finalized `Base.CFunction`.
    result = jl_new_struct_uninit((jl_datatype_t*)output_type);
    memset(result, 0, sizeof(void*) * 4);
    ((jl_value_t**)result)[1] = fobj;
    jl_gc_wb(result, fobj);

    int slot = -1;
    for (int attempt = 0; attempt < 2; attempt++) {
        int has_closures = 0;
        pthread_mutex_lock(&cfunc_lock);
        for (int i = 0; i < JL_CFUNC_POOL_SIZE; i++) {
            if (cfunc_slots[i].used == 0) {
                slot = i;
                break;
            }
            if (cfunc_slots[i].used == 2)
                has_closures = 1;
        }
        if (slot >= 0) {
            size_t base = (size_t)slot * 4;
            cfunc_slots[slot].used = 2;
            cfunc_slots[slot].ret_is_ref = ret_is_ref;
            cfunc_slots[slot].nargs = (uint16_t)nargs;
            jl_array_ptr_set(cfunc_roots, base + 0, fobj);
            jl_array_ptr_set(cfunc_roots, base + 1, declrt);
            jl_array_ptr_set(cfunc_roots, base + 2, c_rt);
            jl_array_ptr_set(cfunc_roots, base + 3, (jl_value_t*)at);
            ((void**)result)[0] = jl_ios_cfunc_stub_addr((uint32_t)slot);
            ((uintptr_t*)result)[2] = (uintptr_t)(slot + 1);
            pthread_mutex_unlock(&cfunc_lock);
            break;
        }
        pthread_mutex_unlock(&cfunc_lock);
        if (attempt == 0 && has_closures) {
            jl_gc_collect(JL_GC_FULL);
            jl_gc_collect(JL_GC_INCREMENTAL);
            continue;
        }
        break;
    }

    if (slot < 0)
        jl_errorf("cfunction: static trampoline pool exhausted (%d slots in use)", JL_CFUNC_POOL_SIZE);

    jl_gc_add_ptr_finalizer(jl_current_task->ptls, result, (void*)(uintptr_t)&cfunc_slot_finalizer);
    JL_GC_POP();
    return result;
#endif
}

#ifdef __cplusplus
}
#endif
