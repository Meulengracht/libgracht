/**
 * Copyright 2019, Philip Meulengracht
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
 * Gracht Server Type Definitions & Structures
 * - This header describes the base server-structure, prototypes
 *   and functionality, refer to the individual things for descriptions
 */

#include <errno.h>
#include "aio.h"
#include "buffer_pool.h"
#include "gatomic.h"
#include "stream_pool_registry.h"
#include "logging.h"
#include "gracht/server.h"
#include "thread_api.h"
#include "rwlock.h"
#include "utils.h"
#include "server_private.h"
#include "hashtable.h"
#include "control.h"
#include <stdlib.h>
#include <string.h>

#define GRACHT_SERVER_MAX_LINKS 4

// The number of buffers in the send pool. One execution unit uses one of them at
// a time, as a send never waits. The rest is room for more units.
#define GRACHT_SERVER_SEND_BUFFERS 8

#define GRACHT_CLIENT_FLAG_STREAM  0x1
#define GRACHT_CLIENT_FLAG_CLEANUP 0x2

struct client_wrapper {
    gracht_conn_t                handle;
    struct gracht_link*          link;
    struct gracht_server_client* client;
};

struct broadcast_context {
    struct gracht_server* server;
    struct gracht_buffer* message;
    unsigned int          flags;
};

struct server_operations {
    void                   (*dispatch)(struct gracht_server*, struct gracht_message*);
    struct gracht_message* (*get_incoming_buffer)(struct gracht_server*, uint32_t streamMessageSize);
    void                   (*put_message)(struct gracht_server*, struct gracht_message*);
};

struct link_table {
    gracht_conn_t       handles[GRACHT_SERVER_MAX_LINKS];
    struct gracht_link* links[GRACHT_SERVER_MAX_LINKS];
};

enum server_state {
    SHUTDOWN,
    RUNNING,
    SHUTDOWN_REQUESTED
};

typedef struct gracht_server {
    // An enum server_state. Any thread can request the shutdown, so the state is
    // atomic, and it only changes through __change_state once the server runs.
    atomic_intptr_t                state;
    struct server_operations*      ops;
    struct gracht_server_callbacks callbacks;
    struct gracht_worker_pool*     worker_pool;
    struct gracht_buffer_pool*     send_pool;
    size_t                         allocation_size;
    size_t                         stream_buffer_size;
    size_t                         stream_buffer_count;
    void*                          recv_buffer;
    struct gracht_buffer_pool*     recv_pool;
    struct gracht_stream_pool_registry stream_send_pools;
    struct gracht_stream_pool_registry stream_recv_pools;
    mtx_t                          stream_pools_lock;
    gracht_handle_t                set_handle;
    int                            set_handle_provided;
    gr_hashtable_t                 protocols;
    struct rwlock                  protocols_lock;
    gr_hashtable_t                 clients;
    struct rwlock                  clients_lock;
    mtx_t                          subscriptions_lock;
    struct link_table              link_table;
} gracht_server_t;

// api we export to generated files
GRACHTAPI int gracht_server_get_buffer(gracht_server_t*, gracht_buffer_t*);
GRACHTAPI int gracht_server_get_stream_buffer(gracht_server_t*, gracht_buffer_t*);
GRACHTAPI int gracht_server_get_stream_buffer_sized(gracht_server_t*, uint32_t, gracht_buffer_t*);
GRACHTAPI int gracht_server_respond(struct gracht_message*, gracht_buffer_t*);
GRACHTAPI int gracht_server_respond_stream(struct gracht_message*, gracht_buffer_t*);
GRACHTAPI int gracht_server_send_event(gracht_server_t*, gracht_conn_t client, gracht_buffer_t*, unsigned int flags);
GRACHTAPI int gracht_server_send_stream_event(gracht_server_t*, gracht_conn_t client, gracht_buffer_t*, unsigned int flags);
GRACHTAPI int gracht_server_broadcast_event(gracht_server_t*, gracht_buffer_t*, unsigned int flags);
GRACHTAPI int gracht_server_broadcast_stream_event(gracht_server_t*, gracht_buffer_t*, unsigned int flags);

static struct gracht_message* get_in_buffer_st(struct gracht_server*, uint32_t);
static void                   put_message_st(struct gracht_server*, struct gracht_message*);
static void                   dispatch_st(struct gracht_server*, struct gracht_message*);

static struct server_operations g_stOperations = {
    dispatch_st,
    get_in_buffer_st,
    put_message_st
};

static struct gracht_message* get_in_buffer_mt(struct gracht_server*, uint32_t);
static void                   put_message_mt(struct gracht_server*, struct gracht_message*);
static void                   dispatch_mt(struct gracht_server*, struct gracht_message*);

static struct server_operations g_mtOperations = {
    dispatch_mt,
    get_in_buffer_mt,
    put_message_mt
};

static void client_destroy(struct gracht_server*, gracht_conn_t);
static int  client_subscribe(struct gracht_server*, struct gracht_server_client*, uint16_t);
static int  client_unsubscribe(struct gracht_server*, struct gracht_server_client*, uint16_t);
static int  client_is_subscribed(struct gracht_server*, struct gracht_server_client*, uint16_t);

static uint64_t client_hash(const void*);
static int      client_cmp(const void*, const void*);
static void     client_enum_destroy(int index, const void* element, void* userContext);
static void     client_enum_broadcast(int index, const void* element, void* userContext);
static int      server_protocol_uses_stream_pool(struct gracht_server*, uint16_t);


static int configure_server(struct gracht_server*, gracht_server_configuration_t*);

static int __is_running(struct gracht_server* server)
{
    return atomic_load(&server->state) == RUNNING;
}

// Moves the server from one state to another in one step. Returns 0 and changes
// nothing when the server is in a different state than from.
static int __change_state(struct gracht_server* server, enum server_state from, enum server_state to)
{
    intptr_t expected = from;
    return atomic_compare_exchange_strong(&server->state, &expected, to);
}

static int server_protocol_uses_stream_pool(struct gracht_server* server, uint16_t protocolId)
{
    struct gracht_protocol* protocol;
    int                     useStream = 0;

    rwlock_r_lock(&server->protocols_lock);
    protocol = gr_hashtable_get(&server->protocols, &(struct gracht_protocol){ .id = protocolId });
    if (protocol && (protocol->flags & GRACHT_PROTOCOL_FLAG_STREAM)) {
        useStream = 1;
    }
    rwlock_r_unlock(&server->protocols_lock);
    return useStream;
}

