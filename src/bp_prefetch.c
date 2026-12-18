/* SPDX-License-Identifier: AGPL-3.0-only */
/* Opt-in, bounded, caller-scheduled adjacent page prefetch.  See
 * bp_prefetch.h for the scheduling, admission and threading contract. */
#include "bp_prefetch.h"

#include "bp_pagecache.h"

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define BP_PREFETCH_TARGETS 2
#define BP_PREFETCH_PASSES 2

typedef struct bp_prefetch_job {
    int page_idx;
    int wpx;
    int hpx;
    int passes_done;
    bool valid;
    bp_render_opts opts;        /* font_dir is NULL here; the copy is below */
    char font_dir[BP_PREFETCH_FONT_DIR_MAX];
} bp_prefetch_job;

struct bp_prefetch {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bp_prefetch_render_fn render; /* immutable after create */
    void *render_ctx;             /* immutable after create */
    size_t budget;                /* immutable after create */
    bp_prefetch_job jobs[BP_PREFETCH_TARGETS];
    int njobs;
    uint64_t epoch;      /* bumped whenever pending/in-flight work is superseded */
    bool stepping;       /* a step is between selection and its final unlock */
    unsigned users;      /* stepping threads that have not yet returned */
    bool destroying;     /* destroy is in progress; no new work is accepted */
    bool drop_scratch;   /* trim arrived while stepping: step frees its buffer */
    uint8_t *scratch;    /* reusable render buffer, owned between steps */
    size_t scratch_cap;
    size_t scheduled;
    size_t completed;
    size_t passes;
    size_t failed;
    size_t cancelled;
};

/* ==================== Job Helpers ==================== */

static void pf_clear_jobs(bp_prefetch *pf) {
    memset(pf->jobs, 0, sizeof(pf->jobs));
    pf->njobs = 0;
}

/* Copy caller options into a job.  font_dir is deep-copied so a stack or
 * temporary string in the viewer is never retained; an over-long path is
 * rejected instead of silently prefetching a different key. */
static bool pf_job_set_opts(bp_prefetch_job *job, const bp_render_opts *opts) {
    if (opts) {
        job->opts = *opts;
    } else {
        memset(&job->opts, 0, sizeof(job->opts));
    }
    job->opts.font_dir = NULL;
    job->font_dir[0] = '\0';
    if (opts && opts->font_dir && opts->font_dir[0]) {
        size_t n = strlen(opts->font_dir);
        if (n >= sizeof(job->font_dir)) return false;
        memcpy(job->font_dir, opts->font_dir, n + 1u);
    }
    return true;
}

static void pf_job_snapshot(const bp_prefetch_job *job, bp_prefetch_job *out) {
    *out = *job;
    out->opts.font_dir = out->font_dir[0] ? out->font_dir : NULL;
}

/* A queued target must be one the page cache could actually retain; this
 * mirrors bp_pagecache_render()'s pre-key bypass so prefetch never spends a
 * render on an image the cache would drop. */
static bool pf_geometry_eligible(size_t budget, int wpx, int hpx) {
    if (wpx <= 0 || hpx <= 0 || budget == 0) return false;
    size_t max_entry = bp_pagecache_max_entry_bytes(budget);
    if (max_entry < 4u) return false;
    uint64_t pixels = (uint64_t)(unsigned)wpx * (uint64_t)(unsigned)hpx;
    return pixels <= (uint64_t)(max_entry / 4u);
}

static bool pf_has_pending(const bp_prefetch *pf) {
    for (int i = 0; i < pf->njobs; i++) {
        const bp_prefetch_job *j = &pf->jobs[i];
        if (j->valid && j->passes_done < BP_PREFETCH_PASSES) return true;
    }
    return false;
}

/* ==================== Lifecycle ==================== */

bp_prefetch *bp_prefetch_create(size_t budget_bytes,
                                bp_prefetch_render_fn render, void *render_ctx) {
    if (!render) return NULL;
    bp_prefetch *pf = (bp_prefetch *)calloc(1, sizeof(*pf));
    if (!pf) return NULL;
    if (pthread_mutex_init(&pf->mu, NULL) != 0) {
        free(pf);
        return NULL;
    }
    if (pthread_cond_init(&pf->cv, NULL) != 0) {
        pthread_mutex_destroy(&pf->mu);
        free(pf);
        return NULL;
    }
    pf->render = render;
    pf->render_ctx = render_ctx;
    pf->budget = budget_bytes;
    return pf;
}

