// This file is a part of Julia. License is MIT: https://julialang.org/license

// This file provides a fallback implementation of the codegen plugin interface,
// used when libjulia-codegen is not available.

#include "julia.h"
#include "julia_internal.h"
#include "processor.h"

#include "intrinsics.h"

#ifndef _OS_WINDOWS_
#include <dlfcn.h>
#endif

#define UNAVAILABLE { jl_errorf("%s: not available in this build of Julia", __func__); }

JL_DLLEXPORT void jl_dump_native_fallback(void *native_code,
        const char *bc_fname, const char *unopt_bc_fname, const char *obj_fname, const char *asm_fname,
        ios_t *z, ios_t *s) UNAVAILABLE
JL_DLLEXPORT void jl_get_llvm_gvs_fallback(void *native_code, size_t *num, void **gvs) UNAVAILABLE
JL_DLLEXPORT void jl_get_llvm_gv_inits_fallback(void *native_code, size_t *num, void **inits) UNAVAILABLE
JL_DLLEXPORT void jl_get_llvm_external_fns_fallback(void *native_code, size_t *num, void **gvs) UNAVAILABLE
JL_DLLEXPORT void jl_get_llvm_cis_fallback(void *native_code, size_t *num, void **CIs) UNAVAILABLE

JL_DLLEXPORT jl_value_t *jl_dump_method_asm_fallback(jl_method_instance_t *linfo, size_t world,
        char emit_mc, char getwrapper, const char* asm_variant, const char *debuginfo, char binary) UNAVAILABLE
JL_DLLEXPORT jl_value_t *jl_dump_function_ir_fallback(jl_llvmf_dump_t *dump, char strip_ir_metadata, char dump_module, const char *debuginfo) UNAVAILABLE
JL_DLLEXPORT void jl_get_llvmf_defn_fallback(jl_llvmf_dump_t *dump, jl_method_instance_t *linfo, jl_code_info_t *src, char getwrapper, char optimize, const jl_cgparams_t params) UNAVAILABLE

JL_DLLEXPORT void *jl_LLVMCreateDisasm_fallback(const char *TripleName, void *DisInfo, int TagType, void *GetOpInfo, void *SymbolLookUp) UNAVAILABLE
JL_DLLEXPORT size_t jl_LLVMDisasmInstruction_fallback(void *DC, uint8_t *Bytes, uint64_t BytesSize, uint64_t PC, char *OutString, size_t OutStringSize) UNAVAILABLE

JL_DLLEXPORT void jl_init_codegen_fallback(void)
{
    // the code generator checks the CPU targets as it sets up its target machine
    jl_check_cpu_target(jl_options.cpu_target, jl_generating_output());
}

// Without codegen there is nothing to read an image's debug info with, so a native
// frame in an image is named from the function table the image was loaded with: the
// function starting closest below the address gives the method and its file, though
// only the line the method is defined on.
typedef struct {
    uintptr_t start;
    jl_code_instance_t *ci; // NULL for code that is not a method's specialized body
} jl_fallback_fptr_t;

typedef struct _jl_fallback_image_t {
    struct _jl_fallback_image_t *next;
    uint64_t base;
    size_t n;
    jl_fallback_fptr_t fptrs[];
} jl_fallback_image_t;

static _Atomic(jl_fallback_image_t*) jl_fallback_images = NULL;

static int jl_fallback_fptr_cmp(const void *a, const void *b) JL_NOTSAFEPOINT
{
    const jl_fallback_fptr_t *x = (const jl_fallback_fptr_t*)a, *y = (const jl_fallback_fptr_t*)b;
    if (x->start != y->start)
        return x->start < y->start ? -1 : 1;
    // a method's body sorts first, so it is the one kept below
    return (x->ci == NULL) - (y->ci == NULL);
}

