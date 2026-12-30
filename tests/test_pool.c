#include "pool.h"

#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <time.h>

#include "check.h"

#define NJOBS 50
#define NWORKERS 4

/* Each worker thread gets its own ctx for its whole lifetime. A job
 * records the thread that ran it on first use and flags a mismatch if a
 * later job on the same ctx runs on a different thread. */
struct worker_ctx {
    int seen;
    pthread_t seen_thread;
    int mismatched;
};

struct run_log {
    pthread_mutex_t mu;
    int ran[NJOBS];
};

struct every_job_ctx {
    struct worker_ctx worker;
    struct run_log *log;
};

static void every_job(int fd, void *ctx_) {
    struct every_job_ctx *ctx = ctx_;
    pthread_t self = pthread_self();
    if (!ctx->worker.seen) {
        ctx->worker.seen = 1;
        ctx->worker.seen_thread = self;
    } else if (!pthread_equal(ctx->worker.seen_thread, self)) {
        ctx->worker.mismatched = 1;
    }

    pthread_mutex_lock(&ctx->log->mu);
    ctx->log->ran[fd]++;
    pthread_mutex_unlock(&ctx->log->mu);
}

static void test_every_job_runs_once_and_ctx_stays_per_worker(void) {
    struct run_log log;
    pthread_mutex_init(&log.mu, NULL);
    for (int i = 0; i < NJOBS; i++) {
        log.ran[i] = 0;
    }

    struct every_job_ctx ctxs[NWORKERS];
    void *ctx_ptrs[NWORKERS];
    for (int i = 0; i < NWORKERS; i++) {
        ctxs[i].worker.seen = 0;
        ctxs[i].worker.mismatched = 0;
        ctxs[i].log = &log;
        ctx_ptrs[i] = &ctxs[i];
    }

    struct pool *p = pool_create(NWORKERS, NJOBS, every_job, ctx_ptrs);
    CHECK(p != NULL);

    for (int i = 0; i < NJOBS; i++) {
        CHECK(pool_try_submit(p, i) == 0);
    }

    /* Shut down right away: some jobs are still queued, not yet run. */
    pool_shutdown(p);

    for (int i = 0; i < NJOBS; i++) {
        CHECK(log.ran[i] == 1);
    }
    for (int i = 0; i < NWORKERS; i++) {
        CHECK(ctxs[i].worker.mismatched == 0);
    }

    pthread_mutex_destroy(&log.mu);
}

/* A job that blocks until the test releases it, so the test can control
 * exactly when the sole worker is busy versus idle. */
struct gate {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int started;
    int release;
};

static void gate_job(int fd, void *ctx_) {
    (void)fd;
    struct gate *g = ctx_;
    pthread_mutex_lock(&g->mu);
    g->started = 1;
    pthread_cond_signal(&g->cv);
    while (!g->release) {
        pthread_cond_wait(&g->cv, &g->mu);
    }
    pthread_mutex_unlock(&g->mu);
}

static void test_queue_full_rejects_without_running(void) {
    struct gate g;
    pthread_mutex_init(&g.mu, NULL);
    pthread_cond_init(&g.cv, NULL);
    g.started = 0;
    g.release = 0;

    void *ctxs[1] = {&g};
    struct pool *p = pool_create(1, 2, gate_job, ctxs);
    CHECK(p != NULL);

    CHECK(pool_try_submit(p, 0) == 0); /* picked up by the one worker */

    pthread_mutex_lock(&g.mu);
    while (!g.started) {
        pthread_cond_wait(&g.cv, &g.mu);
    }
    pthread_mutex_unlock(&g.mu);
    /* the worker is now blocked in gate_job; the queue is empty */

    CHECK(pool_try_submit(p, 1) == 0);  /* queued, count 1 */
    CHECK(pool_try_submit(p, 2) == 0);  /* queued, count 2 == cap */
    CHECK(pool_try_submit(p, 3) == -1); /* full: never queued, never runs */

    pthread_mutex_lock(&g.mu);
    g.release = 1;
    pthread_cond_broadcast(&g.cv);
    pthread_mutex_unlock(&g.mu);

    pool_shutdown(p);

    pthread_mutex_destroy(&g.mu);
    pthread_cond_destroy(&g.cv);
}

static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void unused_job(int fd, void *ctx) {
    (void)fd;
    (void)ctx;
}

static void test_shutdown_of_idle_pool_is_prompt(void) {
    void *ctxs[2] = {NULL, NULL};
    struct pool *p = pool_create(2, 8, unused_job, ctxs);
    CHECK(p != NULL);

    long long start = now_ms();
    pool_shutdown(p);
    long long elapsed = now_ms() - start;

    CHECK(elapsed < 1000);
}

struct sigmask_result {
    int checked;
    int sigint_blocked;
    int sigterm_blocked;
};

static void sigmask_job(int fd, void *ctx_) {
    (void)fd;
    struct sigmask_result *r = ctx_;
    sigset_t mask;
    pthread_sigmask(SIG_BLOCK, NULL, &mask); /* reads the mask without changing it */
    r->sigint_blocked = sigismember(&mask, SIGINT);
    r->sigterm_blocked = sigismember(&mask, SIGTERM);
    r->checked = 1;
}

static void test_workers_start_with_signals_blocked(void) {
    struct sigmask_result r = {0, 0, 0};
    void *ctxs[1] = {&r};
    struct pool *p = pool_create(1, 1, sigmask_job, ctxs);
    CHECK(p != NULL);

    CHECK(pool_try_submit(p, 0) == 0);
    pool_shutdown(p); /* joins the worker, so the job has already run */

    CHECK(r.checked == 1);
    CHECK(r.sigint_blocked != 0);
    CHECK(r.sigterm_blocked != 0);
}

int main(void) {
    test_every_job_runs_once_and_ctx_stays_per_worker();
    test_queue_full_rejects_without_running();
    test_shutdown_of_idle_pool_is_prompt();
    test_workers_start_with_signals_blocked();
    CHECK_EXIT();
}
