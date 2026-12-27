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
 * Gracht Client Type Definitions & Structures
 * - This header describes the base client-structure, prototypes
 *   and functionality, refer to the individual things for descriptions
 */

#include <errno.h>
#include "gracht/client.h"
#include "client_private.h"
#include "buffer_pool.h"
#include "stream_pool_registry.h"
#include "hashtable.h"
#include "logging.h"
#include "thread_api.h"
#include "control.h"
#include "utils.h"
#include <stdbool.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>

// Memory requirements of the client
// On sending:
// 1 shared buffer.
// On recieving:
// N+M buffers. One for each event received and for each call in air

struct gracht_message_awaiter {
    uint32_t      id;
    unsigned int  flags;
    cnd_t         event;
    mtx_t         mutex;
    int           current_count;
    int           count;
};

struct gracht_message_awaiter_entry {
    uint32_t                       id;
    struct gracht_message_awaiter* awaiter;
};

// A protocol registered with the client, and the event table its events are
// delivered to. The protocol is the first member, so protocol_hash and
// protocol_cmp work on these entries.
struct gracht_client_protocol {
    gracht_protocol_t protocol;
    const void*       events;
};

// descriptor | message | params
struct gracht_message_descriptor {
    uint32_t        id;
    uint16_t        protocol_id;
    uint8_t         action_id;
    int             status;
    uint32_t        awaiter_id;
    int             stream_buffer;
    uint32_t        response_buffer_size;
    gracht_buffer_t buffer;
};

typedef struct gracht_client {
    gracht_conn_t        iod;
    uint32_t             current_message_id;
    uint32_t             current_awaiter_id;
    struct gracht_link*  link;
    struct gracht_buffer_pool* recv_pool;
    int                  max_message_size;
    uint32_t             recv_message_size;
    size_t               stream_buffer_size;
    size_t               stream_buffer_count;
    void*                send_buffer;
    mtx_t                send_buffer_lock;
    int                  free_send_buffer;
    mtx_t                stream_pools_lock;
    struct gracht_stream_pool_registry stream_send_pools;
    struct gracht_stream_pool_registry stream_recv_pools;
    void*                context;
    gr_hashtable_t       protocols;
    mtx_t                protocols_lock;
    gr_hashtable_t       messages;
    mtx_t                messages_lock;
    gr_hashtable_t       awaiters;
    mtx_t                awaiters_lock;
    mtx_t                wait_lock;
} gracht_client_t;

#define MESSAGE_STATUS_EXECUTED(status) (status == GRACHT_MESSAGE_ERROR || status == GRACHT_MESSAGE_COMPLETED)

// api we export to generated files
GRACHTAPI int gracht_client_get_buffer(gracht_client_t*, gracht_buffer_t*);
GRACHTAPI int gracht_client_get_stream_buffer(gracht_client_t*, gracht_buffer_t*);
GRACHTAPI int gracht_client_get_stream_buffer_sized(gracht_client_t*, uint32_t, gracht_buffer_t*);
GRACHTAPI int gracht_client_get_status_buffer(gracht_client_t*, struct gracht_message_context*, gracht_buffer_t*);
GRACHTAPI int gracht_client_status_finalize(gracht_client_t* client, struct gracht_buffer*);
GRACHTAPI int gracht_client_invoke(gracht_client_t*, struct gracht_message_context*, gracht_buffer_t*);
GRACHTAPI int gracht_client_invoke_stream(gracht_client_t*, struct gracht_message_context*, gracht_buffer_t*);
GRACHTAPI int gracht_client_invoke_stream_sized(gracht_client_t*, struct gracht_message_context*, gracht_buffer_t*, uint32_t);

// static methods
static uint32_t get_message_id(gracht_client_t*);
static uint32_t get_awaiter_id(gracht_client_t*);
static void     mark_awaiters(gracht_client_t*, uint32_t);
static uint64_t message_hash(const void* element);
static int      message_cmp(const void* element1, const void* element2);
static uint64_t awaiter_hash(const void* element);
static int      awaiter_cmp(const void* element1, const void* element2);
static int      protocol_uses_stream_pool(gracht_client_t*, uint16_t);

static int __add_message(
    gracht_client_t*                   client,
    struct gracht_message_context*     context,
    const gracht_buffer_t*             request,
    int                                streamBuffer,
    uint32_t                           responseBufferSize)
{
    struct gracht_message_descriptor entry = { 0 };
    if (context == NULL) {
        errno = EINVAL;
        return -1;
    }

    entry.id = context->message_id;
    entry.protocol_id = GB_MSG_SID_0(request);
    entry.action_id = GB_MSG_AID_0(request);
    entry.status = GRACHT_MESSAGE_INPROGRESS;
    entry.stream_buffer = streamBuffer;
    entry.response_buffer_size = responseBufferSize;

    mtx_lock(&client->messages_lock);
    gr_hashtable_set(&client->messages, &entry);
    mtx_unlock(&client->messages_lock);
    return 0;
}

static void __remove_message(
        gracht_client_t*                   client,
        struct gracht_message_context*     context)
{
    if (context == NULL) {
        return;
    }

    mtx_lock(&client->messages_lock);
    gr_hashtable_remove(&client->messages,
                     &(struct gracht_message_descriptor) {
        .id = context->message_id
    });
    mtx_unlock(&client->messages_lock);
}

static int protocol_uses_stream_pool(gracht_client_t* client, uint16_t protocolId)
{
    struct gracht_client_protocol* entry;
    int                            usesStreamPool;

    mtx_lock(&client->protocols_lock);
    entry = gr_hashtable_get(&client->protocols, &(struct gracht_client_protocol){ .protocol.id = protocolId });
    usesStreamPool = entry && (entry->protocol.flags & GRACHT_PROTOCOL_FLAG_STREAM);
    mtx_unlock(&client->protocols_lock);
    return usesStreamPool;
}

