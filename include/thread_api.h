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
 * Gracht Threads Type Definitions & Structures
 * - This header describes the base threads-structure, prototypes
 *   and functionality, refer to the individual things for descriptions
 */

#ifndef __GRACHT_THREADS_H__
#define __GRACHT_THREADS_H__

#include "config.h"

#if defined(__clang__)
#define __TLS_VAR __thread
#elif defined(__GNUC__) || defined(__GNUG__)
#define __TLS_VAR __thread
#elif defined(_MSC_VER)
#define __TLS_VAR __declspec(thread)
#endif

#if defined(HAVE_C11_THREADS) || defined(__VALI__)
#include <threads.h>
#elif defined(HAVE_PTHREAD)
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>

typedef pthread_mutex_t mtx_t;
typedef pthread_cond_t cnd_t;
typedef pthread_t thrd_t;

#define thrd_success  0
#define thrd_error    -1
#define thrd_timedout ETIMEDOUT

#define mtx_plain NULL

#define mtx_init    pthread_mutex_init
#define mtx_destroy pthread_mutex_destroy
#define mtx_trylock pthread_mutex_trylock
#define mtx_lock      pthread_mutex_lock
#define mtx_timedlock pthread_mutex_timedlock
#define mtx_unlock    pthread_mutex_unlock

#define cnd_init(cnd) pthread_cond_init(cnd, NULL)
#define cnd_destroy   pthread_cond_destroy
#define cnd_wait      pthread_cond_wait
#define cnd_timedwait pthread_cond_timedwait
#define cnd_signal    pthread_cond_signal
#define cnd_broadcast pthread_cond_broadcast

struct gracht_thread_start {
    int (*function)(void*);
    void* argument;
};

// A C11 thread function returns an int and one of pthreads a pointer. A call through
// the wrong type is undefined, so each thread starts here and calls its function.
static inline void* gracht_thread_main(void* context) {
    struct gracht_thread_start start = *(struct gracht_thread_start*)context;

    free(context);
    return (void*)(intptr_t)start.function(start.argument);
}

static inline int thrd_create(thrd_t* thrp, int (*function)(void*), void* argument) {
    struct gracht_thread_start* start = malloc(sizeof(struct gracht_thread_start));

    if (start == NULL) {
        return thrd_error;
    }

    start->function = function;
    start->argument = argument;
    if (pthread_create(thrp, NULL, gracht_thread_main, start) != 0) {
        free(start);
        return thrd_error;
    }
    return thrd_success;
}

// exitCode can be NULL when the caller does not need the result.
static inline int thrd_join(thrd_t thr, int* exitCode) {
    void* result;

    if (pthread_join(thr, &result) != 0) {
        return thrd_error;
    }
    if (exitCode != NULL) {
        *exitCode = (int)(intptr_t)result;
    }
    return thrd_success;
}

#elif defined(_WIN32)
#include <time.h>
#include <windows.h>

typedef CRITICAL_SECTION mtx_t;
typedef CONDITION_VARIABLE cnd_t;
typedef HANDLE thrd_t;

#define thrd_success  0
#define thrd_error    -1
#define thrd_timedout -2

#define mtx_plain NULL
#define mtx_recursive NULL

static inline int mtx_init(mtx_t* mtx, void* unused) {
    InitializeCriticalSection(mtx);
    return thrd_success;
}

#define mtx_destroy DeleteCriticalSection

static inline int mtx_trylock(mtx_t* mtx) {
    BOOL status = TryEnterCriticalSection(mtx);
    return status == TRUE ? thrd_success : thrd_error;
}

static inline int mtx_lock(mtx_t* mtx) {
    EnterCriticalSection(mtx);
    return thrd_success;
}

// Returns the milliseconds from now until the TIME_UTC deadline, 0 when it has passed.
static inline DWORD __remaining_ms(const struct timespec* deadline) {
    struct timespec now;
    long long       remainingNs;

    timespec_get(&now, TIME_UTC);
    remainingNs = (long long)(deadline->tv_sec - now.tv_sec) * 1000000000LL +
                  (deadline->tv_nsec - now.tv_nsec);
    return remainingNs > 0 ? (DWORD)((remainingNs + 999999) / 1000000) : 0;
}

