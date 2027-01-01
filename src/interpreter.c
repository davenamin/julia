// This file is a part of Julia. License is MIT: https://julialang.org/license

#include <stdlib.h>
#include <setjmp.h>
#ifdef _OS_WINDOWS_
#include <malloc.h>
#endif
#include "julia.h"
#include "julia_internal.h"
#include "builtin_proto.h"
#include "julia_gcext.h"
#include "julia_assert.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    jl_code_info_t *src; // contains the names and number of slots
    jl_method_instance_t *mi; // MethodInstance we're executing, or NULL if toplevel
    jl_code_instance_t *ci; // CodeInstance we're executing (for generated functions)
    jl_module_t *module; // context for globals
    jl_value_t **locals; // slots for holding local slots and ssavalues
    jl_svec_t *sparam_vals; // method static parameters, if eval-ing a method body
    size_t ip; // Leak the currently-evaluating statement index to backtrace capture
    int preevaluation; // use special rules for pre-evaluating expressions (deprecated--only for ccall handling)
    int continue_at; // statement index to jump to after leaving exception handler (0 if none)
    struct _interp_log_t *log; // what this frame counts for --code-coverage and --track-allocation, or NULL
    struct _interp_live_t *live; // where this frame lets go of the locals it no longer needs, or NULL
    int64_t malloc_sync; // for --track-allocation: the bytes allocated before the frame started
} interpreter_state;


// general alloca rules are incompatible on C and C++, so define a macro that deals with the difference
#ifdef __cplusplus
#define JL_CPPALLOCA(var,n)                                                         \
  var = (decltype(var))alloca((n))
#else
#define JL_CPPALLOCA(var,n)                                                         \
  JL_CC_IGNORE_START("-Wc++-compat")                                               \
  var = alloca((n));                                                                \
  JL_CC_IGNORE_STOP
#endif

#ifdef __clang_gcanalyzer__

extern void JL_GC_ENABLEFRAME(interpreter_state*) JL_NOTSAFEPOINT;

// This is necessary, because otherwise the analyzer considers this undefined
// behavior and terminates the exploration
#define JL_GC_PUSHFRAME(frame,locals,n)     \
  JL_CPPALLOCA(frame, sizeof(*frame)+((n) * sizeof(jl_value_t*)));  \
  memset(&frame[1], 0, sizeof(void*) * n); \
  _JL_GC_PUSHARGS((jl_value_t**)&frame[1], n); \
  locals = (jl_value_t**)&frame[1];

#else

#define JL_GC_ENCODE_PUSHFRAME(n)  ((((size_t)(n))<<2)|2)

#define JL_GC_PUSHFRAME(frame,locals,n)                                             \
  JL_CPPALLOCA(frame, sizeof(*frame)+(((n)+3)*sizeof(jl_value_t*)));                \
  ((void**)&frame[1])[0] = NULL;                                                    \
  ((void**)&frame[1])[1] = (void*)JL_GC_ENCODE_PUSHFRAME(n);                        \
  ((void**)&frame[1])[2] = jl_pgcstack;                                             \
  memset(&((void**)&frame[1])[3], 0, (n)*sizeof(jl_value_t*));                      \
  jl_pgcstack = (jl_gcframe_t*)&(((void**)&frame[1])[1]);                           \
  locals = &((jl_value_t**)&frame[1])[3];

// we define this separately so that we can populate the frame before we add it to the backtrace
// it's recommended to mark the containing function with NOINLINE, though not essential
#define JL_GC_ENABLEFRAME(frame) \
    jl_signal_fence(); \
    ((void**)&frame[1])[0] = __builtin_frame_address(0);

#endif


// Code coverage (--code-coverage) and allocation tracking (--track-allocation)
// of interpreted code, counted as codegen's instrumentation counts them
// (emit_function, codegen.cpp): a frame adds one to the line its function is
// defined on, and each statement whose line information differs from the
// statement before it adds one to each of its frames (its own, and those of
// the code inlined into it) that differs; after such a statement, the bytes
// allocated since the last count go to its own line.  Codegen compares each
// statement with the one before it in the order it emits them, which is
// control-flow order; here it is the order of the statements, which is the
// same for most code.  As in stock Julia, plain top-level code is not counted:
// only a method's body, an opaque closure's, and a top-level thunk that would
// have been compiled (one with loops).  Each function's counters are found
// once, and kept.

typedef struct _interp_log_t {
    jl_value_t *debuginfo; // identify the code: the plan is found by its debuginfo
    jl_value_t *def;
    size_t nstmts;
    uint64_t *entry; // the coverage counter of the definition line
    uint32_t *cov_start; // statement i adds one to cov[cov_start[i]] ... cov[cov_end[i] - 1]
    uint32_t *cov_end;
    uint64_t **cov;
    uint64_t **mem; // the allocation counter statement i adds to, or NULL
    int sync; // whether to track allocations at all
} interp_log_t;

typedef struct {
    const char *file;
    size_t filelen;
    int32_t line;
    int32_t line0; // for the first statement, the function's entry line too
    int32_t edgeid;
    int is_user_code;
} interp_lineinfo_t;

typedef struct {
    interp_lineinfo_t *items;
    size_t len, cap;
} interp_lineinfos_t;

static void interp_lineinfos_push(interp_lineinfos_t *a, interp_lineinfo_t x) JL_NOTSAFEPOINT
{
    if (a->len == a->cap) {
        a->cap = a->cap ? 2 * a->cap : 8;
        a->items = (interp_lineinfo_t*)realloc_s(a->items, a->cap * sizeof(*a->items));
    }
    a->items[a->len++] = x;
}

typedef struct {
    uint64_t **items;
    size_t len, cap;
} interp_counters_t;

static void interp_counters_push(interp_counters_t *a, uint64_t *x) JL_NOTSAFEPOINT
{
    if (x == NULL)
        return;
    if (a->len == a->cap) {
        a->cap = a->cap ? 2 * a->cap : 16;
        a->items = (uint64_t**)realloc_s(a->items, a->cap * sizeof(*a->items));
    }
    a->items[a->len++] = x;
}

static int interp_in_user_mod(jl_module_t *mod) JL_NOTSAFEPOINT
{
    return !jl_is_submodule(mod, jl_base_module) && !jl_is_submodule(mod, jl_core_module);
}

static int interp_in_tracked_path(const char *file) JL_NOTSAFEPOINT
{
    const char *path = jl_options.tracked_path;
    return path != NULL && strncmp(file, path, strlen(path)) == 0;
}

static int interp_do_log(int mode, int in_user_code, int is_tracked) JL_NOTSAFEPOINT
{
    return mode == JL_LOG_ALL || (in_user_code && mode == JL_LOG_USER) || (is_tracked && mode == JL_LOG_PATH);
}

// Record each line `debuginfo` has as one that could be covered (as
// record_line_exists in emit_function).
static void interp_record_lines(jl_debuginfo_t *debuginfo, jl_value_t *func, jl_module_t *mod, int mod_is_user) JL_NOTSAFEPOINT
{
    if (!jl_is_symbol(debuginfo->def))
        func = debuginfo->def;
    for (size_t i = 0; i < jl_svec_len(debuginfo->edges); i++)
        interp_record_lines((jl_debuginfo_t*)jl_svecref(debuginfo->edges, i), NULL, mod, mod_is_user);
    while ((jl_value_t*)debuginfo->linetable != jl_nothing)
        debuginfo = debuginfo->linetable;
    jl_module_t *modu = func ? jl_debuginfo_module1(func) : NULL;
    if (modu == NULL)
        modu = mod;
    const char *file = jl_debuginfo_file1(debuginfo);
    if (*file == '\0')
        file = "<missing>";
    int is_user_code = modu == mod ? mod_is_user : interp_in_user_mod(modu);
    if (interp_do_log(jl_options.code_coverage, is_user_code, interp_in_tracked_path(file))) {
        for (size_t pc = 0; 1; pc++) {
            struct jl_codeloc_t lineidx = jl_uncompress1_codeloc((jl_value_t*)debuginfo->codelocs, pc);
            if (lineidx.line == -1)
                break;
            if (lineidx.line > 0)
                jl_coverage_register_line(file, strlen(file), lineidx.line);
        }
    }
}

// The frames of the statement at `pc`, outermost first, appended to `out`, or
// 0 if its line information is the previous statement's (as update_lineinfo in
// emit_function).
static int interp_append_lineinfo(interp_lineinfos_t *out, jl_debuginfo_t *debuginfo, jl_value_t *func, size_t to, size_t pc, jl_module_t *mod, int mod_is_user) JL_NOTSAFEPOINT
{
    while (1) {
        if (!jl_is_symbol(debuginfo->def)) // this is a path
            func = debuginfo->def; // this is inlined
        struct jl_codeloc_t lineidx = jl_uncompress1_codeloc((jl_value_t*)debuginfo->codelocs, pc);
        int32_t i = lineidx.line;
        if (i < 0) // pc out of range: broken debuginfo?
            return 0;
        if (i == 0 && lineidx.to == 0) // no update
            return 0;
        if (pc > 0 && (jl_value_t*)debuginfo->linetable != jl_nothing) {
            // indirection node
            if (!interp_append_lineinfo(out, debuginfo->linetable, func, to, i, mod, mod_is_user))
                return 0;
        }
        else {
            // actual node
            interp_lineinfo_t info;
            info.edgeid = to;
            jl_module_t *modu = func ? jl_debuginfo_module1(func) : NULL;
            if (modu == NULL)
                modu = mod;
            info.file = jl_debuginfo_file1(debuginfo);
            info.line = i;
            info.line0 = 0;
            if (pc == 1) {
                struct jl_codeloc_t lineidx0 = jl_uncompress1_codeloc((jl_value_t*)debuginfo->codelocs, 0);
                if (lineidx0.line > 0 && info.line != lineidx0.line)
                    info.line0 = lineidx0.line;
            }
            if (*info.file == '\0')
                info.file = "<missing>";
            info.filelen = strlen(info.file);
            info.is_user_code = modu == mod ? mod_is_user : interp_in_user_mod(modu);
            interp_lineinfos_push(out, info);
        }
        to = lineidx.to;
        if (to == 0)
            return 1;
        pc = lineidx.pc;
        debuginfo = (jl_debuginfo_t*)jl_svecref(debuginfo->edges, to - 1);
        func = NULL;
    }
}

// The order codegen emits `stmts` in (find_next_stmt in emit_function): each
// block once, a branch's fall-through first and its target after.  Returns
// the number of statements emitted.
static size_t interp_emission_order(jl_array_t *stmts, size_t *order) JL_NOTSAFEPOINT
{
    size_t nstmts = jl_array_nrows(stmts);
    // the statements that start a block (the branch targets of emit_function), 1-indexed
    uint8_t *is_bb = (uint8_t*)calloc_s(nstmts + 2);
    uint8_t *visited = (uint8_t*)calloc_s(nstmts + 2);
    size_t phis_start = 1;
    for (size_t i = 0; i < nstmts; i++) {
        jl_value_t *stmt = jl_array_ptr_ref(stmts, i);
        if (jl_is_gotoifnot(stmt)) {
            is_bb[jl_gotoifnot_label(stmt)] = 1;
            is_bb[i + 2] = 1;
        }
        else if (jl_is_returnnode(stmt)) {
            is_bb[i + 2] = 1;
        }
        else if (jl_is_enternode(stmt)) {
            is_bb[i + 1] = 1;
            is_bb[i + 2] = 1;
            size_t catch_dest = jl_enternode_catch_dest(stmt);
            if (catch_dest)
                is_bb[catch_dest] = 1;
        }
        else if (jl_is_gotonode(stmt)) {
            is_bb[jl_gotonode_label(stmt)] = 1;
            is_bb[i + 2] = 1;
        }
        else if (jl_is_phinode(stmt)) {
            jl_array_t *edges = (jl_array_t*)jl_fieldref_noalloc(stmt, 0);
            for (size_t j = 0; j < jl_array_nrows(edges); ++j) {
                size_t edge = jl_array_data(edges, int32_t)[j];
                if (phis_start <= edge + 1 && edge <= i)
                    is_bb[edge + 1] = 1;
            }
        }
        if (stmt != jl_nothing && !jl_is_phinode(stmt))
            phis_start = i + 2;
    }
    // each statement pushes at most two
    size_t *work = (size_t*)malloc_s((2 * nstmts + 1) * sizeof(size_t));
    size_t nwork = 0, norder = 0;
    ssize_t seq_next = 0;
    while (1) {
        // find_next_stmt(seq_next)
        if (seq_next >= 0 && (size_t)seq_next < nstmts)
            work[nwork++] = seq_next;
        ssize_t cursor = -1;
        while (nwork > 0) {
            size_t item = work[--nwork];
            if (item + 1 > nstmts || !is_bb[item + 1]) {
                cursor = item;
                break;
            }
            if (visited[item + 1])
                continue;
            visited[item + 1] = 1;
            cursor = item;
            break;
        }
        if (cursor == -1)
            break;
        order[norder++] = cursor;
        jl_value_t *stmt = jl_array_ptr_ref(stmts, cursor);
        if (jl_is_returnnode(stmt)) {
            seq_next = -1;
        }
        else if (jl_is_gotonode(stmt)) {
            seq_next = jl_gotonode_label(stmt) - 1;
        }
        else if (jl_is_gotoifnot(stmt)) {
            work[nwork++] = jl_gotoifnot_label(stmt) - 1;
            seq_next = cursor + 1;
        }
        else if (jl_is_enternode(stmt)) {
            size_t catch_dest = jl_enternode_catch_dest(stmt);
            if (catch_dest)
                work[nwork++] = catch_dest - 1;
            seq_next = cursor + 1;
        }
        else {
            seq_next = cursor + 1;
        }
    }
    free(work);
    free(visited);
    free(is_bb);
    return norder;
}