// The CodeInstance whose specialized body starts at `fptr`, or NULL if `fptr` is
// another entry point of `mi` (such as its jlcall wrapper)
static jl_code_instance_t *jl_fallback_body_ci(jl_method_instance_t *mi, void *fptr) JL_NOTSAFEPOINT
{
    if (mi == NULL || fptr == NULL)
        return NULL;
    jl_code_instance_t *ci = jl_atomic_load_relaxed(&mi->cache);
    for (; ci != NULL; ci = jl_atomic_load_relaxed(&ci->next)) {
        if (jl_atomic_load_relaxed(&ci->specptr.fptr) == fptr)
            return ci;
    }
    return NULL;
}

JL_DLLEXPORT int jl_getFunctionInfo_fallback(jl_frame_t **frames_out, uintptr_t pointer, int skipC, int noInline) JL_NOTSAFEPOINT
{
    // This function is not allowed to reference any TLS variables since
    // it can be called from an unmanaged thread (the segfault handler).
    (void)noInline;
    jl_frame_t *frame = (jl_frame_t*)calloc_s(sizeof(jl_frame_t));
    frame->line = -1;
    frame->fromC = 1;
    *frames_out = frame;
#ifndef _OS_WINDOWS_
    Dl_info dlinfo;
    // dladdr(-1) can succeed (see jl_dylib_DI_for_fptr), but -1 is used as a known-bad address
    if (pointer == ~(uintptr_t)0 || !dladdr((void*)pointer, &dlinfo) || !dlinfo.dli_fname)
        return 1;
    jl_fallback_image_t *image = jl_atomic_load_acquire(&jl_fallback_images);
    while (image != NULL && image->base != (uint64_t)(uintptr_t)dlinfo.dli_fbase)
        image = image->next;
    if (image == NULL && skipC)
        return 1;
    jl_code_instance_t *ci = NULL;
    if (image != NULL && image->n > 0 && pointer >= image->fptrs[0].start) {
        size_t lo = 0, hi = image->n; // find the last start <= pointer
        while (hi - lo > 1) {
            size_t mid = lo + (hi - lo) / 2;
            if (image->fptrs[mid].start <= pointer)
                lo = mid;
            else
                hi = mid;
        }
        // a symbol starting past that function means the address is in other code
        if ((uintptr_t)dlinfo.dli_saddr <= image->fptrs[lo].start)
            ci = image->fptrs[lo].ci;
    }
    if (ci != NULL) {
        jl_method_t *m = jl_get_ci_mi(ci)->def.method;
        frame->func_name = strdup(jl_symbol_name(m->name));
        frame->file_name = strdup(jl_symbol_name(m->file));
        frame->line = m->line;
        frame->ci = ci;
        frame->fromC = 0;
    }
    else {
        // the nearest symbol dladdr finds in an image need not be the code's own
        if (image == NULL && dlinfo.dli_sname)
            frame->func_name = strdup(dlinfo.dli_sname);
        frame->file_name = strdup(dlinfo.dli_fname);
    }
#else
    (void)pointer; (void)skipC;
#endif
    return 1;
}

JL_DLLEXPORT void jl_register_fptrs_fallback(uint64_t image_base, const struct _jl_image_fptrs_t *fptrs,
                       jl_method_instance_t **linfos, size_t n)
{
#ifndef _OS_WINDOWS_
    size_t nptrs = fptrs->nptrs, nclones = fptrs->nclones;
    jl_fallback_image_t *image = (jl_fallback_image_t*)malloc_s(sizeof(jl_fallback_image_t) +
            (nptrs + nclones) * sizeof(jl_fallback_fptr_t));
    image->base = image_base;
    size_t k = 0;
    // every function is listed, so an address in one is not taken to be in the one before
    for (size_t i = 0; i < nptrs; i++) {
        void *fptr = fptrs->ptrs[i];
        if (fptr == NULL)
            continue;
        image->fptrs[k].start = (uintptr_t)fptr;
        image->fptrs[k].ci = jl_fallback_body_ci(i < n ? linfos[i] : NULL, fptr);
        k++;
    }
    for (size_t i = 0; i < nclones; i++) {
        void *fptr = fptrs->clone_ptrs[i];
        uint32_t idx = fptrs->clone_idxs[i] & jl_sysimg_val_mask;
        if (fptr == NULL)
            continue;
        image->fptrs[k].start = (uintptr_t)fptr;
        image->fptrs[k].ci = jl_fallback_body_ci(idx < n ? linfos[idx] : NULL, fptr);
        k++;
    }
    qsort(image->fptrs, k, sizeof(jl_fallback_fptr_t), jl_fallback_fptr_cmp);
    size_t m = 0;
    for (size_t i = 0; i < k; i++) {
        if (m == 0 || image->fptrs[i].start != image->fptrs[m - 1].start)
            image->fptrs[m++] = image->fptrs[i];
    }
    image->n = m;
    image->next = jl_atomic_load_relaxed(&jl_fallback_images);
    while (!jl_atomic_cmpswap_release(&jl_fallback_images, &image->next, image))
        ;
#else
    (void)image_base; (void)fptrs; (void)linfos; (void)n;
#endif
}

