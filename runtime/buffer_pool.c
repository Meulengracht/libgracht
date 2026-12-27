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
 *
 * The free buffers form a list. Any number of threads can take and return
 * buffers at the same time without a lock. No thread waits for another one.
 */

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include "buffer_pool.h"
#include "gatomic.h"

struct gracht_buffer_pool {
    // The low half is the number of the first free buffer plus one, or 0 when
    // none is free. The high half is how many buffers were taken so far. It
    // starts again at 0 when it has no more room.
    //
    // A thread that takes a buffer reads the head, then the link of the first
    // buffer, and then exchanges the head. In between, other threads can take
    // that buffer and return it in front of another one. The link that was read
    // is wrong then, although the same buffer is first. Every take raises the
    // count, so the head has changed and the exchange fails.
    atomic_uint_least64_t head;

    // links[i] names the free buffer behind buffer i. It is the number of that
    // buffer plus one, or 0 when buffer i is the last free one.
    //
    // The links are in an array of their own, not inside the free buffers. A
    // thread can read the link of a buffer that another thread has just taken.
    // Inside the buffer, that read would hit the message that is written there.
    // A message that runs past the end of its buffer can't damage a link either.
    atomic_uint*          links;
    void*                 storage;
    uint32_t              buffer_size;
    uint32_t              buffer_count;
    int                   owns_storage;
};

static uint64_t __pack_head(uint32_t first, uint32_t takeCount)
{
    return ((uint64_t)takeCount << 32) | first;
}

static uint32_t __head_first(uint64_t head)
{
    return (uint32_t)head;
}

static uint32_t __head_take_count(uint64_t head)
{
    return (uint32_t)(head >> 32);
}

// Puts every buffer on the free list. The last buffer of the storage is first.
// No other thread knows the pool yet.
static void __fill_free_list(struct gracht_buffer_pool* pool)
{
    uint32_t i;

    // The buffer in front of buffer i has the number i - 1, so its link is i.
    // Buffer 0 gets the link 0, which ends the list.
    for (i = 0; i < pool->buffer_count; i++) {
        atomic_init(&pool->links[i], i);
    }
    atomic_init(&pool->head, __pack_head(pool->buffer_count, 0));
}

static int gracht_buffer_pool_create_internal(
        size_t                     bufferSize,
        size_t                     bufferCount,
        void*                      storage,
        int                        ownsStorage,
        struct gracht_buffer_pool** poolOut)
{
    struct gracht_buffer_pool* pool;

    if (!bufferSize || !bufferCount || !poolOut) {
        errno = EINVAL;
        return -1;
    }
    
    // The pool counts buffers and bytes in 32 bits.
    if (bufferCount > UINT32_MAX / bufferSize) {
        errno = EOVERFLOW;
        return -1;
    }

    pool = malloc(sizeof(struct gracht_buffer_pool));
    if (!pool) {
        errno = ENOMEM;
        return -1;
    }

    pool->storage = storage;
    pool->owns_storage = ownsStorage;
    pool->buffer_size = (uint32_t)bufferSize;
    pool->buffer_count = (uint32_t)bufferCount;
    if (!pool->storage) {
        pool->storage = malloc(bufferSize * bufferCount);
        if (!pool->storage) {
            free(pool);
            errno = ENOMEM;
            return -1;
        }
        pool->owns_storage = 1;
    }

    pool->links = calloc(bufferCount, sizeof(*pool->links));
    if (!pool->links) {
        if (pool->owns_storage) {
            free(pool->storage);
        }
        free(pool);
        errno = ENOMEM;
        return -1;
    }

    __fill_free_list(pool);
    *poolOut = pool;
    return 0;
}

int gracht_buffer_pool_create(size_t bufferSize, size_t bufferCount, struct gracht_buffer_pool** poolOut)
{
    return gracht_buffer_pool_create_internal(bufferSize, bufferCount, NULL, 1, poolOut);
}

int gracht_buffer_pool_create_with_storage(
        size_t                     bufferSize,
        size_t                     bufferCount,
        void*                      storage,
        struct gracht_buffer_pool** poolOut)
{
    if (!storage) {
        errno = EINVAL;
        return -1;
    }
    return gracht_buffer_pool_create_internal(bufferSize, bufferCount, storage, 0, poolOut);
}

void gracht_buffer_pool_destroy(struct gracht_buffer_pool* pool)
{
    if (!pool) {
        return;
    }

    free(pool->links);
    if (pool->owns_storage) {
        free(pool->storage);
    }
    free(pool);
}

void* gracht_buffer_pool_acquire(struct gracht_buffer_pool* pool)
{
    uint64_t head;
    uint64_t newHead;
    uint32_t first;
    uint32_t next;

    if (!pool) {
        return NULL;
    }

    // Reading the head with acquire order makes the link visible that was stored
    // before the head, and what the last user wrote to the buffer.
    head = atomic_load_explicit(&pool->head, memory_order_acquire);
    do {
        first = __head_first(head);
        if (!first) {
            return NULL;
        }

        next    = (uint32_t)atomic_load_explicit(&pool->links[first - 1], memory_order_relaxed);
        newHead = __pack_head(next, __head_take_count(head) + 1);

        // A failed exchange stores the current head in head.
    } while (!atomic_compare_exchange_weak_explicit(
            &pool->head, &head, newHead,
            memory_order_acquire, memory_order_acquire));
    return (uint8_t*)pool->storage + ((size_t)(first - 1) * pool->buffer_size);
}

int gracht_buffer_pool_release(struct gracht_buffer_pool* pool, void* buffer)
{
    uint64_t head;
    uint64_t newHead;
    uint32_t offset;
    uint32_t number;

    if (!gracht_buffer_pool_owns(pool, buffer)) {
        return 0;
    }

    offset = (uint32_t)((uint8_t*)buffer - (uint8_t*)pool->storage);
    number = offset / pool->buffer_size;
    if (number * pool->buffer_size != offset) {
        // The address is inside a buffer.
        return 0;
    }

    head = atomic_load_explicit(&pool->head, memory_order_relaxed);
    do {
        // The link must be stored before the buffer is on the list. The release
        // order of the exchange makes it visible together with the new head.
        atomic_store_explicit(&pool->links[number], __head_first(head), memory_order_relaxed);
        newHead = __pack_head(number + 1, __head_take_count(head));

        // A failed exchange stores the current head in head.
    } while (!atomic_compare_exchange_weak_explicit(
            &pool->head, &head, newHead,
            memory_order_release, memory_order_relaxed));
    return 1;
}

int gracht_buffer_pool_owns(struct gracht_buffer_pool* pool, void* buffer)
{
    uint8_t* start;
    uint8_t* end;
    uint8_t* ptr;

    if (!pool || !buffer || !pool->storage) {
        return 0;
    }

    start = pool->storage;
    end = start + (pool->buffer_size * pool->buffer_count);
    ptr = buffer;
    return ptr >= start && ptr < end;
}