// allocated => list_header, message_id, output_buffer
static int gracht_client_invoke_internal(
    gracht_client_t*               client,
    struct gracht_message_context* context,
    struct gracht_buffer*          message,
    int                            streamBuffer,
    uint32_t                       responseBufferSize)
{
    uint32_t messageID;
    int      status;

    if (streamBuffer) {
        GRTRACE(GRSTR("gracht_client_invoke_stream()"));
    } else {
        GRTRACE(GRSTR("gracht_client_invoke()"));
    }
    
    if (!client || !message) {
        errno = EINVAL;
        return -1;
    }
    
    if (message->error || message->index < GRACHT_MESSAGE_HEADER_SIZE || message->index > message->limit) {
        errno = message->error ? message->error : EMSGSIZE;
        status = -1;
        goto release;
    }

    // fill in some message details
    messageID = get_message_id(client);
    __gracht_write_u32(&message->data[MSG_INDEX_ID], messageID);
    __gracht_write_u32(&message->data[MSG_INDEX_LEN], message->index);

    // store a copy of the message id if the context was provided.
    if (context) {
        context->message_id = messageID;
    }
    
    // require intermediate buffer for sync operations
    if (MESSAGE_FLAG_TYPE(GB_MSG_FLG_0(message)) == MESSAGE_FLAG_SYNC) {
        status = __add_message(client, context, message, streamBuffer, responseBufferSize);
        if (status) {
            goto release;
        }
    }

    status = client->link->ops.client.send(client->link, message, context);
    if (status) {
        __remove_message(client, context);
    }

release:
    if (streamBuffer) {
        if (message->data) {
            mtx_lock(&client->stream_pools_lock);
            gracht_stream_pool_registry_release(&client->stream_send_pools, message->data);
            mtx_unlock(&client->stream_pools_lock);
        }
    } else {
        mtx_unlock(&client->send_buffer_lock);
    }
    return status;
}

int gracht_client_invoke(
        gracht_client_t*               client,
        struct gracht_message_context* context,
        struct gracht_buffer*          message)
{
    return gracht_client_invoke_internal(client, context, message, 0, 0);
}

int gracht_client_invoke_stream(
        gracht_client_t*               client,
        struct gracht_message_context* context,
        struct gracht_buffer*          message)
{
    return gracht_client_invoke_internal(client, context, message, 1, 0);
}

int gracht_client_invoke_stream_sized(
        gracht_client_t*               client,
        struct gracht_message_context* context,
        struct gracht_buffer*          message,
        uint32_t                       responseBufferSize)
{
    return gracht_client_invoke_internal(client, context, message, 1, responseBufferSize);
}

// Delivers an event to the event table its protocol was registered with.
static int __invoke_action(gracht_client_t* client, struct gracht_buffer* message)
{
    struct gracht_client_protocol* entry;
    client_invoke_t                function = NULL;
    const void*                    events = NULL;
    uint16_t                       protocol = GB_MSG_SID(message);
    uint8_t                        action   = GB_MSG_AID(message);
    GRTRACE(GRSTR("__invoke_action()"));

    // Copy what the call needs and release the lock before the call, so the
    // event handler can register and unregister protocols.
    mtx_lock(&client->protocols_lock);
    entry = gr_hashtable_get(&client->protocols, &(struct gracht_client_protocol){ .protocol.id = protocol });
    if (entry) {
        for (int i = 0; i < entry->protocol.num_functions; i++) {
            if (entry->protocol.functions[i].id == action) {
                function = (client_invoke_t)entry->protocol.functions[i].address;
                events = entry->events;
                break;
            }
        }
    }
    mtx_unlock(&client->protocols_lock);

    if (!function) {
        GRERROR(GRSTR("[gracht] [client] event %u:%u is not registered"), protocol, action);
        errno = ENOTSUP;
        return -1;
    }

    message->index += GRACHT_MESSAGE_HEADER_SIZE;
    function(client, message, events, client->context);
    if (message->error) {
        errno = message->error;
        return -1;
    }
    return 0;
}

static int __handle_response(
        gracht_client_t*      client,
        struct gracht_buffer* buffer)
{
    struct gracht_message_descriptor* descriptor;
    uint32_t                          awaiterID;
    GRTRACE(GRSTR("__handle_response()"));

    mtx_lock(&client->messages_lock);
    descriptor = gr_hashtable_get(
            &client->messages,
            &(struct gracht_message_descriptor) {
                .id = GB_MSG_ID(buffer)
            }
    );
    if (!descriptor) {
        mtx_unlock(&client->messages_lock);
        // Late responses are possible after a result has already been consumed.
        // The caller still owns this receive buffer and must release it.
        errno = ENOENT;
        return -1;
    }
    if (descriptor->protocol_id != GB_MSG_SID(buffer) ||
        descriptor->action_id != GB_MSG_AID(buffer)) {
        mtx_unlock(&client->messages_lock);
        // A matching message ID does not make a different response schema safe
        // to decode. Keep the original operation pending for its actual reply.
        errno = EPROTO;
        return -1;
    }
    if (descriptor->status != GRACHT_MESSAGE_INPROGRESS) {
        mtx_unlock(&client->messages_lock);
        // First terminal result wins. Replacing it would leak its receive buffer
        // and could notify an awaiter more than once for the same operation.
        errno = EALREADY;
        return -1;
    }

    // copy data over to message, but increase index, so it skips the meta-data
    descriptor->buffer = *buffer;
    descriptor->buffer.index = buffer->index + GRACHT_MESSAGE_HEADER_SIZE;
    descriptor->status = GRACHT_MESSAGE_COMPLETED;
    awaiterID = descriptor->awaiter_id;
    mtx_unlock(&client->messages_lock);

    // iterate awaiters and mark those that contain this message
    mark_awaiters(client, awaiterID);
    return 0;
}

