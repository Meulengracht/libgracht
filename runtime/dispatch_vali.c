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
#include "server_private.h"
#include <errno.h>
#include <os/usched/xunit.h>
#include <os/usched/job.h>
#include <stdlib.h>

struct gracht_worker_pool {
    struct gracht_server*  server;
};

int gracht_worker_pool_create(struct gracht_server* server, int numberOfWorkers, struct gracht_worker_pool** poolOut)
{
    struct gracht_worker_pool* pool;
    _CRT_UNUSED(numberOfWorkers);

    pool = malloc(sizeof(struct gracht_worker_pool));
    if (pool == NULL) {
        return -1;
    }

    pool->server = server;

    *poolOut = pool;
    return 0;
}

void gracht_worker_pool_destroy(struct gracht_worker_pool* pool)
{
    if (!pool) {
        return;
    }
    free(pool);
}

static void __handle_message(void* context, void* cancellationToken)
{
    struct gracht_message* message = context;
    _CRT_UNUSED(cancellationToken);
    GRTRACE(GRSTR("__handle_message: handling message"));

    server_invoke_action(message->server, message);
    server_cleanup_message(message->server, message);
}

void gracht_worker_pool_dispatch(struct gracht_worker_pool* pool, struct gracht_message* recvMessage)
{
    if (!pool || !recvMessage) {
        return;
    }

    // The message is the only argument the job needs, as it names its server.
    if (usched_job_queue(__handle_message, recvMessage) != UUID_INVALID) {
        return;
    }

    // No job will handle the request. Its client waits for an answer, and the
    // receive pool has a fixed number of buffers, so neither may be forgotten.
    GRERROR(GRSTR("gracht_worker_pool_dispatch: failed to queue a job for a message"));
    server_report_error(recvMessage, ENOMEM);
    server_cleanup_message(pool->server, recvMessage);
}
