// This file is a part of Julia. License is MIT: https://julialang.org/license

/*
  interpreted foreign calls

  `ccall` normally requires codegen: the compiler emits a call in the target's
  C calling convention directly.  Platforms that forbid mapping executable
  memory — iOS being the case this exists for — run everything outside the
  sysimage in the interpreter, where that is not available, and every `ccall`
  reached from interpreted code would otherwise fail outright.

  The call is made with libffi's `ffi_call`, which assembles the arguments and
  branches to the callee without writing any code: only `ffi_prep_closure_loc`
  needs executable memory, and that is the reverse direction (`@cfunction`,
  handing C a pointer to a Julia function), which stays unsupported.

  This is deliberately limited to iOS.  Elsewhere the compiler is available,
  `--compile=min` is a diagnostic mode rather than the only way to run, and
  changing what it accepts would alter behaviour on platforms that have no need
  of it.  Non-iOS builds keep the original error, and raise it before
  evaluating any argument, exactly as before.  libffi is only built for iOS
  (deps/libffi.mk), so nothing else links it either.

  What is supported follows from what libffi can describe: void, `Union{}`,
  integers and floats up to 64 bits, pointers, boxed Julia values (`Any`,
  abstract types, `Array`, `GenericMemory`, opaque-layout types like `String`),
  and concrete non-opaque structs and tuples (both immutable and mutable) of
  those — passed and returned by value, in registers or on the stack or through
  a hidden return pointer, whichever the platform ABI says.  Variadic callees
  work through `ffi_prep_cif_var` with C default argument promotions applied.
  What is left out is named where it is rejected: `Int128`/`UInt128` and
  `Float16`, for which libffi has no type, and `VecElement` vectors, likewise.
*/

#include "julia.h"
#include "julia_internal.h"

// Only iOS routes foreign calls through the interpreter; see the note above.
#if defined(_OS_IOS_)
#  define JL_CCALL_FFI 1
#  include <ffi.h>
// ffi_call reaches no safepoint of its own, and the interpreter calls it
// inside a GC-safe region for `gc_safe` foreign calls.  ffi.h is not a system
// header here, so say so for the GC checker; the call binds to this, the
// latest declaration.
void ffi_call(ffi_cif *cif, void (*fn)(void), void *rvalue, void **avalue) JL_NOTSAFEPOINT;
#else
#  define JL_CCALL_FFI 0
#endif

