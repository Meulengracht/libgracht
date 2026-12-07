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
 * Gracht Socket Link Type Definitions & Structures
 * - This header describes the base link-structure, prototypes
 *   and functionality, refer to the individual things for descriptions
 */

#ifndef __GRACHT_SOCKET_OS_H__
#define __GRACHT_SOCKET_OS_H__

#include "utils.h"

#if defined(MOLLENOS)
#include <errno.h>
#include <inet/socket.h>
#include <ioset.h>
#include <io.h>

static int socket_aio_add(int aio, int iod) {
    struct ioset_event event = {
        .events = IOSETIN | IOSETCTL | IOSETLVT,
        .data.iod = iod
    };
    return ioset_ctrl(aio, IOSET_ADD, iod, &event);
}

#define socket_aio_remove(aio, iod) ioset_ctrl(aio, IOSET_DEL, iod, NULL);

// Waiting for a socket with a timeout is not available here yet.
static inline int socket_wait_readable(int iod, int timeoutMs) {
    (void)iod;
    (void)timeoutMs;
    errno = ENOTSUP;
    return -1;
}

#elif defined(__linux__)
#include <unistd.h>
#include <poll.h>
#include <sys/epoll.h>
#include <sys/socket.h>

static int socket_aio_add(int aio, int iod) {
    struct epoll_event event = {
        .events = EPOLLIN | EPOLLRDHUP,
        .data.fd = iod
    };
    return epoll_ctl(aio, EPOLL_CTL_ADD, iod, &event);
}

#define socket_aio_remove(aio, iod) epoll_ctl(aio, EPOLL_CTL_DEL, iod, NULL)

// Returns 1 when the socket has data, 0 when timeoutMs passed first, or -1 on errors.
static inline int socket_wait_readable(int iod, int timeoutMs) {
    struct pollfd entry = { .fd = iod, .events = POLLIN };
    int           status = poll(&entry, 1, timeoutMs);
    return status > 0 ? 1 : status;
}

#elif defined(_WIN32)
#include <windows.h>
#include <mswsock.h>
#include "aio.h"
#include <io.h>
#include <stdlib.h>
    
#define close closesocket

#define MSG_DONTWAIT 0

struct iocp_socket {
    SOCKET              socket;
    struct iocp_socket* link;
};

static int socket_aio_add(gracht_handle_t aio, gracht_conn_t iod) {
    struct iocp_socket* iocpEntry = malloc(sizeof(struct iocp_socket));
    struct iocp_handle* iocp      = (struct iocp_handle*)aio;
    struct iocp_socket* itr;

    if (!iocpEntry) {
        return -1;
    }

    iocpEntry->link   = NULL;
    iocpEntry->socket = (SOCKET)iod;

    HANDLE handle = CreateIoCompletionPort((HANDLE)iocpEntry->socket, 
        iocp->iocp, (ULONG_PTR)iod, 0);
    if (!handle) {
        free(iocpEntry);
        return -1;
    }

    // add it to the iocp list
    itr = iocp->head;
    if (!itr) {
        iocp->head = iocpEntry;
    }
    else {
        while (itr->link) {
            itr = itr->link;
        }
        itr->link = iocpEntry;
    }
    return 0;
}

static int socket_aio_remove(gracht_handle_t aio, gracht_conn_t iod)
{
    struct iocp_handle* iocp = (struct iocp_handle*)aio;
    struct iocp_socket* itr  = iocp->head;
    struct iocp_socket* prev = NULL;
    
    // remove it from the list of iocp
    while (itr) {
        if (itr->socket == (SOCKET)iod) {
            if (prev) {
                prev->link = itr->link;
                break;
            }
            else {
                iocp->head = itr->link;
                break;
            }
        }

        prev = itr;
        itr  = itr->link;
    }

    if (itr) {
        free(itr);
        return 0;
    }
    return -1;
}

// Returns 1 when the socket has data, 0 when timeoutMs passed first, or -1 on errors.
static inline int socket_wait_readable(gracht_conn_t iod, int timeoutMs) {
    WSAPOLLFD entry = { .fd = (SOCKET)iod, .events = POLLRDNORM };
    int       status = WSAPoll(&entry, 1, timeoutMs);
    return status > 0 ? 1 : status;
}

static inline void __set_nonblocking_if_needed(gracht_conn_t socket, unsigned int flags) {
    u_long opt = 0;
    if (!(flags & GRACHT_MESSAGE_BLOCK)) {
        opt = 1;
    }
    ioctlsocket(socket, FIONBIO, &opt);
}

#endif

struct gracht_link_socket {
    struct gracht_link      base;
    int                     listen;
    int                     domain;
    struct sockaddr_storage bind_address;
    socklen_t               bind_address_length;
    struct sockaddr_storage connect_address;
    socklen_t               connect_address_length;
#ifdef _WIN32
    WSABUF                  waitbuf;
    DWORD                   recvFlags;
    uint8_t                 buffer[512];
    int                     recvLength;
    void*                   pending;
    WSAOVERLAPPED           overlapped;
#endif
};

#endif // !__GRACHT_SOCKET_OS_H__
