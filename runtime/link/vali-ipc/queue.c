/**
 * Vali
 * Copyright 2026, Philip Meulengracht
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
 * Gracht Vali Link Send Queues
 * - No send of a program waits for its receiver. A message that finds no room in
 *   the ring of its receiver is copied into a queue for that receiver, and the send
 *   returns. One job per queue waits for room and moves the messages into the ring
 *   in order. It is the only code of a program that waits for room, and nobody
 *   waits for it. A queue is given back when it is empty.
 *
 * - While a receiver has a queue, every message to it from the same link joins the
 *   queue, so the order of the messages stays as they were sent.
 *
 * - The lock of the queues is held only to change them. It is never held over a
 *   send, an allocation, a job start or a log line.
 *
 * - Each queue has limits. A message beyond them is refused, and its send fails.
 *   The client that waits for a refused answer gets the error event of the control
 *   protocol for its request in place of the answer.
 *
 * - The queues are in static memory of this library. libc.dll has a copy of the
 *   library of its own for the client of the runtime. The limits for a program
 *   count for each copy.
 */

#include <errno.h>
#include <internal/_tls.h>
#include <logging.h>
#include <os/ipc.h>
#include <os/mollenos.h>
#include <os/mutex.h>
#include <os/time.h>
#include <os/usched/job.h>
#include <stdlib.h>
#include <string.h>

#include "control.h"
#include "private.h"

// How many receivers can have a queue at one time.
#define __MAX_QUEUES 32

// The most memory that the messages of all queues may use. The limits for one
// queue are in g_typeLimits.
#define __MAX_QUEUED_BYTES (1024 * 1024)

// How long the job of a queue waits for room before it looks at its queue again.
// The first time it also logs the receiver.
#define __QUEUE_WAIT_NS (10LL * NSEC_PER_SEC)

// How long a thread without a job waits for room before its send fails.
#define __THREAD_WAIT_NS (5LL * NSEC_PER_SEC)

// A send that fails at once when there is no room.
#define __NO_WAIT 0

// The size of an error event: the message header, the message ID and the error code.
#define __ERROR_EVENT_SIZE (GRACHT_MESSAGE_HEADER_SIZE + sizeof(uint32_t) + sizeof(int))

// The types of messages that have a limit of their own in a queue. A flood of events
// can then leave no answer without room, and an error event still has room when the
// answers do not.
enum queued_message_type {
    QUEUED_MESSAGE_EVENT, // An event or a call without an answer. Nobody waits for it.
    QUEUED_MESSAGE_CALL,  // A request with an answer, or an answer.
    QUEUED_MESSAGE_ERROR, // The error event of the control protocol.
    QUEUED_MESSAGE_TYPE_COUNT
};

static const uint32_t g_typeLimits[QUEUED_MESSAGE_TYPE_COUNT] = {
    [QUEUED_MESSAGE_EVENT] = 32 * 1024,
    [QUEUED_MESSAGE_CALL]  = 48 * 1024,
    [QUEUED_MESSAGE_ERROR] = 64 * 1024,
};

struct queued_message {
    struct queued_message*   next;
    enum queued_message_type type;
    uint32_t                 length;
    char                     data[];
};

// IDLE:    The queue is not in use.
// SENDING: The queue has a receiver, and a job that sends its messages. The job ends
//          the queue when it is empty.
// CLOSING: The link of the queue was destroyed. The job drops the messages and ends
//          the queue. Nothing is added any more.
enum send_queue_state {
    SEND_QUEUE_IDLE,
    SEND_QUEUE_SENDING,
    SEND_QUEUE_CLOSING
};

// Whether the log has a line about a slow receiver.
enum slow_report {
    SLOW_REPORT_NONE,
    SLOW_REPORT_LOGGED
};

