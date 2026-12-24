#include "network/net_channel.h"
#include "network/net_protocol.h"
#include <assert.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static void test_send_scope(void)
{
    int first[2], second[2];
    assert(net_channel_send_begin(&net_response_channel) == -1);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, first) == 0);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, second) == 0);
    assert(net_channel_attach(&net_response_channel, first[0], NET_RESPONSE_PORT) == 0);
    assert(net_channel_is_current(&net_response_channel, first[0], NET_RESPONSE_PORT));

    /* AF_UNIX has no IPv4 peer; a failed peer check must release the scope. */
    assert(net_channel_send_begin_for_peer(&net_response_channel, 1) == -1);
    assert(net_channel_send_begin_for_peer(&net_response_channel, 0) == 0);
    assert(net_channel_send_locked(&net_response_channel, "FIRST", 5) == 5);
    net_channel_send_end(&net_response_channel);
    char bytes[5];
    assert(recv(first[1], bytes, sizeof(bytes), MSG_WAITALL) == sizeof(bytes));
    assert(memcmp(bytes, "FIRST", sizeof(bytes)) == 0);

    assert(net_channel_attach(&net_response_channel, second[0], NET_RESPONSE_PORT) == 0);
    net_channel_detach(&net_response_channel, first[0]);
    assert(!net_channel_is_current(&net_response_channel, first[0], NET_RESPONSE_PORT));
    assert(net_channel_is_current(&net_response_channel, second[0], NET_RESPONSE_PORT));
    assert(recv(first[1], bytes, sizeof(bytes), MSG_DONTWAIT) == 0);
    assert(fcntl(first[0], F_GETFD) >= 0);

    assert(net_channel_send(&net_response_channel, "OTHER", 5) == 5);
    assert(recv(second[1], bytes, sizeof(bytes), MSG_WAITALL) == sizeof(bytes));
    assert(memcmp(bytes, "OTHER", sizeof(bytes)) == 0);
    assert(shutdown(second[1], SHUT_RDWR) == 0);
    assert(net_channel_send(&net_response_channel, "FAIL", 4) == -1);
    assert(net_channel_send_begin(&net_response_channel) == -1);
    assert(fcntl(second[0], F_GETFD) >= 0);

    close(first[0]);
    close(first[1]);
    close(second[0]);
    close(second[1]);
}

static void *serve_output(void *argument)
{
    int fd = *(int *)argument;
    net_channel_wait_for_disconnect(&net_event_channel, fd, NET_EVENT_PORT);
    close(fd);
    return NULL;
}

static void test_output_lifecycle(void)
{
    int pair[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    pthread_t thread;
    assert(pthread_create(&thread, NULL, serve_output, &pair[0]) == 0);
    int published = 0;
    for (unsigned i = 0; i < 3000; ++i) {
        published = net_channel_is_current(&net_event_channel, pair[0], NET_EVENT_PORT);
        if (published) break;
        usleep(1000);
    }
    assert(published);
    assert(send(pair[1], "ignored", 7, 0) == 7);
    assert(net_channel_send(&net_event_channel, "EVENT", 5) == 5);
    char bytes[5];
    assert(recv(pair[1], bytes, sizeof(bytes), MSG_WAITALL) == sizeof(bytes));
    assert(memcmp(bytes, "EVENT", sizeof(bytes)) == 0);
    assert(shutdown(pair[1], SHUT_WR) == 0);
    assert(pthread_join(thread, NULL) == 0);
    assert(net_channel_send_begin(&net_event_channel) == -1);
    close(pair[1]);
}

int main(void)
{
    test_send_scope();
    test_output_lifecycle();
    puts("opaque channel scopes, replacement, ownership and output lifecycle passed");
    return 0;
}