int gracht_server_create(gracht_server_configuration_t* config, gracht_server_t** serverOut)
{
    gracht_server_t* server;
    int              status;
    int              error;

    if (!config || !serverOut) {
        errno = EINVAL;
        return -1;
    }

    server = malloc(sizeof(gracht_server_t));
    if (!server) {
        errno = ENOMEM;
        return -1;
    }
    memset(server, 0, sizeof(gracht_server_t));
    server->set_handle = GRACHT_HANDLE_INVALID;
    mtx_init(&server->stream_pools_lock, mtx_plain);

    status = configure_server(server, config);
    if (status) {
        // The caller gets the errno of the step that failed. The log and the calls
        // below can change it.
        error = errno;
        GRERROR(GRSTR("gracht_server_start: invalid configuration provided"));

        // The workers know the server, so they stop before anything else is freed.
        // The receive buffers are made in the last step, so there are none here.
        gracht_worker_pool_destroy(server->worker_pool);
        gracht_buffer_pool_destroy(server->send_pool);
        if (server->set_handle != GRACHT_HANDLE_INVALID && !server->set_handle_provided) {
            gracht_aio_destroy(server->set_handle);
        }
        mtx_destroy(&server->stream_pools_lock);
        free(server);
        errno = error;
        return -1;
    }

    // initialize static members of the instance
    rwlock_init(&server->protocols_lock);
    rwlock_init(&server->clients_lock);
    mtx_init(&server->subscriptions_lock, mtx_plain);
    gr_hashtable_construct(&server->protocols, 0, sizeof(struct gracht_protocol), protocol_hash, protocol_cmp);
    gr_hashtable_construct(&server->clients, 0, sizeof(struct client_wrapper), client_hash, client_cmp);

    // everything is set up - update state before registering control protocol
    atomic_store(&server->state, RUNNING);

    gracht_server_register_protocol(server, &gracht_control_server_protocol);

    *serverOut = server;
    return 0;
}

static int configure_server(struct gracht_server* server, gracht_server_configuration_t* configuration)
{
    size_t bufferCount;
    int    status;

    // set the configuration params that are just transfer
    memcpy(&server->callbacks, &configuration->callbacks, sizeof(struct gracht_server_callbacks));

    // handle the aio descriptor
    if (configuration->set_descriptor_provided) {
        server->set_handle          = configuration->set_descriptor;
        server->set_handle_provided = 1;
    } else {
        server->set_handle = gracht_aio_create();
        if (server->set_handle == GRACHT_HANDLE_INVALID) {
            GRERROR(GRSTR("gracht_server: failed to create aio handle"));
            return -1;
        }
    }

    // configure the allocation size, we use the max message size and add
    // 512 bytes for context data
    server->allocation_size = configuration->max_message_size + 512;

    // The workers are not running yet, so a failure here has no thread to stop.
    status = gracht_buffer_pool_create(server->allocation_size, GRACHT_SERVER_SEND_BUFFERS, &server->send_pool);
    if (status) {
        GRERROR(GRSTR("configure_server: failed to create the send buffer pool"));
        return -1;
    }

    // handle the worker count, if the worker count is not provided we do not use
    // the dispatcher, but instead handle single-threaded.
    if (configuration->server_workers > 1) {
        status = gracht_worker_pool_create(server, configuration->server_workers, &server->worker_pool);
        if (status) {
            GRERROR(GRSTR("configure_server: failed to create the worker pool"));
            return -1;
        }
        server->ops = &g_mtOperations;
    } else {
        server->ops = &g_stOperations;
    }

    // handle the max message size override, otherwise we default to our default value.
    if (configuration->server_workers > 1) {
        bufferCount = (size_t)configuration->server_workers * SERVER_MESSAGES_PER_WORKER;
        status      = gracht_buffer_pool_create(server->allocation_size, bufferCount, &server->recv_pool);
        if (status) {
            GRERROR(GRSTR("configure_server: failed to create the receive buffer pool"));
            return -1;
        }
    } else {
        server->recv_buffer = malloc(server->allocation_size);
        if (!server->recv_buffer) {
            GRERROR(GRSTR("configure_server: failed to allocate memory for incoming messages"));
            errno = ENOMEM;
            return -1;
        }
    }

    server->stream_buffer_size = (size_t)(configuration->stream_buffer_size > 0 ?
            configuration->stream_buffer_size : configuration->max_message_size);
    if (!server->stream_buffer_size) {
        server->stream_buffer_size = GRACHT_DEFAULT_MESSAGE_SIZE;
    }
    server->stream_buffer_count = (size_t)(configuration->stream_buffer_count > 0 ? configuration->stream_buffer_count : 8);
    return 0;
}

int gracht_server_add_link(gracht_server_t* server, struct gracht_link* link)
{
    gracht_conn_t connection;
    int           tableIndex;

    if (!server || !link) {
        errno = EINVAL;
        return -1;
    }

    if (!__is_running(server)) {
        errno = EPERM;
        return -1;
    }

    for (tableIndex = 0; tableIndex < GRACHT_SERVER_MAX_LINKS; tableIndex++) {
        if (!server->link_table.links[tableIndex]) {
            break;
        }
    }

    if (tableIndex >= GRACHT_SERVER_MAX_LINKS) {
        GRERROR(GRSTR("gracht_server_add_link: the maximum link count was reached"));
        errno = ENOENT;
        return -1;
    }

    connection = link->ops.server.setup(link, server->set_handle);
    if (connection == GRACHT_CONN_INVALID) {
        GRERROR(GRSTR("gracht_server_add_link: provided link failed setup"));
        return -1;
    }

    server->link_table.handles[tableIndex] = connection;
    server->link_table.links[tableIndex]   = link;
    return 0;
}