static void* __acquire_stream_recv_buffer(gracht_client_t* client, uint32_t messageSize, uint32_t* outSize)
{
    size_t                     requestedSize;
    struct gracht_buffer_pool* pool;
    void*                      data = NULL;

    requestedSize = gracht_stream_normalize_buffer_size(messageSize, client->stream_buffer_size);
    if (!requestedSize) {
        return NULL;
    }

    if (requestedSize > UINT32_MAX - client->link->ops.client.msg_header_size) {
        errno = EOVERFLOW;
        return NULL;
    }
    requestedSize += client->link->ops.client.msg_header_size;

    mtx_lock(&client->stream_pools_lock);
    pool = gracht_stream_pool_registry_get_or_create(&client->stream_recv_pools, requestedSize, client->stream_buffer_count);
    if (pool) {
        data = gracht_buffer_pool_acquire(pool);
        if (!data) {
            errno = ENOMEM;
        }
    }
    mtx_unlock(&client->stream_pools_lock);
    *outSize = (uint32_t)requestedSize;
    return data;
}

// Takes wait_lock, which lets one thread at a time read from the link. Without
// GRACHT_MESSAGE_BLOCK the call fails with EBUSY when another thread holds it.
// With GRACHT_MESSAGE_BLOCK the call waits for it, until the deadline when one
// is given, and fails with ETIMEDOUT when the deadline passes.
static int __lock_link(
        gracht_client_t*       client,
        unsigned int           flags,
        const struct timespec* deadline)
{
    int status;

    if (mtx_trylock(&client->wait_lock) == thrd_success) {
        return 0;
    }

    if (!(flags & GRACHT_MESSAGE_BLOCK)) {
        errno = EBUSY;
        return -1;
    }

    if (deadline) {
        status = gracht_mtx_timedlock(&client->wait_lock, deadline);
    } else {
        status = mtx_lock(&client->wait_lock);
    }

    if (status == thrd_success) {
        return 0;
    }
    errno = status == thrd_timedout ? ETIMEDOUT : EIO;
    return -1;
}

// Reads one message from the link and handles it. The caller holds wait_lock,
// which is released as soon as the message has been read. streamBuffer and
// expectedStreamSize describe the response the caller waits for, if any.
// messageIdOut receives the id of a handled response, or 0 for anything else.
// receiveFailed is set to 1 when the call failed before the link delivered a
// message (no buffer, or a failed peek or receive), and to 0 otherwise. A message
// that was received but then dropped (bad header, late or duplicate response,
// failing event) leaves it at 0. The synchronous await uses this to tell a dead
// link from a dropped message.
static int __receive_message(
        gracht_client_t*       client,
        int                    streamBuffer,
        uint32_t               expectedStreamSize,
        unsigned int           flags,
        const struct timespec* deadline,
        uint32_t*              messageIdOut,
        int*                   receiveFailed)
{
    struct gracht_buffer buffer = { 0 };
    uint8_t              messageFlags;
    int                  status;

    *messageIdOut = 0;
    *receiveFailed = 0;

    // initialize buffer, after this point NO returning, only jump to exit
    if (client->link->ops.client.peek) {
        uint32_t incomingLength;
        uint16_t protocolId;

        status = client->link->ops.client.peek(client->link, &incomingLength, &protocolId, flags, deadline);
        if (status) {
            mtx_unlock(&client->wait_lock);
            *receiveFailed = 1;
            goto exit;
        }

        if (!streamBuffer) {
            streamBuffer = protocol_uses_stream_pool(client, protocolId);
        }
        if (streamBuffer) {
            buffer.data = __acquire_stream_recv_buffer(client, incomingLength, &buffer.index);
        } else {
            if (incomingLength > (uint32_t)client->max_message_size) {
                mtx_unlock(&client->wait_lock);
                errno = EMSGSIZE;
                status = -1;
                *receiveFailed = 1;
                goto exit;
            }
            buffer.data = gracht_buffer_pool_acquire(client->recv_pool);
            buffer.index = client->recv_message_size;
        }
    } else {
        if (streamBuffer) {
            buffer.data = __acquire_stream_recv_buffer(client, expectedStreamSize, &buffer.index);
        } else {
            buffer.data = gracht_buffer_pool_acquire(client->recv_pool);
            buffer.index = client->recv_message_size;
        }
    }

    if (!buffer.data) {
        mtx_unlock(&client->wait_lock);
        if (!streamBuffer) {
            // out of memory for regular receive buffer
            errno = ENOMEM;
        }
        status = -1;
        *receiveFailed = 1;
        goto exit;
    }

    status = client->link->ops.client.recv(client->link, &buffer, flags, deadline);
    mtx_unlock(&client->wait_lock);
    if (status) {
        // In case of any recieving errors we must exit immediately
        *receiveFailed = 1;
        goto exit;
    }

    buffer.error = 0;
    if (!gracht_codec_reserve(&buffer, GRACHT_MESSAGE_HEADER_SIZE) ||
        GB_MSG_LEN(&buffer) != buffer.limit - buffer.index) {
        errno = EPROTO;
        status = -1;
        goto exit;
    }
    messageFlags = GB_MSG_FLG(&buffer);

    GRTRACE(GRSTR("[gracht] [client] message received %u - %u:%u"),
            messageFlags, GB_MSG_SID(&buffer), GB_MSG_AID(&buffer));
    if (MESSAGE_FLAG_TYPE(messageFlags) == MESSAGE_FLAG_EVENT) {
        status = __invoke_action(client, &buffer);
    } else if (MESSAGE_FLAG_TYPE(messageFlags) == MESSAGE_FLAG_RESPONSE) {
        status = __handle_response(client, &buffer);
        if (status) {
            // Rejected/late responses never transfer ownership to a descriptor.
            // Release this buffer before returning to the application's pump.
            goto exit;
        }

        *messageIdOut = GB_MSG_ID(&buffer);

        // zero the buffer pointer, so it does not get freed, freeing is now handled by
        // the awaiter
        buffer.data = NULL;
    }

exit:
    if (buffer.data) {
        if (streamBuffer) {
            mtx_lock(&client->stream_pools_lock);
            gracht_stream_pool_registry_release(&client->stream_recv_pools, buffer.data);
            mtx_unlock(&client->stream_pools_lock);
        } else {
            gracht_buffer_pool_release(client->recv_pool, buffer.data);
        }
    }
    return status;
}

