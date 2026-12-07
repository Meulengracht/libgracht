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

#ifndef __GRACHT_CLIENT_H__
#define __GRACHT_CLIENT_H__

#include "types.h"
#include "link/link.h"

typedef struct gracht_client_configuration {
    // Link operations, which can be filled by any link-implementation under <link/*>
    // these provide the underlying link implementation like a socket interface or a serial interface.
    struct gracht_link* link;

    // <send_buffer>      if set, provides a buffer that the client should use for sending messages. The size of this
    //                    buffer must be provided in max_message_size. This buffer is not freed upon calling gracht_client_shutdown
    // <recv_buffer>      if set, provides a buffer that the client should use for receiving messages. The size of this
    //                    storage must fit at least one max_message_size plus the link's msg_header_size.
    //                    recv_buffer_size is the total storage size, including each slot's prefix.
    // <max_message_size> specifies the maximum message size that can be handled at once. If not set it defaults
    //                    to GRACHT_DEFAULT_MESSAGE_SIZE as the default value. For links declaring a
    //                    msg_header_size, metadata is allocated in addition to this size.
    void*               send_buffer;
    void*               recv_buffer;
    int                 recv_buffer_size;
    int                 max_message_size;

    // <stream_buffer_size>  configures the size of buffers used for stream/data-plane sends.
    //                       If not set it falls back to max_message_size.
    //                       Receive buffers add the link's msg_header_size to the normalized frame size.
    // <stream_buffer_count> configures how many concurrent stream/data-plane send buffers are kept.
    int                 stream_buffer_size;
    int                 stream_buffer_count;

    // <context> is passed to every event handler of the client. It is set once, when the client is
    //           created, and the client does not use it otherwise.
    void*               context;
} gracht_client_configuration_t;

// Prototype declaration to hide implementation details.
typedef struct gracht_client gracht_client_t;

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Configuration interface, use these as helpers instead of accessing the raw structure.
 */
GRACHTAPI void gracht_client_configuration_init(gracht_client_configuration_t* config);
GRACHTAPI void gracht_client_configuration_set_link(gracht_client_configuration_t* config, struct gracht_link* link);
GRACHTAPI void gracht_client_configuration_set_send_buffer(gracht_client_configuration_t* config, void* buffer);
GRACHTAPI void gracht_client_configuration_set_recv_buffer(gracht_client_configuration_t* config, void* buffer, int size);
GRACHTAPI void gracht_client_configuration_set_max_msg_size(gracht_client_configuration_t* config, int maxMessageSize);
GRACHTAPI void gracht_client_configuration_set_stream_buffer_size(gracht_client_configuration_t* config, int bufferSize, int bufferCount);
GRACHTAPI void gracht_client_configuration_set_context(gracht_client_configuration_t* config, void* context);

/**
 * Creates a new instance of a gracht client based on the link configuration. An application
 * can utilize multiple clients if it wants, though not required. A client can initiate multiple
 * messages and supports fragmented responses.
 * 
 * @param config The client configuration which has been initialized prior to this call.
 * @param clientOut Storage for the client pointer.
 * @return int Returns 0 if the creation was successful.
 */
GRACHTAPI int gracht_client_create(gracht_client_configuration_t* config, gracht_client_t** clientOut);

/**
 * Connects the client to the configured server.
 * 
 * @param client A client previously created by using gracht_client_create.
 * @return int Returns 0 if the connection was successful
 */
GRACHTAPI int gracht_client_connect(gracht_client_t* client);

/**
 * Registers a new protocol with the client. Protocols are told apart by their 16 bit id. If
 * the client receives an event with an unsupported protocol it ignores the event. Only events that
 * match the protocol/function id pair is actually invoked. Registering a protocol again replaces
 * the earlier registration. Generated code wraps this call in <namespace>_<service>_client_register,
 * which takes the event table with its proper type.
 * 
 * @param protocol The protocol instance to register.
 * @param events   The event table of the protocol. Its events are delivered to the handlers in it,
 *                 with the context of the client. The table must stay valid while it is registered.
 * @return int Returns 0 if the protocol was registered, or -1 with errno set to EINVAL on invalid parameters.
 */
GRACHTAPI int gracht_client_register_protocol(gracht_client_t* client, gracht_protocol_t* protocol, const void* events);

/**
 * Unregisters a previously registered protocol. Any messages targetted for that protocol will be ignored after
 * unregistering.
 * 
 * @param protocol The protocol that should be unregistered. 
 */
GRACHTAPI void gracht_client_unregister_protocol(gracht_client_t* client, gracht_protocol_t* protocol);

/**
 * Destroys a previously created client. This frees up the resources associated, and disconnects any outstanding
 * connections. Any messages in-air will be terminated.
 * 
 * @param client A pointer to a previously created gracht client.
 */
GRACHTAPI void gracht_client_shutdown(gracht_client_t* client);

/**
 * Returns the associated connection handle/descriptor that the clients uses. This can be
 * usefull if an application wants to support async transfers with epoll/select/completion ports.
 * 
 * @param client A pointer to a previously created gracht client.
 * @return gracht_conn_t The connection descriptor/handle.
 */
GRACHTAPI gracht_conn_t gracht_client_iod(gracht_client_t* client);