// What a frame running `src` counts: `def` is its method, or its module for
// a top-level thunk.
static interp_log_t *interp_log_build(jl_code_info_t *src, jl_value_t *def, jl_value_t *func) JL_NOTSAFEPOINT
{
    size_t nstmts = jl_array_nrows(src->code);
    int coverage_mode = jl_options.code_coverage;
    int malloc_log_mode = jl_options.malloc_log;
    jl_module_t *mod = jl_is_method(def) ? ((jl_method_t*)def)->module : (jl_module_t*)def;
    jl_debuginfo_t *debuginfo = (jl_value_t*)src->debuginfo == jl_nothing ? NULL : src->debuginfo;
    const char *file = "<missing>";
    int32_t toplineno = -1;
    if (jl_is_method(def)) {
        toplineno = ((jl_method_t*)def)->line;
        file = jl_symbol_name(((jl_method_t*)def)->file);
    }
    else if (debuginfo) {
        jl_debuginfo_t *root = debuginfo;
        while ((jl_value_t*)root->linetable != jl_nothing)
            root = root->linetable;
        file = jl_debuginfo_file(root);
        struct jl_codeloc_t lineidx = jl_uncompress1_codeloc((jl_value_t*)root->codelocs, 0);
        toplineno = lineidx.line > 0 ? lineidx.line : 0;
    }
    int mod_is_user = interp_in_user_mod(mod);
    int mod_is_tracked = interp_in_tracked_path(file);
    interp_log_t *log = (interp_log_t*)calloc_s(sizeof(interp_log_t));
    log->debuginfo = (jl_value_t*)src->debuginfo;
    log->def = def;
    log->nstmts = nstmts;
    log->sync = interp_do_log(malloc_log_mode, 1, mod_is_tracked);
    log->cov_start = (uint32_t*)calloc_s((nstmts + 1) * sizeof(uint32_t));
    log->cov_end = (uint32_t*)calloc_s((nstmts + 1) * sizeof(uint32_t));
    log->mem = (uint64_t**)calloc_s((nstmts + 1) * sizeof(uint64_t*));
    int do_malloc = interp_do_log(malloc_log_mode, mod_is_user, mod_is_tracked);
    if (coverage_mode != JL_LOG_NONE && debuginfo)
        interp_record_lines(debuginfo, func, mod, mod_is_user);
    if (interp_do_log(coverage_mode, mod_is_user, interp_in_tracked_path(file)))
        log->entry = jl_coverage_line_counter(file, strlen(file), toplineno);
    interp_lineinfo_t topinfo = {file, strlen(file), toplineno, 0, 0, mod_is_user};
    interp_lineinfos_t prev = {NULL, 0, 0}, cur = {NULL, 0, 0}, next = {NULL, 0, 0};
    interp_lineinfos_push(&cur, topinfo);
    interp_counters_t cov = {NULL, 0, 0};
    size_t *order = (size_t*)malloc_s((nstmts + 1) * sizeof(size_t));
    size_t norder = interp_emission_order(src->code, order);
    for (size_t k = 0; k < norder; k++) {
        size_t i = order[k];
        log->cov_start[i] = log->cov_end[i] = cov.len;
        next.len = 0;
        if (debuginfo == NULL || !interp_append_lineinfo(&next, debuginfo, func, 0, i + 1, mod, mod_is_user))
            continue;
        interp_lineinfos_t t = prev;
        prev = cur;
        cur = next;
        next = t;
        size_t dbg;
        for (dbg = 0; dbg < cur.len; dbg++) {
            if (dbg >= prev.len || cur.items[dbg].edgeid != prev.items[dbg].edgeid || cur.items[dbg].line != prev.items[dbg].line)
                break;
        }
        for (; dbg < cur.len; dbg++) {
            interp_lineinfo_t *d = &cur.items[dbg];
            if (interp_do_log(coverage_mode, d->is_user_code, interp_in_tracked_path(d->file))) {
                if (d->line0 != 0 && (dbg >= prev.len || d->edgeid != prev.items[dbg].edgeid || d->line0 != prev.items[dbg].line))
                    interp_counters_push(&cov, jl_coverage_line_counter(d->file, d->filelen, d->line0));
                interp_counters_push(&cov, jl_coverage_line_counter(d->file, d->filelen, d->line));
            }
        }
        log->cov_end[i] = cov.len;
        if (do_malloc)
            log->mem[i] = jl_malloc_line_counter(cur.items[0].file, cur.items[0].filelen, cur.items[0].line);
    }
    free(order);
    log->cov = cov.items;
    free(prev.items);
    free(cur.items);
    free(next.items);
    return log;
}

static htable_t interp_logs;
static jl_mutex_t interp_logs_lock;

// What a frame running `src` counts, or NULL if neither is asked for.
static interp_log_t *interp_log_for(jl_code_info_t *src, jl_value_t *def, jl_value_t *func) JL_NOTSAFEPOINT
{
    if ((jl_options.code_coverage == JL_LOG_NONE && jl_options.malloc_log == JL_LOG_NONE) || jl_generating_output())
        return NULL;
    size_t nstmts = jl_array_nrows(src->code);
    JL_LOCK_NOGC(&interp_logs_lock);
    if (interp_logs.table == NULL)
        htable_new(&interp_logs, 0);
    interp_log_t *log = (interp_log_t*)ptrhash_get(&interp_logs, src->debuginfo);
    // a debuginfo freed and another made where it was is another function's
    if (log == HT_NOTFOUND || log->def != def || log->nstmts != nstmts) {
        log = interp_log_build(src, def, func);
        ptrhash_put(&interp_logs, src->debuginfo, log);
    }
    JL_UNLOCK_NOGC(&interp_logs_lock);
    return log;
}

static void interp_log_add(uint64_t *counter, uint64_t n) JL_NOTSAFEPOINT
{
    jl_atomic_fetch_add_relaxed((_Atomic(uint64_t)*)counter, n);
}

// A frame starts: count the line its function is defined on.
static void interp_log_enter(interpreter_state *s) JL_NOTSAFEPOINT
{
    interp_log_t *log = s->log;
    if (log->entry)
        interp_log_add(log->entry, 1);
    if (log->sync)
        s->malloc_sync = jl_gc_diff_total_bytes();
}

// Statement `ip` starts.
static void interp_log_stmt(interp_log_t *log, size_t ip) JL_NOTSAFEPOINT
{
    for (uint32_t i = log->cov_start[ip]; i < log->cov_end[ip]; i++)
        interp_log_add(log->cov[i], 1);
}

// Statement `ip` is done: what it and the rest of its line allocated.
static void interp_log_stmt_done(interp_log_t *log, size_t ip) JL_NOTSAFEPOINT
{
    if (log->mem[ip])
        interp_log_add(log->mem[ip], jl_gc_diff_total_bytes());
}

// Statement `ip` returns from the frame.
static void interp_log_return(interpreter_state *s, size_t ip) JL_NOTSAFEPOINT
{
    interp_log_t *log = s->log;
    if (!log->sync)
        return;
    int64_t bytes = jl_gc_sync_total_bytes(s->malloc_sync);
    if (log->mem[ip])
        interp_log_add(log->mem[ip], bytes);
}

static jl_value_t *eval_value(jl_value_t *e, interpreter_state *s);
static jl_value_t *eval_body(jl_array_t *stmts, interpreter_state *s, size_t ip, int toplevel);

// method definition form

static jl_value_t *eval_methoddef(jl_expr_t *ex, interpreter_state *s)
{
    jl_value_t **args = jl_array_ptr_data(ex->args);

    // generic function definition
    if (jl_expr_nargs(ex) == 1) {
        jl_value_t **args = jl_array_ptr_data(ex->args);
        jl_sym_t *fname = (jl_sym_t*)args[0];
        jl_module_t *modu = s->module;
        if (jl_is_globalref(fname)) {
            modu = jl_globalref_mod(fname);
            fname = jl_globalref_name(fname);
        }
        if (!jl_is_symbol(fname)) {
            jl_error("method: invalid declaration");
        }
        return jl_declare_const_gf(modu, fname);
    }

    jl_value_t *atypes = NULL, *meth = NULL, *fname = NULL;
    JL_GC_PUSH3(&atypes, &meth, &fname);

    fname = eval_value(args[0], s);
    jl_methtable_t *mt = NULL;
    if (jl_is_mtable(fname))
        mt = (jl_methtable_t*)fname;
    atypes = eval_value(args[1], s);
    meth = eval_value(args[2], s);
    jl_method_t *ret = jl_method_def((jl_svec_t*)atypes, mt, (jl_code_info_t*)meth, s->module);
    JL_GC_POP();
    return (jl_value_t *)ret;
}

// expression evaluator

// Index + 1 into jl_builtin_instances of a builtin seen at this hash of its
// address, or 0, so that most lookups skip the search in builtin_fptr.  One
// byte per entry, so a racing update cannot tear, and the check against the
// instance itself makes a stale or colliding entry harmless.
#define BUILTIN_MEMO_SIZE 64
static _Atomic(uint8_t) builtin_memo[BUILTIN_MEMO_SIZE];
static_assert(jl_n_builtins < 255, "builtin_memo stores an index in a byte");

// The C function behind `f` if it is a builtin function or an intrinsic, and
// NULL otherwise.  A builtin has one method, for any arguments, in every
// world, and that method calls this function, so calling it directly is what
// dispatch would do; compiled code does the same.  Going through dispatch is
// what makes these calls, most of an interpreted method's, slow: a builtin's
// signature ends in Vararg, so its method never enters jl_apply_generic's
// call-site cache, and each call hashes its argument types and searches the
// method cache instead.
static jl_fptr_args_t builtin_fptr(jl_value_t *f) JL_NOTSAFEPOINT
{
    jl_datatype_t *dt = (jl_datatype_t*)jl_typeof(f);
    if (dt->super != jl_builtin_type)
        return NULL;
    if (dt == jl_intrinsic_type)
        return jl_builtin_f_addrs[jl_builtin_id_intrinsic_call];
    size_t h = ((uintptr_t)f >> 4) % BUILTIN_MEMO_SIZE;
    uint8_t memo = jl_atomic_load_relaxed(&builtin_memo[h]);
    if (memo && jl_builtin_instances[memo - 1] == f)
        return jl_builtin_f_addrs[memo - 1];
    for (size_t i = 0; i < jl_n_builtins; i++) {
        if (jl_builtin_instances[i] == f) {
            jl_atomic_store_relaxed(&builtin_memo[h], (uint8_t)(i + 1));
            return jl_builtin_f_addrs[i];
        }
    }
    return NULL; // not expected: Julia allows no other subtypes of Core.Builtin
}

static jl_value_t *NOINLINE do_call(jl_value_t **args, size_t nargs, interpreter_state *s)
{
    jl_value_t **argv;
    assert(nargs >= 1);
    JL_GC_PUSHARGS(argv, nargs);
    size_t i;
    for (i = 0; i < nargs; i++)
        argv[i] = eval_value(args[i], s);
    jl_value_t *result;
    jl_fptr_args_t builtin = builtin_fptr(argv[0]);
    if (builtin) {
        result = builtin(argv[0], &argv[1], nargs - 1);
    }
    else {
        // `args` lies in the call expression's own argument list, the same
        // memory each time this statement runs (the interpreted source is kept
        // on its method), so it can stand for the call site where compiled code
        // has a return address: see jl_apply_generic_at.
        result = jl_apply_generic_at(argv[0], &argv[1], nargs - 1, (uintptr_t)args);
    }
    JL_GC_POP();
    return result;
}

static jl_value_t *NOINLINE do_invoke(jl_value_t **args, size_t nargs, interpreter_state *s)
{
    jl_value_t **argv;
    assert(nargs >= 2);
    JL_GC_PUSHARGS(argv, nargs - 1);
    size_t i;
    for (i = 1; i < nargs; i++)
        argv[i-1] = eval_value(args[i], s);
    jl_value_t *c = args[0];
    assert(jl_is_code_instance(c) || jl_is_method_instance(c));
    jl_value_t *result = NULL;
    if (jl_is_code_instance(c)) {
        jl_code_instance_t *codeinst = (jl_code_instance_t*)c;
        assert(jl_atomic_load_relaxed(&codeinst->min_world) <= jl_current_task->world_age &&
               jl_current_task->world_age <= jl_atomic_load_relaxed(&codeinst->max_world));
        jl_callptr_t invoke = jl_atomic_load_acquire(&codeinst->invoke);
        if (!invoke) {
            jl_compile_codeinst(codeinst);
            invoke = jl_atomic_load_acquire(&codeinst->invoke);
        }
        if (invoke) {
            result = invoke(argv[0], nargs == 2 ? NULL : &argv[1], nargs - 2, codeinst);

        } else {
            if (codeinst->owner != jl_nothing) {
                jl_error("Failed to invoke or compile external codeinst");
            }
            result = jl_invoke(argv[0], nargs == 2 ? NULL : &argv[1], nargs - 2, jl_get_ci_mi(codeinst));
        }
    } else {
        result = jl_invoke(argv[0], nargs == 2 ? NULL : &argv[1], nargs - 2, (jl_method_instance_t*)c);
    }
    JL_GC_POP();
    return result;
}

// get the global (throwing if null) in the current world
jl_value_t *jl_eval_global_var(jl_module_t *m, jl_sym_t *e, size_t world)
{
    jl_value_t *v = jl_get_global_value(m, e, world);
    if (v == NULL)
        jl_undefined_var_error(e, (jl_value_t*)m);
    return v;
}

// get the global (throwing if null) in the current world, optimized
jl_value_t *jl_eval_globalref(jl_globalref_t *g, size_t world)
{
    jl_value_t *v = jl_get_globalref_value(g, world);
    if (v == NULL)
        jl_undefined_var_error(g->name, (jl_value_t*)g->mod);
    return v;
}

static int jl_source_nslots(jl_code_info_t *src) JL_NOTSAFEPOINT
{
    return jl_array_nrows(src->slotflags);
}

static int jl_source_nssavalues(jl_code_info_t *src) JL_NOTSAFEPOINT
{
    return jl_is_long(src->ssavaluetypes) ? jl_unbox_long(src->ssavaluetypes) : jl_array_nrows(src->ssavaluetypes);
}

// Letting go of what an interpreted frame no longer needs
//
// Compiled code keeps a value only while something after it may read it, so the GC
// can free the value (and run its finalizers) once nothing can.  An interpreted frame
// holds every slot and SSA value it has set in `s->locals`, which the GC scans, until
// it returns.  So that the two agree, a frame clears a local where liveness analysis
// of its code finds that nothing after can read it:
//   * after a statement, the locals it read or set that nothing after it reads, and,
//     at a `leave`, those only the catch block it leaves reads;
//   * as eval_phi enters a block, the locals its predecessors held, and its phi nodes
//     set, that nothing in the block reads.
// A try region's statements keep whatever its catch block reads.  GC.@preserve keeps
// what it names until its region ends.  Where the analysis cannot place a clear, the
// local stays set, as before.  The plan for a code array is made the first time it
// runs and kept while the array lives (see interp_live_for).