// Receives and handles messages. Without a context it handles one message. With a
// context it keeps reading until the response for that context has been handled,
// an event was handled, or the receive fails. receiveFailed is described at
// __receive_message.
static int __wait_message(
        gracht_client_t*               client,
        struct gracht_message_context* context,
        unsigned int                   flags,
        const struct timespec*         deadline,
        int*                           receiveFailed)
{
    int      streamBuffer = 0;
    uint32_t expectedStreamSize = 0;
    uint32_t messageId;
    int      status;
    GRTRACE(GRSTR("gracht_client_wait_message()"));

    *receiveFailed = 0;

    if (!client) {
        errno = EINVAL;
        return -1;
    }

    for (;;) {
        // Only one thread can read from the link at a time. The others queue up
        // here and wait for the thread that reads right now.
        if (__lock_link(client, flags, deadline)) {
            // EBUSY only means that another thread reads the link right now.
            *receiveFailed = errno != EBUSY;
            return -1;
        }

        // Check the status while holding wait_lock. The thread that read the link
        // before us may already have handled the response we wait for, and the
        // link would then have nothing more for us.
        if (context) {
            struct gracht_message_descriptor* descriptor;

            mtx_lock(&client->messages_lock);
            descriptor = gr_hashtable_get(
                    &client->messages,
                    &(struct gracht_message_descriptor) {
                            .id = context->message_id
                    }
            );
            if (!descriptor) {
                mtx_unlock(&client->messages_lock);
                mtx_unlock(&client->wait_lock);
                errno = ENOENT;
                return -1;
            }
            streamBuffer = descriptor->stream_buffer;
            expectedStreamSize = descriptor->response_buffer_size;
            if (descriptor->status != GRACHT_MESSAGE_INPROGRESS) {
                mtx_unlock(&client->messages_lock);
                mtx_unlock(&client->wait_lock);
                return 0;
            }
            mtx_unlock(&client->messages_lock);
        }

        status = __receive_message(client, streamBuffer, expectedStreamSize, flags, deadline,
                                   &messageId, receiveFailed);

        // With a context the caller waits for one response. Keep reading when
        // the response that was handled belongs to another request.
        if (context && messageId != 0 && messageId != context->message_id) {
            continue;
        }
        return status;
    }
}

int gracht_client_wait_message(
        gracht_client_t*               client,
        struct gracht_message_context* context,
        unsigned int                   flags)
{
    int receiveFailed;
    return __wait_message(client, context, flags, NULL, &receiveFailed);
}

static struct gracht_message_awaiter* __awaiter_new(
        gracht_client_t* client,
        unsigned int     flags,
        int              contextCount)
{
    struct gracht_message_awaiter* awaiter;

    awaiter = malloc(sizeof(struct gracht_message_awaiter));
    if (!awaiter) {
        return NULL;
    }

    awaiter->id            = get_awaiter_id(client);
    awaiter->flags         = flags;
    awaiter->count         = contextCount;
    awaiter->current_count = 0;
    cnd_init(&awaiter->event);
    mtx_init(&awaiter->mutex, mtx_plain);
    return awaiter;
}

static inline void __await_add(
        gracht_client_t*               client,
        struct gracht_message_awaiter* awaiter)
{
    mtx_lock(&client->awaiters_lock);
    gr_hashtable_set(&client->awaiters, &(struct gracht_message_awaiter_entry) {
        .id = awaiter->id,
        .awaiter = awaiter
    });
    mtx_unlock(&client->awaiters_lock);
}

static inline void __await_remove(
        gracht_client_t*               client,
        struct gracht_message_awaiter* awaiter)
{
    mtx_lock(&client->awaiters_lock);
    gr_hashtable_remove(&client->awaiters, &(struct gracht_message_awaiter_entry) {
            .id = awaiter->id
    });
    mtx_unlock(&client->awaiters_lock);
}

// Returns whether the awaiter must keep waiting. An ALL wait ends when every message
// is done, an ANY wait when one of them is.
static int __is_awaiter_pending(
    struct gracht_message_awaiter* awaiter,
    unsigned int                    flags)
{
    if (flags & GRACHT_AWAIT_ALL) {
        return awaiter->current_count < awaiter->count;
    } else {
        return awaiter->current_count == 0;
    }
}

// The synchronous wait: the caller pumps the link itself until the awaiter is done,
// which follows the same GRACHT_AWAIT_ALL/ANY rule as the async wait. Returns 0 when
// the wait is done, and -1 with the errno of the link when the link could not deliver
// a message, or ETIMEDOUT when the deadline passed. Trying again would then spin on
// the same failure, or block for ever on a link that is gone. The messages stay
// pending, so the caller can await them again, read their status or abandon them.
static inline int __await_loop(
        gracht_client_t*                client,
        struct gracht_message_context** contexts,
        struct gracht_message_awaiter*  awaiter,
        const struct timespec*          deadline)
{
    uint32_t messageId;
    int      receiveFailed;
    int      status;

    for (;;) {
        if (__lock_link(client, GRACHT_MESSAGE_BLOCK, deadline)) {
            return -1;
        }

        // Count the awaited messages that are done while holding wait_lock. The
        // thread that read the link before us may have handled our responses, and
        // the link would then have nothing more for us.
        mtx_lock(&client->messages_lock);
        awaiter->current_count = 0;
        for (int i = 0; i < awaiter->count; i++) {
            struct gracht_message_descriptor* descriptor = gr_hashtable_get(
                    &client->messages,
                    &(struct gracht_message_descriptor) {
                            .id = contexts[i]->message_id
                    }
            );
            if (descriptor == NULL || MESSAGE_STATUS_EXECUTED(descriptor->status)) {
                awaiter->current_count++;
            }
        }
        mtx_unlock(&client->messages_lock);

        if (!__is_awaiter_pending(awaiter, awaiter->flags)) {
            mtx_unlock(&client->wait_lock);
            return 0;
        }

        // A message that was received but dropped (a late or duplicate response, a
        // response with the wrong schema, a failing event) does not end the wait.
        status = __receive_message(client, 0, 0, GRACHT_MESSAGE_BLOCK, deadline, &messageId, &receiveFailed);
        if (status && receiveFailed) {
            return -1;
        }
    }
}