static int handle_connection(struct gracht_server* server, struct gracht_link* link)
{
    struct gracht_server_client* client;

    int status = link->ops.server.accept_client(link, server->set_handle, &client);
    if (status) {
        GRERROR(GRSTR("gracht_server: failed to accept client"));
        return status;
    }

    // this is a streaming client, which means we handle them differently if they should
    // unsubscribe to certain protocols. Streaming clients are subscribed to all from start
    client->flags |= GRACHT_CLIENT_FLAG_STREAM;
    client->subscriptions.mode  = GRACHT_SUBSCRIPTION_ALL_BUT_LISTED;
    client->subscriptions.count = 0;
    
    rwlock_w_lock(&server->clients_lock);
    gr_hashtable_set(&server->clients, &(struct client_wrapper) { 
        .handle = client->handle,
        .link = link,
        .client = client
    });
    rwlock_w_unlock(&server->clients_lock);

    // invoke the new client callback at last
    if (server->callbacks.clientConnected) {
        server->callbacks.clientConnected(client->handle);
    }
    return 0;
}

static struct gracht_message* get_in_buffer_st(struct gracht_server* server, uint32_t streamMessageSize)
{
    struct gracht_message*      message;
    struct gracht_buffer_pool*  pool;
    size_t                      requestedSize;

    if (streamMessageSize == 0) {
        message = (struct gracht_message*)server->recv_buffer;
        message->server = server;
        message->index  = (uint32_t)(server->allocation_size - sizeof(*message));
        return message;
    }

    requestedSize = gracht_stream_normalize_buffer_size(
        gracht_codec_size_add(streamMessageSize, 512), 
        gracht_codec_size_add(server->stream_buffer_size, 512)
    );
    
    // acquire a buffer from the stream pool based on the requested size
    mtx_lock(&server->stream_pools_lock);
    pool = gracht_stream_pool_registry_get_or_create(
        &server->stream_recv_pools,
        requestedSize,
        server->stream_buffer_count
    );
    message = pool ? gracht_buffer_pool_acquire(pool) : NULL;
    mtx_unlock(&server->stream_pools_lock);
    
    if (!message) {
        return NULL;
    }
    message->server = server;
    message->index  = (uint32_t)(requestedSize - sizeof(*message));
    return message;
}

static void put_message_st(struct gracht_server* server, struct gracht_message* message)
{
    if (!message || message == server->recv_buffer) {
        return;
    }

    mtx_lock(&server->stream_pools_lock);
    gracht_stream_pool_registry_release(&server->stream_recv_pools, message);
    mtx_unlock(&server->stream_pools_lock);
}

static void dispatch_st(struct gracht_server* server, struct gracht_message* message)
{
    server_invoke_action(server, message);
    server_cleanup_message(server, message);
}

static void dispatch_mt(struct gracht_server* server, struct gracht_message* message)
{
    uint16_t protocol;

    if (message->index > message->size || message->size - message->index < GRACHT_MESSAGE_HEADER_SIZE) {
        server_cleanup_message(server, message);
        return;
    }
    
    // read the protocol from the payload
    protocol = __gracht_read_u16(&message->payload[message->index + MSG_INDEX_SID]);

    // due to the fact that the control protocol modifies state on the server, especially
    // client state - we want to ensure that these methods are run on orchestrator thread.
    if (protocol == 0) {
        server_invoke_action(server, message);
        server_cleanup_message(server, message);
    } else {
        gracht_worker_pool_dispatch(server->worker_pool, message);
    }
}

static struct gracht_message* get_in_buffer_mt(struct gracht_server* server, uint32_t streamMessageSize)
{
    struct gracht_message*     message;
    struct gracht_buffer_pool* pool;
    size_t                     requestedSize;

    if (streamMessageSize == 0) {
        message = gracht_buffer_pool_acquire(server->recv_pool);
        if (!message) {
            return NULL;
        }
        
        message->server = server;
        message->index  = (uint32_t)(server->allocation_size - sizeof(*message));
        return message;
    }

    mtx_lock(&server->stream_pools_lock);
    requestedSize = gracht_stream_normalize_buffer_size(
        gracht_codec_size_add(streamMessageSize, 512),
        gracht_codec_size_add(server->stream_buffer_size, 512)
    );

    pool = gracht_stream_pool_registry_get_or_create(
        &server->stream_recv_pools,
        requestedSize,
        server->stream_buffer_count
    );
    message = pool ? gracht_buffer_pool_acquire(pool) : NULL;
    if (message) {
        message->index = (uint32_t)(requestedSize - sizeof(*message));
    }
    mtx_unlock(&server->stream_pools_lock);
    
    if (!message) {
        return NULL;
    }
    message->server = server;
    return message;
}

static void put_message_mt(struct gracht_server* server, struct gracht_message* message)
{
    server_cleanup_message(server, message);
}

static int handle_packet(struct gracht_server* server, struct gracht_link* link)
{
    struct gracht_message* message;
    int                    status;
    uint32_t               incomingLength = 0;
    uint16_t               protocolId = 0;
    uint32_t               streamMessageSize = 0;
    GRTRACE(GRSTR("handle_packet(conn=%i)"), link->connection);

    if (link->ops.server.peek) {
        status = link->ops.server.peek(link, &incomingLength, &protocolId, GRACHT_MESSAGE_BLOCK);
        if (status) {
            if (errno != ENODATA) {
                GRERROR(GRSTR("handle_packet link->ops.server.peek returned %i"), errno);
            }
            return status;
        }

        if (server_protocol_uses_stream_pool(server, protocolId)) {
            streamMessageSize = incomingLength;
        } else if (incomingLength > (uint32_t)(server->allocation_size - 512)) {
            errno = EMSGSIZE;
            return -1;
        }
    }

    message = server->ops->get_incoming_buffer(server, streamMessageSize);
    if (!message) {
        // The message stays in the link, so the caller can try again when a
        // handler has freed a buffer. This is not logged, as each try would
        // add a line.
        errno = ENOMEM;
        return -1;
    }

    memset(&message->security, 0, sizeof(struct gracht_security_context));
    status = link->ops.server.recv(link, message, GRACHT_MESSAGE_BLOCK);
    if (status) {
        if (errno != ENODATA) {
            GRERROR(GRSTR("handle_packet link->ops.server.recv returned %i"), errno);
        }
        server->ops->put_message(server, message);
        return status;
    }

    server->ops->dispatch(server, message);
    return 0;
}

