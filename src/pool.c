#include "pool.h"

#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>

struct worker_arg {
    struct pool *p;
    size_t index;
};

struct pool {
    pthread_t *threads;
    struct worker_arg *args;
    size_t nthreads;
    size_t nstarted; /* how many of threads[] actually got created */

    void *const *worker_ctx;
    pool_job_fn fn;

    int *queue; /* ring buffer of fds, length cap */
    size_t cap;
    size_t head;
    size_t count;

    pthread_mutex_t mu;
    pthread_cond_t not_empty;
    int stopping;
};

static void *worker_main(void *arg_) {
    struct worker_arg *arg = arg_;
    struct pool *p = arg->p;
    void *ctx = p->worker_ctx[arg->index];

    for (;;) {
        pthread_mutex_lock(&p->mu);
        while (p->count == 0 && !p->stopping) {
            pthread_cond_wait(&p->not_empty, &p->mu);
        }
        if (p->count == 0) { /* stopping, and the queue is drained */
            pthread_mutex_unlock(&p->mu);
            break;
        }
        int fd = p->queue[p->head];
        p->head = (p->head + 1) % p->cap;
        p->count--;
        pthread_mutex_unlock(&p->mu);

        p->fn(fd, ctx);
    }
    return NULL;
}

static void free_pool(struct pool *p) {
    free(p->threads);
    free(p->args);
    free(p->queue);
    free(p);
}

struct pool *pool_create(size_t nthreads, size_t queue_cap, pool_job_fn fn,
                          void *const *worker_ctx) {
    if (nthreads == 0 || queue_cap == 0) {
        return NULL;
    }

    struct pool *p = calloc(1, sizeof(*p));
    if (!p) {
        return NULL;
    }
    p->threads = calloc(nthreads, sizeof(*p->threads));
    p->args = calloc(nthreads, sizeof(*p->args));
    p->queue = calloc(queue_cap, sizeof(*p->queue));
    if (!p->threads || !p->args || !p->queue) {
        free_pool(p);
        return NULL;
    }
    p->nthreads = nthreads;
    p->cap = queue_cap;
    p->worker_ctx = worker_ctx;
    p->fn = fn;

    if (pthread_mutex_init(&p->mu, NULL) != 0) {
        free_pool(p);
        return NULL;
    }
    if (pthread_cond_init(&p->not_empty, NULL) != 0) {
        pthread_mutex_destroy(&p->mu);
        free_pool(p);
        return NULL;
    }

    /* Block every signal for the duration of spawning, so the workers
     * inherit a fully-blocked mask and only the calling thread ever sees
     * one land. */
    sigset_t full_mask, old_mask;
    sigfillset(&full_mask);
    pthread_sigmask(SIG_SETMASK, &full_mask, &old_mask);

    for (size_t i = 0; i < nthreads; i++) {
        p->args[i].p = p;
        p->args[i].index = i;
        if (pthread_create(&p->threads[i], NULL, worker_main, &p->args[i]) != 0) {
            fprintf(stderr, "pool_create: pthread_create failed at worker %zu\n", i);
            pthread_sigmask(SIG_SETMASK, &old_mask, NULL);
            pool_shutdown(p); /* joins the i workers already started, then frees */
            return NULL;
        }
        p->nstarted++;
    }

    pthread_sigmask(SIG_SETMASK, &old_mask, NULL);
    return p;
}

int pool_try_submit(struct pool *p, int fd) {
    pthread_mutex_lock(&p->mu);
    if (p->count == p->cap) {
        pthread_mutex_unlock(&p->mu);
        return -1;
    }
    size_t tail = (p->head + p->count) % p->cap;
    p->queue[tail] = fd;
    p->count++;
    pthread_cond_signal(&p->not_empty);
    pthread_mutex_unlock(&p->mu);
    return 0;
}

void pool_shutdown(struct pool *p) {
    pthread_mutex_lock(&p->mu);
    p->stopping = 1;
    pthread_cond_broadcast(&p->not_empty);
    pthread_mutex_unlock(&p->mu);

    for (size_t i = 0; i < p->nstarted; i++) {
        pthread_join(p->threads[i], NULL);
    }

    pthread_mutex_destroy(&p->mu);
    pthread_cond_destroy(&p->not_empty);
    free_pool(p);
}
