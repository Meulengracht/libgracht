/**
 * Vali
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
 * Gracht Vali Link Type Definitions & Structures
 * - This header describes the base link-structure, prototypes
 *   and functionality, refer to the individual things for descriptions
 */

// Link operations not supported in a packet-based environment
// - Events
// - Stream

#include <errno.h>
#include "private.h"
#include <ipcontext.h>
#include <io.h>
#include <ioset.h>
#include <stdlib.h>
#include <string.h>
#include <logging.h>

struct vali_link_client {
    struct gracht_server_client base;
    IPCAddress_t                address;
    struct gracht_link_vali*    link;
};

static int vali_link_send_client(struct vali_link_client* client,
    struct gracht_buffer* data, unsigned int flags)
{
    int          status;
    IPCAddress_t addr;
    _CRT_UNUSED(flags);

    addr.Type = IPC_ADDRESS_HANDLE;
    addr.Data.GlobalHandleID = (uuid_t)client->base.handle;

    // send to connection-less client (all of them)
    status = gracht_vali_send(client->link, &addr, data->data, data->index);
    if (status) {
        return status;
    }
    return 0;
}

static int vali_link_recv_client(struct gracht_server_client* client,
    struct gracht_message* context, unsigned int flags)
{
    _CRT_UNUSED(client);
    _CRT_UNUSED(context);
    _CRT_UNUSED(flags);
    errno = (ENOTSUP);
    return -1;
}

static int vali_link_create_client(struct gracht_link_vali* link, struct gracht_message* message,
    struct vali_link_client** clientOut)
{
    struct vali_link_client* client;
    
    if (!link || !message || !clientOut) {
        errno = (EINVAL);
        return -1;
    }

    client = (struct vali_link_client*)malloc(sizeof(struct vali_link_client));
    if (!client) {
        errno = (ENOMEM);
        return -1;
    }

    memset(client, 0, sizeof(struct vali_link_client));
    client->base.handle = message->client;
    client->link = link;

    client->address.Type = IPC_ADDRESS_HANDLE;
    client->address.Data.GlobalHandleID = message->client;

    *clientOut = client;
    return 0;
}

static int vali_link_destroy_client(struct vali_link_client* client, gracht_handle_t set_handle)
{
    _CRT_UNUSED(set_handle); // we do not support individual links
    
    if (!client) {
        errno = (EINVAL);
        return -1;
    }

    free(client);
    return 0;
}

static int vali_link_accept(struct gracht_link_vali*      link,
                            gracht_handle_t               set_handle,
                            struct gracht_server_client** clientOut)
{
    // we don't support listen links like this
    _CRT_UNUSED(link);
    _CRT_UNUSED(set_handle);
    _CRT_UNUSED(clientOut);
    errno = (ENOTSUP);
    return -1;
}

// Reads one message from the ring. Never waits, also not with GRACHT_MESSAGE_BLOCK. An
// empty ring gives -1 with errno ENODATA.
// The server calls this for each event of its set, and the ring can be empty by then. The
// kernel writes a message first and reports the ring after that, so the message may have
// been read before its event arrives. The caller is the event loop of the program. If it
// waited here, a driver would handle no interrupt until the next message.
static int vali_link_recv(struct gracht_link_vali* link, struct gracht_message* context, unsigned int flags)
{
    IPCMessageContext_t credentials;
    int                 bytesRead;
    TRACE("vali_link_recv %u", flags);

    if (link->base.type != gracht_link_packet_based) {
        errno = ENOSYS;
        return -1;
    }

    memset(&context->security, 0, sizeof(context->security));
    bytesRead = iprecv(
        link->base.connection,
        &context->payload[0],
        context->index,
        IPC_DONTWAIT,
        NULL,
        &credentials
    );
    if (bytesRead < 0) {
        return bytesRead;
    }

    // ->server is set by server
    context->link   = link->base.connection;
    context->client = (gracht_conn_t)credentials.SenderGlobalHandleID;
    if (credentials.SenderGroupGlobalHandleID != 0) {
        context->security.principal = credentials.SenderGroupGlobalHandleID;
        context->security.capabilities = credentials.Capabilities;
        context->security.source = GRACHT_SECURITY_KERNEL;
    }
    context->size   = (uint32_t)bytesRead;
    context->index  = 0;
    return 0;
}

static int vali_link_send(struct gracht_link_vali* link,
                          struct gracht_message*   messageContext,
                          struct gracht_buffer*    data)
{
    int          status;
    IPCAddress_t addr;

    if (link->base.type != gracht_link_packet_based) {
        errno = ENOSYS;
        return -1;
    }

    addr.Type = IPC_ADDRESS_HANDLE;
    addr.Data.GlobalHandleID = messageContext->client;

    // send to connection-less client (all of them)
    status = gracht_vali_send(link, &addr, data->data, data->index);
    if (status) {
        return status;
    }
    return 0;
}

static void vali_link_destroy(struct gracht_link_vali* link, gracht_handle_t set_handle)
{
    if (!link) {
        return;
    }

    gracht_vali_queue_close(link);

    // remove the link
    if (link->base.connection > 0) {
        int status = ioset_ctrl(set_handle, IOSET_DEL, link->base.connection, NULL);
        if (status) {
            GRWARNING(GRSTR("vali_link_destroy failed to remove link socket from set_handle"));
        }

        close(link->base.connection);
    }
    free(link);
}

static int vali_link_setup(struct gracht_link_vali* link, gracht_handle_t set_handle)
{
    if (!link || link->base.type != gracht_link_packet_based) {
        errno = EINVAL;
        return GRACHT_CONN_INVALID;
    }

    // create an ipc context
    if (gracht_vali_open(link, &link->address) == GRACHT_CONN_INVALID) {
        return GRACHT_CONN_INVALID;
    }

    ioset_ctrl(set_handle, IOSET_ADD, link->base.connection, &(struct ioset_event){
        .data.iod = link->base.connection,
        .events   = IOSETIN | IOSETCTL | IOSETLVT
    });
    return link->base.connection;
}

void gracht_link_server_vali_api(struct gracht_link_vali* link)
{
    link->base.ops.server.accept_client  = (server_accept_client_fn)vali_link_accept;
    link->base.ops.server.create_client  = (server_create_client_fn)vali_link_create_client;
    link->base.ops.server.destroy_client = (server_destroy_client_fn)vali_link_destroy_client;

    link->base.ops.server.recv_client = (server_recv_client_fn)vali_link_recv_client;
    link->base.ops.server.send_client = (server_send_client_fn)vali_link_send_client;
    link->base.ops.server.peek_client = NULL;

    link->base.ops.server.recv    = (server_link_recv_fn)vali_link_recv;
    link->base.ops.server.send    = (server_link_send_fn)vali_link_send;
    link->base.ops.server.peek    = NULL;

    link->base.ops.server.setup   = (server_link_setup_fn)vali_link_setup;
    link->base.ops.server.destroy = (server_link_destroy_fn)vali_link_destroy;
}