static struct gracht_link* get_link_by_conn(struct gracht_server* server, gracht_conn_t connection)
{
    for (int i = 0; i < GRACHT_SERVER_MAX_LINKS; i++) {
        if (server->link_table.handles[i] == connection) {
            return server->link_table.links[i];
        }
    }
    return NULL;
}

static int handle_client_event(struct gracht_server* server, gracht_conn_t handle, uint32_t events)
{
    int status;
    GRTRACE(GRSTR("handle_client_event %" F_CONN_T ", 0x%x"), handle, events);

    // Check for control event. On non-passive sockets, control event is the
    // disconnect event.
    if (events & GRACHT_AIO_EVENT_DISCONNECT) {
        client_destroy(server, handle);
    } else if ((events & GRACHT_AIO_EVENT_IN) || !events) {
        struct client_wrapper* entry;

        rwlock_r_lock(&server->clients_lock);
        entry = gr_hashtable_get(&server->clients, &(struct client_wrapper){ .handle = handle });
        while (entry) {
            uint32_t               incomingLength = 0;
            uint16_t               protocolId = 0;
            uint32_t               streamMessageSize = 0;
            struct gracht_message* message;

#ifndef _WIN32
            if (entry->link->ops.server.peek_client) {
                status = entry->link->ops.server.peek_client(entry->client, &incomingLength, &protocolId, 0);
                if (status) {
                    rwlock_r_unlock(&server->clients_lock);

                    if (errno != ENODATA && errno != EAGAIN && errno != EFAULT) {
                        GRERROR(GRSTR("handle_client_event server_object.link->peek_client returned %i"), errno);
                    }

                    if (errno == EFAULT) {
                        GRTRACE(GRSTR("handle_client_event client disconnected, cleaning up"));
                        client_destroy(server, handle);
                    }
                    return 0;
                }

                if (server_protocol_uses_stream_pool(server, protocolId)) {
                    streamMessageSize = incomingLength;
                } else if (incomingLength > (uint32_t)(server->allocation_size - 512)) {
                    rwlock_r_unlock(&server->clients_lock);
                    errno = EMSGSIZE;
                    return -1;
                }
            }
#endif

            message = server->ops->get_incoming_buffer(server, streamMessageSize);
            if (!message) {
                rwlock_r_unlock(&server->clients_lock);
                GRERROR(GRSTR("handle_client_event ran out of receiving buffers"));
                errno = ENOMEM;
                return -1;
            }
            
            memset(&message->security, 0, sizeof(struct gracht_security_context));
            status = entry->link->ops.server.recv_client(entry->client, message, 0);
            if (status) {
                server->ops->put_message(server, message);
                rwlock_r_unlock(&server->clients_lock);

                // silence the three below error codes, those are expected
                if (errno != ENODATA && errno != EAGAIN && errno != EFAULT) {
                    GRERROR(GRSTR("handle_client_event server_object.link->recv_client returned %i"), errno);
                }

                // detect cases of disconnection or transmission failures that are fatal.
                // in these cases we expect the underlying link to specify EFAULT
                if (errno == EFAULT) {
                    GRTRACE(GRSTR("handle_client_event client disconnected, cleaning up"));
                    client_destroy(server, handle);
                }
                return 0;
            }

            server->ops->dispatch(server, message);
        }
        rwlock_r_unlock(&server->clients_lock);
    }
    return 0;
}

static int gracht_server_shutdown(gracht_server_t* server)
{
    int i;
    GRTRACE(GRSTR("gracht_server_shutdown()"));

    // Both callers come here after a shutdown was requested. Only the first of
    // them may free the server.
    if (!__change_state(server, SHUTDOWN_REQUESTED, SHUTDOWN)) {
        errno = EALREADY;
        return -1;
    }
    
    // destroy all our workers
    if (server->worker_pool) {
        gracht_worker_pool_destroy(server->worker_pool);
    }

    // start out by destroying all our clients
    rwlock_w_lock(&server->clients_lock);
    gr_hashtable_enumerate(&server->clients, client_enum_destroy, server);
    rwlock_w_unlock(&server->clients_lock);

    // destroy all our links
    for (i = 0; i < GRACHT_SERVER_MAX_LINKS; i++) {
        if (server->link_table.links[i]) {
            server->link_table.links[i]->ops.server.destroy(server->link_table.links[i], server->set_handle);
            server->link_table.links[i] = NULL;
        }
    }
    
    // destroy the event descriptor
    if (server->set_handle != GRACHT_HANDLE_INVALID && !server->set_handle_provided) {
        gracht_aio_destroy(server->set_handle);
    }

    // destroy all our allocated resources
    gracht_buffer_pool_destroy(server->send_pool);
    if (server->recv_pool) {
        gracht_buffer_pool_destroy(server->recv_pool);
    }

    gracht_stream_pool_registry_destroy(&server->stream_send_pools);
    gracht_stream_pool_registry_destroy(&server->stream_recv_pools);
    
    if (server->recv_buffer) {
        free(server->recv_buffer);
    }

    gr_hashtable_destroy(&server->protocols);
    gr_hashtable_destroy(&server->clients);
    mtx_destroy(&server->stream_pools_lock);
    rwlock_destroy(&server->protocols_lock);
    rwlock_destroy(&server->clients_lock);
    mtx_destroy(&server->subscriptions_lock);
    free(server);
    return 0;
}

void gracht_server_request_shutdown(gracht_server_t* server)
{
    if (!server) {
        errno = EINVAL;
        return;
    }

    if (!__change_state(server, RUNNING, SHUTDOWN_REQUESTED)) {
        errno = EPERM;
    }
}

