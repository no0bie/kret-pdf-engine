#include "bp_pool.h"

#include <pthread.h>
#ifdef __APPLE__
#include <pthread/qos.h>
#endif
#include <stdbool.h>
#include <stdint.h>
#include <unistd.h>

#define BP_POOL_MAX_JOBS 64

typedef struct {
    void *(*fn)(void *);
    void *arg;
} bp_pool_job;

static struct {
    pthread_mutex_t mu;
    pthread_cond_t work_cv;
    pthread_cond_t done_cv;
    bool inited;
    bool shutdown;    /* set once at unload/exit; the pool never respawns after it */
    bool active;      /* a batch is in flight (dispatched by some thread) */
    unsigned long gen; /* bumped on every batch to wake workers */
    int njobs;        /* jobs queued for this batch (tasks 1..nt-1) */
    int next;         /* next job index to claim */
    int remaining;    /* jobs not yet finished */
    bp_pool_job jobs[BP_POOL_MAX_JOBS];
    int nworkers;
    pthread_t workers[BP_POOL_MAX_WORKERS];
} pool = {
    PTHREAD_MUTEX_INITIALIZER,
    PTHREAD_COND_INITIALIZER,
    PTHREAD_COND_INITIALIZER,
    false, false, false, 0, 0, 0, 0, {{0, 0}}, 0, {0}
};

/* Set while a pool worker executes a task.  A worker that re-enters the
 * raster code runs nested batches inline instead of waiting on itself. */
static _Thread_local int pool_is_worker = 0;

static void *bp_pool_worker(void *unused) {
    (void)unused;
#ifdef __APPLE__
    (void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
#endif
    pool_is_worker = 1;
    unsigned long seen_gen = 0;
    pthread_mutex_lock(&pool.mu);
    for (;;) {
        while (pool.gen == seen_gen && !pool.shutdown) {
            pthread_cond_wait(&pool.work_cv, &pool.mu);
        }
        if (pool.shutdown) break;
        seen_gen = pool.gen;
        for (;;) {
            if (pool.next >= pool.njobs) break;
            int j = pool.next++;
            void *(*fn)(void *) = pool.jobs[j].fn;
            void *arg = pool.jobs[j].arg;
            pthread_mutex_unlock(&pool.mu);
            (void)fn(arg);
            pthread_mutex_lock(&pool.mu);
            if (--pool.remaining == 0) {
                pthread_cond_signal(&pool.done_cv);
            }
        }
    }
    pthread_mutex_unlock(&pool.mu);
    return NULL;
}

#if !defined(_WIN32)
/* A forked child inherits the lock and flags but none of the worker threads;
 * without this it would queue a batch and wait for workers that do not exist.
 * The child resets the pool so its first batch spawns fresh workers. */
static void bp_pool_atfork_prepare(void) { pthread_mutex_lock(&pool.mu); }
static void bp_pool_atfork_parent(void) { pthread_mutex_unlock(&pool.mu); }
static void bp_pool_atfork_child(void) {
    (void)pthread_mutex_init(&pool.mu, NULL);
    (void)pthread_cond_init(&pool.work_cv, NULL);
    (void)pthread_cond_init(&pool.done_cv, NULL);
    pool.inited = false;
    pool.active = false;
    pool.nworkers = 0;
    pool.njobs = 0;
    pool.next = 0;
    pool.remaining = 0;
    pool.gen = 0;
    pool_is_worker = 0;
}
#endif

/* Stop and join the workers.  Runs as a library destructor (process exit for
 * static/shared links, dlclose for a dlopen'ed library): a worker blocked on
 * the condition variable must not outlive the code it is sleeping in.  The
 * pool stays dead afterwards; any later batch runs inline. */
static void bp_pool_shutdown(void) {
    pthread_mutex_lock(&pool.mu);
    int n = pool.inited ? pool.nworkers : 0;
    pthread_t th[BP_POOL_MAX_WORKERS];
    for (int i = 0; i < n; i++) th[i] = pool.workers[i];
    pool.shutdown = true;
    pool.inited = false;
    pool.nworkers = 0;
    pool.gen++;
    pthread_cond_broadcast(&pool.work_cv);
    pthread_mutex_unlock(&pool.mu);
    for (int i = 0; i < n; i++) (void)pthread_join(th[i], NULL);
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((destructor)) static void bp_pool_on_unload(void) { bp_pool_shutdown(); }
#endif

static void bp_pool_init_locked(void) {
    if (pool.inited || pool.shutdown) return;
    if (pool.nworkers > 0) return;
#if !defined(_WIN32)
    static bool atfork_registered = false;
    if (!atfork_registered) {
        atfork_registered = true;
        (void)pthread_atfork(bp_pool_atfork_prepare, bp_pool_atfork_parent, bp_pool_atfork_child);
    }
#endif
    pool.inited = true;
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    int want = BP_POOL_MAX_WORKERS;
    if (ncpu > 0 && ncpu - 1 < want) want = (int)ncpu - 1;
    if (want < 0) want = 0;
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) {
        pool.nworkers = 0;
        return;
    }
    (void)pthread_attr_setstacksize(&attr, 512u * 1024u);
    for (int i = 0; i < want; i++) {
        pthread_t th;
        if (pthread_create(&th, &attr, bp_pool_worker, NULL) != 0) break;
        pool.workers[pool.nworkers++] = th;
    }
    pthread_attr_destroy(&attr);
}

static int bp_pool_run_chunk(int nt, void *(*fn)(void *), void *const *argp) {
    if (nt == 1 || pool_is_worker) {
        for (int i = 0; i < nt; i++) (void)fn(argp[i]);
        return 0;
    }
    pthread_mutex_lock(&pool.mu);
    bp_pool_init_locked();
    int nworkers = pool.nworkers;
    if (nworkers <= 0 || pool.active || pool.shutdown || nt - 1 > nworkers) {
        /* No pool, another thread is using it, or it has fewer workers than
         * this batch needs: run inline, never block and never drop a task. */
        pthread_mutex_unlock(&pool.mu);
        for (int i = 0; i < nt; i++) (void)fn(argp[i]);
        return 0;
    }

    /* Publish tasks 1..nt-1 and wake the workers. */
    pool.active = true;
    pool.njobs = nt - 1;
    pool.next = 0;
    pool.remaining = nt - 1;
    for (int j = 0; j < nt - 1; j++) {
        pool.jobs[j].fn = fn;
        pool.jobs[j].arg = argp[j + 1];
    }
    pool.gen++;
    pthread_cond_broadcast(&pool.work_cv);
    pthread_mutex_unlock(&pool.mu);

    /* The caller runs task 0 while the workers take the rest. */
    (void)fn(argp[0]);

    pthread_mutex_lock(&pool.mu);
    while (pool.remaining > 0) {
        pthread_cond_wait(&pool.done_cv, &pool.mu);
    }
    pool.active = false;
    pthread_mutex_unlock(&pool.mu);
    return 1;
}

int bp_pool_is_busy(void) {
    if (pool_is_worker) return 1;
    return __atomic_load_n(&pool.active, __ATOMIC_RELAXED) ? 1 : 0;
}

int bp_pool_run(int nt, void *(*fn)(void *), void *const *argp) {
    if (!fn || !argp || nt <= 0) return 1;
    const int chunk = BP_POOL_MAX_WORKERS + 1;
    int used = 0;
    for (int base = 0; base < nt; base += chunk) {
        int cnt = nt - base < chunk ? nt - base : chunk;
        if (cnt > 1) used |= bp_pool_run_chunk(cnt, fn, argp + base);
        else (void)fn(argp[base]);
    }
    return used;
}