void bp_prefetch_destroy(bp_prefetch *pf) {
    if (!pf) return;
    pthread_mutex_lock(&pf->mu);
    pf->destroying = true;
    pf->epoch++;
    pf_clear_jobs(pf);
    /* Synchronize with a step that is inside the render callback.  It sees
     * destroying when it re-locks, discards the pass and frees its local
     * scratch buffer before dropping its user reference. */
    while (pf->users != 0) pthread_cond_wait(&pf->cv, &pf->mu);
    uint8_t *buf = pf->scratch;
    pf->scratch = NULL;
    pf->scratch_cap = 0;
    pthread_mutex_unlock(&pf->mu);
    free(buf);
    pthread_cond_destroy(&pf->cv);
    pthread_mutex_destroy(&pf->mu);
    free(pf);
}

/* ==================== Request / Cancel / Trim ==================== */

int bp_prefetch_note_manual_nav(bp_prefetch *pf, int current_page,
                                int page_count, int wpx, int hpx,
                                const bp_render_opts *opts, int direction) {
    if (!pf) return 0;

    bp_prefetch_job fresh[BP_PREFETCH_TARGETS];
    memset(fresh, 0, sizeof(fresh));
    int nfresh = 0;

    bool in_range = current_page >= 0 && current_page < page_count;
    if (in_range && pf_geometry_eligible(pf->budget, wpx, hpx)) {
        /* Manual travel most often continues the same way: the leading
         * neighbour is the one in the direction of the last page change. */
        int lead = direction < 0 ? -1 : 1;
        int cand[BP_PREFETCH_TARGETS] = {current_page + lead, current_page - lead};
        for (int k = 0; k < BP_PREFETCH_TARGETS; k++) {
            int page = cand[k];
            if (page < 0 || page >= page_count || page == current_page) continue;
            bp_prefetch_job *job = &fresh[nfresh];
            job->page_idx = page;
            job->wpx = wpx;
            job->hpx = hpx;
            job->passes_done = 0;
            job->valid = true;
            if (!pf_job_set_opts(job, opts)) {
                /* Options cannot be represented faithfully: schedule nothing
                 * rather than warm the cache under a different key. */
                nfresh = 0;
                break;
            }
            nfresh++;
        }
    }

    pthread_mutex_lock(&pf->mu);
    if (pf->destroying) {
        pthread_mutex_unlock(&pf->mu);
        return 0;
    }
    /* A new settled navigation supersedes the old queue even when it has no
     * neighbours (first/last/single page), so stale speculative work stops. */
    pf->epoch++;
    pf_clear_jobs(pf);
    for (int i = 0; i < nfresh; i++) pf->jobs[i] = fresh[i];
    pf->njobs = nfresh;
    pf->scheduled += (size_t)nfresh;
    pthread_mutex_unlock(&pf->mu);
    return nfresh;
}

void bp_prefetch_cancel(bp_prefetch *pf) {
    if (!pf) return;
    pthread_mutex_lock(&pf->mu);
    if (pf->destroying) {
        pthread_mutex_unlock(&pf->mu);
        return;
    }
    pf->epoch++;
    pf_clear_jobs(pf);
    pthread_mutex_unlock(&pf->mu);
}

void bp_prefetch_trim(bp_prefetch *pf) {
    if (!pf) return;
    pthread_mutex_lock(&pf->mu);
    if (pf->destroying) {
        pthread_mutex_unlock(&pf->mu);
        return;
    }
    pf->epoch++;
    pf_clear_jobs(pf);
    if (pf->stepping) {
        /* The active step owns the scratch buffer right now.  It will see
         * this flag on return and free the buffer instead of reattaching it. */
        pf->drop_scratch = true;
        pthread_mutex_unlock(&pf->mu);
        return;
    }
    uint8_t *buf = pf->scratch;
    pf->scratch = NULL;
    pf->scratch_cap = 0;
    pf->drop_scratch = false;
    pthread_mutex_unlock(&pf->mu);
    free(buf);
}

void bp_prefetch_get_stats(bp_prefetch *pf, bp_prefetch_stats *out) {
    if (!out) return;
    if (!pf) {
        memset(out, 0, sizeof(*out));
        return;
    }
    pthread_mutex_lock(&pf->mu);
    out->budget_bytes = pf->budget;
    out->scheduled = pf->scheduled;
    out->completed = pf->completed;
    out->pending = 0;
    for (int i = 0; i < pf->njobs; i++) {
        const bp_prefetch_job *j = &pf->jobs[i];
        if (j->valid && j->passes_done < BP_PREFETCH_PASSES) out->pending++;
    }
    out->passes = pf->passes;
    out->failed = pf->failed;
    out->cancelled = pf->cancelled;
    pthread_mutex_unlock(&pf->mu);
}