typedef struct _interp_live_t {
    jl_weakref_t *wr;     // to the code array the plan is for, which the GC clears when the array dies
    size_t nstmts;
    uint32_t nslots, nssa;
    int usable;           // 0: no plan could be made for this code
    uint32_t *stmt_off;   // [nstmts + 1]: clear idx[stmt_off[i]:stmt_off[i+1]] after statement i
    uint32_t *entry_off;  // [nstmts + 1]: clear idx[entry_off[i]:entry_off[i+1]] as eval_phi(i) returns
    uint32_t *idx;        // indices into s->locals
} interp_live_t;

// Statements eval_phi evaluates with the phi nodes around them (it stops at any other).
// An EnterNode is no constant: evaluated there, its handler would never be pushed
// (and its :leave would unwind to an outer one).
static inline int interp_phi_block_allows(jl_value_t *e) JL_NOTSAFEPOINT
{
    return !(jl_is_expr(e) || jl_is_returnnode(e) || jl_is_gotoifnot(e) ||
             jl_is_gotonode(e) || jl_is_phicnode(e) || jl_is_upsilonnode(e) ||
             jl_is_enternode(e) || jl_is_ssavalue(e));
}

// The statement eval_phi(to) returns.
static inline size_t interp_phi_block_end(jl_array_t *stmts, size_t ns, size_t to) JL_NOTSAFEPOINT
{
    size_t last_phi = 0;
    for (size_t i = to; i < ns; i++) {
        jl_value_t *e = jl_array_ptr_ref(stmts, i);
        if (jl_is_phinode(e))
            last_phi = i - to + 1;
        else if (!interp_phi_block_allows(e))
            break;
    }
    return to + last_phi;
}

typedef struct {
    uint32_t *a;
    size_t n, max;
} lv_vec_t;

static void lv_push(lv_vec_t *v, uint32_t x) JL_NOTSAFEPOINT
{
    if (v->n == v->max) {
        v->max = v->max ? 2 * v->max : 16;
        v->a = (uint32_t*)realloc_s(v->a, v->max * sizeof(uint32_t));
    }
    v->a[v->n++] = x;
}

static inline int lv_get(const uint64_t *b, size_t i) JL_NOTSAFEPOINT
{
    return (b[i >> 6] >> (i & 63)) & 1;
}

static inline void lv_set(uint64_t *b, size_t i) JL_NOTSAFEPOINT
{
    b[i >> 6] |= (uint64_t)1 << (i & 63);
}

static inline void lv_clr(uint64_t *b, size_t i) JL_NOTSAFEPOINT
{
    b[i >> 6] &= ~((uint64_t)1 << (i & 63));
}

typedef struct {
    jl_array_t *stmts;
    size_t ns;
    uint32_t nslots, nssa;
    uint64_t *pinned;     // slots GC.@preserve names, which are never cleared
    int fail;
} lv_ctx_t;

// The locals evaluating `v` reads.  Reading more than it does only keeps a local longer.
static void lv_reads(lv_ctx_t *c, lv_vec_t *out, jl_value_t *v, int depth) JL_NOTSAFEPOINT
{
    if (v == NULL || c->fail)
        return;
    if (jl_is_ssavalue(v)) {
        ssize_t id = ((jl_ssavalue_t*)v)->id - 1;
        if (id >= 0 && (size_t)id < c->nssa)
            lv_push(out, c->nslots + id);
    }
    else if (jl_is_slotnumber(v) || jl_is_argument(v)) {
        ssize_t n = jl_slot_number(v) - 1;
        if (n >= 0 && (size_t)n < c->nslots)
            lv_push(out, n);
    }
    else if (jl_is_pinode(v)) {
        lv_reads(c, out, jl_fieldref_noalloc(v, 0), depth + 1);
    }
    else if (jl_is_expr(v)) {
        jl_expr_t *ex = (jl_expr_t*)v;
        size_t na = jl_expr_nargs(ex);
        if (depth > 64) {
            c->fail = 1;
            return;
        }
        for (size_t k = 0; k < na; k++)
            lv_reads(c, out, jl_exprarg(ex, k), depth + 1);
        if (ex->head == jl_gc_preserve_begin_sym) {
            for (size_t k = 0; k < na; k++) {
                jl_value_t *a = jl_exprarg(ex, k);
                if (jl_is_slotnumber(a) || jl_is_argument(a)) {
                    ssize_t n = jl_slot_number(a) - 1;
                    if (n >= 0 && (size_t)n < c->nslots)
                        lv_set(c->pinned, n);
                }
            }
        }
        else if (ex->head == jl_gc_preserve_end_sym) {
            // What the region's gc_preserve_begin names is read where it ends.
            for (size_t k = 0; k < na; k++) {
                jl_value_t *tok = jl_exprarg(ex, k);
                jl_value_t *begin = NULL;
                if (jl_is_ssavalue(tok)) {
                    ssize_t id = ((jl_ssavalue_t*)tok)->id - 1;
                    if (id >= 0 && (size_t)id < c->ns)
                        begin = jl_array_ptr_ref(c->stmts, id);
                }
                if (begin == NULL || !jl_is_expr(begin) || ((jl_expr_t*)begin)->head != jl_gc_preserve_begin_sym) {
                    c->fail = 1;
                    return;
                }
                size_t nb = jl_expr_nargs(begin);
                for (size_t j = 0; j < nb; j++)
                    lv_reads(c, out, jl_exprarg(begin, j), depth + 1);
            }
        }
    }
}

// What statement `i` reads and sets, as eval_body runs it.
static void lv_stmt(lv_ctx_t *c, size_t i, const int32_t *phic_of, lv_vec_t *reads, lv_vec_t *sets) JL_NOTSAFEPOINT
{
    jl_value_t *stmt = jl_array_ptr_ref(c->stmts, i);
    uint32_t self = c->nslots + i;
    reads->n = 0;
    sets->n = 0;
    if (jl_is_gotonode(stmt) || jl_is_phicnode(stmt)) {
    }
    else if (jl_is_gotoifnot(stmt)) {
        lv_reads(c, reads, jl_gotoifnot_cond(stmt), 0);
    }
    else if (jl_is_returnnode(stmt)) {
        lv_reads(c, reads, jl_returnnode_value(stmt), 0);
    }
    else if (jl_is_upsilonnode(stmt)) {
        // sets its PhiC's value; its own local holds which PhiC that is
        lv_reads(c, reads, jl_fieldref_noalloc(stmt, 0), 0);
        if (phic_of[i] >= 0)
            lv_push(sets, c->nslots + phic_of[i]);
    }
    else if (jl_is_phinode(stmt)) {
        lv_push(sets, self); // its reads are on its edges
    }
    else if (jl_is_enternode(stmt)) {
        lv_reads(c, reads, jl_enternode_scope(stmt), 0);
        lv_push(sets, self);
    }
    else if (jl_is_newvarnode(stmt)) {
        // its SlotNumber is stored inline, as its first field
        ssize_t n = jl_slot_number(stmt) - 1;
        if (n >= 0 && (size_t)n < c->nslots)
            lv_push(sets, n);
    }
    else if (jl_is_expr(stmt)) {
        jl_expr_t *ex = (jl_expr_t*)stmt;
        if (ex->head == jl_assign_sym && jl_expr_nargs(ex) == 2) {
            jl_value_t *lhs = jl_exprarg(ex, 0);
            lv_reads(c, reads, jl_exprarg(ex, 1), 0);
            if (jl_is_slotnumber(lhs)) {
                ssize_t n = jl_slot_number(lhs) - 1;
                if (n >= 0 && (size_t)n < c->nslots)
                    lv_push(sets, n);
            }
        }
        else if (ex->head == jl_leave_sym || ex->head == jl_pop_exception_sym) {
            lv_reads(c, reads, stmt, 0);
        }
        else {
            lv_reads(c, reads, stmt, 0);
            lv_push(sets, self);
        }
    }
    else {
        lv_reads(c, reads, stmt, 0);
        lv_push(sets, self);
    }
}

// The handlers a `leave` pops, as eval_body counts them.
static int lv_leave_count(jl_array_t *stmts, jl_value_t *stmt) JL_NOTSAFEPOINT
{
    int n = 0;
    for (size_t k = 0; k < jl_expr_nargs(stmt); k++) {
        jl_value_t *arg = jl_exprarg(stmt, k);
        if (arg == jl_nothing)
            continue;
        if (!jl_is_ssavalue(arg))
            return -1;
        ssize_t id = ((jl_ssavalue_t*)arg)->id - 1;
        if (id < 0 || (size_t)id >= jl_array_nrows(stmts))
            return -1;
        if (jl_array_ptr_ref(stmts, id) == jl_nothing)
            continue;
        n++;
    }
    return n;
}

#define LV_MAX_WORDS (1 << 19) // bits of live sets for all blocks, in 64-bit words
#define LV_MAX_ROUNDS 256

