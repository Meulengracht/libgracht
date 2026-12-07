/**
 * A timed wait on the socket link. The client connects to a Unix stream socket
 * whose peer reads nothing and answers only when the test tells it to. A wait
 * with a time limit must end with ETIMEDOUT after the limit, leave the request
 * pending, and find the answer in a later wait.
 */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <gracht/client.h>
#include <gracht/link/socket.h>
#include <utils.h>

/* These entry points are also declared by generated client bindings. */
extern int gracht_client_get_buffer(gracht_client_t*, gracht_buffer_t*);
extern int gracht_client_invoke(gracht_client_t*, struct gracht_message_context*, gracht_buffer_t*);

enum {
    SERVICE = 0x1234,
    ACTION = 7,
    TIMEOUT_MS = 50
};

static long long NowMs(void)
{
    struct timespec now;
    assert(timespec_get(&now, TIME_UTC) == TIME_UTC);
    return (long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static struct gracht_message_context Request(gracht_client_t* client)
{
    struct gracht_message_context context = {0};
    gracht_buffer_t buffer;
    assert(gracht_client_get_buffer(client, &buffer) == 0);
    memset(buffer.data, 0, GRACHT_MESSAGE_HEADER_SIZE);
    __gracht_write_u16(buffer.data + MSG_INDEX_SID, SERVICE);
    buffer.data[MSG_INDEX_AID] = ACTION;
    buffer.data[MSG_INDEX_FLG] = MESSAGE_FLAG_SYNC;
    buffer.index = GRACHT_MESSAGE_HEADER_SIZE;
    assert(gracht_client_invoke(client, &context, &buffer) == 0);
    return context;
}

static void Answer(int peer, uint32_t messageId)
{
    char frame[GRACHT_MESSAGE_HEADER_SIZE + 4] = {0};
    __gracht_write_u32(frame + MSG_INDEX_ID, messageId);
    __gracht_write_u32(frame + MSG_INDEX_LEN, sizeof(frame));
    __gracht_write_u16(frame + MSG_INDEX_SID, SERVICE);
    frame[MSG_INDEX_AID] = ACTION;
    frame[MSG_INDEX_FLG] = MESSAGE_FLAG_RESPONSE;
    __gracht_write_u32(frame + GRACHT_MESSAGE_HEADER_SIZE, 21);
    assert(write(peer, frame, sizeof(frame)) == (ssize_t)sizeof(frame));
}

int main(void)
{
    struct sockaddr_storage       storage = {0};
    struct sockaddr_un*           address = (struct sockaddr_un*)&storage;
    struct gracht_link_socket*    link;
    gracht_client_configuration_t config;
    gracht_client_t*              client;
    struct gracht_message_context context;
    long long                     start;
    int                           listener;
    int                           peer;

    address->sun_family = AF_LOCAL;
    snprintf(address->sun_path, sizeof(address->sun_path), "/tmp/gracht-timeout-%d", (int)getpid());
    unlink(address->sun_path);
    listener = socket(AF_LOCAL, SOCK_STREAM, 0);
    assert(listener >= 0);
    assert(bind(listener, (struct sockaddr*)address, sizeof(*address)) == 0);
    assert(listen(listener, 1) == 0);

    assert(gracht_link_socket_create(&link) == 0);
    gracht_link_socket_set_type(link, gracht_link_stream_based);
    gracht_link_socket_set_domain(link, AF_LOCAL);
    gracht_link_socket_set_connect_address(link, &storage, sizeof(*address));
    gracht_client_configuration_init(&config);
    gracht_client_configuration_set_link(&config, (struct gracht_link*)link);
    assert(gracht_client_create(&config, &client) == 0);
    assert(gracht_client_connect(client) == 0);
    peer = accept(listener, NULL, NULL);
    assert(peer >= 0);

    // No answer: a synchronous ANY wait and ALL wait both end after the time
    // limit with ETIMEDOUT.
    context = Request(client);
    for (unsigned int flags = 0; flags <= GRACHT_AWAIT_ALL; flags += GRACHT_AWAIT_ALL) {
        start = NowMs();
        errno = 0;
        assert(gracht_client_await_timeout(client, &context, flags, TIMEOUT_MS) == -1);
        assert(errno == ETIMEDOUT);
        assert(NowMs() - start >= TIMEOUT_MS);
        assert(gracht_client_get_status(client, &context) == GRACHT_MESSAGE_INPROGRESS);
    }

    // The answer arrives later, and the next wait finds it.
    Answer(peer, context.message_id);
    assert(gracht_client_await_timeout(client, &context, 0, 1000) == 0);
    assert(gracht_client_get_status(client, &context) == GRACHT_MESSAGE_COMPLETED);
    assert(gracht_client_abandon(client, &context) == 0);

    gracht_client_shutdown(client);
    close(peer);
    close(listener);
    unlink(address->sun_path);
    puts("socket link timeout regression passed");
    return 0;
}