// The messages of one link to one receiver. sender and receiver are the IDs of the two
// rings. They do not change while the queue is in use, so its job reads them without
// the lock. The first message stays in the list until it was sent, and only the job
// removes it. link is valid in the state SENDING, and only with the lock held.
struct send_queue {
    enum send_queue_state    state;
    enum slow_report         report;
    struct gracht_link_vali* link;
    uuid_t                   sender;
    uuid_t                   receiver;
    struct queued_message*   first;
    struct queued_message*   last;
    uint32_t                 count;
    uint32_t                 bytes[QUEUED_MESSAGE_TYPE_COUNT];
    uint32_t                 refused; // Messages beyond a limit.
    uint32_t                 failed;  // Messages that the kernel did not take.
};

// lock guards everything here. bytes counts the messages of all queues. report is for
// receivers that got no queue, and starts again when a queue is given back.
struct send_queue_table {
    Mutex_t           lock;
    uint32_t          bytes;
    enum slow_report  report;
    struct send_queue queues[__MAX_QUEUES];
};

// The numbers of a log line. They are copied with the lock held and logged after it.
struct queue_numbers {
    uuid_t   receiver;
    uint32_t count;
    uint32_t bytes;
    uint32_t refused;
    uint32_t failed;
};

static struct send_queue_table g_table = {
    .lock = MUTEX_INIT(MUTEX_PLAIN)
};

static enum queued_message_type __get_message_type(const char* data)
{
    unsigned int type = MESSAGE_FLAG_TYPE((uint8_t)data[MSG_INDEX_FLG]);

    if (type == MESSAGE_FLAG_SYNC || type == MESSAGE_FLAG_RESPONSE) {
        return QUEUED_MESSAGE_CALL;
    }

    if (type == MESSAGE_FLAG_EVENT &&
        __gracht_read_u16(&data[MSG_INDEX_SID]) == SERVICE_GRACHT_CONTROL_ID &&
        (uint8_t)data[MSG_INDEX_AID] == SERVICE_GRACHT_CONTROL_EVENT_ERROR_ID) {
        return QUEUED_MESSAGE_ERROR;
    }
    return QUEUED_MESSAGE_EVENT;
}

// The memory that a message uses in a queue. The limits count this.
static uint32_t __get_message_size(const struct queued_message* message)
{
    return (uint32_t)sizeof(struct queued_message) + message->length;
}

static struct queued_message* __message_new(const void* data, uint32_t length)
{
    struct queued_message* message;

    message = malloc(sizeof(struct queued_message) + length);
    if (message == NULL) {
        errno = ENOMEM;
        return NULL;
    }
    message->next = NULL;
    message->type = __get_message_type(data);
    message->length = length;
    memcpy(&message->data[0], data, length);
    return message;
}

// Sends one message with the ID of the sending ring in place of the link's descriptor.
// The descriptor can be closed, and its number used again, while a job waits here.
// Without an async context the calling thread waits.
static oserr_t __send(uuid_t sender, IPCAddress_t* address, const void* data, uint32_t length, int64_t wait_ns)
{
    OSHandle_t        handle = { .ID = sender };
    OSAsyncContext_t* async_context = __tls_current()->async_context;
    OSTimestamp_t     deadline;
    oserr_t           oserr;

    if (wait_ns != __NO_WAIT) {
        oserr = OSGetTime(OSTimeSource_MONOTONIC, &deadline);
        if (oserr != OS_EOK) {
            GRERROR(GRSTR("gracht: failed to read the clock for a send: %u"), oserr);
            return oserr;
        }
        OSTimestampAddNsec(&deadline, &deadline, wait_ns);
    }

    if (async_context != NULL) {
        OSAsyncContextInitialize(async_context);
    }
    return IPCContextSend(&handle, address, data, length, wait_ns == __NO_WAIT ? NULL : &deadline, async_context);
}

static struct send_queue* __find_queue_locked(const struct gracht_link_vali* link, uuid_t receiver)
{
    for (int i = 0; i < __MAX_QUEUES; i++) {
        struct send_queue* queue = &g_table.queues[i];

        if (queue->state == SEND_QUEUE_SENDING && queue->link == link && queue->receiver == receiver) {
            return queue;
        }
    }
    return NULL;
}