static interp_live_t *interp_live_build(jl_code_info_t *src) JL_NOTSAFEPOINT
{
    jl_array_t *stmts = src->code;
    size_t ns = jl_array_nrows(stmts);
    size_t nslots = jl_source_nslots(src);
    size_t nssa = jl_source_nssavalues(src);
    size_t nargs = src->nargs;
    if (ns == 0 || nssa < ns || nslots + nssa >= UINT32_MAX / 2 || ns >= UINT32_MAX / 2)
        return NULL;
    size_t nv = nslots + nssa;
    size_t W = (nv + 63) / 64;
    interp_live_t *live = NULL;
    lv_ctx_t c = {stmts, ns, (uint32_t)nslots, (uint32_t)nssa, NULL, 0};
    c.pinned = (uint64_t*)calloc_s(W * sizeof(uint64_t));

    // Blocks.  A run of phi nodes starts one, as it starts one where eval_phi meets it.
    uint8_t *is_start = (uint8_t*)calloc_s(ns + 1);
    int32_t *phic_of = (int32_t*)malloc_s(ns * sizeof(int32_t));
    int ok = 1;
    is_start[0] = 1;
    for (size_t i = 0; i < ns && ok; i++) {
        jl_value_t *stmt = jl_array_ptr_ref(stmts, i);
        phic_of[i] = -1;
        ssize_t tgt = -1;
        if (jl_is_gotonode(stmt))
            tgt = jl_gotonode_label(stmt) - 1;
        else if (jl_is_gotoifnot(stmt))
            tgt = jl_gotoifnot_label(stmt) - 1;
        else if (jl_is_enternode(stmt))
            tgt = jl_enternode_catch_dest(stmt) ? (ssize_t)jl_enternode_catch_dest(stmt) - 1 : -2;
        else if (jl_is_phinode(stmt)) {
            if (i == 0)
                ok = 0;
            else if (!jl_is_phinode(jl_array_ptr_ref(stmts, i - 1)))
                is_start[i] = 1;
        }
        if (tgt != -1 && tgt != -2) {
            if (tgt < 0 || (size_t)tgt >= ns)
                ok = 0;
            else
                is_start[tgt] = 1;
        }
        if (jl_is_gotonode(stmt) || jl_is_gotoifnot(stmt) || jl_is_returnnode(stmt) || jl_is_enternode(stmt))
            is_start[i + 1] = 1;
    }
    // The PhiC each Upsilon sets (see upsilon_phic).
    for (size_t i = 0; i < ns && ok; i++) {
        jl_value_t *stmt = jl_array_ptr_ref(stmts, i);
        if (!jl_is_phicnode(stmt))
            continue;
        jl_array_t *values = (jl_array_t*)jl_fieldref_noalloc(stmt, 0);
        for (size_t k = 0; k < jl_array_nrows(values); k++) {
            jl_value_t *val = jl_array_ptr_ref(values, k);
            ssize_t id = val && jl_is_ssavalue(val) ? ((jl_ssavalue_t*)val)->id - 1 : -1;
            if (id < 0 || (size_t)id >= ns || !jl_is_upsilonnode(jl_array_ptr_ref(stmts, id)) ||
                (phic_of[id] != -1 && phic_of[id] != (int32_t)i))
                ok = 0;
            else
                phic_of[id] = i;
        }
    }
    size_t nb = 0;
    for (size_t i = 0; i < ns; i++)
        nb += is_start[i];
    if (!ok || nb * W > LV_MAX_WORDS) {
        free(is_start);
        free(phic_of);
        free(c.pinned);
        return NULL;
    }
    uint32_t *bstart = (uint32_t*)malloc_s((nb + 1) * sizeof(uint32_t));
    uint32_t *blk = (uint32_t*)malloc_s(ns * sizeof(uint32_t));
    uint32_t *btop = (uint32_t*)malloc_s(nb * sizeof(uint32_t)); // its first statement after its phi nodes
    for (size_t i = 0, b = 0; i < ns; i++) {
        if (is_start[i])
            bstart[b++] = i;
        blk[i] = b - 1;
    }
    bstart[nb] = ns;
    int32_t *succ = (int32_t*)malloc_s(2 * nb * sizeof(int32_t));
    for (size_t b = 0; b < nb; b++) {
        size_t i = bstart[b];
        while (i < bstart[b + 1] && jl_is_phinode(jl_array_ptr_ref(stmts, i)))
            i++;
        btop[b] = i;
        size_t l = bstart[b + 1] - 1;
        jl_value_t *stmt = jl_array_ptr_ref(stmts, l);
        int32_t next = l + 1 < ns ? (int32_t)blk[l + 1] : -1;
        succ[2 * b] = succ[2 * b + 1] = -1;
        if (jl_is_gotonode(stmt))
            succ[2 * b] = blk[jl_gotonode_label(stmt) - 1];
        else if (jl_is_gotoifnot(stmt)) {
            succ[2 * b] = blk[jl_gotoifnot_label(stmt) - 1];
            succ[2 * b + 1] = next;
        }
        else if (jl_is_returnnode(stmt)) {
        }
        else if (jl_is_enternode(stmt)) {
            succ[2 * b] = next;
            if (jl_enternode_catch_dest(stmt))
                succ[2 * b + 1] = blk[jl_enternode_catch_dest(stmt) - 1];
        }
        else
            succ[2 * b] = next;
    }

    // The handler each statement runs under (the `enter` it is in, or -1), as a
    // forward walk of the blocks pushes them at `enter` and pops them at `leave`.
    int32_t *hnd = (int32_t*)malloc_s(ns * sizeof(int32_t));
    int32_t *parent = (int32_t*)malloc_s(ns * sizeof(int32_t));
    int32_t *hin = (int32_t*)malloc_s(nb * sizeof(int32_t));
    uint32_t *work = (uint32_t*)malloc_s(nb * sizeof(uint32_t));
    size_t nwork = 0;
    for (size_t i = 0; i < ns; i++)
        hnd[i] = parent[i] = -1;
    for (size_t b = 0; b < nb; b++)
        hin[b] = -2;
    hin[0] = -1;
    work[nwork++] = 0;
    while (nwork && ok) {
        size_t b = work[--nwork];
        int32_t cur = hin[b];
        int32_t out[2] = {cur, cur};
        for (size_t i = bstart[b]; i < bstart[b + 1]; i++) {
            jl_value_t *stmt = jl_array_ptr_ref(stmts, i);
            hnd[i] = cur;
            if (jl_is_enternode(stmt)) {
                if (parent[i] != -1 && parent[i] != cur)
                    ok = 0;
                parent[i] = cur;
                out[0] = i;   // the `try`
                out[1] = cur; // its catch block
            }
            else if (jl_is_expr(stmt) && ((jl_expr_t*)stmt)->head == jl_leave_sym) {
                int n = lv_leave_count(stmts, stmt);
                if (n < 0)
                    ok = 0;
                for (; n > 0 && ok; n--) {
                    if (cur < 0)
                        ok = 0;
                    else
                        cur = parent[cur];
                }
                out[0] = out[1] = cur;
            }
        }
        for (int k = 0; k < 2 && ok; k++) {
            int32_t s = succ[2 * b + k];
            if (s < 0)
                continue;
            if (hin[s] == -2) {
                hin[s] = out[k];
                work[nwork++] = s;
            }
            else if (hin[s] != out[k]) {
                ok = 0;
            }
        }
    }
    free(work);
    // The catch block an exception in statement i goes to, or -1.
    int32_t *exc = (int32_t*)malloc_s(ns * sizeof(int32_t));
    for (size_t i = 0; i < ns; i++) {
        int32_t h = hnd[i];
        for (size_t up = 0; h >= 0 && jl_enternode_catch_dest(jl_array_ptr_ref(stmts, h)) == 0; up++) {
            if (up == ns) {
                ok = 0;
                break;
            }
            h = parent[h];
        }
        exc[i] = h >= 0 ? (int32_t)blk[jl_enternode_catch_dest(jl_array_ptr_ref(stmts, h)) - 1] : -1;
    }

    // What each statement reads and sets, and what phi nodes read on each edge.
    lv_vec_t reads = {0}, sets = {0};
    uint32_t *rd_off = (uint32_t*)malloc_s((ns + 1) * sizeof(uint32_t));
    uint32_t *st_off = (uint32_t*)malloc_s((ns + 1) * sizeof(uint32_t));
    lv_vec_t rd = {0}, st = {0}, edge_b = {0}, edge_v = {0};
    for (size_t i = 0; i < ns && ok; i++) {
        rd_off[i] = rd.n;
        st_off[i] = st.n;
        lv_stmt(&c, i, phic_of, &reads, &sets);
        for (size_t k = 0; k < reads.n; k++)
            lv_push(&rd, reads.a[k]);
        for (size_t k = 0; k < sets.n; k++)
            lv_push(&st, sets.a[k]);
        jl_value_t *stmt = jl_array_ptr_ref(stmts, i);
        if (jl_is_phinode(stmt)) {
            jl_array_t *edges = (jl_array_t*)jl_fieldref_noalloc(stmt, 0);
            jl_array_t *values = (jl_array_t*)jl_fieldref_noalloc(stmt, 1);
            if (jl_array_nrows(values) < jl_array_nrows(edges))
                ok = 0;
            for (size_t k = 0; k < jl_array_nrows(edges) && ok; k++) {
                ssize_t from = jl_array_data(edges, int32_t)[k] - 1;
                if (from < 0 || (size_t)from >= ns) {
                    ok = 0;
                    break;
                }
                reads.n = 0;
                lv_reads(&c, &reads, jl_array_ptr_ref(values, k), 0);
                for (size_t j = 0; j < reads.n; j++) {
                    lv_push(&edge_b, blk[from]);
                    lv_push(&edge_v, reads.a[j]);
                }
            }
        }
    }
    rd_off[ns] = rd.n;
    st_off[ns] = st.n;
    ok = ok && !c.fail;
    // edge reads by predecessor block
    uint32_t *eu_off = (uint32_t*)calloc_s((nb + 1) * sizeof(uint32_t));
    uint32_t *eu = (uint32_t*)malloc_s((edge_v.n + 1) * sizeof(uint32_t));
    for (size_t k = 0; k < edge_b.n; k++)
        eu_off[edge_b.a[k] + 1]++;
    for (size_t b = 0; b < nb; b++)
        eu_off[b + 1] += eu_off[b];
    {
        uint32_t *fill = (uint32_t*)malloc_s((nb + 1) * sizeof(uint32_t));
        memcpy(fill, eu_off, (nb + 1) * sizeof(uint32_t));
        for (size_t k = 0; k < edge_b.n; k++)
            eu[fill[edge_b.a[k]]++] = edge_v.a[k];
        free(fill);
    }

    // Live sets: live_in[b] is what is live where block b is entered, before its phi
    // nodes.  Backward data flow to a fixed point.
    uint64_t *live_in = (uint64_t*)calloc_s((nb * W + 1) * sizeof(uint64_t));
    uint64_t *cur = (uint64_t*)malloc_s((W + 1) * sizeof(uint64_t));
    uint64_t *tmp = (uint64_t*)malloc_s((W + 1) * sizeof(uint64_t));
#define LV_IN(b) (live_in + (size_t)(b) * W)
    int changed = ok;
    int rounds = 0;
    while (changed) {
        changed = 0;
        if (++rounds > LV_MAX_ROUNDS) {
            ok = 0;
            break;
        }
        for (ssize_t b = nb - 1; b >= 0; b--) {
            if (hin[b] == -2) // not reached
                continue;
            memset(cur, 0, W * sizeof(uint64_t));
            for (int k = 0; k < 2; k++) {
                int32_t s = succ[2 * b + k];
                if (s >= 0)
                    for (size_t w = 0; w < W; w++)
                        cur[w] |= LV_IN(s)[w];
            }
            for (size_t k = eu_off[b]; k < eu_off[b + 1]; k++)
                lv_set(cur, eu[k]);
            int32_t pinned_c = -1;
            for (ssize_t i = bstart[b + 1] - 1; i >= (ssize_t)btop[b]; i--) {
                int32_t x = exc[i];
                if (x >= 0 && x != pinned_c)
                    for (size_t w = 0; w < W; w++)
                        cur[w] |= LV_IN(x)[w];
                pinned_c = x;
                for (size_t k = st_off[i]; k < st_off[i + 1]; k++)
                    if (x < 0 || !lv_get(LV_IN(x), st.a[k]))
                        lv_clr(cur, st.a[k]);
                for (size_t k = rd_off[i]; k < rd_off[i + 1]; k++)
                    lv_set(cur, rd.a[k]);
            }
            for (size_t i = bstart[b]; i < btop[b]; i++) // phi nodes
                lv_clr(cur, nslots + i);
            if (memcmp(cur, LV_IN(b), W * sizeof(uint64_t))) {
                memcpy(LV_IN(b), cur, W * sizeof(uint64_t));
                changed = 1;
            }
        }
    }

    if (ok) {
        // What to clear: (statement, local) pairs after statements and on entries.
        lv_vec_t ks = {0}, kv = {0}, es = {0}, ev = {0};
        uint32_t *stamp = (uint32_t*)malloc_s((nv + 1) * sizeof(uint32_t));
        for (size_t v = 0; v < nv; v++)
            stamp[v] = UINT32_MAX;
#define LV_CLEARABLE(v) ((v) >= nslots ? 1 : ((v) >= nargs && !lv_get(c.pinned, (v))))
        // exceptions' catch blocks: which statements reach each
        uint32_t *xc_off = (uint32_t*)calloc_s((nb + 1) * sizeof(uint32_t));
        uint32_t *xc = (uint32_t*)malloc_s((ns + 1) * sizeof(uint32_t));
        for (size_t i = 0; i < ns; i++)
            if (exc[i] >= 0 && hin[blk[i]] != -2)
                xc_off[exc[i] + 1]++;
        for (size_t b = 0; b < nb; b++)
            xc_off[b + 1] += xc_off[b];
        {
            uint32_t *fill = (uint32_t*)malloc_s((nb + 1) * sizeof(uint32_t));
            memcpy(fill, xc_off, (nb + 1) * sizeof(uint32_t));
            for (size_t i = 0; i < ns; i++)
                if (exc[i] >= 0 && hin[blk[i]] != -2)
                    xc[fill[exc[i]]++] = i;
            free(fill);
        }
        uint8_t *is_catch = (uint8_t*)calloc_s(nb + 1);
        for (size_t i = 0; i < ns; i++) {
            jl_value_t *stmt = jl_array_ptr_ref(stmts, i);
            if (jl_is_enternode(stmt) && jl_enternode_catch_dest(stmt))
                is_catch[blk[jl_enternode_catch_dest(stmt) - 1]] = 1;
        }
        for (size_t b = 0; b < nb; b++) {
            if (hin[b] == -2)
                continue;
            memset(cur, 0, W * sizeof(uint64_t));
            for (int k = 0; k < 2; k++) {
                int32_t s = succ[2 * b + k];
                if (s >= 0)
                    for (size_t w = 0; w < W; w++)
                        cur[w] |= LV_IN(s)[w];
            }
            for (size_t k = eu_off[b]; k < eu_off[b + 1]; k++)
                lv_set(cur, eu[k]);
            int32_t pinned_c = -1;
            for (ssize_t i = bstart[b + 1] - 1; i >= (ssize_t)btop[b]; i--) {
                int32_t x = exc[i];
                jl_value_t *stmt = jl_array_ptr_ref(stmts, i);
                int leaves = jl_is_expr(stmt) && ((jl_expr_t*)stmt)->head == jl_leave_sym &&
                             lv_leave_count(stmts, stmt) > 0;
                if (leaves)
                    memcpy(tmp, cur, W * sizeof(uint64_t)); // what is live after it
                else {
                    // what it reads or sets that nothing after reads
                    for (size_t k = rd_off[i]; k < rd_off[i + 1]; k++) {
                        uint32_t v = rd.a[k];
                        if (!lv_get(cur, v) && LV_CLEARABLE(v) && stamp[v] != i) {
                            stamp[v] = i;
                            lv_push(&ks, i);
                            lv_push(&kv, v);
                        }
                    }
                    for (size_t k = st_off[i]; k < st_off[i + 1]; k++) {
                        uint32_t v = st.a[k];
                        if (!lv_get(cur, v) && LV_CLEARABLE(v) && stamp[v] != i) {
                            stamp[v] = i;
                            lv_push(&ks, i);
                            lv_push(&kv, v);
                        }
                    }
                }
                if (x >= 0 && x != pinned_c)
                    for (size_t w = 0; w < W; w++)
                        cur[w] |= LV_IN(x)[w];
                pinned_c = x;
                for (size_t k = st_off[i]; k < st_off[i + 1]; k++)
                    if (x < 0 || !lv_get(LV_IN(x), st.a[k]))
                        lv_clr(cur, st.a[k]);
                for (size_t k = rd_off[i]; k < rd_off[i + 1]; k++)
                    lv_set(cur, rd.a[k]);
                if (leaves) {
                    // a `leave` also lets go of what only its catch block reads
                    for (size_t w = 0; w < W; w++) {
                        uint64_t d = cur[w] & ~tmp[w];
                        while (d) {
                            size_t v = w * 64 + __builtin_ctzll(d);
                            d &= d - 1;
                            if (LV_CLEARABLE(v)) {
                                lv_push(&ks, i);
                                lv_push(&kv, v);
                            }
                        }
                    }
                }
            }
            // cur: what is live at btop[b].  On entry (as eval_phi returns at btop[b]),
            // clear what the predecessors held, and the phi nodes set, that is not.
            if (interp_phi_block_end(stmts, ns, bstart[b]) != btop[b])
                continue; // eval_phi(bstart[b]) goes on into another block
            if (is_catch[b] && btop[b] != bstart[b])
                continue; // the exception path clears before eval_phi
            memset(tmp, 0, W * sizeof(uint64_t));
            for (size_t p = 0; p < nb; p++) {
                if (hin[p] == -2 || (succ[2 * p] != (int32_t)b && succ[2 * p + 1] != (int32_t)b))
                    continue;
                for (int k = 0; k < 2; k++) {
                    int32_t s = succ[2 * p + k];
                    if (s >= 0)
                        for (size_t w = 0; w < W; w++)
                            tmp[w] |= LV_IN(s)[w];
                }
                for (size_t k = eu_off[p]; k < eu_off[p + 1]; k++)
                    lv_set(tmp, eu[k]);
            }
            for (size_t i = bstart[b]; i < btop[b]; i++)
                lv_set(tmp, nslots + i);
            // what a statement an exception leaves may hold
            size_t lastb = SIZE_MAX;
            for (size_t k = xc_off[b]; k < xc_off[b + 1]; k++) {
                size_t i = xc[k];
                if (blk[i] != lastb) {
                    lastb = blk[i];
                    for (size_t w = 0; w < W; w++)
                        tmp[w] |= LV_IN(lastb)[w];
                    for (size_t j = bstart[lastb]; j < btop[lastb]; j++)
                        lv_set(tmp, nslots + j);
                }
                for (size_t j = st_off[i]; j < st_off[i + 1]; j++)
                    lv_set(tmp, st.a[j]);
            }
            for (size_t w = 0; w < W; w++) {
                uint64_t d = tmp[w] & ~cur[w];
                while (d) {
                    size_t v = w * 64 + __builtin_ctzll(d);
                    d &= d - 1;
                    if (v < nv && LV_CLEARABLE(v)) {
                        lv_push(&es, bstart[b]);
                        lv_push(&ev, v);
                    }
                }
            }
        }
#undef LV_CLEARABLE
        free(stamp);
        free(xc_off);
        free(xc);
        free(is_catch);
        // the plan
        size_t nidx = kv.n + ev.n;
        live = (interp_live_t*)calloc_s(sizeof(interp_live_t) + (2 * (ns + 1) + nidx) * sizeof(uint32_t));
        live->stmt_off = (uint32_t*)(live + 1);
        live->entry_off = live->stmt_off + ns + 1;
        live->idx = live->entry_off + ns + 1;
        for (size_t k = 0; k < ks.n; k++)
            live->stmt_off[ks.a[k] + 1]++;
        for (size_t k = 0; k < es.n; k++)
            live->entry_off[es.a[k] + 1]++;
        for (size_t i = 0; i < ns; i++) {
            live->stmt_off[i + 1] += live->stmt_off[i];
            live->entry_off[i + 1] += live->entry_off[i];
        }
        for (size_t i = 0; i <= ns; i++)
            live->entry_off[i] += kv.n;
        uint32_t *fill = (uint32_t*)malloc_s(2 * (ns + 1) * sizeof(uint32_t));
        memcpy(fill, live->stmt_off, (ns + 1) * sizeof(uint32_t));
        memcpy(fill + ns + 1, live->entry_off, (ns + 1) * sizeof(uint32_t));
        for (size_t k = 0; k < ks.n; k++)
            live->idx[fill[ks.a[k]]++] = kv.a[k];
        for (size_t k = 0; k < es.n; k++)
            live->idx[fill[ns + 1 + es.a[k]]++] = ev.a[k];
        free(fill);
        live->nstmts = ns;
        live->nslots = nslots;
        live->nssa = nssa;
        live->usable = 1;
        free(ks.a);
        free(kv.a);
        free(es.a);
        free(ev.a);
    }
#undef LV_IN
    free(live_in);
    free(cur);
    free(tmp);
    free(eu_off);
    free(eu);
    free(rd_off);
    free(st_off);
    free(rd.a);
    free(st.a);
    free(edge_b.a);
    free(edge_v.a);
    free(reads.a);
    free(sets.a);
    free(exc);
    free(hnd);
    free(parent);
    free(hin);
    free(succ);
    free(bstart);
    free(blk);
    free(btop);
    free(is_start);
    free(phic_of);
    free(c.pinned);
    return live;
}