JL_DLLEXPORT void jl_generate_fptr_for_unspecialized_fallback(jl_code_instance_t *unspec)
{
    jl_atomic_store_release(&unspec->invoke, &jl_fptr_interpret_call);
}

JL_DLLEXPORT int jl_compile_codeinst_fallback(jl_code_instance_t *unspec)
{
    // Once its source has been given to the JIT (which jl_emit_codeinst_to_jit_fallback
    // keeps in ->inferred), the interpreter runs that source: inferred and optimized, it
    // is the code compiling would run. Source that needs the code generator (see
    // jl_code_requires_compiler) is left without an ->invoke: the caller notices and
    // interprets its method instance's lowered code instead. That fallback is only the
    // native cache's: an external AbstractInterpreter's code instance runs its own source.
    if (jl_atomic_load_relaxed(&unspec->invoke) != NULL)
        return 0;
    jl_value_t *src = jl_atomic_load_relaxed(&unspec->inferred);
    // an opaque closure's wrapper has no source at all (see new_opaque_closure)
    if (src == NULL || !jl_is_code_info(src))
        return 0;
    JL_GC_PROMISE_ROOTED(src); // kept by unspec: jl_emit_codeinst_to_jit_fallback stores it once
    if (unspec->owner == jl_nothing && jl_code_requires_compiler((jl_code_info_t*)src, 0))
        return 0;
    jl_callptr_t expected = NULL;
    return jl_atomic_cmpswap(&unspec->invoke, &expected, &jl_fptr_interpret_call);
}

JL_DLLEXPORT void jl_emit_codeinst_to_jit_fallback(jl_code_instance_t *codeinst, jl_code_info_t *src)
{
    // new_opaque_closure passes no source to ask for an OpaqueClosure wrapper,
    // which only codegen can make; the closure is interpreted without one.
    if (src == NULL)
        return;
    jl_value_t *inferred = jl_atomic_load_relaxed(&codeinst->inferred);
    if (jl_is_code_info(inferred))
        return;
    if (jl_is_svec(src->edges)) {
        jl_atomic_store_release(&codeinst->inferred, (jl_value_t*)src->edges);
        jl_gc_wb(codeinst, src->edges);
    }
    jl_atomic_store_release(&codeinst->debuginfo, src->debuginfo);
    jl_gc_wb(codeinst, src->debuginfo);
    jl_atomic_store_release(&codeinst->inferred, (jl_value_t*)src);
    jl_gc_wb(codeinst, src);
}

JL_DLLEXPORT uint32_t jl_get_LLVM_VERSION_fallback(void)
{
    return 0;
}

JL_DLLEXPORT int jl_compile_extern_c_fallback(LLVMOrcThreadSafeModuleRef llvmmod, void *params, void *sysimg, jl_value_t *name, jl_value_t *declrt, jl_value_t *sigt)
{
    // Assume we were able to register the ccallable with the JIT. The
    // fact that we didn't is not observable since we cannot compile
    // anything else.
    return 1;
}

JL_DLLEXPORT void jl_teardown_codegen_fallback(void) JL_NOTSAFEPOINT
{
}

JL_DLLEXPORT size_t jl_jit_total_bytes_fallback(void)
{
    return 0;
}