// Critical sections have no timed wait, so try again every millisecond.
static inline int mtx_timedlock(mtx_t* mtx, const struct timespec* deadline) {
    while (!TryEnterCriticalSection(mtx)) {
        if (__remaining_ms(deadline) == 0) {
            return thrd_timedout;
        }
        Sleep(1);
    }
    return thrd_success;
}

static inline int mtx_unlock(mtx_t* mtx) {
    LeaveCriticalSection(mtx);
    return thrd_success;
}

static inline int cnd_init(cnd_t* cnd)
{
    InitializeConditionVariable(cnd);
    return thrd_success;
}

#define cnd_destroy WakeAllConditionVariable

static inline int cnd_signal(cnd_t* cnd)
{
    WakeConditionVariable(cnd);
    return thrd_success;
}

static inline int cnd_broadcast(cnd_t* cnd)
{
    WakeAllConditionVariable(cnd);
    return thrd_success;
}

static inline int cnd_wait(cnd_t* cnd, mtx_t* mtx)
{
    BOOL status = SleepConditionVariableCS(cnd, mtx, INFINITE);
    return status == TRUE ? thrd_success : thrd_error;
}

static inline int cnd_timedwait(cnd_t* cnd, mtx_t* mtx, const struct timespec* deadline)
{
    if (SleepConditionVariableCS(cnd, mtx, __remaining_ms(deadline)) == TRUE) {
        return thrd_success;
    }
    return GetLastError() == ERROR_TIMEOUT ? thrd_timedout : thrd_error;
}

static inline int thrd_create(thrd_t* thrp, int (*start)(void*), void* arg) {
    thrd_t thr = CreateThread(NULL, 0, (LPTHREAD_START_ROUTINE)start, arg, 0, NULL);
    if (thr == NULL) {
        return thrd_error;
    }
    *thrp = thr;
    return 0;
}

// exitCode can be NULL when the caller does not need the result.
static inline int thrd_join(thrd_t thrp, int* exitCode) {
    DWORD result;
    BOOL  status;

    WaitForSingleObject(thrp, INFINITE);
    status = GetExitCodeThread(thrp, &result);
    if (status != TRUE) {
        return thrd_error;
    }
    if (exitCode != NULL) {
        *exitCode = (int)result;
    }
    return thrd_success;
}
#else
#error "Undefined platform for threads"
#endif

// GRACHT_DEADLINE_BASE is the timespec_get time base of every deadline in
// gracht: the timed waits below, and the deadline that recv and peek of a
// client link take. gracht_mtx_timedlock and gracht_cnd_timedwait wait until a
// deadline on that base.
// On Vali every wait takes a time on the monotonic clock, so the waits go to
// usched directly. The C11 calls there take a TIME_UTC time and would follow
// a change of the wall clock between two waits of one loop.
// Elsewhere the deadline is TIME_UTC, as the C11, pthread and Windows waits
// above take it.
#if defined(__VALI__)
#include <errno.h>
#include <os/usched/cond.h>
#include <os/usched/mutex.h>

#define GRACHT_DEADLINE_BASE TIME_MONOTONIC

static inline int gracht_mtx_timedlock(mtx_t* mtx, const struct timespec* deadline)
{
    if (usched_mtx_timedlock(mtx, deadline) == 0) {
        return thrd_success;
    }
    return errno == ETIME ? thrd_timedout : thrd_error;
}

static inline int gracht_cnd_timedwait(cnd_t* cnd, mtx_t* mtx, const struct timespec* deadline)
{
    if (usched_cnd_timedwait(cnd, mtx, deadline) == 0) {
        return thrd_success;
    }
    return errno == ETIME ? thrd_timedout : thrd_error;
}
#else
#define GRACHT_DEADLINE_BASE TIME_UTC
#define gracht_mtx_timedlock mtx_timedlock
#define gracht_cnd_timedwait cnd_timedwait
#endif

#endif // !__GRACHT_THREADS_H__