static struct send_queue* __start_queue_locked(struct gracht_link_vali* link, uuid_t receiver)
{
    for (int i = 0; i < __MAX_QUEUES; i++) {
        struct send_queue* queue = &g_table.queues[i];

        if (queue->state == SEND_QUEUE_IDLE) {
            memset(queue, 0, sizeof(struct send_queue));
            queue->state = SEND_QUEUE_SENDING;
            queue->link = link;
            queue->sender = link->handle_id;
            queue->receiver = receiver;
            atomic_fetch_add(&link->queues_in_use, 1);
            return queue;
        }
    }
    return NULL;
}

// Gives a queue back and returns the messages that are still in it. The link of a
// closing queue is gone and has no count to change.
static struct queued_message* __end_queue_locked(struct send_queue* queue)
{
    struct queued_message* messages = queue->first;

    for (int i = 0; i < QUEUED_MESSAGE_TYPE_COUNT; i++) {
        g_table.bytes -= queue->bytes[i];
    }

    if (queue->state == SEND_QUEUE_SENDING) {
        atomic_fetch_sub(&queue->link->queues_in_use, 1);
    }
    queue->state = SEND_QUEUE_IDLE;
    queue->link = NULL;
    queue->first = NULL;
    queue->last = NULL;
    g_table.report = SLOW_REPORT_NONE;
    return messages;
}

static int __has_room_locked(const struct send_queue* queue, const struct queued_message* message)
{
    uint32_t size = __get_message_size(message);

    return queue->bytes[message->type] + size <= g_typeLimits[message->type] &&
        g_table.bytes + size <= __MAX_QUEUED_BYTES;
}

static void __append_locked(struct send_queue* queue, struct queued_message* message)
{
    uint32_t size = __get_message_size(message);

    if (queue->last != NULL) {
        queue->last->next = message;
    } else {
        queue->first = message;
    }
    queue->last = message;
    queue->count++;
    queue->bytes[message->type] += size;
    g_table.bytes += size;
}

static void __get_numbers_locked(const struct send_queue* queue, struct queue_numbers* numbers)
{
    numbers->receiver = queue->receiver;
    numbers->count = queue->count;
    numbers->bytes = 0;
    for (int i = 0; i < QUEUED_MESSAGE_TYPE_COUNT; i++) {
        numbers->bytes += queue->bytes[i];
    }
    numbers->refused = queue->refused;
    numbers->failed = queue->failed;
}

// Returns whether the caller must log the receiver as slow, which it must do once for
// each queue. The caller logs after it has released the lock.
static int __needs_slow_line_locked(struct send_queue* queue, struct queue_numbers* numbers)
{
    if (queue->report == SLOW_REPORT_LOGGED) {
        return 0;
    }
    queue->report = SLOW_REPORT_LOGGED;
    __get_numbers_locked(queue, numbers);
    return 1;
}

static void __log_slow_receiver(const struct queue_numbers* numbers)
{
    GRWARNING(GRSTR("gracht: slow receiver %u does not read its messages, %u messages (%u bytes) wait for it"),
              numbers->receiver, numbers->count, numbers->bytes);
}

static void __log_queue_end(const struct queue_numbers* numbers)
{
    if (numbers->refused != 0 || numbers->failed != 0) {
        GRWARNING(GRSTR("gracht: the queue for receiver %u ended, %u messages were refused and %u could not be sent"),
                  numbers->receiver, numbers->refused, numbers->failed);
    }
}

// Returns the first message of the queue. It stays in the queue. When there is none, or
// when the link is gone, this ends the queue and returns NULL. Other sends can use the
// queue from then on, so the job must not touch it again.
static struct queued_message* __get_first_message(struct send_queue* queue)
{
    struct queued_message* message = NULL;
    struct queued_message* dropped = NULL;
    struct queue_numbers   numbers = { 0 };

