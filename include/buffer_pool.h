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
 * Fixed-size buffer pool implementation.
 */

#ifndef __GRACHT_BUFFER_POOL_H__
#define __GRACHT_BUFFER_POOL_H__

#include <stddef.h>

struct gracht_buffer_pool;

/**
 * @brief Creates a pool and allocates the memory for its buffers.
 *
 * @param bufferSize  Size of a buffer in bytes. Must not be 0.
 * @param bufferCount Number of buffers. Must not be 0. All buffers together must
 *                    be smaller than 4 GiB.
 * @param poolOut     Receives the pool on success.
 * @return 0 on success, or -1 with errno set to EINVAL, EOVERFLOW or ENOMEM.
 */
int   gracht_buffer_pool_create(size_t bufferSize, size_t bufferCount, struct gracht_buffer_pool** poolOut);

/**
 * @brief Creates a pool like gracht_buffer_pool_create, but in the given storage.
 * The storage must have room for all buffers and must stay valid until the pool
 * is destroyed. The pool does not free it.
 */
int   gracht_buffer_pool_create_with_storage(size_t bufferSize, size_t bufferCount, void* storage, struct gracht_buffer_pool** poolOut);

/**
 * @brief Frees the pool. No other thread may use the pool or its buffers any more.
 */
void  gracht_buffer_pool_destroy(struct gracht_buffer_pool* pool);

/**
 * @brief Takes a free buffer. Several threads can call this at the same time.
 *
 * @return The buffer that was returned last, or NULL when no buffer is free.
 */
void* gracht_buffer_pool_acquire(struct gracht_buffer_pool* pool);

/**
 * @brief Returns a buffer to the pool. Several threads can call this at the same
 * time. A buffer must be returned only once, as a second return is not noticed.
 *
 * @param buffer Address that gracht_buffer_pool_acquire gave.
 * @return 1 when the buffer was returned. 0 when the pool or the buffer is NULL,
 *         or the address is not the start of a buffer of this pool. The pool is
 *         unchanged then.
 */
int   gracht_buffer_pool_release(struct gracht_buffer_pool* pool, void* buffer);

/**
 * @brief Returns 1 when the address is anywhere inside the buffers of the pool,
 * and 0 otherwise.
 */
int   gracht_buffer_pool_owns(struct gracht_buffer_pool* pool, void* buffer);

#endif //! __GRACHT_BUFFER_POOL_H__