void server_invoke_action(struct gracht_server* server, struct gracht_message* recvMessage)
{
    gracht_protocol_function_t* function;
    gracht_buffer_t             buffer = { .data = (char*)&recvMessage->payload[0], .index = recvMessage->index, .limit = recvMessage->size, .error = 0 };
    uint32_t                    messageId;
    uint16_t                    protocol;
    uint8_t                     action;

    if (!gracht_codec_reserve(&buffer, GRACHT_MESSAGE_HEADER_SIZE) ||
        GB_MSG_LEN(&buffer) != buffer.limit - buffer.index) {
        errno = EPROTO;
        return;
    }
    
    messageId = GB_MSG_ID(&buffer);
    protocol  = GB_MSG_SID(&buffer);
    action    = GB_MSG_AID(&buffer);
    GRTRACE(GRSTR("server_invoke_action %u: %u/%u"), messageId, protocol, action);

    rwlock_r_lock(&server->protocols_lock);
    function = get_protocol_action(&server->protocols, protocol, action);
    rwlock_r_unlock(&server->protocols_lock);
    if (!function) {
        GRWARNING(GRSTR("server_invoke_action failed to invoke server action"));
        gracht_control_event_error_single(server, recvMessage->client, messageId, ENOENT);
        return;
    }

    // skip the message header when invoking
    buffer.index += GRACHT_MESSAGE_HEADER_SIZE;
    ((server_invoke_t)function->address)(recvMessage, &buffer);
    
    if (buffer.error) {
        gracht_control_event_error_single(
            server,
            recvMessage->client,
            messageId,
            buffer.error
        );
    }
}

void server_cleanup_message(struct gracht_server* server, struct gracht_message* recvMessage)
{
    int isReturned;

    // The receive buffer of a server without workers belongs to no pool.
    if (!server || !recvMessage || recvMessage == server->recv_buffer) {
        return;
    }

    // Most messages come from the receive pool, which needs no lock. It refuses
    // the others. Those come from a stream pool, and the list of these pools can
    // grow while another thread reads it.
    if (gracht_buffer_pool_release(server->recv_pool, recvMessage)) {
        return;
    }

    mtx_lock(&server->stream_pools_lock);
    isReturned = gracht_stream_pool_registry_release(&server->stream_recv_pools, recvMessage);
    mtx_unlock(&server->stream_pools_lock);
    if (!isReturned) {
        GRERROR(GRSTR("server_cleanup_message: message %p belongs to no pool"), (void*)recvMessage);
    }
}

void server_report_error(const struct gracht_message* message, int error)
{
    uint32_t messageId = __gracht_read_u32(&message->payload[message->index + MSG_INDEX_ID]);
    int      status;

    status = gracht_control_event_error_single(message->server, message->client, messageId, error);
    if (status) {
        GRERROR(GRSTR("gracht_server: failed to report error %i of request %u to client %" F_CONN_T ": %i"),
                error, messageId, message->client, errno);
    }
}

int gracht_server_handle_event(gracht_server_t* server, gracht_conn_t handle, unsigned int events)
{
    struct gracht_link* link;
    intptr_t            state;

    if (!server) {
        errno = EINVAL;
        return -1;
    }

    // assert current state, and cleanup if state is request shutdown
    state = atomic_load(&server->state);
    if (state != RUNNING) {
        if (state == SHUTDOWN_REQUESTED) {
            gracht_server_shutdown(server);
        }
        errno = EPIPE;
        return -1;
    }

    link = get_link_by_conn(server, handle);
    if (!link) {
        return handle_client_event(server, handle, events);
    }

    if (link->type == gracht_link_stream_based) {
        return handle_connection(server, link);
    }
    else if (link->type == gracht_link_packet_based) {
        return handle_packet(server, link);
    }
    return -1;
}

int gracht_server_main_loop(gracht_server_t* server)
{
    gracht_aio_event_t events[32];
    int                i;

    if (!server) {
        errno = EINVAL;
        return -1;
    }

    if (!__is_running(server)) {
        errno = EPERM;
        return -1;
    }

    GRTRACE(GRSTR("gracht_server: started..."));
    while (__is_running(server)) {
        GRTRACE(GRSTR("gracht_server: waiting for events..."));
        int num_events = gracht_io_wait(server->set_handle, &events[0], 32);
        GRTRACE(GRSTR("gracht_server: %i events received!"), num_events);
        for (i = 0; i < num_events; i++) {
            gracht_conn_t handle = gracht_aio_event_handle(&events[i]);
            uint32_t      flags  = gracht_aio_event_events(&events[i]);

            GRTRACE(GRSTR("gracht_server: event %u from %" F_CONN_T), flags, handle);
            if (gracht_server_handle_event(server, handle, flags) == -1 && errno == EPIPE) {
                // server has been shutdown by the handle_event
                return 0;
            }
        }
    }

    return gracht_server_shutdown(server);
}

int gracht_server_get_buffer(gracht_server_t* server, gracht_buffer_t* buffer)
{
    void* data;
    if (!server) {
        errno = EINVAL;
        return -1;
    }

    // When every buffer of the pool is in use, this message gets one of its own.
    // __release_send_buffer frees it.
    data = gracht_buffer_pool_acquire(server->send_pool);
    if (!data) {
        data = malloc(server->allocation_size);
        if (!data) {
            errno = ENOMEM;
            return -1;
        }
    }

    // this should always return a safe buffer to use for the request
    buffer->data  = data;
    buffer->index = 0;
    buffer->limit = (uint32_t)server->allocation_size;
    buffer->error = 0;
    return 0;
}

int gracht_server_get_stream_buffer(gracht_server_t* server, gracht_buffer_t* buffer)
{
    return gracht_server_get_stream_buffer_sized(server, 0, buffer);
}

int gracht_server_get_stream_buffer_sized(gracht_server_t* server, uint32_t requiredSize, gracht_buffer_t* buffer)
{
    struct gracht_buffer_pool* pool;
    size_t                     normalizedSize;

    if (!server || !buffer) {
        errno = EINVAL;
        return -1;
    }

    normalizedSize = gracht_stream_normalize_buffer_size(
        requiredSize,
        server->stream_buffer_size
    );
    if (!normalizedSize || normalizedSize > UINT32_MAX) {
        errno = EOVERFLOW;
        return -1;
    }
    
    mtx_lock(&server->stream_pools_lock);
    pool = gracht_stream_pool_registry_get_or_create(
        &server->stream_send_pools,
        normalizedSize,
        server->stream_buffer_count
    );
    if (pool) {
        buffer->data = gracht_buffer_pool_acquire(pool);
    } else {
        buffer->data = NULL;
    }
    mtx_unlock(&server->stream_pools_lock);
    
    if (!buffer->data) {
        errno = ENOMEM;
        return -1;
    }

    buffer->index = 0;
    buffer->limit = (uint32_t)normalizedSize;
    buffer->error = 0;
    return 0;
}

