/*
 * TCP服务实现：监听器、当前连接代次、线程回收及完整报文发送。
 * TCP implementation: listeners, connection generations, cleanup and full sends.
 * 保留既有连接替换、保活及发送期限，不处理CAN业务负载。
 * Preserve replacement, keepalive and send deadlines; do not interpret CAN data.
 */
#include "net_tcp.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define NET_LISTENERS 4
#define NET_CONNECTIONS 24
typedef struct { int fd; uint16_t port; pthread_t thread; int started; int current_fd; uint64_t generation; net_client_handler_fn handler; } listener;
typedef struct { int shutdown_fd; uint64_t generation; listener *server; int *argument; net_client_handler_fn handler; } connection;
static listener listeners[NET_LISTENERS];
static connection connections[NET_CONNECTIONS];
static pthread_mutex_t server_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t server_idle = PTHREAD_COND_INITIALIZER;
static int server_running;
static size_t listener_count, client_count;

uint16_t net_tcp_bound_port(size_t index)
{
    return index < listener_count ? listeners[index].port : 0;
}

void net_tcp_configure_client(int fd)
{
    int one = 1, idle = 60, interval = 10, probes = 3;
    struct timeval timeout = {5, 0};
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &interval, sizeof(interval));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &probes, sizeof(probes));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    fcntl(fd, F_SETFD, FD_CLOEXEC);
}

uint32_t net_tcp_peer_address(int fd)
{
    struct sockaddr_in address;
    socklen_t length = sizeof(address);
    if (getpeername(fd, (struct sockaddr *)&address, &length) != 0 ||
        address.sin_family != AF_INET) return 0;
    return ntohl(address.sin_addr.s_addr);
}

ssize_t net_tcp_send_all(int fd, const void *data, size_t size)
{
    const uint8_t *bytes = data;
    size_t done = 0;
    struct timespec started;
    clock_gettime(CLOCK_MONOTONIC, &started);
    while (done < size) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        long elapsed = (now.tv_sec-started.tv_sec)*1000 + (now.tv_nsec-started.tv_nsec)/1000000;
        if (elapsed >= 3000) { errno = ETIMEDOUT; return -1; }
        ssize_t n = send(fd, bytes + done, size - done, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd pfd = {fd, POLLOUT, 0};
            int ret = poll(&pfd, 1, (int)(3000-elapsed));
            if (ret < 0 && errno == EINTR) continue;
            if (ret <= 0 || (pfd.revents & (POLLERR|POLLHUP|POLLNVAL))) {
                if (!ret) errno = ETIMEDOUT;
                return -1;
            }
            continue;
        }
        if (n <= 0) return -1;
        done += (size_t)n;
    }
    return (ssize_t)done;
}

int net_tcp_client_is_current(int fd, uint16_t port)
{
    pthread_mutex_lock(&server_mutex);
    int current = listener_count == 0;
    for (size_t i = 0; i < listener_count; ++i)
        if (listeners[i].port == port) current = listeners[i].current_fd == fd;
    pthread_mutex_unlock(&server_mutex);
    return current;
}

static void *net_connection_run(void *arg)
{
    connection *client = arg;
    client->handler(client->argument);
    pthread_mutex_lock(&server_mutex);
    if (client->server->generation == client->generation) client->server->current_fd = -1;
    close(client->shutdown_fd);
    client->shutdown_fd = -1;
    --client_count;
    pthread_cond_broadcast(&server_idle);
    pthread_mutex_unlock(&server_mutex);
    return NULL;
}

static void *net_listener_run(void *arg)
{
    listener *server = arg;
    for (;;) {
        struct pollfd pfd = {server->fd, POLLIN, 0};
        int ready = poll(&pfd, 1, 250);
        pthread_mutex_lock(&server_mutex);
        int active = server_running;
        pthread_mutex_unlock(&server_mutex);
        if (!active) break;
        if (ready <= 0 || !(pfd.revents & POLLIN)) continue;
        int fd = accept4(server->fd, NULL, NULL, SOCK_CLOEXEC);
        if (fd < 0) continue;
        net_tcp_configure_client(fd);
        int *argument = malloc(sizeof(*argument));
        if (!argument) { close(fd); continue; }
        *argument = fd;
        pthread_mutex_lock(&server_mutex);
        connection *client = NULL;
        for (unsigned i = 0; i < NET_CONNECTIONS; ++i)
            if (connections[i].shutdown_fd < 0) { client = &connections[i]; break; }
        if (!server_running || !client) {
            pthread_mutex_unlock(&server_mutex); close(fd); free(argument); continue;
        }
        for (unsigned i = 0; i < NET_CONNECTIONS; ++i)
            if (connections[i].shutdown_fd >= 0 && connections[i].server == server)
                shutdown(connections[i].shutdown_fd, SHUT_RDWR);
        /* A separate descriptor prevents shutdown racing the handler's final close. */
        client->shutdown_fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
        client->argument = argument; client->handler = server->handler;
        client->server = server; client->generation = server->generation+1;
        pthread_t thread;
        int ret = client->shutdown_fd < 0 ? -1 : pthread_create(&thread, NULL, net_connection_run, client);
        if (ret != 0) {
            if (client->shutdown_fd >= 0) close(client->shutdown_fd);
            client->shutdown_fd = -1; close(fd); free(argument);
        } else { server->current_fd = fd; server->generation = client->generation; ++client_count; pthread_detach(thread); }
        pthread_mutex_unlock(&server_mutex);
    }
    return NULL;
}

void net_tcp_stop(void)
{
    pthread_mutex_lock(&server_mutex);
    server_running = 0;
    for (unsigned i = 0; i < NET_CONNECTIONS; ++i)
        if (connections[i].shutdown_fd >= 0) shutdown(connections[i].shutdown_fd, SHUT_RDWR);
    pthread_mutex_unlock(&server_mutex);
    for (size_t i = 0; i < listener_count; ++i) {
        if (listeners[i].started) pthread_join(listeners[i].thread, NULL);
        close(listeners[i].fd);
    }
    listener_count = 0;
    pthread_mutex_lock(&server_mutex);
    while (client_count) pthread_cond_wait(&server_idle, &server_mutex);
    pthread_mutex_unlock(&server_mutex);
}

int net_tcp_start(const net_tcp_endpoint *endpoints, size_t count)
{
    if (!endpoints || !count || count > NET_LISTENERS || listener_count) return -1;
    for (unsigned i = 0; i < NET_CONNECTIONS; ++i) connections[i].shutdown_fd = -1;
    server_running = 1;
    for (size_t i = 0; i < count; ++i) {
        int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        if (fd < 0) goto fail;
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        struct sockaddr_in address = {0};
        address.sin_family = AF_INET; address.sin_port = htons(endpoints[i].port);
        address.sin_addr.s_addr = htonl(INADDR_ANY);
        if (bind(fd, (struct sockaddr *)&address, sizeof(address)) || listen(fd, 8)) {
            close(fd); goto fail;
        }
        socklen_t address_length = sizeof(address);
        if (getsockname(fd, (struct sockaddr *)&address, &address_length)) { close(fd); goto fail; }
        listeners[i] = (listener){.fd=fd, .port=ntohs(address.sin_port), .current_fd=-1, .handler=endpoints[i].handler};
        ++listener_count;
        if (pthread_create(&listeners[i].thread, NULL, net_listener_run, &listeners[i])) goto fail;
        listeners[i].started = 1;
    }
    return 0;
fail:
    net_tcp_stop();
    return -1;
}