// The async wait: another thread pumps the link and signals the awaiter. Returns 0
// when the wait is done, and -1 with errno ETIMEDOUT when the deadline passed.
static int __await_signal(
        struct gracht_message_awaiter* awaiter,
        const struct timespec*         deadline)
{
    int status = 0;

    mtx_lock(&awaiter->mutex);
    // A response may arrive after registration but before this lock is acquired.
    while (__is_awaiter_pending(awaiter, awaiter->flags)) {
        if (!deadline) {
            cnd_wait(&awaiter->event, &awaiter->mutex);
        } else if (gracht_cnd_timedwait(&awaiter->event, &awaiter->mutex, deadline) == thrd_timedout) {
            // A response may have arrived together with the timeout.
            if (__is_awaiter_pending(awaiter, awaiter->flags)) {
                errno = ETIMEDOUT;
                status = -1;
            }
            break;
        }
    }
    mtx_unlock(&awaiter->mutex);
    return status;
}

// A descriptor holds the id of the awaiter that waits on it, and gracht_client_abandon
// refuses to remove a descriptor while that id is set. The link must end when the
// awaiter stops waiting, however the wait ended (an answer, an error, or the first of
// several messages for an ANY wait), so the caller can abandon the message afterwards.
// A descriptor that a later awaiter has linked to itself keeps that link.
static void __await_unlink(
        gracht_client_t*                client,
        struct gracht_message_context** contexts,
        struct gracht_message_awaiter*  awaiter)
{
    mtx_lock(&client->messages_lock);
    for (int i = 0; i < awaiter->count; i++) {
        struct gracht_message_descriptor* descriptor = gr_hashtable_get(
                &client->messages,
                &(struct gracht_message_descriptor) {
                        .id = contexts[i]->message_id
                }
        );
        if (descriptor && descriptor->awaiter_id == awaiter->id) {
            descriptor->awaiter_id = 0;
        }
    }
    mtx_unlock(&client->messages_lock);
}

// Waits for the messages as described at gracht_client_await_multiple. A NULL
// deadline waits without a time limit.
static int __await_multiple(
        gracht_client_t*                client,
        struct gracht_message_context** contexts,
        int                             contextCount,
        unsigned int                    flags,
        const struct timespec*          deadline)
{
    struct gracht_message_awaiter* awaiter;
    int                            i;
    bool                           bail;
    int                            status = 0;
    int                            error = 0;
    GRTRACE(GRSTR("gracht_client_await_multiple()"));
    
    if (!client || !contexts || !contextCount) {
        errno = EINVAL;
        return -1;
    }

    // create the awaiter
    awaiter = __awaiter_new(client, flags, contextCount);
    if (awaiter == NULL) {
        return -1;
    }

    // first step is to get a status of all messages we are awaiting
    mtx_lock(&client->messages_lock);
    for (i = 0; i < contextCount; i++) {
        struct gracht_message_descriptor* descriptor = gr_hashtable_get(
                &client->messages,
                &(struct gracht_message_descriptor) {
                    .id = contexts[i]->message_id
                }
        );
        if (!descriptor) {
            // we were waiting for a non-existant message, in theory it could
            // have dissappeared?
            awaiter->current_count++;
            continue;
        }

        descriptor->awaiter_id = awaiter->id;
        if (MESSAGE_STATUS_EXECUTED(descriptor->status)) {
            awaiter->current_count++;
        }
    }

    // calculate here whether we can bail early, so we can skip time
    // not adding the awaiter
    bail = !__is_awaiter_pending(awaiter, flags);

    // add the awaiter while we hold the message lock to avoid a data-race
    // between those
    if (!bail) {
        __await_add(client, awaiter);
    }
    mtx_unlock(&client->messages_lock);

    // early bail?
    if (bail) {
        goto cleanup;
    }
    
    // in async bail mode we expect another thread to do the event pumping,
    // and thus we should just use the awaiter. Otherwise we are a single threaded
    // application (maybe) and we should also handle the pumping of messages.
    if (flags & GRACHT_AWAIT_ASYNC) {
        status = __await_signal(awaiter, deadline);
    } else {
        status = __await_loop(client, contexts, awaiter, deadline);
    }
    error = errno;
    __await_remove(client, awaiter);

cleanup:
    // the wait is over, so the messages no longer belong to this awaiter. This
    // runs after __await_remove, so a response that still finds the awaiter id
    // in a descriptor finds no awaiter to mark.
    __await_unlink(client, contexts, awaiter);

    // cleanup the awaiter
    cnd_destroy(&awaiter->event);
    mtx_destroy(&awaiter->mutex);
    free(awaiter);
    if (status) {
        // keep the errno of the failed wait for the caller
        errno = error;
    }
    return status;
}

// Turns a timeout into an absolute deadline on GRACHT_DEADLINE_BASE, which stays
// the same however often a wait loops. Fails with EIO when the clock cannot be read.
static int __deadline_from_timeout(uint32_t timeoutMs, struct timespec* deadline)
{
    if (timespec_get(deadline, GRACHT_DEADLINE_BASE) != GRACHT_DEADLINE_BASE) {
        errno = EIO;
        return -1;
    }

    deadline->tv_sec += timeoutMs / 1000;
    deadline->tv_nsec += (long)(timeoutMs % 1000) * 1000000;
    if (deadline->tv_nsec >= 1000000000) {
        deadline->tv_sec++;
        deadline->tv_nsec -= 1000000000;
    }
    return 0;
}