// Returns a buffer after a send or in place of one. This keeps errno, as the callers
// report the error of the send with it, and free can change it.
static void __release_send_buffer(gracht_server_t* server, void* data, int stream)
{
    int error = errno;

    if (stream) {
        mtx_lock(&server->stream_pools_lock);
        gracht_stream_pool_registry_release(&server->stream_send_pools, data);
        mtx_unlock(&server->stream_pools_lock);
    } else if (!gracht_buffer_pool_release(server->send_pool, data)) {
        if (gracht_buffer_pool_owns(server->send_pool, data)) {
            GRERROR(GRSTR("gracht_server: %p is not the start of a send buffer"), data);
        } else {
            // The pool was empty, so gracht_server_get_buffer allocated this one.
            free(data);
        }
    }
    errno = error;
}

static int __server_respond(struct gracht_message* messageContext, gracht_buffer_t* message, int stream)
{
    struct client_wrapper* entry;
    int                    status;
    GRTRACE(GRSTR("gracht_server_respond()"));

    if (!messageContext || !message) {
        GRERROR(GRSTR("gracht_server: null message or context"));
        errno = EINVAL;
        return -1;
    }

    if (message->error || message->index < GRACHT_MESSAGE_HEADER_SIZE || message->index > message->limit) {
        int error = message->error ? message->error : EMSGSIZE;
        __release_send_buffer(messageContext->server, message->data, stream);
        errno = error;
        return -1;
    }
    
    __gracht_write_u32(&message->data[MSG_INDEX_ID], __gracht_read_u32(&messageContext->payload[messageContext->index]));
    __gracht_write_u32(&message->data[MSG_INDEX_LEN], message->index);

    rwlock_r_lock(&messageContext->server->clients_lock);
    entry = gr_hashtable_get(&messageContext->server->clients, &(struct client_wrapper){ .handle = messageContext->client });
    if (!entry) {
        struct gracht_link* link;

        rwlock_r_unlock(&messageContext->server->clients_lock);
        link = get_link_by_conn(messageContext->server, messageContext->link);
        if (!link) {
            errno = ENODEV;
            __release_send_buffer(messageContext->server, message->data, stream);
            return -1;
        }
        status = link->ops.server.send(link, messageContext, message);
    } else {
        status = entry->link->ops.server.send_client(entry->client, message, GRACHT_MESSAGE_BLOCK);
        rwlock_r_unlock(&messageContext->server->clients_lock);
    }

    __release_send_buffer(messageContext->server, message->data, stream);
    return status;
}

int gracht_server_respond(struct gracht_message* messageContext, gracht_buffer_t* message)
{
    return __server_respond(messageContext, message, 0);
}

int gracht_server_respond_stream(struct gracht_message* messageContext, gracht_buffer_t* message)
{
    return __server_respond(messageContext, message, 1);
}

static int __server_send_event(gracht_server_t* server, gracht_conn_t client, gracht_buffer_t* message, unsigned int flags, int stream)
{
    struct client_wrapper* clientEntry;
    int                    status;
    GRTRACE(GRSTR("gracht_server_send_event()"));

    if (!server || !message) {
        errno = EINVAL;
        return -1;
    }

    if (message->error || message->index < GRACHT_MESSAGE_HEADER_SIZE || message->index > message->limit) {
        int error = message->error ? message->error : EMSGSIZE;
        __release_send_buffer(server, message->data, stream);
        errno = error;
        return -1;
    }
    __gracht_write_u32(&message->data[MSG_INDEX_LEN], message->index);

    rwlock_r_lock(&server->clients_lock);
    clientEntry = gr_hashtable_get(&server->clients, &(struct client_wrapper){ .handle = client });
    if (!clientEntry) {
        rwlock_r_unlock(&server->clients_lock);
        errno = ENOENT;
        __release_send_buffer(server, message->data, stream);
        return -1;
    }

    // When sending target specific events - we do not care about subscriptions
    status = clientEntry->link->ops.server.send_client(clientEntry->client, message, flags);
    rwlock_r_unlock(&server->clients_lock);

    __release_send_buffer(server, message->data, stream);
    return status;
}

int gracht_server_send_event(gracht_server_t* server, gracht_conn_t client, gracht_buffer_t* message, unsigned int flags)
{
    return __server_send_event(server, client, message, flags, 0);
}

int gracht_server_send_stream_event(gracht_server_t* server, gracht_conn_t client, gracht_buffer_t* message, unsigned int flags)
{
    return __server_send_event(server, client, message, flags, 1);
}

static int __server_broadcast_event(gracht_server_t* server, gracht_buffer_t* message, unsigned int flags, int stream)
{
    struct broadcast_context context = {
        .server  = server,
        .message = message,
        .flags   = flags
    };

    if (!server || !message) {
        errno = EINVAL;
        return -1;
    }

    if (message->error || message->index < GRACHT_MESSAGE_HEADER_SIZE || message->index > message->limit) {
        int error = message->error ? message->error : EMSGSIZE;
        __release_send_buffer(server, message->data, stream);
        errno = error;
        return -1;
    }
    __gracht_write_u32(&message->data[MSG_INDEX_LEN], message->index);

    rwlock_r_lock(&server->clients_lock);
    gr_hashtable_enumerate(&server->clients, client_enum_broadcast, &context);
    rwlock_r_unlock(&server->clients_lock);

    __release_send_buffer(server, message->data, stream);
    return 0;
}

int gracht_server_broadcast_event(gracht_server_t* server, gracht_buffer_t* message, unsigned int flags)
{
    return __server_broadcast_event(server, message, flags, 0);
}

int gracht_server_broadcast_stream_event(gracht_server_t* server, gracht_buffer_t* message, unsigned int flags)
{
    return __server_broadcast_event(server, message, flags, 1);
}

int gracht_server_register_protocol(gracht_server_t* server, gracht_protocol_t* protocol)
{
    if (!server || !protocol) {
        errno = EINVAL;
        return -1;
    }
    
    if (!__is_running(server)) {
        errno = EPERM;
        return -1;
    }

    rwlock_w_lock(&server->protocols_lock);
    if (gr_hashtable_get(&server->protocols, protocol)) {
        rwlock_w_unlock(&server->protocols_lock);
        errno = EEXIST;
        return -1;
    }
    gr_hashtable_set(&server->protocols, protocol);
    rwlock_w_unlock(&server->protocols_lock);
    return 0;
}

