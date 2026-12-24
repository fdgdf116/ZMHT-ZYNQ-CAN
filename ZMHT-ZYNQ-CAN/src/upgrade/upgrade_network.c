/* 维护线程独占升级连接和半包缓存，只有升级工作线程能执行擦写。 */
#include "upgrade_network.h"
#include "upgrade_manager.h"
#include "network/net_discovery.h"
#include "network/net_protocol.h"
#include "network/net_tcp.h"
#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* Accept the reply channel first, even when both connects arrive together. */
enum { REPLY, COMMAND, EVENT, PORT_COUNT };
static const uint16_t ports[] = {UPGRADE_RESPONSE_PORT, UPGRADE_COMMAND_PORT, UPGRADE_EVENT_PORT};
static int servers[PORT_COUNT];
static pthread_t thread;
static int running;

typedef struct {
    int fd[PORT_COUNT];
    uint32_t peer;
    uint8_t bytes[NET_COMMAND_CAPACITY];
    size_t used;
} maintenance;

static void disconnect(maintenance *m, int slot)
{
    if (m->fd[slot] < 0) return;
    close(m->fd[slot]);
    m->fd[slot] = -1;
    if (slot == COMMAND) {
        m->used = 0;
        net_discovery_controller_change(-1);
    } else if (slot == REPLY) {
        /* Never execute a delayed request on a replacement reply connection. */
        disconnect(m, COMMAND);
        m->peer = 0;
    }
}

static void accept_client(maintenance *m, int slot)
{
    int fd = accept4(servers[slot], NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (fd < 0) return;
    uint32_t peer = net_tcp_peer_address(fd);
    if (!peer || (m->peer && m->peer != peer) || (slot == COMMAND && m->fd[REPLY] < 0)) {
        close(fd);
        return;
    }
    net_tcp_configure_client(fd);
    disconnect(m, slot);
    m->fd[slot] = fd;
    if (slot == REPLY) {
        m->peer = peer;
        if (m->fd[EVENT] >= 0 && net_tcp_peer_address(m->fd[EVENT]) != peer)
            disconnect(m, EVENT);
    }
    if (slot == COMMAND) net_discovery_controller_change(1);
}

static int dispatch(maintenance *m, const uint8_t *frame, size_t length)
{
    uint16_t cmd = net_read_u16(frame+10);
    uint8_t response[NET_HEADER_SIZE + UPGRADE_CAPABILITY_SIZE];
    uint8_t *body = response + NET_HEADER_SIZE;
    size_t size = upgrade_manager_handle_command(m->peer, cmd, frame+NET_HEADER_SIZE,
                                                 length-NET_HEADER_SIZE, body);
    /* The local health/store diagnostics extend the V0.1 wire enums. */
    if (net_read_u32(body+8) == UPGRADE_HEALTH_FAILED)
        net_write_u32(body+8, UPGRADE_FAILED_UNRECOVERED);
    if (net_read_u32(body+28) > 20) net_write_u32(body+28, 20);
    net_build_header(response, NET_RESPONSE_SYNC, size, net_read_u16(frame+8), cmd);
    size += NET_HEADER_SIZE;
    if (net_tcp_send_all(m->fd[REPLY], response, size) != (ssize_t)size) return -1;
    if (cmd == 0x0207 && net_read_u32(body+4) == 1)
        upgrade_manager_reboot_after_reply(m->peer);
    return 0;
}

static void read_commands(maintenance *m)
{
    ssize_t n = recv(m->fd[COMMAND], m->bytes+m->used, sizeof(m->bytes)-m->used, 0);
    if (n <= 0) {
        if (!n || (errno != EINTR && errno != EAGAIN)) disconnect(m, COMMAND);
        return;
    }
    m->used += (size_t)n;
    size_t offset = 0;
    while (offset < m->used) {
        size_t length;
        int status = net_frame_peek(m->bytes+offset, m->used-offset, sizeof(m->bytes),
                                    NET_REQUEST_SYNC, &length);
        if (!status) break;
        if (status < 0) { ++offset; continue; }
        if (dispatch(m, m->bytes+offset, length)) {
            disconnect(m, REPLY);
            return;
        }
        offset += length;
    }
    m->used -= offset;
    if (offset) memmove(m->bytes, m->bytes+offset, m->used);
}

static void *serve(void *unused)
{
    (void)unused;
    maintenance m = {.fd = {-1, -1, -1}};
    while (__atomic_load_n(&running, __ATOMIC_ACQUIRE)) {
        struct pollfd fds[2*PORT_COUNT];
        for (int i=0; i<PORT_COUNT; ++i) {
            fds[i] = (struct pollfd){servers[i], POLLIN, 0};
            fds[PORT_COUNT+i] = (struct pollfd){m.fd[i], POLLIN, 0};
        }
        int ready = poll(fds, 2*PORT_COUNT, 200);
        if (ready <= 0) continue;
        /* Reply/event sockets are output-only. No event frame is defined in V0.1. */
        for (int i=0; i<PORT_COUNT; ++i)
            if (i != COMMAND && fds[PORT_COUNT+i].revents) disconnect(&m, i);
        for (int i=0; i<PORT_COUNT; ++i)
            if (fds[i].revents & POLLIN) accept_client(&m, i);
        if (m.fd[COMMAND] >= 0 && fds[PORT_COUNT+COMMAND].revents)
            read_commands(&m);
    }
    disconnect(&m, REPLY);
    disconnect(&m, EVENT);
    return NULL;
}

int upgrade_network_start(void)
{
    if (__atomic_load_n(&running, __ATOMIC_ACQUIRE)) return -1;
    int count = 0;
    while (count < PORT_COUNT) {
        struct sockaddr_in addr = {.sin_family=AF_INET, .sin_port=htons(ports[count])};
        int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        if (fd < 0) goto fail;
        servers[count++] = fd;
        int one = 1;
        if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) ||
            bind(fd, (struct sockaddr *)&addr, sizeof(addr)) || listen(fd, 4)) {
            fprintf(stderr, "Upgrade TCP %u: %s\n", ports[count-1], strerror(errno));
            goto fail;
        }
    }
    __atomic_store_n(&running, 1, __ATOMIC_RELEASE);
    if (!pthread_create(&thread, NULL, serve, NULL)) return 0;
    __atomic_store_n(&running, 0, __ATOMIC_RELEASE);
fail:
    while (count) close(servers[--count]);
    return -1;
}

void upgrade_network_stop(void)
{
    if (!__atomic_exchange_n(&running, 0, __ATOMIC_ACQ_REL)) return;
    pthread_join(thread, NULL);
    for (int i=0; i<PORT_COUNT; ++i) close(servers[i]);
}