// Plans by code array.  The root scanner keeps each plan's weak reference alive; the
// GC clears a reference when its array dies, and a plan whose array is dead (so that
// no frame runs it) is freed.
static htable_t interp_lives;
static jl_mutex_t interp_lives_lock;
static _Atomic(int) interp_lives_scanned; // the root scanner is registered
static jl_mutex_t interp_lives_scanned_lock;

// Each thread's recent plans, looked up without a lock.  An entry holds until the
// next GC: only a GC frees a code array (so that another can be made where it was)
// or the plan of a dead one.
#define INTERP_LIVE_RECENT 64
typedef struct {
    uintptr_t code;
    interp_live_t *live;
    size_t gcs;
} interp_live_recent_t;
static __thread interp_live_recent_t interp_live_recent[INTERP_LIVE_RECENT];
static _Atomic(size_t) interp_live_gcs = 1; // GCs since the root scanner was registered, plus one
static size_t interp_lives_count;
static size_t interp_lives_purge_at = 64;

static void interp_live_mark(int full) JL_NOTSAFEPOINT
{
    // The world is stopped, and no thread is inside interp_lives_lock, which no
    // safepoint is in.
    jl_ptls_t ptls = jl_current_task->ptls;
    jl_atomic_fetch_add_relaxed(&interp_live_gcs, 1);
    void **table = interp_lives.table;
    for (size_t i = 0; table && i < interp_lives.size; i += 2) {
        interp_live_t *live = (interp_live_t*)table[i + 1];
        if (live != HT_NOTFOUND)
            jl_gc_mark_queue_obj(ptls, (jl_value_t*)live->wr);
    }
}

// Under interp_lives_lock: free the plans whose arrays are dead.
static void interp_live_purge(void) JL_NOTSAFEPOINT
{
    void **table = interp_lives.table;
    for (size_t i = 0; i < interp_lives.size; i += 2) {
        interp_live_t *live = (interp_live_t*)table[i + 1];
        if (live != HT_NOTFOUND && live->wr->value != (jl_value_t*)table[i]) {
            table[i + 1] = HT_NOTFOUND;
            free(live);
            interp_lives_count--;
        }
    }
    interp_lives_purge_at = 2 * interp_lives_count + 64;
}

// The plan for `src`, whose code outlives the frame (it is a method's or a code
// instance's), or NULL.  The frame must root `src`.
static interp_live_t *interp_live_for(jl_code_info_t *src)
{
#ifdef WITH_THIRD_PARTY_HEAP
    return NULL;
#endif
    jl_array_t *code = src->code;
    size_t nslots = jl_source_nslots(src), nssa = jl_source_nssavalues(src);
    size_t gcs = jl_atomic_load_relaxed(&interp_live_gcs);
    interp_live_recent_t *recent = &interp_live_recent[((uintptr_t)code >> 4) % INTERP_LIVE_RECENT];
    interp_live_t *live;
    if (recent->code == (uintptr_t)code && recent->gcs == gcs) {
        live = recent->live;
        goto found;
    }
    if (!jl_atomic_load_acquire(&interp_lives_scanned)) {
        // before any plan is in the table
        JL_LOCK(&interp_lives_scanned_lock);
        if (!jl_atomic_load_relaxed(&interp_lives_scanned)) {
            jl_gc_set_cb_root_scanner(interp_live_mark, 1);
            jl_atomic_store_release(&interp_lives_scanned, 1);
        }
        JL_UNLOCK(&interp_lives_scanned_lock);
    }
    JL_LOCK_NOGC(&interp_lives_lock);
    if (interp_lives.table == NULL)
        htable_new(&interp_lives, 0);
    live = (interp_live_t*)ptrhash_get(&interp_lives, code);
    if (live != HT_NOTFOUND && live->wr->value != (jl_value_t*)code) {
        // a dead array's plan, where `code` was made after it died
        ptrhash_remove(&interp_lives, code);
        free(live);
        interp_lives_count--;
        live = (interp_live_t*)HT_NOTFOUND;
    }
    JL_UNLOCK_NOGC(&interp_lives_lock);
    if (live == HT_NOTFOUND) {
        interp_live_t *built = interp_live_build(src);
        if (built == NULL)
            built = (interp_live_t*)calloc_s(sizeof(interp_live_t));
        jl_weakref_t *wr = jl_gc_new_weakref((jl_value_t*)code);
        built->wr = wr;
        JL_LOCK_NOGC(&interp_lives_lock);
        live = (interp_live_t*)ptrhash_get(&interp_lives, code);
        if (live == HT_NOTFOUND) {
            ptrhash_put(&interp_lives, code, built);
            live = built;
            built = NULL;
            if (++interp_lives_count >= interp_lives_purge_at)
                interp_live_purge();
        }
        JL_UNLOCK_NOGC(&interp_lives_lock);
        free(built);
    }
    // a GC since `gcs` was read leaves the entry stale, as it should.  The task
    // can be on another thread by now (finalizers run by a GC can switch tasks).
    recent = &interp_live_recent[((uintptr_t)code >> 4) % INTERP_LIVE_RECENT];
    recent->code = (uintptr_t)code;
    recent->live = live;
    recent->gcs = gcs;
found:
    if (!live->usable || live->nstmts != jl_array_nrows(code) || live->nslots != nslots || live->nssa != nssa)
        return NULL;
    return live;
}

static void interp_live_clear(interpreter_state *s, const uint32_t *from, const uint32_t *to) JL_NOTSAFEPOINT
{
    for (const uint32_t *k = from; k < to; k++)
        s->locals[*k] = NULL;
}

// Statement `ip` is done.
static inline void interp_live_after(interpreter_state *s, size_t ip) JL_NOTSAFEPOINT
{
    interp_live_t *live = s->live;
    uint32_t a = live->stmt_off[ip], b = live->stmt_off[ip + 1];
    if (a != b)
        interp_live_clear(s, live->idx + a, live->idx + b);
}

// eval_phi(to) is returning.
static inline void interp_live_enter(interpreter_state *s, size_t to) JL_NOTSAFEPOINT
{
    interp_live_t *live = s->live;
    if (to >= live->nstmts) // past the end: eval_body throws
        return;
    uint32_t a = live->entry_off[to], b = live->entry_off[to + 1];
    if (a != b)
        interp_live_clear(s, live->idx + a, live->idx + b);
}

// The value of a statement, or of the right side of an assignment.  A call, the
// commonest, is made from here rather than from eval_value, so that it takes one
// C frame less: deep interpreted recursion then fits in less stack.
static jl_value_t *eval_stmt_rhs(jl_value_t *e, interpreter_state *s)
{
    if (jl_is_expr(e)) {
        jl_expr_t *ex = (jl_expr_t*)e;
        if (ex->head == jl_call_sym)
            return do_call(jl_array_ptr_data(ex->args), jl_array_nrows(ex->args), s);
        if (ex->head == jl_invoke_sym)
            return do_invoke(jl_array_ptr_data(ex->args), jl_array_nrows(ex->args), s);
    }
    return eval_value(e, s);
}

static void eval_stmt_value(jl_value_t *stmt, interpreter_state *s)
{
    jl_value_t *res = eval_stmt_rhs(stmt, s);
    s->locals[jl_source_nslots(s->src) + s->ip] = res;
}