void gracht_server_unregister_protocol(gracht_server_t* server, gracht_protocol_t* protocol)
{
    if (!server || !protocol) {
        errno = EINVAL;
        return;
    }

    if (!__is_running(server)) {
        errno = EPERM;
        return;
    }
    
    rwlock_w_lock(&server->protocols_lock);
    gr_hashtable_remove(&server->protocols, protocol);
    rwlock_w_unlock(&server->protocols_lock);
}

gracht_handle_t gracht_server_get_aio_handle(gracht_server_t* server)
{
    if (!server) {
        errno = EINVAL;
        return GRACHT_HANDLE_INVALID;
    }

    if (!__is_running(server)) {
        errno = EPERM;
        return GRACHT_HANDLE_INVALID;
    }

    return server->set_handle;
}

void gracht_server_defer_message(struct gracht_message* in, struct gracht_message* out)
{
    if (!in || !out) {
        return;
    }

    memcpy(out, in, GRACHT_MESSAGE_DEFERRABLE_SIZE(in));
}

#if defined(MOLLENOS)

const struct gracht_security_context* gracht_server_get_security_context(const struct gracht_message* request)
{
    if (request == NULL || request->security.source == GRACHT_SECURITY_NONE ||
        request->security.principal == 0) {
        return NULL;
    }
    return &request->security;
}
#elif defined(_WIN32)
const struct gracht_security_context* gracht_server_get_security_context(const struct gracht_message* request)
{
    (void)request;
    // not supported yet
    return NULL;
}
#else
const struct gracht_security_context* gracht_server_get_security_context(const struct gracht_message* request)
{
    if (request == NULL || request->security.source == GRACHT_SECURITY_NONE) {
        return NULL;
    }
    return &request->security;
}
#endif

// Client helpers
static void client_destroy(struct gracht_server* server, gracht_conn_t client)
{
    struct client_wrapper* entry;

    if (server->callbacks.clientDisconnected) {
        server->callbacks.clientDisconnected(client);
    }

    rwlock_w_lock(&server->clients_lock);
    entry = gr_hashtable_remove(&server->clients, &(struct client_wrapper){ .handle = client });
    if (entry) {
        entry->link->ops.server.destroy_client(entry->client, server->set_handle);
    }
    rwlock_w_unlock(&server->clients_lock);
}

// Client subscription helpers. The control protocol changes a client's
// subscriptions and broadcasts read them, possibly on different threads. Both
// only hold the clients lock for reading, so the subscriptions have their own
// lock. Always take the clients lock first, then the subscriptions lock.
static int __find_listed_protocol(const struct gracht_client_subscriptions* subscriptions, uint16_t id)
{
    int i;

    for (i = 0; i < subscriptions->count; i++) {
        if (subscriptions->protocols[i] == id) {
            return i;
        }
    }
    return -1;
}

// Adds a protocol to the list. Fails with ENOSPC when the list is full.
static int __list_protocol(struct gracht_client_subscriptions* subscriptions, uint16_t id)
{
    if (__find_listed_protocol(subscriptions, id) >= 0) {
        return 0;
    }

    if (subscriptions->count == GRACHT_CLIENT_MAX_SUBSCRIPTIONS) {
        errno = ENOSPC;
        return -1;
    }

    subscriptions->protocols[subscriptions->count++] = id;
    return 0;
}

static void __unlist_protocol(struct gracht_client_subscriptions* subscriptions, uint16_t id)
{
    int index = __find_listed_protocol(subscriptions, id);
    if (index < 0) {
        return;
    }

    // The order of the list does not matter, so fill the gap with the last entry.
    subscriptions->protocols[index] = subscriptions->protocols[--subscriptions->count];
}

// Changes the mode of the list. The listed protocols mean the opposite in the
// other mode, so the list is emptied.
static void __reset_subscriptions(struct gracht_client_subscriptions* subscriptions, enum gracht_subscription_mode mode)
{
    subscriptions->mode  = mode;
    subscriptions->count = 0;
}

static int client_subscribe(struct gracht_server* server, struct gracht_server_client* client, uint16_t id)
{
    struct gracht_client_subscriptions* subscriptions = &client->subscriptions;
    int                                 status = 0;

    mtx_lock(&server->subscriptions_lock);
    if (id == GRACHT_PROTOCOL_ID_ALL) {
        __reset_subscriptions(subscriptions, GRACHT_SUBSCRIPTION_ALL_BUT_LISTED);
    } else if (subscriptions->mode == GRACHT_SUBSCRIPTION_LISTED) {
        status = __list_protocol(subscriptions, id);
    } else {
        __unlist_protocol(subscriptions, id);
    }
    mtx_unlock(&server->subscriptions_lock);
    return status;
}

static int client_unsubscribe(struct gracht_server* server, struct gracht_server_client* client, uint16_t id)
{
    struct gracht_client_subscriptions* subscriptions = &client->subscriptions;
    int                                 status = 0;

    mtx_lock(&server->subscriptions_lock);
    if (id == GRACHT_PROTOCOL_ID_ALL) {
        __reset_subscriptions(subscriptions, GRACHT_SUBSCRIPTION_LISTED);
    } else if (subscriptions->mode == GRACHT_SUBSCRIPTION_LISTED) {
        __unlist_protocol(subscriptions, id);
    } else {
        status = __list_protocol(subscriptions, id);
    }
    mtx_unlock(&server->subscriptions_lock);
    return status;
}

static int client_is_subscribed(struct gracht_server* server, struct gracht_server_client* client, uint16_t id)
{
    struct gracht_client_subscriptions* subscriptions = &client->subscriptions;
    int                                 listed;
    int                                 subscribed;

    mtx_lock(&server->subscriptions_lock);
    listed = __find_listed_protocol(subscriptions, id) >= 0;
    if (subscriptions->mode == GRACHT_SUBSCRIPTION_LISTED) {
        subscribed = listed;
    } else {
        subscribed = !listed;
    }
    mtx_unlock(&server->subscriptions_lock);
    return subscribed;
}