/**
 * Wait for any incoming message. This function can be used to block untill a message is recieved. 
 * This should not be invoked to wait for a specific message, but rather be used to poll for new events. 
 * It is not mandatory to use this call if the client is not used for events.
 * 
 * @param client A pointer to a previously created gracht client.
 * @param context The message context if required.
 * @param flags The flag GRACHT_MESSAGE_BLOCK can be specified to block untill a new message is received.
 * @return int Result of the wait. Returns 0 if a message was received and handled. Returns -1 if no messages are in queue.
 */
GRACHTAPI int gracht_client_wait_message(gracht_client_t *client, struct gracht_message_context *context, unsigned int flags);

/**
 * Inspect a request without waiting, receiving messages, or consuming its result.
 * Returns GRACHT_MESSAGE_INPROGRESS, COMPLETED, or ERROR; an unknown context
 * returns -1 with errno ENOENT. A terminal ERROR returns with errno EIO.
 *
 * Event-loop users should call generated *_result helpers only after COMPLETED:
 * those helpers return 0 on successful decoding, which is also the numeric value
 * of INPROGRESS. Use this query to distinguish readiness from decode success.
 * Exactly one consumer must own result retrieval for a given context; readiness
 * inspection does not reserve a result against another consuming thread.
 */
GRACHTAPI int gracht_client_get_status(gracht_client_t* client, struct gracht_message_context* context);

/**
 * Drop local tracking before an application-level retry. This does not cancel
 * remote work or authorize reclaiming shared storage. Serialize with result
 * consumption; contexts registered with an awaiter return EBUSY.
 */
GRACHTAPI int gracht_client_abandon(gracht_client_t* client, struct gracht_message_context* context);

/**
 * Result-buffer support for generated *_result functions. This never waits or
 * pumps messages. INPROGRESS leaves the request registered and returns an empty
 * buffer, so checking again after a later event-loop turn is safe. COMPLETED
 * consumes the request exactly once and transfers its response buffer to the
 * caller; release that buffer with gracht_client_status_finalize after decoding.
 * ERROR consumes a terminal failure without transferring buffer ownership.
 * Unknown/already-consumed contexts return -1 with errno ENOENT.
 *
 * A completed buffer retains transport sender metadata. Protocol/function IDs
 * are checked by the runtime; authorization remains the transport/application's 
 * responsibility.
 * Inspecting a result does not cancel remote work.
 */
GRACHTAPI int gracht_client_get_status_buffer(gracht_client_t* client, struct gracht_message_context* context, gracht_buffer_t* buffer);
GRACHTAPI int gracht_client_status_finalize(gracht_client_t* client, gracht_buffer_t* buffer);

/**
 * Can be used to await a response for a specific function invoke. This only returns when the function response
 * was received. The default waiting mode is synchronous, and that means that this function internally calls 
 * wait_message unless an asynchronous mode was specified.
 * 
 * @param client A pointer to a previously created gracht client.
 * @param context The message context that should be awaited.
 * @param flags The waiting mode that should be used.
 * @return int Status of the wait. Only returns -1 if there was any connection issues.
 */
GRACHTAPI int gracht_client_await(gracht_client_t* client, struct gracht_message_context* context, unsigned int flags);

/**
 * Can be used to await multiple response for function invokes. The client can initiate multiple function calls
 * and wait for one or all to complete. The wait operation is specified by the flags GRACHT_AWAIT_*. The default
 * waiting mode is synchronous, and that means that this function internally calls wait_message unless an asynchronous
 * mode was specified.
 * 
 * @param client A pointer to a previously created gracht client.
 * @param context The message contexts that should be awaited.
 * @param count The number of message contexts that should be awaited. Must be >0.
 * @param flags The waiting mode that should be used.
 * @return int Status of the wait. Only returns -1 if there was any connection issues. In the synchronous
 *             mode this happens when the link fails to deliver a message, and errno is the one of the link.
 *             The awaited messages stay pending and can be awaited again, inspected or abandoned.
 *             Without GRACHT_AWAIT_ALL the wait returns as soon as one of the messages is done, in both modes.
 */
GRACHTAPI int gracht_client_await_multiple(gracht_client_t* client, struct gracht_message_context** contexts, int count, unsigned int flags);

/**
 * The same waits as gracht_client_await and gracht_client_await_multiple, with a time limit.
 * When timeoutMs passes before the wait is done, the call returns -1 with errno ETIMEDOUT.
 * The awaited messages stay pending: the caller can await them again, read their status
 * or abandon them. A response that arrives after an abandon is dropped. The server is not
 * told about the timeout, and may still carry out the call.
 *
 * @param timeoutMs The time limit in milliseconds. 0 waits without a time limit.
 */
GRACHTAPI int gracht_client_await_timeout(gracht_client_t* client, struct gracht_message_context* context, unsigned int flags, uint32_t timeoutMs);
GRACHTAPI int gracht_client_await_multiple_timeout(gracht_client_t* client, struct gracht_message_context** contexts, int count, unsigned int flags, uint32_t timeoutMs);

GRACHTAPI int gracht_client_get_stream_buffer(gracht_client_t* client, gracht_buffer_t* buffer);
GRACHTAPI int gracht_client_get_stream_buffer_sized(gracht_client_t* client, uint32_t requiredSize, gracht_buffer_t* buffer);
GRACHTAPI int gracht_client_invoke_stream(gracht_client_t* client, struct gracht_message_context* context, gracht_buffer_t* message);
GRACHTAPI int gracht_client_invoke_stream_sized(gracht_client_t* client, struct gracht_message_context* context, gracht_buffer_t* message, uint32_t responseBufferSize);

#ifdef __cplusplus
}
#endif
#endif // !__GRACHT_CLIENT_H__