JL_DLLEXPORT void *jl_create_native_fallback(LLVMOrcThreadSafeModuleRef llvmmod, int _trim, int _external_linkage, size_t _world, jl_array_t *_mod_array, jl_array_t *_worklist, int _all, jl_array_t *_module_init_order) UNAVAILABLE
JL_DLLEXPORT void *jl_emit_native_fallback(jl_array_t *codeinfos, LLVMOrcThreadSafeModuleRef llvmmod, const jl_cgparams_t *cgparams, int _external_linkage) UNAVAILABLE

JL_DLLEXPORT void jl_dump_compiles_fallback(void *s)
{
}

JL_DLLEXPORT void jl_dump_emitted_mi_name_fallback(void *s)
{
}

JL_DLLEXPORT void jl_dump_llvm_opt_fallback(void *s)
{
}

JL_DLLEXPORT jl_value_t *jl_dump_fptr_asm_fallback(uint64_t fptr, char emit_mc, const char* asm_variant, const char *debuginfo, char binary) UNAVAILABLE

JL_DLLEXPORT jl_value_t *jl_dump_function_asm_fallback(jl_llvmf_dump_t* dump, char emit_mc, const char* asm_variant, const char *debuginfo, char binary, char raw) UNAVAILABLE

JL_DLLEXPORT void jl_get_function_id_fallback(void *native_code, jl_code_instance_t *ncode,
        int32_t *func_idx, int32_t *specfunc_idx)
{
    // Without codegen there is no native code, so no function was generated
    // for ncode: leave the ids alone, as codegen does when given no native code.
    // Writing a .ji cache asks this of every code instance it saves.
}


JL_DLLEXPORT void *jl_get_llvm_function_fallback(void *native_code, uint32_t idx) UNAVAILABLE

JL_DLLEXPORT LLVMOrcThreadSafeModuleRef jl_get_llvm_module_fallback(void *native_code) UNAVAILABLE

JL_DLLEXPORT void *jl_type_to_llvm_fallback(jl_value_t *jt, LLVMContextRef llvmctxt, bool_t *isboxed) UNAVAILABLE

JL_DLLEXPORT void *jl_struct_to_llvm_fallback(jl_value_t *jt, LLVMContextRef llvmctxt, bool_t *isboxed) UNAVAILABLE

JL_DLLEXPORT jl_value_t *jl_get_libllvm_fallback(void) JL_NOTSAFEPOINT
{
    return jl_nothing;
}

JL_DLLEXPORT uint64_t jl_getUnwindInfo_fallback(uint64_t dwAddr)
{
    return 0;
}

JL_DLLEXPORT void jl_register_passbuilder_callbacks_fallback(void *PB) { }

//LLVM C api to the julia JIT
JL_DLLEXPORT void* JLJITGetLLVMOrcExecutionSession_fallback(void* JIT) UNAVAILABLE

JL_DLLEXPORT void* JLJITGetJuliaOJIT_fallback(void) UNAVAILABLE

JL_DLLEXPORT void* JLJITGetExternalJITDylib_fallback(void* JIT) UNAVAILABLE

JL_DLLEXPORT void* JLJITAddObjectFile_fallback(void* JIT, void* JD, void* ObjBuffer) UNAVAILABLE

JL_DLLEXPORT void* JLJITAddLLVMIRModule_fallback(void* JIT, void* JD, void* TSM) UNAVAILABLE

JL_DLLEXPORT void* JLJITLookup_fallback(void* JIT, void* Result, const char *Name) UNAVAILABLE

JL_DLLEXPORT void* JLJITMangleAndIntern_fallback(void* JIT, const char *Name) UNAVAILABLE

JL_DLLEXPORT const char *JLJITGetTripleString_fallback(void* JIT) UNAVAILABLE

JL_DLLEXPORT const char JLJITGetGlobalPrefix_fallback(void* JIT) UNAVAILABLE

JL_DLLEXPORT const char *JLJITGetDataLayoutString_fallback(void* JIT) UNAVAILABLE

JL_DLLEXPORT void* JLJITGetIRCompileLayer_fallback(void* JIT) UNAVAILABLE