/* ==================== Caller-Scheduled Step ==================== */

bp_prefetch_status bp_prefetch_step(bp_prefetch *pf) {
    if (!pf) return BP_PREFETCH_INVALID;

    pthread_mutex_lock(&pf->mu);
    if (pf->destroying) {
        /* Wake a destroy waiting for users==0 even though this call never
         * became a user; harmless if nobody is waiting. */
        pthread_cond_broadcast(&pf->cv);
        pthread_mutex_unlock(&pf->mu);
        return BP_PREFETCH_CANCELLED;
    }
    if (pf->stepping) {
        /* Never run two render callbacks at once, even across threads: the
         * native document renderer is not a concurrent render API. */
        pthread_mutex_unlock(&pf->mu);
        return BP_PREFETCH_BUSY;
    }

    int idx = -1;
    for (int i = 0; i < pf->njobs; i++) {
        bp_prefetch_job *j = &pf->jobs[i];
        if (!j->valid || j->passes_done >= BP_PREFETCH_PASSES) continue;
        if (!pf_geometry_eligible(pf->budget, j->wpx, j->hpx)) {
            /* Defensive: eligibility is already enforced at request time. */
            j->valid = false;
            continue;
        }
        idx = i;
        break;
    }
    if (idx < 0) {
        pthread_mutex_unlock(&pf->mu);
        return BP_PREFETCH_IDLE;
    }

    bp_prefetch_job local;
    pf_job_snapshot(&pf->jobs[idx], &local);
    uint64_t my_epoch = pf->epoch;
    /* Take the scratch buffer out of the object so trim/destroy can never
     * free memory the callback is writing.  Only one step can be active. */
    uint8_t *buf = pf->scratch;
    size_t cap = pf->scratch_cap;
    pf->scratch = NULL;
    pf->scratch_cap = 0;
    pf->stepping = true;
    pf->users++;
    pthread_mutex_unlock(&pf->mu);

    size_t bytes = (size_t)((uint64_t)(unsigned)local.wpx *
                            (uint64_t)(unsigned)local.hpx * 4u);
    bool oom = false;
    if (cap < bytes) {
        uint8_t *grown = (uint8_t *)realloc(buf, bytes);
        if (!grown) oom = true;
        else {
            buf = grown;
            cap = bytes;
        }
    }

    int rc = 0;
    if (!oom) {
        rc = pf->render(pf->render_ctx, local.page_idx, local.wpx, local.hpx,
                        &local.opts, buf);
    }

    pthread_mutex_lock(&pf->mu);
    bool stale = (pf->epoch != my_epoch) || pf->destroying;

    /* Reattach or release scratch.  The buffer is private to this step until
     * this point, so these branches cannot race with cancel/trim/destroy. */
    if (pf->destroying || pf->drop_scratch) {
        free(buf);
        buf = NULL;
        pf->drop_scratch = false;
    } else {
        pf->scratch = buf;
        pf->scratch_cap = cap;
    }

    bp_prefetch_status status;
    if (oom) {
        if (!stale) pf->jobs[idx].valid = false; /* drop the target, not the object */
        status = stale ? BP_PREFETCH_CANCELLED : BP_PREFETCH_NO_MEMORY;
    } else {
        pf->passes++;
        if (stale) {
            /* The pass ran, then a request/cancel/trim/destroy superseded it.
             * Do not count progress against the replacement queue. */
            if (rc == 0) pf->cancelled++;
            status = BP_PREFETCH_CANCELLED;
        } else if (rc != 0) {
            pf->failed++;
            pf->jobs[idx].valid = false; /* failed render is never retained */
            status = BP_PREFETCH_FAILED;
        } else {
            bp_prefetch_job *j = &pf->jobs[idx];
            j->passes_done++;
            if (j->passes_done >= BP_PREFETCH_PASSES) {
                j->valid = false;
                pf->completed++;
            }
            status = pf_has_pending(pf) ? BP_PREFETCH_PROGRESS : BP_PREFETCH_DONE;
        }
    }

    pf->stepping = false;
    pf->users--;
    if (pf->destroying && pf->users == 0) pthread_cond_broadcast(&pf->cv);
    pthread_mutex_unlock(&pf->mu);
    return status;
}