static jl_value_t *eval_value(jl_value_t *e, interpreter_state *s)
{
    jl_code_info_t *src = s->src;
    if (jl_is_ssavalue(e)) {
        ssize_t id = ((jl_ssavalue_t*)e)->id - 1;
        if (src == NULL || id >= jl_source_nssavalues(src) || id < 0 || s->locals == NULL)
            jl_error("access to invalid SSAValue");
        else
            return s->locals[jl_source_nslots(src) + id];
    }
    if (jl_is_slotnumber(e) || jl_is_argument(e)) {
        ssize_t n = jl_slot_number(e);
        if (src == NULL || n > jl_source_nslots(src) || n < 1 || s->locals == NULL)
            jl_error("access to invalid slot number");
        jl_value_t *v = s->locals[n - 1];
        if (v == NULL)
            jl_undefined_var_error((jl_sym_t*)jl_array_ptr_ref(src->slotnames, n - 1), (jl_value_t*)jl_local_sym);
        return v;
    }
    if (jl_is_quotenode(e)) {
        return jl_quotenode_value(e);
    }
    if (jl_is_globalref(e)) {
        return jl_eval_globalref((jl_globalref_t*)e, jl_current_task->world_age);
    }
    if (jl_is_symbol(e)) {  // bare symbols appear in toplevel exprs not wrapped in `thunk`
        return jl_eval_global_var(s->module, (jl_sym_t*)e, jl_current_task->world_age);
    }
    if (jl_is_pinode(e)) {
        jl_value_t *val = eval_value(jl_fieldref_noalloc(e, 0), s);
#ifndef JL_NDEBUG
        JL_GC_PUSH1(&val);
        jl_typeassert(val, jl_fieldref_noalloc(e, 1));
        JL_GC_POP();
#endif
        return val;
    }
    assert(!jl_is_phinode(e) && !jl_is_phicnode(e) && !jl_is_upsilonnode(e) && "malformed IR");
    if (!jl_is_expr(e))
        return e;
    jl_expr_t *ex = (jl_expr_t*)e;
    jl_value_t **args = jl_array_ptr_data(ex->args);
    size_t nargs = jl_array_nrows(ex->args);
    jl_sym_t *head = ex->head;
    if (head == jl_call_sym) {
        return do_call(args, nargs, s);
    }
    else if (head == jl_invoke_sym) {
        return do_invoke(args, nargs, s);
    }
    else if (head == jl_invoke_modify_sym) {
        return do_call(args + 1, nargs - 1, s);
    }
    else if (head == jl_isdefined_sym) {
        jl_value_t *sym = args[0];
        int defined = 0;
        assert(nargs == 1 && "malformed IR");
        if (jl_is_slotnumber(sym) || jl_is_argument(sym)) {
            ssize_t n = jl_slot_number(sym);
            if (src == NULL || n > jl_source_nslots(src) || n < 1 || s->locals == NULL)
                jl_error("access to invalid slot number");
            defined = s->locals[n - 1] != NULL;
        }
        else if (jl_is_globalref(sym) || jl_is_symbol(sym)) {
            jl_error("[Internal Error]: :isdefined on globalref should use `isdefinedglobal`");
        }
        else if (jl_is_expr(sym) && ((jl_expr_t*)sym)->head == jl_static_parameter_sym) {
            ssize_t n = jl_unbox_long(jl_exprarg(sym, 0));
            assert(n > 0);
            if (s->sparam_vals && n <= jl_svec_len(s->sparam_vals)) {
                jl_value_t *sp = jl_svecref(s->sparam_vals, n - 1);
                defined = !jl_is_typevar(sp);
            }
            else {
                // static parameter val unknown needs to be an error for ccall
                jl_error("could not determine static parameter value");
            }
        }
        else {
            assert(0 && "malformed isdefined expression");
        }
        return defined ? jl_true : jl_false;
    }
    else if (head == jl_throw_undef_if_not_sym) {
        jl_value_t *cond = eval_value(args[1], s);
        assert(jl_is_bool(cond));
        if (cond == jl_false) {
            jl_sym_t *var = (jl_sym_t*)args[0];
            if (var == jl_getfield_undefref_sym)
                jl_throw(jl_undefref_exception);
            else
                jl_undefined_var_error(var, (jl_value_t*)jl_local_sym);
        }
        return jl_nothing;
    }
    else if (head == jl_new_sym) {
        jl_value_t **argv;
        JL_GC_PUSHARGS(argv, nargs);
        for (size_t i = 0; i < nargs; i++)
            argv[i] = eval_value(args[i], s);
        jl_value_t *v = jl_new_structv((jl_datatype_t*)argv[0], &argv[1], nargs - 1);
        JL_GC_POP();
        return v;
    }
    else if (head == jl_splatnew_sym) {
        jl_value_t **argv;
        JL_GC_PUSHARGS(argv, 2);
        argv[0] = eval_value(args[0], s);
        argv[1] = eval_value(args[1], s);
        jl_value_t *v = jl_new_structt((jl_datatype_t*)argv[0], argv[1]);
        JL_GC_POP();
        return v;
    }
    else if (head == jl_new_opaque_closure_sym) {
        jl_value_t **argv;
        JL_GC_PUSHARGS(argv, nargs);
        for (size_t i = 0; i < nargs; i++)
            argv[i] = eval_value(args[i], s);
        JL_NARGSV(new_opaque_closure, 4);
        jl_value_t *ret = (jl_value_t*)jl_new_opaque_closure((jl_tupletype_t*)argv[0], argv[1], argv[2],
            argv[4], argv+5, nargs-5, 1);
        JL_GC_POP();
        return ret;
    }
    else if (head == jl_static_parameter_sym) {
        ssize_t n = jl_unbox_long(args[0]);
        assert(n > 0);
        if (s->sparam_vals && n <= jl_svec_len(s->sparam_vals)) {
            jl_value_t *sp = jl_svecref(s->sparam_vals, n - 1);
            if (jl_is_typevar(sp) && !s->preevaluation)
                jl_undefined_var_error(((jl_tvar_t*)sp)->name, (jl_value_t*)jl_static_parameter_sym);
            return sp;
        }
        // static parameter val unknown needs to be an error for ccall
        jl_error("could not determine static parameter value");
    }
    else if (head == jl_copyast_sym) {
        return jl_copy_ast(eval_value(args[0], s));
    }
    else if (head == jl_exc_sym) {
        return jl_current_exception(jl_current_task);
    }
    else if (head == jl_boundscheck_sym) {
        // As codegen's bounds_check_enabled: inlining under @inbounds gives the
        // expression a `false` argument.  The memoryref builtins take their own
        // `boundscheck` argument (memoryref_checks_bounds in builtins.c).
        if (jl_options.check_bounds == JL_OPTIONS_CHECK_BOUNDS_ON)
            return jl_true;
        if (jl_options.check_bounds == JL_OPTIONS_CHECK_BOUNDS_OFF)
            return jl_false;
        return (nargs > 0 && args[0] == jl_false) ? jl_false : jl_true;
    }
    else if (head == jl_meta_sym || head == jl_coverageeffect_sym || head == jl_inbounds_sym || head == jl_loopinfo_sym ||
             head == jl_aliasscope_sym || head == jl_popaliasscope_sym || head == jl_inline_sym || head == jl_noinline_sym) {
        return jl_nothing;
    }
    else if (head == jl_gc_preserve_begin_sym || head == jl_gc_preserve_end_sym) {
        // The interpreter generally keeps values that were assigned in this scope
        // rooted. If the interpreter learns to be more aggressive here, we may
        // want to explicitly root these values.
        return jl_nothing;
    }
    else if (head == jl_method_sym && nargs == 1) {
        return eval_methoddef(ex, s);
    }
    else if (head == jl_foreigncall_sym) {
        // Only builds that cannot generate code at runtime perform the call
        // here; everywhere else this raises before evaluating any argument.
        if (!jl_foreigncall_interpretable())
            jl_error("`ccall` requires the compiler");
        // (callee, rt, at, nreq, (cc, effects, gc_safe), args...), with rt and
        // at already evaluated to a type and an svec of types and a named
        // callee normalized to `Expr(:tuple, name[, library])`, both by
        // jl_resolve_definition_effects in method.c.
        if (nargs < 5)
            jl_error("ccall: malformed foreigncall expression");
        jl_value_t *rt = args[1];
        jl_value_t *at = args[2];
        size_t nreq = jl_unbox_long(args[3]);
        jl_value_t *jlcc = jl_is_quotenode(args[4]) ? jl_quotenode_value(args[4]) : args[4];
        jl_sym_t *cc = (jl_sym_t*)jlcc;
        int gc_safe = 0;
        if (jl_is_tuple(jlcc)) {
            cc = (jl_sym_t*)jl_get_nth_field_noalloc(jlcc, 0);
            // gc_safe is a Bool stored inline in the tuple, not a boxed field.
            jl_datatype_t *cct = (jl_datatype_t*)jl_typeof(jlcc);
            gc_safe = jl_datatype_nfields(cct) > 2 && jl_field_type(cct, 2) == (jl_value_t*)jl_bool_type &&
                *(uint8_t*)((char*)jlcc + jl_field_offset(cct, 2)) != 0;
        }
        if (!jl_is_symbol((jl_value_t*)cc))
            jl_error("ccall: malformed calling convention");
        if (!jl_is_svec(at))
            jl_error("ccall: unresolved argument-type list");
        size_t nccallargs = jl_svec_len(at);
        if (nargs < 5 + nccallargs)
            jl_error("ccall: malformed foreigncall expression");
        size_t nroots = nargs - 5 - nccallargs;
        // Roots: callee, library, static-parameter-substituted rt and at,
        // ccall arguments, and any trailing GC roots emitted by lowering.
        jl_value_t **argv;
        JL_GC_PUSHARGS(argv, nccallargs + nroots + 4);
        jl_value_t **callargs = argv + 4;
        jl_value_t *callee = args[0];
        if (jl_is_expr(callee) && ((jl_expr_t*)callee)->head == jl_symbol("tuple")) {
            // A name, looked up in the given library or else in the process.
            argv[0] = eval_value(jl_exprarg(callee, 0), s);
            if (jl_expr_nargs(callee) > 1)
                argv[1] = eval_value(jl_exprarg(callee, 1), s);
        }
        else {
            // Anything else has to evaluate to a pointer.
            argv[0] = eval_value(callee, s);
            if (!jl_is_cpointer(argv[0]))
                // a TypeError, as codegen's emit_cpointercheck throws
                jl_type_error("ccall: first argument not a pointer or valid constant expression",
                              (jl_value_t*)jl_pointer_type, argv[0]);
        }
        for (size_t i = 0; i < nccallargs; i++)
            callargs[i] = eval_value(args[5 + i], s);
        for (size_t i = 0; i < nroots; i++) {
            jl_value_t *r = args[5 + nccallargs + i];
            if (!jl_is_long(r))
                argv[4 + nccallargs + i] = eval_value(r, s);
        }

        // Substitute this method's static parameters into the declared types,
        // as codegen does (src/ccall.cpp).  Inside a `where {T}` method they
        // can carry T as a free typevar -- `unsafe_wrap` declares its return as
        // `Array{T,1}` -- and the return-value check needs the actual type.
        if (s->mi != NULL && jl_is_method(s->mi->def.value) &&
                s->sparam_vals != NULL && jl_svec_len(s->sparam_vals) > 0) {
            jl_unionall_t *env = (jl_unionall_t*)s->mi->def.method->sig;
            if (jl_is_unionall((jl_value_t*)env)) {
                if (jl_has_typevar_from_unionall(rt, env)) {
                    rt = jl_instantiate_type_in_env(rt, env, jl_svec_data(s->sparam_vals));
                    argv[2] = rt;
                }
                jl_svec_t *at2 = NULL;
                for (size_t i = 0; i < nccallargs; i++) {
                    jl_value_t *ty = jl_svecref(at, i);
                    if (!jl_has_typevar_from_unionall(ty, env))
                        continue;
                    if (at2 == NULL) {
                        at2 = jl_svec_copy((jl_svec_t*)at);
                        argv[3] = (jl_value_t*)at2;
                    }
                    jl_svecset(at2, i,
                               jl_instantiate_type_in_env(ty, env, jl_svec_data(s->sparam_vals)));
                }
                if (at2 != NULL)
                    at = (jl_value_t*)at2;
            }
        }

        jl_value_t *v = jl_interpret_foreigncall(argv[0], argv[1], rt, (jl_svec_t*)at,
                                                 nreq, cc, gc_safe, callargs, nccallargs);
        JL_GC_POP();
        return v;
    }
    else if (head == jl_cfunction_sym) {
        if (!jl_foreigncall_interpretable())
            jl_error("`cfunction` requires the compiler");
        // (output_type, fexpr, rt, at, cc_quotenode), with constant `f`, `rt`,
        // and `at` already evaluated by `jl_resolve_definition_effects` in method.c.
        if (nargs != 5)
            jl_error("cfunction: malformed cfunction expression");
        jl_value_t *output_type = args[0];
        jl_value_t *rt = args[2];
        jl_value_t *at = args[3];
        jl_value_t *jlcc = jl_is_quotenode(args[4]) ? jl_quotenode_value(args[4]) : args[4];
        if (!jl_is_symbol(jlcc))
            jl_error("cfunction: malformed calling convention");
        if (!jl_is_svec(at))
            jl_error("cfunction: unresolved argument-type list");
        jl_value_t *fobj = NULL;
        jl_value_t *rt_root = NULL;
        jl_value_t *at_root = NULL;
        JL_GC_PUSH3(&fobj, &rt_root, &at_root);
        fobj = eval_value(args[1], s);

        if (s->mi != NULL && jl_is_method(s->mi->def.value) &&
                s->sparam_vals != NULL && jl_svec_len(s->sparam_vals) > 0) {
            jl_unionall_t *env = (jl_unionall_t*)s->mi->def.method->sig;
            if (jl_is_unionall((jl_value_t*)env)) {
                if (jl_has_typevar_from_unionall(rt, env)) {
                    rt = jl_instantiate_type_in_env(rt, env, jl_svec_data(s->sparam_vals));
                    rt_root = rt;
                }
                size_t nargt = jl_svec_len(at);
                jl_svec_t *at2 = NULL;
                for (size_t i = 0; i < nargt; i++) {
                    jl_value_t *ty = jl_svecref(at, i);
                    if (!jl_has_typevar_from_unionall(ty, env))
                        continue;
                    if (at2 == NULL) {
                        at2 = jl_svec_copy((jl_svec_t*)at);
                        at_root = (jl_value_t*)at2;
                    }
                    jl_svecset(at2, i,
                               jl_instantiate_type_in_env(ty, env, jl_svec_data(s->sparam_vals)));
                }
                if (at2 != NULL)
                    at = (jl_value_t*)at2;
            }
        }

        jl_value_t *v = jl_interpret_cfunction(output_type, fobj, rt, (jl_svec_t*)at, (jl_sym_t*)jlcc);
        JL_GC_POP();
        return v;
    }
    jl_errorf("unsupported or misplaced expression %s", jl_symbol_name(head));
    abort();
}

// The phi block at `to`, which interp_phi_block_end says ends at `end`: its phi nodes
// take their values from the edge `s->ip` left by.
static size_t NOINLINE eval_phi_block(jl_array_t *stmts, interpreter_state *s, size_t ns, size_t to, size_t end)
{
    size_t from = s->ip;
    size_t entered = to;
    unsigned nphiblockstmts = end - to;
    size_t ip = end;
    if (s->log) {
        for (unsigned i = 0; i < nphiblockstmts; i++)
            interp_log_stmt(s->log, to + i);
    }
    if (nphiblockstmts) {
        jl_value_t **dest = &s->locals[jl_source_nslots(s->src) + to];
        jl_value_t **phis; // = (jl_value_t**)alloca(sizeof(jl_value_t*) * nphiblockstmts);
        JL_GC_PUSHARGS(phis, nphiblockstmts);
        for (unsigned i = 0; i < nphiblockstmts; i++) {
            jl_value_t *e = jl_array_ptr_ref(stmts, to + i);
            if (!jl_is_phinode(e)) {
                // IR verification guarantees that the only thing that gets
                // evaluated here are constants, so it doesn't matter if we
                // update the locals or the phis, but let's be consistent
                // for simplicity.
                phis[i] = eval_value(e, s);
                continue;
            }
            jl_array_t *edges = (jl_array_t*)jl_fieldref_noalloc(e, 0);
            ssize_t edge = -1;
            size_t closest = to; // implicit edge has `to <= edge - 1 < to + i`
            // this is because we could see the following IR (all 1-indexed):
            //   goto %3 unless %cond
            //   %2 = phi ...
            //   %3 = phi (1)[1 => %a], (2)[2 => %b]
            // from = 1, to = closest = 2, i = 1 --> edge = 2, edge_from = 2, from = 2
            for (unsigned j = 0; j < jl_array_nrows(edges); ++j) {
                size_t edge_from = jl_array_data(edges, int32_t)[j]; // 1-indexed
                if (edge_from == from + 1) {
                    if (edge == -1)
                        edge = j;
                }
                else if (closest < edge_from && edge_from < (to + i + 1)) {
                    // if we found a nearer implicit branch from fall-through,
                    // that occurred since the last explicit branch,
                    // we should use the value from that edge instead
                    edge = j;
                    closest = edge_from;
                }
            }
            jl_value_t *val = NULL;
            unsigned n_oldphi = closest - to;
            if (n_oldphi) {
                // promote this implicit branch to a basic block start
                // and move all phi values to their position in edges
                // note that we might have already processed some phi nodes
                // in this basic block, so we need to be extra careful here
                // to ignore those
                for (unsigned j = 0; j < n_oldphi; j++) {
                    dest[j] = phis[j];
                }
                for (unsigned j = n_oldphi; j < i; j++) {
                    // move the rest to the start of phis
                    phis[j - n_oldphi] = phis[j];
                    phis[j] = NULL;
                }
                from = closest - 1;
                i -= n_oldphi;
                dest += n_oldphi;
                to += n_oldphi;
                nphiblockstmts -= n_oldphi;
            }
            if (edge != -1) {
                // if edges list doesn't contain last branch, or the value is explicitly undefined
                // then this value should be unused.
                jl_array_t *values = (jl_array_t*)jl_fieldref_noalloc(e, 1);
                val = jl_array_ptr_ref(values, edge);
                if (val)
                    val = eval_value(val, s);
            }
            phis[i] = val;
        }
        // now move all phi values to their position in edges
        for (unsigned j = 0; j < nphiblockstmts; j++) {
            dest[j] = phis[j];
        }
        JL_GC_POP();
    }
    if (s->live)
        interp_live_enter(s, entered);
    return ip;
}

// phi nodes don't behave like proper instructions, so we require a special interpreter to handle them
static inline size_t eval_phi(jl_array_t *stmts, interpreter_state *s, size_t ns, size_t to)
{
    // Cut off the phi block at the last phi node. For global refs that are not
    // actually in the phi block, we want to evaluate them in the regular interpreter
    // loop instead to make sure exception state is set up properly in case they throw.
    size_t end = interp_phi_block_end(stmts, ns, to);
    if (end != to) // most statements have no phi node after them
        return eval_phi_block(stmts, s, ns, to, end);
    if (s->live)
        interp_live_enter(s, to);
    return to;
}

