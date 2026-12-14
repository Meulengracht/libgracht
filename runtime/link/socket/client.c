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
 * Gracht Socket Link Type Definitions & Structures
 * - This header describes the base link-structure, prototypes
 *   and functionality, refer to the individual things for descriptions
 */

#include <assert.h>
#include <errno.h>
#include "gracht/link/socket.h"
#include "logging.h"
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "socket_os.h"
#include "thread_api.h"

// Waits until the socket has data, when the caller blocks with a deadline. The
// recv calls that follow then find the data. Returns -1 with errno ETIMEDOUT
// when the deadline passes first.
static int socket_link_wait_deadline(struct gracht_link_socket* link, unsigned int flags,
    const struct timespec* deadline)
{
    struct timespec now;
    long long       remainingNs;
    long long       remainingMs;
    int             status;

    if (deadline == NULL || !(flags & GRACHT_MESSAGE_BLOCK)) {
        return 0;
    }

    // The deadline is a time on GRACHT_DEADLINE_BASE (thread_api.h).
    if (timespec_get(&now, GRACHT_DEADLINE_BASE) != GRACHT_DEADLINE_BASE) {
        errno = EIO;
        return -1;
    }

    // Round up, so the wait never ends before the deadline.
    remainingNs = (long long)(deadline->tv_sec - now.tv_sec) * 1000000000LL +
                  (deadline->tv_nsec - now.tv_nsec);
    remainingMs = remainingNs > 0 ? (remainingNs + 999999) / 1000000 : 0;
    if (remainingMs > INT_MAX) {
        remainingMs = INT_MAX;
    }

    status = socket_wait_readable(link->base.connection, (int)remainingMs);
    if (status == 0) {
        errno = ETIMEDOUT;
        return -1;
    }
    return status < 0 ? -1 : 0;
}

static int socket_link_send_stream(struct gracht_link_socket* link,
    struct gracht_buffer* message)
{
    long byteCount;
    
    byteCount = (long)send(link->base.connection, &message->data[0], message->index, 0);
    if ((uint32_t)byteCount != message->index) {
        GRERROR(GRSTR("link_client: failed to send message, bytes sent: %li, expected: %u (%i)"),
              byteCount, message->index, errno);
        errno = (EPIPE);
        return -1;
    }
    return 0;
}

static int socket_link_peek_header(struct gracht_link_socket* link,
    uint32_t* messageLengthOut, uint16_t* serviceIdOut, unsigned int flags)
{
    unsigned int socketFlags = 0;
    uint8_t      header[GRACHT_MESSAGE_HEADER_SIZE];
    intmax_t     bytesRead;

    if (!messageLengthOut || !serviceIdOut) {
        errno = EINVAL;
        return -1;
    }

#ifdef _WIN32
    __set_nonblocking_if_needed(link->base.connection, flags);
#endif

    if (!(flags & GRACHT_MESSAGE_BLOCK)) {
        socketFlags |= MSG_DONTWAIT;
    }
    socketFlags |= MSG_PEEK;

    bytesRead = recv(link->base.connection, (char*)&header[0], GRACHT_MESSAGE_HEADER_SIZE, socketFlags);
    if (bytesRead != GRACHT_MESSAGE_HEADER_SIZE) {
        if (bytesRead < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return -1;
            }
            errno = EPIPE;
        } else if (bytesRead == 0) {
            errno = ENODATA;
        } else {
            errno = EPIPE;
        }
        return -1;
    }

    *messageLengthOut = __gracht_read_u32(&header[MSG_INDEX_LEN]);
    *serviceIdOut = __gracht_read_u16(&header[MSG_INDEX_SID]);
    if (*messageLengthOut < GRACHT_MESSAGE_HEADER_SIZE) {
        errno = EPROTO;
        return -1;
    }
    return 0;
}

static int socket_link_recv_stream(struct gracht_link_socket* link,
    struct gracht_buffer* message, unsigned int flags)
{
    size_t   bytesRead;
    uint32_t missingData;
    uint32_t length;

    if (message->index < GRACHT_MESSAGE_HEADER_SIZE) {
        errno = EMSGSIZE;
        return -1;
    }
    
    GRTRACE(GRSTR("[gracht_connection_recv_stream] reading message header"));
    bytesRead = recv(link->base.connection, &message->data[0], GRACHT_MESSAGE_HEADER_SIZE, flags);
    if (bytesRead != GRACHT_MESSAGE_HEADER_SIZE) {
        if (bytesRead == 0) {
            errno = (ENODATA);
        }
        else {
            errno = (EPIPE);
        }
        return -1;
    }
    
    length = __gracht_read_u32(&message->data[MSG_INDEX_LEN]);
    if (length < GRACHT_MESSAGE_HEADER_SIZE || length > message->index) {
        errno = EMSGSIZE;
        return -1;
    }
    
    missingData = length - GRACHT_MESSAGE_HEADER_SIZE;
    if (missingData) {
        GRTRACE(GRSTR("[gracht_connection_recv_stream] reading message payload"));
        bytesRead = recv(link->base.connection, &message->data[GRACHT_MESSAGE_HEADER_SIZE], missingData, MSG_WAITALL);
        if (bytesRead != missingData) {
            // do not process incomplete requests
            GRERROR(GRSTR("[gracht_connection_recv_message] did not read full amount of bytes (%u, expected %u)"),
                  (uint32_t)bytesRead, missingData);
            errno = (EPIPE);
            return -1; 
        }
    }

    message->index = 0;
    message->limit = length;
    return 0;
}

