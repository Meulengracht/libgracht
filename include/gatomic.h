/**
 * Copyright 2020, Philip Meulengracht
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
 * atomic operation definitions
 */

#ifndef __GRACHT_ATOMIC_H__
#define __GRACHT_ATOMIC_H__

#ifdef _WIN32
#include <stddef.h>
#include <stdint.h>
#include <windows.h>

typedef intptr_t atomic_flag;
typedef intptr_t atomic_bool;
typedef intptr_t atomic_char;
typedef intptr_t atomic_schar;
typedef intptr_t atomic_uchar;
typedef intptr_t atomic_short;
typedef intptr_t atomic_ushort;
typedef intptr_t atomic_int;
typedef intptr_t atomic_uint;
typedef intptr_t atomic_long;
typedef intptr_t atomic_ulong;
typedef intptr_t atomic_llong;
typedef intptr_t atomic_ullong;
typedef intptr_t atomic_wchar_t;
typedef intptr_t atomic_int_least8_t;
typedef intptr_t atomic_uint_least8_t;
typedef intptr_t atomic_int_least16_t;
typedef intptr_t atomic_uint_least16_t;
typedef intptr_t atomic_int_least32_t;
typedef intptr_t atomic_uint_least32_t;
typedef intptr_t atomic_int_least64_t;
typedef int64_t  atomic_uint_least64_t;
typedef intptr_t atomic_int_fast8_t;
typedef intptr_t atomic_uint_fast8_t;
typedef intptr_t atomic_int_fast16_t;
typedef intptr_t atomic_uint_fast16_t;
typedef intptr_t atomic_int_fast32_t;
typedef intptr_t atomic_uint_fast32_t;
typedef intptr_t atomic_int_fast64_t;
typedef intptr_t atomic_uint_fast64_t;
typedef intptr_t atomic_intptr_t;
typedef intptr_t atomic_uintptr_t;
typedef intptr_t atomic_size_t;
typedef intptr_t atomic_ptrdiff_t;
typedef intptr_t atomic_intmax_t;
typedef intptr_t atomic_uintmax_t;

#define ATOMIC_FLAG_INIT 0
#define atomic_load(object) \
(MemoryBarrier(), *(object))
#define atomic_store(object, desired)   \
do {                                    \
    *(object) = (desired);              \
    MemoryBarrier();                    \
} while (0)

static inline int atomic_compare_exchange_strong(
    intptr_t *object, intptr_t *expected, intptr_t desired)
{
    intptr_t old = *expected;
    *expected = (intptr_t)InterlockedCompareExchangePointer(
        (PVOID *)object, (PVOID)desired, (PVOID)old);
    return *expected == old;
}

#define atomic_init(object, value) \
    ((void)(*(object) = (value)))

// The operations below ignore the memory order. They always use the strongest one.
#ifdef _WIN64
#define atomic_load_explicit(object, order) \
    atomic_load(object)
#else
// A plain read of 64 bits is done in two halves on Win32. An exchange of 0 with 0
// reads both at once and changes nothing.
#define atomic_load_explicit(object, order)                                 \
    (sizeof(*(object)) == sizeof(LONG64) ?                                  \
        InterlockedCompareExchange64((LONG64 volatile *)(object), 0, 0) :   \
        (LONG64)atomic_load(object))
#endif

// Not for atomic_uint_least64_t, as Win32 writes 64 bits in two halves.
#define atomic_store_explicit(object, desired, order) \
    atomic_store(object, desired)

// Only for atomic_uint_least64_t.
#define atomic_compare_exchange_weak_explicit(object, expected, desired, success, failure) \
    gracht_atomic_compare_exchange_64(object, expected, desired)

static inline int gracht_atomic_compare_exchange_64(
    int64_t *object, uint64_t *expected, uint64_t desired)
{
    uint64_t old = *expected;
    *expected = (uint64_t)InterlockedCompareExchange64(
        (LONG64 volatile *)object, (LONG64)desired, (LONG64)old);
    return *expected == old;
}

#ifdef _WIN64
#define atomic_fetch_add(object, operand) \
    InterlockedExchangeAdd64(object, operand)

#define atomic_fetch_sub(object, operand) \
    InterlockedExchangeAdd64(object, -(operand))
#else
#define atomic_fetch_add(object, operand) \
    InterlockedExchangeAdd(object, operand)

#define atomic_fetch_sub(object, operand) \
    InterlockedExchangeAdd(object, -(operand))
#endif
#else
#include <stdatomic.h>
#endif

#endif //! __GRACHT_ATOMIC_H__
