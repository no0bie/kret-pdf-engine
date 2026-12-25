/* Persistent worker pool for fork-join raster tasks.
 *
 * Rasterising a page issues many short parallel jobs (one per filled path,
 * composited surface, stroked path, band batch, ...).  Spawning a fresh set
 * of pthreads for each of them spends more time in pthread_create/join than
 * in the raster code itself, so those call sites borrow workers from this
 * process-wide pool instead.  The task split is unchanged: the caller's own
 * thread always runs task 0 and the pool workers run tasks 1..nt-1, so every
 * task sees exactly the same input as before and the pixels are identical.
 *
 * The pool is safe for concurrent use by several application threads: only
 * one batch is dispatched at a time, and a caller that finds the pool busy
 * (or is itself a pool worker) simply runs its tasks inline on its own
 * thread.  It never blocks waiting for the pool to become free. */
#ifndef BP_POOL_H
#define BP_POOL_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Maximum number of workers the pool keeps alive (tasks 1..BP_POOL_MAX_WORKERS). */
#define BP_POOL_MAX_WORKERS 15

/* Run fn(argp[i]) for i in [0, nt).  Returns 1 when the pool ran the batch
 * (fn(argp[0]) on the calling thread and the rest on pool workers) and 0 when
 * everything was run inline on the calling thread.  In both cases every task
 * has completed when the function returns.  nt <= 1 runs the single task
 * inline.  argp may point to stack storage owned by the caller. */
int bp_pool_run(int nt, void *(*fn)(void *), void *const *argp);

/* Non-blocking hint: returns 1 when the global pool is currently busy (or the
 * caller is a pool worker), so callers can skip splitting work into N bands
 * that would only execute sequentially inline. */
int bp_pool_is_busy(void);

/* Run fn(ptr + i*stride) for i in [0, nt), using the pool when possible. */
static inline void bp_pool_run_range(int nt, void *(*fn)(void *), void *ptr, size_t stride) {
    if (nt <= 0) return;
    if (nt == 1) { (void)fn(ptr); return; }
    void *argp[BP_POOL_MAX_WORKERS + 1];
    for (int base = 0; base < nt; base += BP_POOL_MAX_WORKERS + 1) {
        int cnt = nt - base < BP_POOL_MAX_WORKERS + 1 ? nt - base : BP_POOL_MAX_WORKERS + 1;
        for (int i = 0; i < cnt; i++) argp[i] = (char *)ptr + (size_t)(base + i) * stride;
        bp_pool_run(cnt, fn, argp);
    }
}

/* Run fn(arg) nt times (for workers that pull shared work themselves). */
static inline void bp_pool_run_same(int nt, void *(*fn)(void *), void *arg) {
    if (nt <= 0) return;
    if (nt == 1) { (void)fn(arg); return; }
    void *argp[BP_POOL_MAX_WORKERS + 1];
    for (int base = 0; base < nt; base += BP_POOL_MAX_WORKERS + 1) {
        int cnt = nt - base < BP_POOL_MAX_WORKERS + 1 ? nt - base : BP_POOL_MAX_WORKERS + 1;
        for (int i = 0; i < cnt; i++) argp[i] = arg;
        bp_pool_run(cnt, fn, argp);
    }
}

#ifdef __cplusplus
}
#endif

#endif /* BP_POOL_H */
