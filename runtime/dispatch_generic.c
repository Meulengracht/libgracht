/**
 * Copyright 2021, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ? , either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 *
 *
 * Gracht Server Dispatcher
 */

#include "logging.h"
#include "thread_api.h"
#include "queue.h"
#include "server_private.h"
#include <errno.h>
#include <stdlib.h>

enum gracht_worker_pool_state {
    WORKER_POOL_RUNNING,
    WORKER_POOL_SHUTDOWN_REQUESTED
};

struct gracht_worker_pool {
    struct gracht_server*         server;
    thrd_t*                       workers;
    int                           worker_count; // the workers that were started
    mtx_t                         sync_object;  // protects messages and state
    cnd_t                         signal;       // a message was queued, or the state has changed
    struct gr_queue               messages;     // the received messages that wait for a worker
    enum gracht_worker_pool_state state;
};

static int worker_dowork(void*);

// Creates the pool without a worker.
static struct gracht_worker_pool* __create_pool(struct gracht_server* server, int numberOfWorkers)
{
    struct gracht_worker_pool* pool;

    pool = malloc(sizeof(struct gracht_worker_pool));
    if (!pool) {
        errno = ENOMEM;
        return NULL;
    }

    pool->server       = server;
    pool->worker_count = 0;
    pool->state        = WORKER_POOL_RUNNING;
    pool->workers      = malloc(sizeof(thrd_t) * numberOfWorkers);
    if (!pool->workers) {
        errno = ENOMEM;
        goto free_pool;
    }

    // Every message of the receive pool fits at the same time, as that pool has as
    // many buffers. Only messages from the stream pools can find the queue full.
    if (gr_queue_construct(&pool->messages, (unsigned int)numberOfWorkers * SERVER_MESSAGES_PER_WORKER)) {
        goto free_workers;
    }

    if (mtx_init(&pool->sync_object, mtx_plain) != thrd_success) {
        errno = ENOMEM;
        goto free_messages;
    }

    if (cnd_init(&pool->signal) != thrd_success) {
        errno = ENOMEM;
        goto destroy_lock;
    }
    return pool;

destroy_lock:
    mtx_destroy(&pool->sync_object);
free_messages:
    gr_queue_destroy(&pool->messages);
free_workers:
    free(pool->workers);
free_pool:
    free(pool);
    return NULL;
}

int gracht_worker_pool_create(struct gracht_server* server, int numberOfWorkers, struct gracht_worker_pool** poolOut)
{
    struct gracht_worker_pool* pool;

    if (!poolOut || numberOfWorkers <= 0) {
        errno = EINVAL;
        return -1;
    }

    pool = __create_pool(server, numberOfWorkers);
    if (!pool) {
        GRERROR(GRSTR("gracht_worker_pool_create: failed to create the pool: %i"), errno);
        return -1;
    }

    while (pool->worker_count < numberOfWorkers) {
        if (thrd_create(&pool->workers[pool->worker_count], worker_dowork, pool) != thrd_success) {
            GRERROR(GRSTR("gracht_worker_pool_create: failed to start worker %i of %i"),
                    pool->worker_count + 1, numberOfWorkers);

            // This stops the workers that were started.
            gracht_worker_pool_destroy(pool);
            errno = EAGAIN;
            return -1;
        }
        pool->worker_count++;
    }

    *poolOut = pool;
    return 0;
}

void gracht_worker_pool_destroy(struct gracht_worker_pool* pool)
{
    struct gracht_message* message;
    int                    i;

    if (!pool) {
        return;
    }

    mtx_lock(&pool->sync_object);
    pool->state = WORKER_POOL_SHUTDOWN_REQUESTED;
    cnd_broadcast(&pool->signal);
    mtx_unlock(&pool->sync_object);

    // wait for the workers, each finishes the message it handles
    for (i = 0; i < pool->worker_count; i++) {
        if (thrd_join(pool->workers[i], NULL) != thrd_success) {
            GRERROR(GRSTR("gracht_worker_pool_destroy: failed to wait for worker %i"), i + 1);
        }
    }

    // No other thread uses the pool any more. The messages that are left are
    // returned and not handled.
    message = gr_queue_dequeue(&pool->messages);
    while (message) {
        server_cleanup_message(pool->server, message);
        message = gr_queue_dequeue(&pool->messages);
    }

    // cleanup resources
    cnd_destroy(&pool->signal);
    mtx_destroy(&pool->sync_object);
    gr_queue_destroy(&pool->messages);
    free(pool->workers);
    free(pool);
}

void gracht_worker_pool_dispatch(struct gracht_worker_pool* pool, struct gracht_message* recvMessage)
{
    int status;

    if (!pool || !recvMessage) {
        return;
    }

    mtx_lock(&pool->sync_object);
    status = gr_queue_enqueue(&pool->messages, recvMessage);
    mtx_unlock(&pool->sync_object);
    if (!status) {
        cnd_signal(&pool->signal);
        return;
    }

    // The queue is full, so no worker will handle the request. Its client waits for
    // an answer, and its pool has a fixed number of buffers, so neither may be
    // forgotten.
    GRERROR(GRSTR("gracht_worker_pool_dispatch: no room in the queue for a message"));
    server_report_error(recvMessage, EBUSY);
    server_cleanup_message(pool->server, recvMessage);
}

static int worker_dowork(void* context)
{
    struct gracht_worker_pool* pool = context;
    struct gracht_message*     message;
    GRTRACE(GRSTR("worker_dowork: running"));

    // The lock is held from each check to the wait, so no request and no message
    // is missed in between. A wake can come without either of them.
    mtx_lock(&pool->sync_object);
    while (pool->state != WORKER_POOL_SHUTDOWN_REQUESTED) {
        message = gr_queue_dequeue(&pool->messages);
        if (!message) {
            cnd_wait(&pool->signal, &pool->sync_object);
            continue;
        }
        mtx_unlock(&pool->sync_object);

        GRTRACE(GRSTR("worker_dowork: handling message"));
        server_invoke_action(pool->server, message);
        server_cleanup_message(pool->server, message);
        mtx_lock(&pool->sync_object);
    }
    mtx_unlock(&pool->sync_object);
    GRTRACE(GRSTR("worker_dowork: shutting down"));
    return 0;
}