    MutexLock(&g_table.lock);
    if (queue->state == SEND_QUEUE_SENDING) {
        message = queue->first;
    }
    if (message == NULL) {
        __get_numbers_locked(queue, &numbers);
        dropped = __end_queue_locked(queue);
    }
    MutexUnlock(&g_table.lock);

    if (message == NULL) {
        __log_queue_end(&numbers);
        while (dropped != NULL) {
            struct queued_message* next = dropped->next;
            free(dropped);
            dropped = next;
        }
    }
    return message;
}

static void __remove_first_message(struct send_queue* queue, oserr_t result)
{
    struct queued_message* message;
    uint32_t               size;

    MutexLock(&g_table.lock);
    message = queue->first;
    size = __get_message_size(message);
    queue->first = message->next;
    if (queue->first == NULL) {
        queue->last = NULL;
    }
    queue->count--;
    queue->bytes[message->type] -= size;
    g_table.bytes -= size;
    if (result != OS_EOK) {
        queue->failed++;
    }
    MutexUnlock(&g_table.lock);
    free(message);
}

// Called by the job after it waited in vain for room in the ring of the receiver. Logs that
// once. Returns whether the link still exists.
static int __is_link_open(struct send_queue* queue, uuid_t receiver)
{
    struct queue_numbers numbers;
    int                  is_open;
    int                  is_line_needed = 0;

    MutexLock(&g_table.lock);
    is_open = queue->state == SEND_QUEUE_SENDING;
    if (is_open) {
        is_line_needed = __needs_slow_line_locked(queue, &numbers);
    }
    MutexUnlock(&g_table.lock);

    if (is_line_needed) {
        numbers.receiver = receiver;
        __log_slow_receiver(&numbers);
    }
    return is_open;
}

// Sends one message from the job of a queue, and waits until there is room for it. Fails
// when the kernel refuses the message, as its receiver is gone or never takes a message
// of this size, and when the link was destroyed.
static oserr_t __send_from_job(struct send_queue* queue, uuid_t receiver, const void* data, uint32_t length)
{
    IPCAddress_t address = IPC_ADDRESS_HANDLE_INIT(receiver);
    oserr_t      oserr;

    for (;;) {
        // Most messages find room, as the receiver has often read more than one. So
        // the clock is only read when this one does not.
        oserr = __send(queue->sender, &address, data, length, __NO_WAIT);
        if (oserr != OS_EBUSY) {
            return oserr;
        }

        oserr = __send(queue->sender, &address, data, length, __QUEUE_WAIT_NS);
        if (oserr != OS_ETIMEOUT) {
            return oserr;
        }

        if (!__is_link_open(queue, receiver)) {
            return OS_ECANCELLED;
        }
    }
}

// Writes the error event for a request into storage, which has __ERROR_EVENT_SIZE bytes.
static int __write_error_event(char* storage, uint32_t message_id, int error)
{
    gracht_buffer_t buffer = { .data = storage, .index = 0, .limit = __ERROR_EVENT_SIZE, .error = 0 };

    gracht_control_write_error(&buffer, message_id, error);
    if (buffer.error) {
        GRERROR(GRSTR("gracht: failed to write the error event for message %u: %i"), message_id, buffer.error);
        errno = buffer.error;
        return -1;
    }
    return 0;
}

// A request whose send returned success did not reach its service. A job waits for the
// answer, so it gets the error event through the program's own ring. The reader of the
// ring makes room, so the wait for room here ends.
static void __fail_request(struct send_queue* queue, const struct queued_message* message)
{
    char     event[__ERROR_EVENT_SIZE];
    uint32_t message_id = __gracht_read_u32(&message->data[MSG_INDEX_ID]);
    oserr_t  oserr;

    if (__write_error_event(&event[0], message_id, EPIPE)) {
        return;
    }

    oserr = __send_from_job(queue, queue->sender, &event[0], sizeof(event));
    if (oserr != OS_EOK) {
        // The ring is closed together with the link, and then nobody waits.
        GRTRACE(GRSTR("gracht: no error event for request %u: %u"), message_id, oserr);
    }
}

