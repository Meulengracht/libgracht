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
 * Gracht Vali Link Type Definitions & Structures
 * - This header describes the base link-structure, prototypes
 *   and functionality, refer to the individual things for descriptions
 */

#ifndef __GRACHT_VALI_PRIVATE_H__
#define __GRACHT_VALI_PRIVATE_H__

#include <gracht/link/vali.h>
#include <stdatomic.h>
#include <utils.h>

// handle_id is the ID of the link's own ring. queues_in_use counts the receivers that
// have a send queue (queue.c). It is changed with the lock of the queues held, and every
// send reads it without the lock.
struct gracht_link_vali {
    struct gracht_link              base;
    IPCAddress_t                    address;
    uuid_t                          handle_id;
    enum gracht_link_vali_send_mode send_mode;
    _Atomic(uint32_t)               queues_in_use;
};

/**
 * @brief Creates the ring of a link and stores its descriptor and its ID in the link.
 * @param link The link to open.
 * @param address The address of the ring, or NULL for a ring without one.
 * @return The descriptor, or GRACHT_CONN_INVALID on failure with errno set.
 */
int gracht_vali_open(struct gracht_link_vali* link, IPCAddress_t* address);

/**
 * @brief Sends a request, a response or an event. Never waits for the receiver. When
 * it has no room, the message goes into a queue for it, unless the link has the mode
 * GRACHT_LINK_VALI_SEND_NO_WAIT. Only a thread without a job waits, for 5 seconds at most.
 * @param link The link that sends. Must be open.
 * @param address The address of the IPC recipient.
 * @param data The message, with its header filled in. It is not used after the call.
 * @param length Length of the message in bytes.
 * @return 0 when the message is in the ring of the receiver or in its queue, or -1 on
 *         failure with errno set. EBUSY means that a link that never waits found no
 *         room, and ENOBUFS that a limit of the queues was reached.
 */
int gracht_vali_send(struct gracht_link_vali* link, IPCAddress_t* address, const void* data, unsigned int length);

/**
 * @brief Finds out whether messages to a receiver must join a queue to keep their order.
 * Takes the lock of the queues, unless the calling thread has no job.
 * @param link The link that sends.
 * @param address The address of the receiver.
 * @return 1 when the receiver has a queue. 0 when it has none, and for a thread without
 *         a job, which never uses the queues.
 */
int gracht_vali_has_queue(struct gracht_link_vali* link, const IPCAddress_t* address);

/**
 * @brief Sends a message whose receiver had no room, or has a queue already. Only
 * gracht_vali_send calls this. A response that is refused is replaced by the error event
 * of the control protocol. The parameters and the result are those of gracht_vali_send.
 */
int gracht_vali_queue_send(struct gracht_link_vali* link, IPCAddress_t* address, const void* data, unsigned int length);

/**
 * @brief Ends the queues of a link that is destroyed. Their messages are dropped. Must be
 * called before the ring of the link is closed. No send on the link may be under way.
 * @param link The link. It can be freed after this call.
 */
void gracht_vali_queue_close(struct gracht_link_vali* link);

#endif // !__GRACHT_VALI_PRIVATE_H__