int gracht_client_await_multiple(
        gracht_client_t*                client,
        struct gracht_message_context** contexts,
        int                             contextCount,
        unsigned int                    flags)
{
    return __await_multiple(client, contexts, contextCount, flags, NULL);
}

int gracht_client_await_multiple_timeout(
        gracht_client_t*                client,
        struct gracht_message_context** contexts,
        int                             contextCount,
        unsigned int                    flags,
        uint32_t                        timeoutMs)
{
    struct timespec deadline;

    if (timeoutMs == 0) {
        return __await_multiple(client, contexts, contextCount, flags, NULL);
    }

    if (__deadline_from_timeout(timeoutMs, &deadline)) {
        return -1;
    }
    return __await_multiple(client, contexts, contextCount, flags, &deadline);
}

int gracht_client_await(gracht_client_t* client, struct gracht_message_context* context, unsigned int flags)
{
    GRTRACE(GRSTR("gracht_client_await()"));
    return gracht_client_await_multiple(client, &context, 1, flags);
}

int gracht_client_await_timeout(
        gracht_client_t*               client,
        struct gracht_message_context* context,
        unsigned int                   flags,
        uint32_t                       timeoutMs)
{
    GRTRACE(GRSTR("gracht_client_await_timeout()"));
    return gracht_client_await_multiple_timeout(client, &context, 1, flags, timeoutMs);
}

int gracht_client_get_buffer(gracht_client_t* client, gracht_buffer_t* buffer)
{
    GRTRACE(GRSTR("gracht_client_get_buffer()"));
    if (!client) {
        return -1;
    }

    mtx_lock(&client->send_buffer_lock);
    buffer->data = client->send_buffer;
    buffer->index = 0;
    buffer->limit = (uint32_t)client->max_message_size;
    buffer->error = 0;
    return 0;
}

int gracht_client_get_stream_buffer(gracht_client_t* client, gracht_buffer_t* buffer)
{
    return gracht_client_get_stream_buffer_sized(client, 0, buffer);
}

int gracht_client_get_stream_buffer_sized(gracht_client_t* client, uint32_t requiredSize, gracht_buffer_t* buffer)
{
    struct gracht_buffer_pool* pool;
    size_t                     normalizedSize;

    GRTRACE(GRSTR("gracht_client_get_stream_buffer()"));
    if (!client || !buffer) {
        errno = EINVAL;
        return -1;
    }

    normalizedSize = gracht_stream_normalize_buffer_size(requiredSize, client->stream_buffer_size);
    if (!normalizedSize || normalizedSize > UINT32_MAX) {
        errno = EOVERFLOW;
        return -1;
    }
    mtx_lock(&client->stream_pools_lock);
    pool = gracht_stream_pool_registry_get_or_create(&client->stream_send_pools, normalizedSize, client->stream_buffer_count);
    if (pool) {
        buffer->data = gracht_buffer_pool_acquire(pool);
    } else {
        buffer->data = NULL;
    }
    mtx_unlock(&client->stream_pools_lock);
    if (!buffer->data) {
        errno = ENOMEM;
        return -1;
    }

    buffer->index = 0;
    buffer->limit = (uint32_t)normalizedSize;
    buffer->error = 0;
    return 0;
}

int gracht_client_abandon(gracht_client_t* client, struct gracht_message_context* context)
{
    struct gracht_message_descriptor* descriptor;
    gracht_buffer_t buffer;
    if (!client || !context) { errno = EINVAL; return -1; }
    mtx_lock(&client->messages_lock);
    descriptor = gr_hashtable_get(&client->messages,
            &(struct gracht_message_descriptor){ .id = context->message_id });
    if (!descriptor || descriptor->awaiter_id) {
        errno = descriptor ? EBUSY : ENOENT;
        mtx_unlock(&client->messages_lock);
        return -1;
    }
    buffer = descriptor->buffer;
    gr_hashtable_remove(&client->messages,
            &(struct gracht_message_descriptor){ .id = context->message_id });
    mtx_unlock(&client->messages_lock);
    return gracht_client_status_finalize(client, &buffer);
}

int gracht_client_get_status(gracht_client_t* client, struct gracht_message_context* context)
{
    struct gracht_message_descriptor* descriptor;
    int status;

    if (!client || !context) {
        errno = EINVAL;
        return -1;
    }
    mtx_lock(&client->messages_lock);
    descriptor = gr_hashtable_get(&client->messages,
            &(struct gracht_message_descriptor){ .id = context->message_id });
    status = descriptor ? descriptor->status : GRACHT_MESSAGE_ERROR;
    if (!descriptor) {
        errno = ENOENT;
    } else if (status == GRACHT_MESSAGE_ERROR) {
        errno = EIO;
    }
    mtx_unlock(&client->messages_lock);
    return status;
}

int gracht_client_get_status_buffer(
        gracht_client_t*               client,
        struct gracht_message_context* context,
        struct gracht_buffer*          buffer)
{
    struct gracht_message_descriptor* descriptor;
    struct gracht_message_descriptor  completed;
    int                               status;
    GRTRACE(GRSTR("gracht_client_get_status_buffer()"));
    
    if (!client || !context || !buffer) {
        errno = EINVAL;
        return -1;
    }
    
    // Inspection must not consume a pending request. Generated result helpers
    // are also used by nonblocking executors, which may call them repeatedly
    // between event-pump turns. Transfer a buffer only for a terminal result.
    mtx_lock(&client->messages_lock);
    descriptor = gr_hashtable_get(
            &client->messages,
            &(struct gracht_message_descriptor) {
                    .id = context->message_id
            }
    );
    if (!descriptor) {
        mtx_unlock(&client->messages_lock);
        errno = ENOENT;
        return -1;
    }
    