static int __is_request(const struct queued_message* message)
{
    return MESSAGE_FLAG_TYPE((uint8_t)message->data[MSG_INDEX_FLG]) == MESSAGE_FLAG_SYNC;
}

// The job of a queue. When the receiver is gone every send fails at once, so the queue
// gets empty and ends in the normal way.
static void __send_queued_messages(void* argument, void* cancellation_token)
{
    struct send_queue*     queue = argument;
    struct queued_message* message;
    oserr_t                oserr;
    _CRT_UNUSED(cancellation_token);

    message = __get_first_message(queue);
    while (message != NULL) {
        oserr = __send_from_job(queue, queue->receiver, &message->data[0], message->length);
        if (oserr != OS_EOK && __is_request(message)) {
            __fail_request(queue, message);
        }
        __remove_first_message(queue, oserr);
        message = __get_first_message(queue);
    }
}

static void __send_error_event(struct gracht_link_vali* link, uuid_t receiver, uint32_t message_id, int error);

// Ends a queue whose job could not be started. Its first message is the one of the
// caller, whose send fails. Another thread can have added more, and their sends have
// returned success. The requests among them end with the error event.
static void __end_queue_without_job(struct send_queue* queue)
{
    struct gracht_link_vali* link;
    struct queued_message*   message;
    struct queued_message*   next;

    MutexLock(&g_table.lock);
    link = queue->link;
    message = __end_queue_locked(queue);
    MutexUnlock(&g_table.lock);

    next = message->next;
    free(message);
    for (message = next; message != NULL; message = next) {
        next = message->next;
        if (__is_request(message)) {
            __send_error_event(link, link->handle_id, __gracht_read_u32(&message->data[MSG_INDEX_ID]), ENOMEM);
        } else {
            GRERROR(GRSTR("gracht: a queued message was lost, as its job did not start"));
        }
        free(message);
    }
}

// Adds a message to the queue of its receiver, and starts the queue if there is none.
// Takes the message in every case. Fails with ENOBUFS when a limit is reached.
static int __queue_message(struct gracht_link_vali* link, uuid_t receiver, struct queued_message* message)
{
    struct send_queue*   queue;
    struct send_queue*   started = NULL;
    struct queue_numbers numbers = { .receiver = receiver };
    int                  is_line_needed = 0;
    int                  is_refused = 1;

    MutexLock(&g_table.lock);
    queue = __find_queue_locked(link, receiver);
    if (queue != NULL) {
        if (__has_room_locked(queue, message)) {
            __append_locked(queue, message);
            is_refused = 0;
        } else {
            queue->refused++;
            is_line_needed = __needs_slow_line_locked(queue, &numbers);
        }
    } else if (g_table.bytes + __get_message_size(message) <= __MAX_QUEUED_BYTES) {
        started = __start_queue_locked(link, receiver);
        if (started != NULL) {
            __append_locked(started, message);
            is_refused = 0;
        }
    }

    // A receiver without a queue is logged once until another queue is given back.
    if (queue == NULL && is_refused) {
        is_line_needed = g_table.report == SLOW_REPORT_NONE;
        g_table.report = SLOW_REPORT_LOGGED;
        numbers.bytes = g_table.bytes;
    }
    MutexUnlock(&g_table.lock);

    if (is_line_needed && queue != NULL) {
        __log_slow_receiver(&numbers);
    } else if (is_line_needed) {
        GRWARNING(GRSTR("gracht: no queue is free for slow receiver %u, the queues of the program hold %u bytes"),
                  numbers.receiver, numbers.bytes);
    }

    if (is_refused) {
        free(message);
        errno = ENOBUFS;
        return -1;
    }

    if (started != NULL && usched_job_queue(__send_queued_messages, started) == UUID_INVALID) {
        GRERROR(GRSTR("gracht: failed to start the job of the queue for receiver %u"), receiver);
        __end_queue_without_job(started);
        errno = ENOMEM;
        return -1;
    }
    return 0;
}