#ifdef __cplusplus
extern "C" {
#endif

int jl_foreigncall_interpretable(void) JL_NOTSAFEPOINT
{
    return JL_CCALL_FFI;
}


// Report why a call could not be made, naming the callee so the message points
// at something actionable.
static JL_NORETURN void ccall_unsupported(const char *what)
{
    jl_errorf("ccall: %s is not supported by the interpreter; "
              "this method must be compiled into the system image to call it", what);
}

#if JL_CCALL_FFI

// Signatures are described in fixed storage rather than allocated: a Julia
// exception unwinds straight past this frame, so anything malloc'd on the way
// in would leak.  These bounds are far above any real C signature, and the
// message says which one was hit.
#define JL_FFI_MAX_ARGS       64
#define JL_FFI_MAX_AGGREGATES 64
#define JL_FFI_MAX_ELEMENTS   512
#define JL_FFI_MAX_RETURN     512

// `ffi_type` nodes for the aggregates in one signature, plus the element
// pointer and offset arrays they refer to.  Scalars use libffi's own static
// types and take no space here, so a signature without structs fills none of it.
typedef struct {
    ffi_type  types[JL_FFI_MAX_AGGREGATES];
    ffi_type *elements[JL_FFI_MAX_ELEMENTS];
    size_t    offsets[JL_FFI_MAX_ELEMENTS];
    int ntypes;
    int nelements;
} jl_ffi_arena_t;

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

static ffi_type *ffi_type_for(jl_value_t *ty, jl_ffi_arena_t *arena, int is_return);

// `Ref{T}` names no type C can see, and codegen substitutes before describing
// the signature (`jl_is_abstract_ref_type` in ccall.cpp): an argument becomes
// `Ptr{Cvoid}` — by then the `ccall` lowering has already run
// `unsafe_convert(Ref{T}, ...)`, so the value in hand is a `Ptr` — and a
// return becomes `Any`, a bare `jl_value_t*` with no check against `T`.
// Substituting here likewise is what keeps `Ref` behaving as it does compiled;
// describing `Ref{T}` itself would pass the address of the argument's box, and
// would reject a returned object for not being a `Ref`.
static jl_value_t *ccall_deref_return(jl_value_t *rt)
{
    if (!jl_is_abstract_ref_type(rt))
        return rt;
    jl_value_t *param = jl_tparam0(rt);
    if (param == (jl_value_t*)jl_any_type)
        jl_error("ccall: return type Ref{Any} is invalid. Use Any or Ptr{Any} instead.");
    if (jl_is_typevar(param))
        jl_error("ccall: return type Ref should have an element type, not Ref{<:T}");
    return (jl_value_t*)jl_any_type;
}

// Build the `ffi_type` for a concrete non-opaque struct or tuple from Julia's
// own field list, then verify that libffi agrees with Julia on size, alignment,
// and every non-ghost field offset.
static ffi_type *ffi_type_for_aggregate(jl_value_t *ty, jl_ffi_arena_t *arena, int is_return)
{
    jl_datatype_t *dt = (jl_datatype_t*)ty;
    size_t nf = jl_datatype_nfields(dt);
    if (nf == 0 || jl_datatype_size(dt) == 0)
        ccall_unsupported("an empty struct, which C has no representation for");
    if (dt->name->atomicfields != NULL)
        ccall_unsupported("a struct with atomic fields");
    if (is_return && dt->layout->npointers != 0)
        jl_error("ccall: return type struct fields cannot contain a reference");
    if (jl_is_vecelement_type(ty) ||
            (jl_is_tuple_type(ty) && jl_is_vecelement_type(jl_field_type(dt, 0))))
        ccall_unsupported("VecElement / SIMD vector types, which libffi has no type for");
    if (arena->ntypes >= JL_FFI_MAX_AGGREGATES)
        ccall_unsupported("a signature with more aggregate types than this build handles");
    if (arena->nelements + (int)nf + 1 > JL_FFI_MAX_ELEMENTS)
        ccall_unsupported("a signature with more aggregate fields than this build handles");

    int elem_start = arena->nelements;
    ffi_type *out = &arena->types[arena->ntypes++];
    ffi_type **elems = &arena->elements[elem_start];
    size_t *elem_offsets = &arena->offsets[elem_start];
    // Reserve slots before recursing so nested aggregates do not overlap this
    // element list.
    arena->nelements += (int)nf + 1;

    size_t nnonempty = 0;
    for (size_t i = 0; i < nf; i++) {
        if (jl_field_size(dt, (int)i) == 0)
            continue;
        if (jl_field_isptr(dt, (int)i)) {
            elems[nnonempty++] = &ffi_type_pointer;
        }
        else {
            jl_value_t *ft = jl_field_type(dt, i);
            if (jl_is_uniontype(ft))
                ccall_unsupported("a struct with an inline Union field");
            elems[nnonempty++] = ffi_type_for(ft, arena, is_return);
        }
    }
    if (nnonempty == 0)
        ccall_unsupported("an empty struct, which C has no representation for");
    elems[nnonempty] = NULL;

    out->size = 0;              // libffi fills these in
    out->alignment = 0;
    out->type = FFI_TYPE_STRUCT;
    out->elements = elems;

    if (ffi_get_struct_offsets(FFI_DEFAULT_ABI, out, elem_offsets) != FFI_OK)
        ccall_unsupported("a struct libffi could not lay out");
    if (out->size != jl_datatype_size(dt) ||
            out->alignment != jl_datatype_align(dt))
        ccall_unsupported("a struct whose C layout differs from its Julia layout");
    for (size_t i = 0, k = 0; i < nf; i++) {
        if (jl_field_size(dt, (int)i) == 0)
            continue;
        if (elem_offsets[k++] != jl_field_offset(dt, (int)i))
            ccall_unsupported("a struct whose C field offsets differ from its Julia layout");
    }
    return out;
}

// Map a Julia type to the way it travels to or from C.  Mirrors what codegen
// would emit for the same declaration.
static ffi_type *ffi_type_for(jl_value_t *ty, jl_ffi_arena_t *arena, int is_return)
{
    if (ty == (jl_value_t*)jl_nothing_type || ty == (jl_value_t*)jl_bottom_type)
        return &ffi_type_void;
    if (jl_is_cpointer_type(ty)) {
        if (is_return && !jl_is_concrete_type(ty))
            jl_error("ccall: return type Ptr should have an element type (not Ptr{<:T})");
        return &ffi_type_pointer;
    }
    if (is_return && !jl_is_concrete_type(ty) && jl_is_cpointer_type(jl_unwrap_unionall(ty)))
        jl_error("ccall: return type Ptr should have an element type (not Ptr{<:T})");
    if (ccall_boxed(ty))
        return &ffi_type_pointer;
    if (ty == (jl_value_t*)jl_float32_type)
        return &ffi_type_float;
    if (ty == (jl_value_t*)jl_float64_type)
        return &ffi_type_double;
    if (jl_is_primitivetype(ty)) {
        // libffi has no half-precision type, and passing the bits as a 16-bit
        // integer would put them in the wrong register class on AArch64.
        if (ty == (jl_value_t*)jl_float16_type)
            ccall_unsupported("Float16, which libffi has no type for");
        int is_signed = jl_signed_type != NULL && jl_subtype(ty, (jl_value_t*)jl_signed_type);
        switch (jl_datatype_size(ty)) {
            case 1: return is_signed ? &ffi_type_sint8  : &ffi_type_uint8;
            case 2: return is_signed ? &ffi_type_sint16 : &ffi_type_uint16;
            case 4: return is_signed ? &ffi_type_sint32 : &ffi_type_uint32;
            case 8: return is_signed ? &ffi_type_sint64 : &ffi_type_uint64;
            default: break;
        }
        // 128-bit integers cannot be expressed: libffi has no type for them,
        // and a two-word struct is not equivalent — AArch64 gives a 16-byte
        // *integer* an even-aligned register pair, which libffi's aarch64 port
        // does not do for composites.
        ccall_unsupported("a 128-bit primitive type, which libffi has no type for");
    }
    if (jl_is_datatype(ty) && ((jl_datatype_t*)ty)->isconcretetype)
        return ffi_type_for_aggregate(ty, arena, is_return);
    ccall_unsupported("this type");
}

// Resolve the callee: either a `Ptr`, or a name to look up -- in `lib` if one
// was given, which may be a name or anything `Libdl.dlopen` accepts, and
// otherwise wherever the process already has that symbol.  The lookup is the
// one codegen falls back on when it cannot resolve a name at compile time, so
// both find the same function.
static void *ccall_resolve(jl_value_t *callee, jl_value_t *lib)
{
    if (jl_is_cpointer(callee))
        return jl_unbox_voidpointer(callee);
    return jl_lazy_load_and_lookup(lib, callee);
}

#endif // JL_CCALL_FFI

jl_value_t *jl_interpret_foreigncall(jl_value_t *callee, jl_value_t *lib,
                                     jl_value_t *rt, jl_svec_t *at, size_t nreq,
                                     jl_sym_t *cc, int gc_safe,
                                     jl_value_t **argv, size_t nargs)
{
#if !JL_CCALL_FFI
    (void)callee; (void)lib; (void)rt; (void)at;
    (void)nreq; (void)cc; (void)gc_safe; (void)argv; (void)nargs;
    ccall_unsupported("this build");
#else
    if (cc != jl_symbol("ccall"))
        ccall_unsupported("a non-C calling convention");
    // `at` is an expression until `jl_resolve_definition_effects_in_ir` turns
    // it into an svec; being handed the expression means some path reached the
    // interpreter without that pass, which is a bug here rather than a limit
    // of the call.
    if (!jl_is_svec((jl_value_t*)at))
        ccall_unsupported("an unresolved argument-type list");
    if (nargs != jl_svec_len(at))
        ccall_unsupported("an argument count that disagrees with the type list");
    if (nreq > nargs)
        ccall_unsupported("more fixed arguments than total arguments");
    if (nargs > JL_FFI_MAX_ARGS)
        ccall_unsupported("more arguments than this build handles");

    jl_ffi_arena_t arena;
    arena.ntypes = 0;
    arena.nelements = 0;

    rt = ccall_deref_return(rt);
    ffi_type *rtype = ffi_type_for(rt, &arena, 1);
    if (rtype->size > JL_FFI_MAX_RETURN)
        ccall_unsupported("a return value larger than this build handles");

    ffi_type *atypes[JL_FFI_MAX_ARGS];
    void     *avalues[JL_FFI_MAX_ARGS];
    // Storage for arguments whose pointer cannot point directly at `jl_data_ptr(v)`:
    // boxed `jl_value_t*` pointers (where `avalues[i]` must point at the pointer)
    // and variadic arguments widened by C default argument promotions.
    union {
        void    *p;
        int32_t  i32;
        uint32_t u32;
        double   d;
    } storage[JL_FFI_MAX_ARGS];

    for (size_t i = 0; i < nargs; i++) {
        jl_value_t *ty = jl_svecref(at, i);
        jl_value_t *v = argv[i];
        if (ty == (jl_value_t*)jl_nothing_type)
            ccall_unsupported("a void argument");
        if (jl_is_abstract_ref_type(ty)) {
            if (jl_is_typevar(jl_tparam0(ty)))
                jl_error("ccall: argument type Ref should have an element type, not Ref{<:T}");
            // The same check codegen emits here (`emit_cpointercheck`): after
            // `unsafe_convert` this must be a pointer, and passing anything
            // else would hand C the address of a Julia box.
            if (!jl_is_cpointer(v))
                jl_error("ccall: argument to Ref{T} is not a pointer");
            ty = (jl_value_t*)jl_voidpointer_type;
        }
        else if (ty == (jl_value_t*)jl_voidpointer_type) {
            // Match `typeassert_input` in ccall.cpp: any `Ptr{T}` is accepted
            // for `Ptr{Cvoid}`.
            if (!jl_is_cpointer(v))
                jl_type_error("ccall argument", ty, v);
        }
        else if (!jl_isa(v, ty)) {
            jl_type_error("ccall argument", ty, v);
        }

        atypes[i] = ffi_type_for(ty, &arena, 0);
        if (atypes[i] == &ffi_type_pointer && ccall_boxed(ty)) {
            storage[i].p = v;
            avalues[i] = &storage[i].p;
        }
        else if (nreq > 0 && i >= nreq) {
            // Apply C default argument promotions for variadic arguments, as
            // codegen does (src/ccall.cpp): Float32 -> double, and integers
            // narrower than int -> int32/uint32.  libffi's `ffi_prep_cif_var`
            // expects the caller to pass the promoted types.
            if (atypes[i] == &ffi_type_float) {
                storage[i].d = (double)(*(float*)jl_data_ptr(v));
                atypes[i] = &ffi_type_double;
                avalues[i] = &storage[i].d;
            }
            else if (atypes[i] == &ffi_type_sint8) {
                storage[i].i32 = (int32_t)(*(int8_t*)jl_data_ptr(v));
                atypes[i] = &ffi_type_sint32;
                avalues[i] = &storage[i].i32;
            }
            else if (atypes[i] == &ffi_type_uint8) {
                storage[i].u32 = (uint32_t)(*(uint8_t*)jl_data_ptr(v));
                atypes[i] = &ffi_type_uint32;
                avalues[i] = &storage[i].u32;
            }
            else if (atypes[i] == &ffi_type_sint16) {
                storage[i].i32 = (int32_t)(*(int16_t*)jl_data_ptr(v));
                atypes[i] = &ffi_type_sint32;
                avalues[i] = &storage[i].i32;
            }
            else if (atypes[i] == &ffi_type_uint16) {
                storage[i].u32 = (uint32_t)(*(uint16_t*)jl_data_ptr(v));
                atypes[i] = &ffi_type_uint32;
                avalues[i] = &storage[i].u32;
            }
            else {
                avalues[i] = jl_data_ptr(v);
            }
        }
        else {
            // Every other class is stored inline in the box, and `argv` is
            // rooted by the caller for the duration of the call.
            avalues[i] = jl_data_ptr(v);
        }
    }

    // `nreq > 0` is exactly how codegen decides a call is variadic
    // (`isVa` in emit_ccall); it counts the arguments before the `...`.
    ffi_cif cif;
    ffi_status status = (nreq > 0)
        ? ffi_prep_cif_var(&cif, FFI_DEFAULT_ABI, (unsigned)nreq, (unsigned)nargs, rtype, atypes)
        : ffi_prep_cif(&cif, FFI_DEFAULT_ABI, (unsigned)nargs, rtype, atypes);
    if (status != FFI_OK)
        ccall_unsupported("a signature libffi rejected");

    void *fptr = ccall_resolve(callee, lib);
    if (fptr == NULL)
        jl_error("ccall: null function pointer");

    // libffi widens an integer return to `ffi_arg`, so the buffer is at least
    // that big however narrow the declared type is.  `long double` in the union
    // is there for its alignment, which is the strictest any member needs.
    union {
        ffi_arg     i;
        double      d;
        long double ld;
        void       *p;
        char        bytes[JL_FFI_MAX_RETURN];
    } rbuf;
    if (gc_safe) {
        // The declaration promises the callee does not touch the Julia
        // runtime, so let the GC run alongside it, as codegen does.  The
        // arguments stay rooted by the caller.
        jl_ptls_t ptls = jl_current_task->ptls;
        int8_t gc_state = jl_gc_safe_enter(ptls);
        ffi_call(&cif, FFI_FN(fptr), &rbuf, avalues);
        jl_gc_safe_leave(ptls, gc_state);
    }
    else {
        ffi_call(&cif, FFI_FN(fptr), &rbuf, avalues);
    }

    if (rt == (jl_value_t*)jl_bottom_type)
        jl_error("ccall: function declared to return Union{} returned");
    if (rtype == &ffi_type_void)
        return jl_nothing;
    if (rtype == &ffi_type_pointer && ccall_boxed(rt)) {
        // The callee returned the object itself; nothing is converted or
        // copied.  Root it before `jl_isa`, which may allocate — until then
        // the only reference is in this frame, invisible to the GC.
        jl_value_t *v = (jl_value_t*)rbuf.p;
        if (v == NULL)
            jl_error("ccall: returned NULL where a Julia value was declared; "
                     "declare the return type as a `Ptr` if the callee can return NULL");
        JL_GC_PUSH1(&v);
        // Codegen does not check this, but a device has no debugger and a
        // mis-declared return type otherwise corrupts the heap silently.
        if (!jl_isa(v, rt))
            jl_type_error("ccall return value", rt, v);
        JL_GC_POP();
        return v;
    }
    // `jl_new_bits` copies exactly `jl_datatype_size(rt)` bytes from the start
    // of the buffer, which on these little-endian targets is where a value
    // narrower than `ffi_arg` sits.  Safe because `ffi_type_for_aggregate`
    // rejects return structs containing GC pointers.
    return jl_new_bits(rt, &rbuf);
#endif
}

#ifdef __cplusplus
}
#endif