// Tells a client that its subscribe or unsubscribe request could not be stored.
// These requests carry no response, so the control protocol's error event is
// the only way the client can learn about it.
static void __report_subscription_failure(const struct gracht_message* message, uint16_t protocol, int error)
{
    GRERROR(GRSTR("gracht_server: failed to change subscription of client %" F_CONN_T " for protocol %u: %i"),
            message->client, protocol, error);
    server_report_error(message, error);
}

// Server control protocol implementation
int gracht_server_register_client(const struct gracht_message* message)
{
    struct client_wrapper  newEntry;
    struct client_wrapper* entry;
    gracht_server_t*       server;
    int                    status;

    // Validate the input message and ensure it has an associated server.
    if (!message || !message->server) { 
        errno = EINVAL;
        return -1;
    }

    server = message->server;

    // Stream dispatch already holds a read lock. Existing senders must not
    // upgrade it to a write lock merely to subscribe/register again.
    rwlock_r_lock(&server->clients_lock);
    entry = gr_hashtable_get(&server->clients,
        &(struct client_wrapper){ .handle = message->client });
    if (entry) {
        entry->client->flags &= ~GRACHT_CLIENT_FLAG_CLEANUP;
        rwlock_r_unlock(&server->clients_lock);
        return 0;
    }
    rwlock_r_unlock(&server->clients_lock);

    // Recheck after acquiring the write lock: another executor may have
    // registered this packet sender while we changed lock modes.
    rwlock_w_lock(&server->clients_lock);
    entry = gr_hashtable_get(
        &server->clients,
        &(struct client_wrapper){
            .handle = message->client 
        }
    );
    if (entry) {
        // If a client entry already exists, 
        // clear the cleanup flag and return success.
        entry->client->flags &= ~GRACHT_CLIENT_FLAG_CLEANUP;
        rwlock_w_unlock(&server->clients_lock);
        return 0;
    }

    // Retrieve the link the connection belongs to and check if
    // we need to invoke the create_client callback.
    newEntry.link = get_link_by_conn(server, message->link);
    if (!newEntry.link || !newEntry.link->ops.server.create_client) {
        rwlock_w_unlock(&server->clients_lock);
        errno = EINVAL; return -1;
    }

    status = newEntry.link->ops.server.create_client(
        newEntry.link,
        (struct gracht_message*)message, 
        &newEntry.client
    );
    if (status) {
        rwlock_w_unlock(&server->clients_lock);
        return -1;
    }

    newEntry.handle = message->client;
    
    // Hashtable growth can fail. Check insertion before reporting a routable
    // client; the new link object must not leak on that path.
    errno = 0;
    if (gr_hashtable_set(&server->clients, &newEntry) == NULL && errno == ENOMEM) {
        newEntry.link->ops.server.destroy_client(newEntry.client, server->set_handle);
        rwlock_w_unlock(&server->clients_lock);
        return -1;
    }
    rwlock_w_unlock(&server->clients_lock);
    
    // Client was inserted and is now considered connected, 
    // invoke the clientConnected callback if it is set.
    if (server->callbacks.clientConnected) {
        server->callbacks.clientConnected(message->client);
    }
    return 0;
}

void gracht_control_subscribe_invocation(const struct gracht_message* message, const uint16_t protocol)
{
    struct client_wrapper* entry;
    int                    status = 0;
    int                    error = 0;

    // Ensure the client is registered before subscribing to a protocol.
    if (gracht_server_register_client(message)) {
        return;
    }
    
    rwlock_r_lock(&message->server->clients_lock);
    entry = gr_hashtable_get(
        &message->server->clients,
        &(struct client_wrapper){ 
            .handle = message->client 
        }
    );
    if (entry) {
        // Subscribe the client to the specified protocol.
        status = client_subscribe(message->server, entry->client, protocol);
        if (status) {
            error = errno;
        }
    }
    rwlock_r_unlock(&message->server->clients_lock);

    if (status) {
        __report_subscription_failure(message, protocol, error);
    }
}

void gracht_control_unsubscribe_invocation(const struct gracht_message* message, const uint16_t protocol)
{
    struct client_wrapper* entry;
    int                    cleanup = 0;
    int                    status;
    int                    error = 0;
    
    rwlock_r_lock(&message->server->clients_lock);
    entry = gr_hashtable_get(&message->server->clients, &(struct client_wrapper){ .handle = message->client });
    if (!entry) {
        rwlock_r_unlock(&message->server->clients_lock);
        return;
    }

    status = client_unsubscribe(message->server, entry->client, protocol);
    if (status) {
        error = errno;
    }
    
    // cleanup the client if we unsubscribe, but do not do it from here as the client
    // structure will be reffered later on
    if (protocol == GRACHT_PROTOCOL_ID_ALL) {
        if (!(entry->client->flags & GRACHT_CLIENT_FLAG_STREAM)) {
            entry->client->flags |= GRACHT_CLIENT_FLAG_CLEANUP; // this flag is not needed
            cleanup = 1;
        }
    }
    rwlock_r_unlock(&message->server->clients_lock);

    if (status) {
        __report_subscription_failure(message, protocol, error);
    }

    // when receiving unsubscribe events on connection-less links we must check
    // after handling messages whether a client has been marked for cleanup
    // in this case we do not hold the lock and can therefore actually take the write-lock
    if (cleanup) {
        client_destroy(message->server, message->client);
    }
}

static uint64_t client_hash(const void* element)
{
    const struct client_wrapper* client = element;
    return (uint64_t)client->handle;
}

static int client_cmp(const void* element1, const void* element2)
{
    const struct client_wrapper* client1 = element1;
    const struct client_wrapper* client2 = element2;
    return client1->handle == client2->handle ? 0 : 1;
}

static void client_enum_broadcast(int index, const void* element, void* userContext)
{
    const struct client_wrapper* entry   = element;
    struct broadcast_context*    context = userContext;
    uint16_t                     protocol = GB_MSG_SID_0(context->message);
    GRTRACE(GRSTR("client_enum_broadcast()"));
    (void)index;

    if (client_is_subscribed(context->server, entry->client, protocol)) {
        entry->link->ops.server.send_client(entry->client, context->message, context->flags);
    }
}

static void client_enum_destroy(int index, const void* element, void* userContext)
{
    const struct client_wrapper* entry  = element;
    struct gracht_server*        server = userContext;
    (void)index;
    (void)userContext;
    entry->link->ops.server.destroy_client(entry->client, server->set_handle);
}