// Tells a client that one of its requests ended with an error. The event names its
// request, so it may pass the messages that wait in a queue. It is small and often fits
// where the answer did not. An event that is refused as well is counted by the queue.
static void __send_error_event(struct gracht_link_vali* link, uuid_t receiver, uint32_t message_id, int error)
{
    IPCAddress_t           address = IPC_ADDRESS_HANDLE_INIT(receiver);
    char                   event[__ERROR_EVENT_SIZE];
    struct queued_message* message;

    if (__write_error_event(&event[0], message_id, error)) {
        return;
    }

    // Any other result means that the receiver has the event, or is gone.
    if (__send(link->handle_id, &address, &event[0], sizeof(event), __NO_WAIT) != OS_EBUSY) {
        return;
    }

    message = __message_new(&event[0], sizeof(event));
    if (message == NULL) {
        GRERROR(GRSTR("gracht: failed to allocate the error event for message %u to %u"), message_id, receiver);
        return;
    }
    (void)__queue_message(link, receiver, message);
}

// No job runs in a thread that has its async context switched off: the start of a
// process before main, and the crash report. Nothing would run the job of a queue there,
// so the thread waits for room itself. It takes no lock of the queues, as a program can
// crash with that lock held.
static int __send_without_job(struct gracht_link_vali* link, IPCAddress_t* address, const void* data, uint32_t length)
{
    oserr_t oserr;

    oserr = __send(link->handle_id, address, data, length, __THREAD_WAIT_NS);
    if (oserr != OS_EOK) {
        GRERROR(GRSTR("gracht: a thread without a job failed to send message %u (%u bytes): %u"),
                __gracht_read_u32(&((const char*)data)[MSG_INDEX_ID]), length, oserr);
    }
    return OsErrToErrNo(oserr);
}

int gracht_vali_has_queue(struct gracht_link_vali* link, const IPCAddress_t* address)
{
    int has_queue;

    if (__tls_current()->async_context == NULL || address->Type != IPC_ADDRESS_HANDLE) {
        return 0;
    }

    MutexLock(&g_table.lock);
    has_queue = __find_queue_locked(link, address->Data.GlobalHandleID) != NULL;
    MutexUnlock(&g_table.lock);
    return has_queue;
}

int gracht_vali_queue_send(struct gracht_link_vali* link, IPCAddress_t* address, const void* data, unsigned int length)
{
    struct queued_message* message;
    uuid_t                 receiver;
    int                    status = -1;
    int                    error;

    if (__tls_current()->async_context == NULL) {
        return __send_without_job(link, address, data, length);
    }

    // A queue is found by the ID of its receiver. A path can lead to another receiver
    // later, so a message to a path is not kept.
    if (address->Type != IPC_ADDRESS_HANDLE) {
        GRERROR(GRSTR("gracht: no room at %s, and a message to a path cannot wait"), address->Data.Path);
        errno = EBUSY;
        return -1;
    }

    receiver = address->Data.GlobalHandleID;
    message = __message_new(data, length);
    if (message != NULL) {
        status = __queue_message(link, receiver, message);
    }

    // The send fails, so the service can undo what the answer would have given to the
    // client. The client still waits, and must hear that no answer comes.
    if (status && MESSAGE_FLAG_TYPE(((const uint8_t*)data)[MSG_INDEX_FLG]) == MESSAGE_FLAG_RESPONSE) {
        error = errno;
        __send_error_event(link, receiver, __gracht_read_u32(&((const char*)data)[MSG_INDEX_ID]), error);
        errno = error;
    }
    return status;
}

void gracht_vali_queue_close(struct gracht_link_vali* link)
{
    MutexLock(&g_table.lock);
    for (int i = 0; i < __MAX_QUEUES; i++) {
        struct send_queue* queue = &g_table.queues[i];

        if (queue->state == SEND_QUEUE_SENDING && queue->link == link) {
            queue->state = SEND_QUEUE_CLOSING;
            queue->link = NULL;
        }
    }
    MutexUnlock(&g_table.lock);
}
