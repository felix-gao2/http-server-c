#ifndef POOL_H
#define POOL_H

#include <stddef.h>

struct pool;

/* Called by a worker thread for every fd it dequeues. `worker_ctx` is
 * that thread's own context, fixed for its lifetime -- e.g. its own
 * database connection. The job owns `fd` and must close it. */
typedef void (*pool_job_fn)(int fd, void *worker_ctx);

/* Creates `nthreads` worker threads sharing a queue of up to `queue_cap`
 * pending fds. worker_ctx[i] is handed to every job thread i runs, for
 * the life of the pool; the array itself (and what it points to) must
 * outlive the pool. Returns NULL on failure (after printing why to
 * stderr); no threads are left running in that case. */
struct pool *pool_create(size_t nthreads, size_t queue_cap, pool_job_fn fn,
                          void *const *worker_ctx);

/* Queues fd for a worker to handle. Returns 0 if queued, -1 if the queue
 * is full -- the caller still owns fd and must do something with it
 * (e.g. send a 503 and close it), since pool_try_submit never touches it
 * on failure. */
int pool_try_submit(struct pool *p, int fd);

/* Stops taking new work, lets every worker finish the fd it's already
 * running plus anything still queued, joins every worker thread, then
 * frees the pool. */
void pool_shutdown(struct pool *p);

#endif