    status = descriptor->status;
    if (status == GRACHT_MESSAGE_INPROGRESS) {
        memset(buffer, 0, sizeof(*buffer));
        mtx_unlock(&client->messages_lock);
        return status;
    }

    // Hashtable storage may move on a concurrent insertion/removal. Snapshot the
    // terminal descriptor while locked; never dereference it after unlocking.
    completed = *descriptor;
    gr_hashtable_remove(&client->messages, &completed);
    *buffer = completed.buffer;
    mtx_unlock(&client->messages_lock);

    // immediately cleanup the buffer if an error has ocurred
    if (status == GRACHT_MESSAGE_ERROR && completed.buffer.data) {
        if (completed.stream_buffer) {
            mtx_lock(&client->stream_pools_lock);
            gracht_stream_pool_registry_release(&client->stream_recv_pools, completed.buffer.data);
            mtx_unlock(&client->stream_pools_lock);
        } else {
            gracht_buffer_pool_release(client->recv_pool, completed.buffer.data);
        }
        // No ownership is handed to callers on an error result.
        memset(buffer, 0, sizeof(*buffer));
    }
    return status;
}

int gracht_client_status_finalize(gracht_client_t* client, struct gracht_buffer* buffer)
{
    int isReturned;
    GRTRACE(GRSTR("gracht_client_status_finalize()"));
    
    if (!client || !buffer) {
        errno = EINVAL;
        return -1;
    }

    // Most answers come from the receive pool, which needs no lock. It refuses
    // the others. Those come from a stream pool, and the list of these pools can
    // grow while another thread reads it.
    if (!buffer->data || gracht_buffer_pool_release(client->recv_pool, buffer->data)) {
        return 0;
    }

    mtx_lock(&client->stream_pools_lock);
    isReturned = gracht_stream_pool_registry_release(&client->stream_recv_pools, buffer->data);
    mtx_unlock(&client->stream_pools_lock);
    if (!isReturned) {
        GRERROR(GRSTR("gracht_client: answer %p belongs to no pool"), (void*)buffer->data);
    }
    return 0;
}

int gracht_client_create(gracht_client_configuration_t* config, gracht_client_t** clientOut)
{
    gracht_client_t* client;
    int              status;
    size_t           poolSize;
    size_t           bufferCount;
    
    if (!config || !config->link || !clientOut) {
        GRERROR(GRSTR("[gracht] [client] config or config link was null"));
        errno = EINVAL;
        return -1;
    }
    
    client = (gracht_client_t*)malloc(sizeof(gracht_client_t));
    if (!client) {
        GRERROR(GRSTR("gracht_client: failed to allocate memory for client data"));
        errno = ENOMEM;
        return -1;
    }
    
    memset(client, 0, sizeof(gracht_client_t));
    mtx_init(&client->send_buffer_lock, mtx_plain);
    mtx_init(&client->wait_lock, mtx_plain);
    mtx_init(&client->messages_lock, mtx_plain);
    mtx_init(&client->awaiters_lock, mtx_plain);
    mtx_init(&client->stream_pools_lock, mtx_plain);
    mtx_init(&client->protocols_lock, mtx_plain);
    gr_hashtable_construct(&client->protocols, 0, sizeof(struct gracht_client_protocol), protocol_hash, protocol_cmp);
    gr_hashtable_construct(&client->messages, 0, sizeof(struct gracht_message_descriptor), message_hash, message_cmp);
    gr_hashtable_construct(&client->awaiters, 0, sizeof(struct gracht_message_awaiter_entry), awaiter_hash, awaiter_cmp);

    client->link = config->link;
    client->context = config->context;
    client->iod = GRACHT_CONN_INVALID;
    client->current_awaiter_id = 1;
    client->current_message_id = 1;

    // handle memory sizes
    client->max_message_size = config->max_message_size;
    if (client->max_message_size <= 0) {
        client->max_message_size = GRACHT_DEFAULT_MESSAGE_SIZE;
    }
    
    if (client->link->ops.client.msg_header_size > UINT32_MAX - (uint32_t)client->max_message_size) {
        errno = EOVERFLOW;
        goto error;
    }

    client->recv_message_size = (uint32_t)client->max_message_size + client->link->ops.client.msg_header_size;
    poolSize = config->recv_buffer_size > 0 ? (size_t)config->recv_buffer_size : 0;
    
    if (config->recv_buffer) {
        bufferCount = poolSize / client->recv_message_size;
        if (!bufferCount) {
            GRERROR(GRSTR("gracht_client: recv_buffer_size must fit at least one message"));
            errno = EINVAL;
            goto error;
        }
    } else {
        // Keep the requested number of slots
        bufferCount = poolSize / (size_t)client->max_message_size;
        if (bufferCount < 2) {
            bufferCount = 2;
        }
    }

    // handle send buffer configuration
    client->send_buffer = config->send_buffer;
    if (!client->send_buffer) {
        client->send_buffer = malloc(client->max_message_size);
        if (!client->send_buffer) {
            GRERROR(GRSTR("gracht_client: failed to allocate memory for send buffer"));
            errno = ENOMEM;
            goto error;
        }
        client->free_send_buffer = 1;
    }
    
    if (config->recv_buffer) {
        status = gracht_buffer_pool_create_with_storage(
                client->recv_message_size,
                bufferCount,
                config->recv_buffer,
                &client->recv_pool);
    } else {
        status = gracht_buffer_pool_create(
                client->recv_message_size,
                bufferCount,
                &client->recv_pool);
    }
    if (status) {
        GRERROR(GRSTR("gracht_client: failed to create the receive buffer pool"));
        errno = ENOMEM;
        goto error;
    }

    client->stream_buffer_size = (size_t)(config->stream_buffer_size > 0 ?
            config->stream_buffer_size : client->max_message_size);
    client->stream_buffer_count = (size_t)(config->stream_buffer_count > 0 ? config->stream_buffer_count : 8);

    // register the control protocol, its error event is handled by the runtime
    gracht_client_register_protocol(client, &gracht_control_client_protocol, NULL);
    *clientOut = client;
    goto exit;
    
error:
    gracht_client_shutdown(client);
    status = -1;

exit:
    return status;
}

