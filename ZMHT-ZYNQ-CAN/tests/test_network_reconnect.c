#include "network/net_tcp.h"
#include "network/net_channel.h"
#include "network/net_protocol.h"
#include "network/net_discovery.h"
#include "network/can_buffer_report.h"
#include <arpa/inet.h>
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static uint16_t port;
static void *client_run(void *argument)
{
    int fd = *(int *)argument; free(argument);
    if (!net_channel_attach(&net_response_channel, fd, port)) {
        assert(net_channel_send(&net_response_channel, "READY", 5) == 5);
        char data[32];
        for (;;) {
            ssize_t n = recv(fd, data, sizeof(data), 0);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
        }
        net_channel_detach(&net_response_channel, fd);
    }
    close(fd); return NULL;
}

static int connect_client(void)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0); assert(fd >= 0);
    struct sockaddr_in addr = {.sin_family=AF_INET, .sin_port=htons(port)};
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    assert(connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    return fd;
}

static unsigned open_fds(void)
{
    DIR *directory = opendir("/proc/self/fd"); assert(directory);
    unsigned count = 0;
    while (readdir(directory)) ++count;
    closedir(directory); return count;
}

static void receive_marker(int fd)
{
    struct pollfd pfd = {fd, POLLIN, 0};
    assert(poll(&pfd, 1, 5000) > 0);
    char bytes[5];
    assert(recv(fd, bytes, sizeof(bytes), MSG_WAITALL) == sizeof(bytes));
    assert(memcmp(bytes, "READY", sizeof(bytes)) == 0);
}

static void *flood_sender(void *unused)
{
    (void)unused;
    size_t size = 16*1024*1024;
    char *data = calloc(1, size); assert(data);
    assert(net_channel_send(&net_response_channel, data, size) == -1);
    free(data); return NULL;
}

static void snapshot(uint8_t channel, uint32_t values[6], void *unused)
{
    (void)unused;
    values[0] = 100+channel; values[1] = 10+channel; values[2] = 20+channel;
}

int main(void)
{
    assert(net_crc32("123456789", 9) == 0xcbf43926U);
    MultiChannelBufResponse report;
    can_buffer_report_build(&report, 1, snapshot, NULL);
    assert(sizeof(report) == 816 && net_read_u32(&report) == NET_RESPONSE_SYNC);
    assert(net_read_u32((uint8_t *)&report+4) == 800);
    for (unsigned ch = 0; ch < 32; ++ch) {
        assert(report.channels[ch].channel == ch);
        assert(report.channels[ch].normal_buf_remaining == (ch < 6 ? 100+ch : UINT32_MAX));
    }
    can_buffer_report_build(&report, 0, snapshot, NULL);
    assert(report.tcp_buffer_head == 0 && report.channels[6].channel == 0);
    assert(report.channels[0].dmaddr_space == UINT32_MAX);
    uint8_t query[12] = {0}, response[116];
    net_write_u32(query, 0x5a4d4854); net_write_u16(query+4, 1);
    net_write_u16(query+6, 1); net_write_u32(query+8, 0x12345678);
    net_discovery_config discovery = {.model="test", .software_version="1"};
    assert(net_discovery_encode(&discovery, query, 11, 0, 0, response) == 0);
    assert(net_discovery_encode(&discovery, query, 12, 0xc0a80818, 0xffffff00, response) == 116);
    assert(net_read_u32(response+8) == 0x12345678 && net_read_u32(response+76) == 0xc0a80818);
    for (unsigned i = 0; i < 4; ++i) assert(net_read_u16(response+84+2*i) == 9005+i);
    unsigned before = open_fds();
    net_tcp_endpoint endpoint = {.port=0, .handler=client_run};
    assert(net_tcp_start(&endpoint, 1) == 0); port = net_tcp_bound_port(0); assert(port);
    int previous = -1;
    for (unsigned i = 0; i < 200; ++i) {
        int fd = connect_client(); receive_marker(fd);
        if (previous >= 0) {
            char byte; struct pollfd pfd = {previous, POLLIN, 0};
            assert(poll(&pfd, 1, 1000) > 0);
            assert(recv(previous, &byte, 1, 0) <= 0); close(previous);
        }
        previous = fd;
    }
    assert(net_channel_send_begin_for_peer(&net_response_channel, 0x7f000002U) == -1);
    assert(net_channel_send_begin_for_peer(&net_response_channel, 0x7f000001U) == 0);
    net_channel_send_end(&net_response_channel);
    pthread_t sender; assert(pthread_create(&sender, NULL, flood_sender, NULL) == 0);
    usleep(50000);
    int fd = connect_client(); receive_marker(fd);
    pthread_join(sender, NULL); close(previous); close(fd);
    net_tcp_stop(); assert(open_fds() == before);
    endpoint.port = port;
    assert(net_tcp_start(&endpoint, 1) == 0);
    fd = connect_client(); receive_marker(fd); close(fd); net_tcp_stop();
    assert(open_fds() == before);
    puts("network reconnect, blocked send, discovery and FIFO report passed");
}