static int socket_link_send_packet(struct gracht_link_socket* link, struct gracht_buffer* message)
{
    intmax_t byteCount;

    GRTRACE(GRSTR("link_client: send message (%u)"), message->index);

    byteCount = send(link->base.connection, &message->data[0], message->index, 0);
    if (byteCount != message->index) {
        GRERROR(GRSTR("link_client: failed to send message, bytes sent: %u, expected: %u"),
              (uint32_t)byteCount, message->index);
        errno = (EPIPE);
        return -1;
    }
    return 0;
}

static int socket_link_recv_packet(struct gracht_link_socket* link, struct gracht_buffer* message, unsigned int flags)
{
    // important to use the address we receive from (i.e 
    // the length of the address we connect to)
    socklen_t addrlen = link->connect_address_length;
    if (message->index < addrlen || message->index - addrlen < GRACHT_MESSAGE_HEADER_SIZE) {
        errno = EMSGSIZE;
        return -1;
    }
    char*     base    = &message->data[addrlen];
    size_t    len     = message->index - addrlen;
    long      bytes_read;
    
    message->index = addrlen;
    
    // Packets are atomic, either the full packet is there, or none is. So avoid
    // the use of MSG_WAITALL here.
    GRTRACE(GRSTR("[gracht_connection_recv_stream] reading full message"));
    bytes_read = (long)recvfrom(link->base.connection, base, len, flags, 
        (struct sockaddr*)&message->data[0], &addrlen);
    if (bytes_read < GRACHT_MESSAGE_HEADER_SIZE) {
        if (bytes_read == 0) {
            errno = (ENODATA);
        }
        else {
            errno = (EPIPE);
        }
        return -1;
    }
    message->limit = message->index + (uint32_t)bytes_read;
    return 0;
}

static gracht_conn_t socket_link_connect(struct gracht_link_socket* link)
{
    int type = link->base.type == gracht_link_stream_based ? SOCK_STREAM : SOCK_DGRAM;
    int status;
    
    link->base.connection = socket(link->domain, type, 0);
    if (link->base.connection < 0) {
        GRERROR(GRSTR("client_link: failed to create socket"));
        return -1;
    }
    
    if (link->bind_address_length > 0) {
        status = bind(link->base.connection, 
            (const struct sockaddr*)&link->bind_address, 
            link->bind_address_length);
        if (status) {
            GRERROR(GRSTR("client_link: failed to bind socket to local address"));
            close(link->base.connection);
            link->base.connection = GRACHT_CONN_INVALID;
            return status;
        }
    }

    status = connect(link->base.connection, 
        (const struct sockaddr*)&link->connect_address,
        link->connect_address_length);
    if (status) {
        GRERROR(GRSTR("client_link: failed to connect to socket"));
        close(link->base.connection);
        link->base.connection = GRACHT_CONN_INVALID;
        return status;
    }
    return link->base.connection;
}

static int socket_link_recv(struct gracht_link_socket* link,
    struct gracht_buffer* message, unsigned int flags, const struct timespec* deadline)
{
    unsigned int convertedFlags = MSG_WAITALL;
    int          status         = -1;

    if (socket_link_wait_deadline(link, flags, deadline)) {
        return -1;
    }

#ifdef _WIN32
        __set_nonblocking_if_needed(link->base.connection, flags);
#endif

    if (!(flags & GRACHT_MESSAGE_BLOCK)) {
        convertedFlags |= MSG_DONTWAIT;
    }
    
    if (link->base.type == gracht_link_stream_based) {
        status = socket_link_recv_stream(link, message, convertedFlags);
    }
    else if (link->base.type == gracht_link_packet_based) {
        status = socket_link_recv_packet(link, message, convertedFlags);
    }
    else {
        errno = (ENOTSUP);
    }
    return status;
}

static int socket_link_send(struct gracht_link_socket* link,
    struct gracht_buffer* message, void* messageContext)
{
    // not used for socket
    (void)messageContext;

#ifdef _WIN32
        __set_nonblocking_if_needed(link->base.connection, GRACHT_MESSAGE_BLOCK);
#endif

    if (link->base.type == gracht_link_stream_based) {
        return socket_link_send_stream(link, message);
    }
    else if (link->base.type == gracht_link_packet_based) {
        return socket_link_send_packet(link, message);
    }
    else
    {
        errno = (ENOTSUP);
        return GRACHT_MESSAGE_ERROR;
    }
}

static int socket_link_peek(struct gracht_link_socket* link,
    uint32_t* messageLengthOut, uint16_t* serviceIdOut, unsigned int flags, const struct timespec* deadline)
{
    if (link->base.type != gracht_link_stream_based && link->base.type != gracht_link_packet_based) {
        errno = ENOTSUP;
        return -1;
    }

    if (socket_link_wait_deadline(link, flags, deadline)) {
        return -1;
    }
    return socket_link_peek_header(link, messageLengthOut, serviceIdOut, flags);
}

static void socket_link_destroy(struct gracht_link_socket* link)
{
    if (!link) {
        return;
    }
    
    if (link->base.connection != GRACHT_CONN_INVALID) {
        close(link->base.connection);
    }
    free(link);
}

void gracht_link_client_socket_api(struct gracht_link_socket* link)
{
    link->base.ops.client.connect = (client_link_connect_fn)socket_link_connect;
    link->base.ops.client.recv    = (client_link_recv_fn)socket_link_recv;
    link->base.ops.client.send    = (client_link_send_fn)socket_link_send;
    link->base.ops.client.peek    = (client_link_peek_fn)socket_link_peek;
    link->base.ops.client.destroy = (client_link_destroy_fn)socket_link_destroy;
    
    link->base.ops.client.msg_header_size = 0;
}