int gracht_client_connect(gracht_client_t* client)
{
    if (!client) {
        errno = EINVAL;
        return -1;
    }

    if (client->iod != GRACHT_CONN_INVALID) {
        errno = EISCONN;
        return -1;
    }

    client->iod = client->link->ops.client.connect(client->link);
    if (client->iod == GRACHT_CONN_INVALID) {
        GRERROR(GRSTR("gracht_client: failed to connect client"));
        return -1;
    }
    return 0;
}

void gracht_client_shutdown(gracht_client_t* client)
{
    if (!client) {
        errno = EINVAL;
        return;
    }
    
    if (client->link != NULL && client->link->ops.client.destroy != NULL) {
        client->link->ops.client.destroy(client->link);
    }

    if (client->free_send_buffer) {
        free(client->send_buffer);
    }

    if (client->recv_pool) {
        gracht_buffer_pool_destroy(client->recv_pool);
    }

    gracht_stream_pool_registry_destroy(&client->stream_send_pools);
    gracht_stream_pool_registry_destroy(&client->stream_recv_pools);
    
    gr_hashtable_destroy(&client->awaiters);
    gr_hashtable_destroy(&client->messages);
    gr_hashtable_destroy(&client->protocols);
    mtx_destroy(&client->wait_lock);
    mtx_destroy(&client->stream_pools_lock);
    mtx_destroy(&client->send_buffer_lock);
    mtx_destroy(&client->messages_lock);
    mtx_destroy(&client->awaiters_lock);
    mtx_destroy(&client->protocols_lock);
    free(client);
}

gracht_conn_t gracht_client_iod(gracht_client_t* client)
{
    if (!client) {
        errno = EINVAL;
        return -1;
    }
    return client->iod;
}

int gracht_client_register_protocol(gracht_client_t* client, gracht_protocol_t* protocol, const void* events)
{
    if (!client || !protocol) {
        errno = EINVAL;
        return -1;
    }

    mtx_lock(&client->protocols_lock);
    gr_hashtable_set(&client->protocols, &(struct gracht_client_protocol) {
        .protocol = *protocol,
        .events = events
    });
    mtx_unlock(&client->protocols_lock);
    return 0;
}

void gracht_client_unregister_protocol(gracht_client_t* client, gracht_protocol_t* protocol)
{
    if (!client || !protocol) {
        errno = EINVAL;
        return;
    }

    mtx_lock(&client->protocols_lock);
    gr_hashtable_remove(&client->protocols, &(struct gracht_client_protocol){ .protocol.id = protocol->id });
    mtx_unlock(&client->protocols_lock);
}

static void mark_awaiters(gracht_client_t* client, uint32_t awaiterID)
{
    struct gracht_message_awaiter_entry* entry;
    struct gracht_message_awaiter*       awaiter;

    mtx_lock(&client->awaiters_lock);
    entry = gr_hashtable_get(
        &client->awaiters,
        &(struct gracht_message_awaiter_entry) { .id = awaiterID }
    );
    if (!entry) {
        mtx_unlock(&client->awaiters_lock);
        return;
    }
    awaiter = entry->awaiter;

    // an ANY waiter can remove and free itself as soon as another response has arrived.
    // Synchronous awaiters count the completed descriptors in their receive loop.
    if (awaiter->flags & GRACHT_AWAIT_ASYNC) {
        mtx_lock(&awaiter->mutex);
        awaiter->current_count++;
        if (!(awaiter->flags & GRACHT_AWAIT_ALL) ||
            awaiter->current_count == awaiter->count) {
            cnd_signal(&awaiter->event);
        }
        mtx_unlock(&awaiter->mutex);
    }
    mtx_unlock(&client->awaiters_lock);
}

static uint32_t get_message_id(gracht_client_t* client)
{
    return client->current_message_id++;
}

static uint32_t get_awaiter_id(gracht_client_t* client)
{
    return client->current_awaiter_id++;
}

void gracht_control_error_invocation(gracht_client_t* client, const uint32_t messageId, const int errorCode)
{
    struct gracht_message_descriptor* descriptor;
    uint32_t                          awaiterID;
    (void)errorCode;

    mtx_lock(&client->messages_lock);
    descriptor = gr_hashtable_get(
            &client->messages,
            &(struct gracht_message_descriptor) {
                .id = messageId
            }
    );
    if (!descriptor) {
        mtx_unlock(&client->messages_lock);
        // what the heck?
        GRERROR(GRSTR("gracht_control_error_invocation no-one was listening for message %u"), messageId);
        return;
    }
    
    // Match normal response handling: one terminal result, one notification.
    if (descriptor->status != GRACHT_MESSAGE_INPROGRESS) {
        mtx_unlock(&client->messages_lock);
        return;
    }

    // set status
    descriptor->status = GRACHT_MESSAGE_ERROR;
    awaiterID = descriptor->awaiter_id;
    mtx_unlock(&client->messages_lock);
    
    // iterate awaiters and mark those that contain this message
    mark_awaiters(client, awaiterID);
}

static uint64_t message_hash(const void* element)
{
    const struct gracht_message_descriptor* message = element;
    return message->id;
}

static int message_cmp(const void* element1, const void* element2)
{
    const struct gracht_message_descriptor* message1 = element1;
    const struct gracht_message_descriptor* message2 = element2;
    return message1->id == message2->id ? 0 : 1;
}

static uint64_t awaiter_hash(const void* element)
{
    const struct gracht_message_awaiter_entry* awaiter = element;
    return awaiter->id;
}

static int awaiter_cmp(const void* element1, const void* element2)
{
    const struct gracht_message_awaiter_entry* awaiter1 = element1;
    const struct gracht_message_awaiter_entry* awaiter2 = element2;
    return awaiter1->id == awaiter2->id ? 0 : 1;
}