// The PhiC node an Upsilon node at `ip` (0-based) gives a value to.
static jl_value_t *upsilon_phic(jl_array_t *stmts, size_t ns, size_t ip)
{
    for (size_t i = 0; i < ns; i++) {
        jl_value_t *phicnode = jl_array_ptr_ref(stmts, i);
        if (!jl_is_phicnode(phicnode))
            continue;
        jl_array_t *values = (jl_array_t*)jl_fieldref_noalloc(phicnode, 0);
        for (size_t j = 0; j < jl_array_nrows(values); j++) {
            jl_value_t *val = jl_array_ptr_ref(values, j);
            if (jl_is_ssavalue(val) && (size_t)((jl_ssavalue_t*)val)->id - 1 == ip)
                return jl_box_ssavalue(i + 1);
        }
    }
    jl_error("Internal Error: an Upsilon node with no PhiC node");
}

// The `enter` at statement `ip`: runs its `try` body (eval_body, inside a handler
// this frame holds) and returns the statement execution goes on at, after its
// `leave` or in its catch block.  It is a function of its own so that the frames of
// code running no `try` do not hold a handler.
static size_t NOINLINE eval_enter(jl_array_t *stmts, interpreter_state *s, size_t ns, size_t ip, int toplevel)
{
    jl_handler_t __eh;
    jl_task_t *ct = jl_current_task;
    jl_value_t *stmt = jl_array_ptr_ref(stmts, ip);
    size_t next_ip = ip + 1;
    jl_enter_handler(ct, &__eh);
    // This is a bit tricky, but supports the implementation of PhiC nodes.
    // They are conceptually slots, but the slot to store to doesn't get explicitly
    // mentioned in the store (aka the "UpsilonNode") (this makes them integrate more
    // nicely with the rest of the SSA representation). In a compiler, we would figure
    // out which slot to store to at compile time when we encounter the statement. We
    // can't quite do that here, but we do something similar: We scan the catch entry
    // block (the only place where PhiC nodes may occur) to find all the Upsilons we
    // can possibly encounter. Then, we remember which slot they store to (we abuse the
    // SSA value result array for this purpose). TODO: We could do this only the first
    // time we encounter a given enter.
    size_t catch_ip = jl_enternode_catch_dest(stmt);
    if (catch_ip) {
        catch_ip -= 1;
        while (catch_ip < ns) {
            jl_value_t *phicnode = jl_array_ptr_ref(stmts, catch_ip);
            if (!jl_is_phicnode(phicnode))
                break;
            jl_array_t *values = (jl_array_t*)jl_fieldref_noalloc(phicnode, 0);
            for (size_t i = 0; i < jl_array_nrows(values); ++i) {
                jl_value_t *val = jl_array_ptr_ref(values, i);
                assert(jl_is_ssavalue(val));
                size_t upsilon = ((jl_ssavalue_t*)val)->id - 1;
                assert(jl_is_upsilonnode(jl_array_ptr_ref(stmts, upsilon)));
                s->locals[jl_source_nslots(s->src) + upsilon] = jl_box_ssavalue(catch_ip + 1);
            }
            // The PhiC keeps its value: an Upsilon just ahead of this `enter`
            // has given it the one the catch block sees if nothing in the `try`
            // gives it another (codegen does not clear it here either).
            catch_ip += 1;
        }
        // store current top of exception stack for restore in pop_exception.
    }
    s->locals[jl_source_nslots(s->src) + ip] = jl_box_ulong(jl_excstack_state(ct));
    if (jl_enternode_scope(stmt)) {
        jl_value_t *old_scope = ct->scope; // Identical to __eh.scope
        // GC preserve the old_scope, since it is not rooted in the `jl_handler_t *`,
        // the newly entered scope is preserved through the current_task.
        JL_GC_PUSH1(&old_scope);
        ct->scope = eval_value(jl_enternode_scope(stmt), s);
        jl_gc_wb_current_task(ct, ct->scope);
        if (!jl_setjmp(__eh.eh_ctx, 0)) {
            ct->eh = &__eh;
            eval_body(stmts, s, eval_phi(stmts, s, ns, next_ip), toplevel);
            jl_unreachable();
        }
        JL_GC_POP();
    }
    else {
        if (!jl_setjmp(__eh.eh_ctx, 0)) {
            ct->eh = &__eh;
            // In optimized code the `try` body can start with phi nodes (a
            // loop's, say) that take a value from the `enter`'s block.
            eval_body(stmts, s, eval_phi(stmts, s, ns, next_ip), toplevel);
            jl_unreachable();
        }
    }

    if (s->continue_at) { // means we reached a :leave expression
        jl_eh_restore_state_noexcept(ct, &__eh);
        // s->ip is still the :leave, whose successor can start with phi nodes
        if (s->live)
            interp_live_after(s, s->ip);
        ip = eval_phi(stmts, s, ns, s->continue_at);
        s->continue_at = 0;
        return ip;
    }
    else { // a real exception
        jl_eh_restore_state(ct, &__eh);
        assert(jl_enternode_catch_dest(stmt) != 0);
        // catch_ip is past the catch block's PhiC nodes.  In optimized code that
        // block can end there and fall through to one that starts with phi nodes
        // (a loop's, say), which take their values from the edge out of it.
        s->ip = catch_ip - 1;
        // what the catch block does not read, ahead of any phi nodes after it
        if (s->live && catch_ip != jl_enternode_catch_dest(stmt) - 1)
            interp_live_enter(s, jl_enternode_catch_dest(stmt) - 1);
        return eval_phi(stmts, s, ns, catch_ip);
    }
}

static jl_value_t *eval_body(jl_array_t *stmts, interpreter_state *s, size_t ip, int toplevel)
{
    size_t ns = jl_array_nrows(stmts);
    jl_task_t *ct = jl_current_task;

    while (1) {
        s->ip = ip;
        if (ip >= ns)
            jl_error("`body` expression must terminate in `return`. Use `block` instead.");
        jl_value_t *stmt = jl_array_ptr_ref(stmts, ip);
        assert(!jl_is_phinode(stmt));
        if (s->log)
            interp_log_stmt(s->log, ip);
        size_t next_ip = ip + 1;
        if (jl_is_gotonode(stmt)) {
            next_ip = jl_gotonode_label(stmt) - 1;
        }
        else if (jl_is_gotoifnot(stmt)) {
            jl_value_t *cond = eval_value(jl_gotoifnot_cond(stmt), s);
            if (cond == jl_false) {
                next_ip = jl_gotoifnot_label(stmt) - 1;
            }
            else if (cond != jl_true) {
                jl_type_error("if", (jl_value_t*)jl_bool_type, cond);
            }
        }
        else if (jl_is_returnnode(stmt)) {
            jl_value_t *retval = jl_returnnode_value(stmt);
            // optimized code marks code it found unreachable with a ReturnNode
            // without a value, where compiled code traps
            if (retval == NULL)
                jl_error("reached code that inference found unreachable");
            retval = eval_value(retval, s);
            if (s->log)
                interp_log_return(s, ip);
            return retval;
        }
        else if (jl_is_upsilonnode(stmt)) {
            jl_value_t *val = jl_fieldref_noalloc(stmt, 0);
            if (val)
                val = eval_value(val, s);
            jl_value_t *phic = s->locals[jl_source_nslots(s->src) + ip];
            if (phic == NULL) {
                // An Upsilon that runs before the `try` whose catch block holds its
                // PhiC (one giving the PhiC its value from before the `try`) is not
                // yet in the map the EnterNode makes: find its PhiC now.
                phic = upsilon_phic(stmts, ns, ip);
                s->locals[jl_source_nslots(s->src) + ip] = phic;
            }
            assert(jl_is_ssavalue(phic));
            ssize_t id = ((jl_ssavalue_t*)phic)->id - 1;
            s->locals[jl_source_nslots(s->src) + id] = val;
        }
        else if (jl_is_phicnode(stmt)) {
            // A catch block that is also a loop's header is reached by the loop's back
            // edge too.  The Upsilons at the end of the edge's block have given its PhiC
            // nodes their values, which they keep.
        }
        else if (jl_is_enternode(stmt)) {
            ip = eval_enter(stmts, s, ns, ip, toplevel);
            continue;
        }
        else if (jl_is_expr(stmt)) {
            // Most exprs are allowed to end a BB by fall through
            jl_sym_t *head = ((jl_expr_t*)stmt)->head;
            if (head == jl_assign_sym) {
                jl_value_t *lhs = jl_exprarg(stmt, 0);
                jl_value_t *rhs = eval_stmt_rhs(jl_exprarg(stmt, 1), s);
                if (jl_is_slotnumber(lhs)) {
                    ssize_t n = jl_slot_number(lhs);
                    assert(n <= jl_source_nslots(s->src) && n > 0);
                    s->locals[n - 1] = rhs;
                }
                else {
                    // This is an unmodeled error. Our frontend only generates
                    // legal `=` expressions, but since GlobalRef used to be legal
                    // here, give a loud error in case any package is modifying
                    // internals.
                    jl_error("Invalid IR: Assignment LHS not a Slot");
                }
            }
            else if (head == jl_leave_sym) {
                int hand_n_leave = 0;
                for (int i = 0; i < jl_expr_nargs(stmt); ++i) {
                    jl_value_t *arg = jl_exprarg(stmt, i);
                    if (arg == jl_nothing)
                        continue;
                    assert(jl_is_ssavalue(arg));
                    jl_value_t *enter_stmt = jl_array_ptr_ref(stmts, ((jl_ssavalue_t*)arg)->id - 1);
                    if (enter_stmt == jl_nothing)
                        continue;
                    hand_n_leave += 1;
                }
                if (hand_n_leave > 0) {
                    assert(hand_n_leave > 0);
                    // equivalent to jl_pop_handler(hand_n_leave), longjmping
                    // to the :enter code above instead, which handles cleanup
                    jl_handler_t *eh = ct->eh;
                    while (--hand_n_leave > 0) {
                        // pop GC frames for any skipped handlers
                        ct->gcstack = eh->gcstack;
                        eh = eh->prev;
                    }
                    // leave happens during normal control flow, but we must
                    // longjmp to pop the eval_body call for each enter.
                    s->continue_at = next_ip;
                    asan_unpoison_task_stack(ct, &eh->eh_ctx);
                    jl_longjmp(eh->eh_ctx, 1);
                }
            }
            else if (head == jl_pop_exception_sym) {
                size_t prev_state = jl_unbox_ulong(eval_value(jl_exprarg(stmt, 0), s));
                jl_restore_excstack(ct, prev_state);
            }
            else if (toplevel) {
                if (head == jl_method_sym && jl_expr_nargs(stmt) > 1) {
                    jl_value_t *res = eval_methoddef((jl_expr_t*)stmt, s);
                    s->locals[jl_source_nslots(s->src) + s->ip] = res;
                }
                else if (head == jl_toplevel_sym) {
                    jl_value_t *res = jl_toplevel_eval(s->module, stmt);
                    s->locals[jl_source_nslots(s->src) + s->ip] = res;
                }
                else if (head == jl_latestworld_sym) {
                    ct->world_age = jl_atomic_load_acquire(&jl_world_counter);
                }
                else if (jl_is_toplevel_only_expr(stmt)) {
                    jl_toplevel_eval(s->module, stmt);
                }
                else if (head == jl_meta_sym) {
                    if (jl_expr_nargs(stmt) == 1 && jl_exprarg(stmt, 0) == (jl_value_t*)jl_nospecialize_sym) {
                        jl_set_module_nospecialize(s->module, 1);
                    }
                    if (jl_expr_nargs(stmt) == 1 && jl_exprarg(stmt, 0) == (jl_value_t*)jl_specialize_sym) {
                        jl_set_module_nospecialize(s->module, 0);
                    }
                    if (jl_expr_nargs(stmt) == 2) {
                        if (jl_exprarg(stmt, 0) == (jl_value_t*)jl_optlevel_sym) {
                            if (jl_is_long(jl_exprarg(stmt, 1))) {
                                int n = jl_unbox_long(jl_exprarg(stmt, 1));
                                jl_set_module_optlevel(s->module, n);
                            }
                        }
                        else if (jl_exprarg(stmt, 0) == (jl_value_t*)jl_compile_sym) {
                            if (jl_is_long(jl_exprarg(stmt, 1))) {
                                jl_set_module_compile(s->module, jl_unbox_long(jl_exprarg(stmt, 1)));
                            }
                        }
                        else if (jl_exprarg(stmt, 0) == (jl_value_t*)jl_infer_sym) {
                            if (jl_is_long(jl_exprarg(stmt, 1))) {
                                jl_set_module_infer(s->module, jl_unbox_long(jl_exprarg(stmt, 1)));
                            }
                        }
                        else if (jl_exprarg(stmt, 0) == (jl_value_t*)jl_max_methods_sym) {
                            if (jl_is_long(jl_exprarg(stmt, 1))) {
                                jl_set_module_max_methods(s->module, jl_unbox_long(jl_exprarg(stmt, 1)));
                            }
                        }
                    }
                }
                else {
                    eval_stmt_value(stmt, s);
                }
            }
            else {
                eval_stmt_value(stmt, s);
            }
        }
        else if (jl_is_newvarnode(stmt)) {
            jl_value_t *var = jl_fieldref(stmt, 0);
            assert(jl_is_slotnumber(var));
            ssize_t n = jl_slot_number(var);
            assert(n <= jl_source_nslots(s->src) && n > 0);
            s->locals[n - 1] = NULL;
        }
        else if (toplevel && jl_is_linenode(stmt)) {
            jl_atomic_store_relaxed(&jl_lineno, jl_linenode_line(stmt));
        }
        else {
            eval_stmt_value(stmt, s);
        }
        if (s->log && !jl_is_gotonode(stmt) && !jl_is_upsilonnode(stmt))
            interp_log_stmt_done(s->log, ip);
        if (s->live)
            interp_live_after(s, ip);
        ip = eval_phi(stmts, s, ns, next_ip);
    }
    abort();
}

// preparing method IR for interpreter

// An opaque closure built from optimized IR has no source: the one
// specialization of its method holds that code, in a CodeInstance of its
// cache.  Look past any other entry put ahead of it.
static jl_code_instance_t *jl_opaque_closure_optimized_ci(jl_method_instance_t *mi JL_PROPAGATES_ROOT) JL_NOTSAFEPOINT
{
    jl_code_instance_t *ci = jl_atomic_load_relaxed(&mi->cache);
    for (; ci; ci = jl_atomic_load_relaxed(&ci->next)) {
        jl_value_t *src = jl_atomic_load_relaxed(&ci->inferred);
        if (ci->owner == jl_nothing && src != NULL && src != jl_nothing)
            return ci;
    }
    return NULL;
}

