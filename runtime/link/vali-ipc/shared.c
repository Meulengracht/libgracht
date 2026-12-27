/**
 * MollenOS
 *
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
 * Gracht OS Type Definitions & Structures
 * - This header describes the base os-structure, prototypes
 *   and functionality, refer to the individual things for descriptions
 */

#include <errno.h>
#include <internal/_utils.h>
#include <ipcontext.h>
#include "gracht/link/vali.h"
#include "private.h"
#include <inet/socket.h>
#include <inet/local.h>
#include <io.h>
#include <logging.h>
#include <stdlib.h>
#include <string.h>

extern void gracht_link_client_vali_api(struct gracht_link_vali*);
extern void gracht_link_server_vali_api(struct gracht_link_vali*);

int gracht_os_get_server_client_address(struct sockaddr_storage* address, int* address_length_out)
{
    struct sockaddr_lc* local_address = sstolc(address);
    *address_length_out               = sizeof(struct sockaddr_lc);

    // Prepare the server address.
    memset(local_address, 0, sizeof(struct sockaddr_lc));
    memcpy(&local_address->slc_addr[0], LCADDR_WM0, strlen(LCADDR_WM0));
    local_address->slc_len    = sizeof(struct sockaddr_lc);
    local_address->slc_family = AF_LOCAL;
    return 0;
}

int gracht_os_get_server_packet_address(struct sockaddr_storage* address, int* address_length_out)
{
    struct sockaddr_lc* local_address = sstolc(address);
    *address_length_out               = sizeof(struct sockaddr_lc);

    // Prepare the server address. 
    memset(local_address, 0, sizeof(struct sockaddr_lc));
    memcpy(&local_address->slc_addr[0], LCADDR_WM1, strlen(LCADDR_WM1));
    local_address->slc_len    = sizeof(struct sockaddr_lc);
    local_address->slc_family = AF_LOCAL;
    return 0;
}

int gracht_link_vali_create(struct gracht_link_vali** linkOut)
{
    struct gracht_link_vali* link;

    link = (struct gracht_link_vali*)malloc(sizeof(struct gracht_link_vali));
    if (!link) {
        errno = ENOMEM;
        return -1;
    }

    memset(link, 0, sizeof(struct gracht_link_vali));
    link->base.connection = GRACHT_CONN_INVALID;
    link->base.type = gracht_link_packet_based;
    gracht_link_client_vali_api(link);

    *linkOut = link;
    return 0;
}

void gracht_link_vali_set_listen(struct gracht_link_vali* link, int listen)
{
    if (listen) {
        gracht_link_server_vali_api(link);
    } else {
        gracht_link_client_vali_api(link);
    }
}

void gracht_link_vali_set_address(struct gracht_link_vali* link, IPCAddress_t* address)
{
    memcpy(&link->address, address, sizeof(IPCAddress_t));
}

void gracht_link_vali_set_send_mode(struct gracht_link_vali* link, enum gracht_link_vali_send_mode mode)
{
    link->send_mode = mode;
}

int gracht_vali_open(struct gracht_link_vali* link, IPCAddress_t* address)
{
    // 16kB should be more than enough
    link->base.connection = ipcontext(0x4000, address);
    if (link->base.connection == GRACHT_CONN_INVALID) {
        return GRACHT_CONN_INVALID;
    }

    link->handle_id = GetNativeHandle(link->base.connection);
    if (link->handle_id == UUID_INVALID) {
        GRERROR(GRSTR("gracht: the ring of descriptor %i has no handle"), link->base.connection);
        close(link->base.connection);
        link->base.connection = GRACHT_CONN_INVALID;
        errno = EBADF;
        return GRACHT_CONN_INVALID;
    }
    return link->base.connection;
}

int gracht_vali_send(struct gracht_link_vali* link, IPCAddress_t* address, const void* data, unsigned int length)
{
    int status;

    // Without a queue for the receiver the message goes straight into the ring. A send
    // without a deadline never waits. Most of the time the link has no queue at all, and
    // the read of the count is all that a send costs then.
    if (atomic_load_explicit(&link->queues_in_use, memory_order_acquire) == 0 ||
        !gracht_vali_has_queue(link, address)) {
        status = ipsend(link->base.connection, address, data, length, NULL);
        if (status == 0 || errno != EBUSY || link->send_mode == GRACHT_LINK_VALI_SEND_NO_WAIT) {
            return status;
        }
    }
    return gracht_vali_queue_send(link, address, data, length);
}