jl_value_t *jl_code_or_ci_for_interpreter(jl_method_instance_t *mi, size_t world)
{
    jl_value_t *ret = NULL;
    jl_code_info_t *src = NULL;
    if (jl_is_method(mi->def.value)) {
        // An optional generator (`if @generated`) gives the code that compiled code
        // runs whenever it may be called: always, on concrete argument types (see
        // `may_invoke_generator`).  Run that code here too rather than the fallback,
        // so interpreted and compiled calls agree.  If the generator throws, run the
        // fallback, as inference does.
        if (mi->def.method->source && mi->def.method->generator &&
            jl_is_dispatch_tupletype(mi->specTypes)) {
            jl_code_instance_t *uninferred = jl_cached_uninferred(jl_atomic_load_relaxed(&mi->cache), world);
            if (!uninferred) {
                JL_TRY {
                    jl_code_for_staged(mi, world, &uninferred);
                }
                JL_CATCH {
                    uninferred = NULL;
                }
            }
            if (uninferred) {
                jl_value_t *generated = jl_atomic_load_relaxed(&uninferred->inferred);
                if (generated && jl_is_code_info(generated))
                    return (jl_value_t*)uninferred;
            }
        }
        if (mi->def.method->source) {
            jl_method_t *m = mi->def.method;
            src = (jl_code_info_t*)m->source;
            if (!jl_is_code_info(src)) {
                src = jl_uncompress_ir(mi->def.method, NULL, (jl_value_t*)src);
                // Replace the method source by the uncompressed version,
                // under the assumption that the interpreter may need to
                // access it frequently. TODO: Have some sort of usage-based
                // cache here.
                m->source = (jl_value_t*)src;
                jl_gc_wb(m, src);
            }
            ret = (jl_value_t*)src;
        }
        else if (mi->def.method->is_for_opaque_closure) {
            jl_code_instance_t *ci = jl_opaque_closure_optimized_ci(mi);
            if (ci) {
                ret = (jl_value_t*)ci;
                src = (jl_code_info_t*)jl_atomic_load_relaxed(&ci->inferred);
            }
        }
        else {
            jl_code_instance_t *cache = jl_atomic_load_relaxed(&mi->cache);
            jl_code_instance_t *uninferred = jl_cached_uninferred(cache, world);
            if (!uninferred) {
                assert(mi->def.method->generator);
                src = jl_code_for_staged(mi, world, &uninferred);
            }
            ret = (jl_value_t*)uninferred;
            src = (jl_code_info_t*)jl_atomic_load_relaxed(&uninferred->inferred);
        }
    }
    else {
        jl_code_instance_t *uninferred = jl_cached_uninferred(jl_atomic_load_relaxed(&mi->cache), world);
        ret = (jl_value_t*)uninferred;
        if (ret) {
            src = (jl_code_info_t*)jl_atomic_load_relaxed(&uninferred->inferred);
        }
    }
    if (!src || !jl_is_code_info(src)) {
        jl_throw(jl_new_struct(jl_missingcodeerror_type, (jl_value_t*)mi));
    }
    return ret;
}

jl_code_info_t *jl_code_for_interpreter(jl_method_instance_t *mi, size_t world)
{
    jl_value_t *code_or_ci = jl_code_or_ci_for_interpreter(mi, world);
    if (jl_is_code_instance(code_or_ci))
        return (jl_code_info_t*)jl_atomic_load_relaxed(&((jl_code_instance_t*)code_or_ci)->inferred);
    return (jl_code_info_t*)code_or_ci;
}

// interpreter entry points

jl_value_t *NOINLINE jl_fptr_interpret_call(jl_value_t *f, jl_value_t **args, uint32_t nargs, jl_code_instance_t *codeinst)
{
    interpreter_state *s;
    jl_method_instance_t *mi = jl_get_ci_mi(codeinst);
    jl_task_t *ct = jl_current_task;
    size_t last_age = ct->world_age;
    // A code instance of an opaque closure's method is called with the closure
    // itself (an `invoke` of it in optimized code, see do_invoke).  As codegen's
    // entry for such a body does (emit_function), give the body the closure's
    // captures as its first argument, and run it in the closure's world.
    jl_opaque_closure_t *oc = NULL;
    if (jl_is_method(mi->def.value) && mi->def.method->is_for_opaque_closure && jl_is_opaque_closure(f)) {
        oc = (jl_opaque_closure_t*)f;
        ct->world_age = oc->world;
    }
    size_t world = ct->world_age;
    jl_code_info_t *src = NULL;
    // A code instance is run from its own source when it has one (see
    // jl_compile_codeinst_fallback): without codegen, the inferred and optimized code
    // compiling would have run; for an external AbstractInterpreter, the only code that
    // is what it was made from. Otherwise run its method instance's lowered code.
    jl_value_t *inferred = jl_atomic_load_relaxed(&codeinst->inferred);
    jl_value_t *code = inferred != NULL && jl_is_code_info(inferred) ?
        (jl_value_t*)codeinst : jl_code_or_ci_for_interpreter(mi, world);
    jl_code_instance_t *ci = NULL;
    if (jl_is_code_instance(code)) {
        ci = (jl_code_instance_t*)code;
        src = (jl_code_info_t*)jl_atomic_load_relaxed(&ci->inferred);
    } else {
        src = (jl_code_info_t*)code;
    }
    jl_array_t *stmts = src->code;
    assert(jl_typetagis(stmts, jl_array_any_type));
    unsigned nroots = jl_source_nslots(src) + jl_source_nssavalues(src) + 2;
    jl_value_t **locals = NULL;
    JL_GC_PUSHFRAME(s, locals, nroots);
    locals[0] = (jl_value_t*)src;
    locals[1] = (jl_value_t*)stmts;
    s->locals = locals + 2;
    s->src = src;
    if (jl_is_module(mi->def.value)) {
        s->module = mi->def.module;
    }
    else {
        s->module = mi->def.method->module;
        size_t defargs = src->nargs;
        int isva = src->isva;
        size_t i;
        s->locals[0] = oc ? oc->captures : f;
        assert(isva ? nargs + 2 >= defargs : nargs + 1 == defargs);
        for (i = 1; i < defargs - isva; i++)
            s->locals[i] = args[i - 1];
        if (isva) {
            assert(defargs >= 2);
            s->locals[defargs - 1] = jl_f_tuple(NULL, &args[defargs - 2], nargs + 2 - defargs);
        }
    }
    s->sparam_vals = mi->sparam_vals;
    s->preevaluation = 0;
    s->continue_at = 0;
    s->mi = mi;
    s->ci = ci;
    s->log = interp_log_for(src, mi->def.value, (jl_value_t*)mi);
    s->live = NULL;
    s->malloc_sync = 0;
    JL_GC_ENABLEFRAME(s);
    // src is the method's or a code instance's: it outlives the frame
    if (!jl_is_module(mi->def.value))
        s->live = interp_live_for(src);
    if (s->log)
        interp_log_enter(s);
    // A top-level thunk that jl_toplevel_eval_flex sent to be compiled (it has
    // loops) runs here when there is no codegen.  Run it as top-level code, as
    // codegen compiles it: `latestworld` and top-level-only expressions are
    // statements there (src/codegen.cpp), and misplaced in a function body.
    jl_value_t *r = eval_body(stmts, s, 0, jl_is_module(mi->def.value));
    if (oc) {
        locals[0] = r; // GC root
        JL_GC_PROMISE_ROOTED(r);
        ct->world_age = last_age;
        jl_typeassert(r, jl_tparam1(jl_typeof(oc)));
    }
    JL_GC_POP();
    return r;
}

JL_DLLEXPORT const jl_callptr_t jl_fptr_interpret_call_addr = &jl_fptr_interpret_call;

jl_value_t *jl_interpret_opaque_closure(jl_opaque_closure_t *oc, jl_value_t **args, size_t nargs)
{
    jl_method_t *source = oc->source;
    jl_code_info_t *code = NULL;
    // The frame's method instance and code instance, as a compiled closure's
    // frame has them, so that a backtrace names the closure's method.  Only a
    // code instance holding its code uncompressed can stand for the frame:
    // StackTraces reads the frame's line info from that code.
    jl_method_instance_t *frame_mi = NULL;
    jl_code_instance_t *frame_ci = NULL;
    int code_kept = 0; // code is the closure's own, not decompressed for this call
    if (source->source) {
        code_kept = jl_is_code_info(source->source);
        code = jl_uncompress_ir(source, NULL, (jl_value_t*)source->source);
    }
    else {
        // OC constructed from optimized IR. It'll have a single specialization with optimized code
        // in it that we'll try to interpret.
        jl_svec_t *specializations = (jl_svec_t*)jl_atomic_load_relaxed(&source->specializations);
        assert(jl_is_method_instance(specializations));
        jl_method_instance_t *mi = (jl_method_instance_t *)specializations;
        jl_code_instance_t *ci = jl_opaque_closure_optimized_ci(mi);
        jl_value_t *src = ci ? jl_atomic_load_relaxed(&ci->inferred) : NULL;
        if (!src) {
            // This can happen if somebody did :new_opaque_closure with broken IR. This is definitely bad
            // and UB, but let's try to be slightly nicer than segfaulting here for people debugging.
            jl_error("Internal Error: Opaque closure with no source at all");
        }
        if (jl_is_code_info(src)) {
            frame_mi = mi;
            frame_ci = ci;
            code_kept = 1;
        }
        code = jl_uncompress_ir(source, ci, src);
    }
    interpreter_state *s;
    unsigned nroots = jl_source_nslots(code) + jl_source_nssavalues(code) + 2;
    jl_task_t *ct = jl_current_task;
    size_t last_age = ct->world_age;
    ct->world_age = oc->world;
    jl_value_t **locals = NULL;
    JL_GC_PUSHFRAME(s, locals, nroots);
    locals[0] = (jl_value_t*)oc;
    // The analyzer has some trouble with this
    locals[1] = (jl_value_t*)code;
    JL_GC_PROMISE_ROOTED(code);
    locals[2] = (jl_value_t*)oc->captures;
    s->locals = locals + 2;
    s->src = code;
    s->module = source->module;
    s->sparam_vals = NULL;
    s->preevaluation = 0;
    s->continue_at = 0;
    s->mi = frame_mi;
    s->ci = frame_ci;
    s->log = interp_log_for(code, (jl_value_t*)source, frame_mi ? (jl_value_t*)frame_mi : (jl_value_t*)source);
    s->live = NULL;
    s->malloc_sync = 0;
    size_t defargs = source->nargs;
    int isva = source->isva;
    assert(isva ? nargs + 2 >= defargs : nargs + 1 == defargs);
    for (size_t i = 1; i < defargs - isva; i++)
        s->locals[i] = args[i - 1];
    if (isva) {
        assert(defargs >= 2);
        s->locals[defargs - 1] = jl_f_tuple(NULL, &args[defargs - 2], nargs + 2 - defargs);
    }
    JL_GC_ENABLEFRAME(s);
    if (code_kept)
        s->live = interp_live_for(code);
    if (s->log)
        interp_log_enter(s);
    jl_value_t *r = eval_body(code->code, s, 0, 0);
    locals[0] = r; // GC root
    JL_GC_PROMISE_ROOTED(r);
    ct->world_age = last_age;
    jl_typeassert(r, jl_tparam1(jl_typeof(oc)));
    JL_GC_POP();
    return r;
}

jl_value_t *NOINLINE jl_interpret_toplevel_thunk(jl_module_t *m, jl_code_info_t *src)
{
    interpreter_state *s;
    unsigned nroots = jl_source_nslots(src) + jl_source_nssavalues(src);
    JL_GC_PUSHFRAME(s, s->locals, nroots);
    jl_array_t *stmts = src->code;
    assert(jl_typetagis(stmts, jl_array_any_type));
    s->src = src;
    s->module = m;
    s->sparam_vals = jl_emptysvec;
    s->continue_at = 0;
    s->mi = NULL;
    s->ci = NULL;
    s->log = NULL; // as stock Julia, which interprets top-level code, does not count it
    s->live = NULL;
    s->malloc_sync = 0;
    JL_GC_ENABLEFRAME(s);
    jl_value_t *r = eval_body(stmts, s, 0, 1);
    JL_GC_POP();
    return r;
}

// deprecated: do not use this method in new code
// it uses special scoping / evaluation / error rules
// which should instead be handled in lowering
jl_value_t *NOINLINE jl_interpret_toplevel_expr_in(jl_module_t *m, jl_value_t *e, jl_code_info_t *src, jl_svec_t *sparam_vals)
{
    interpreter_state *s;
    jl_value_t **locals;
    JL_GC_PUSHFRAME(s, locals, 0);
    (void)locals;
    s->src = src;
    s->module = m;
    s->sparam_vals = sparam_vals;
    s->preevaluation = (sparam_vals != NULL);
    s->continue_at = 0;
    s->mi = NULL;
    s->ci = NULL;
    s->log = NULL;
    s->live = NULL;
    s->malloc_sync = 0;
    JL_GC_ENABLEFRAME(s);
    jl_value_t *v = eval_value(e, s);
    assert(v);
    JL_GC_POP();
    return v;
}

JL_DLLEXPORT size_t jl_capture_interp_frame(jl_bt_element_t *bt_entry,
        void *stateend, size_t space_remaining)
{
    interpreter_state *s = &((interpreter_state*)stateend)[-1];
    int need_module = !s->mi;
    int required_space = need_module ? 4 : 3;
    if (space_remaining < required_space)
        return 0; // Should not happen
    size_t njlvalues = need_module ? 2 : 1;
    uintptr_t entry_tags = jl_bt_entry_descriptor(njlvalues, 0, JL_BT_INTERP_FRAME_TAG, s->ip);
    bt_entry[0].uintptr = JL_BT_NON_PTR_ENTRY;
    bt_entry[1].uintptr = entry_tags;
    bt_entry[2].jlvalue = s->ci  ? (jl_value_t*)s->ci  :
                          s->mi  ? (jl_value_t*)s->mi  :
                          s->src ? (jl_value_t*)s->src : (jl_value_t*)jl_nothing;
    if (need_module) {
        // If we only have a CodeInfo (s->src), we are in a top level thunk and
        // need to record the module separately.
        bt_entry[3].jlvalue = (jl_value_t*)s->module;
    }
    return required_space;
}


#ifdef __cplusplus
}
#endif
