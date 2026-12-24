/*
 * 通道实现：内部持有socket及互斥锁，调用方只通过接口操作连接。
 * Channel implementation: keep sockets and locks private behind the channel API.
 * 发送失败仅shutdown并撤下连接，最终close仍由连接处理线程执行。
 * Send failure shuts down/unpublishes; the connection handler owns final close.
 */
#include "net_channel.h"
#include "net_tcp.h"
#include <errno.h>
#include <pthread.h>
#include <sys/socket.h>

struct net_channel {
    pthread_mutex_t mutex;
    int fd;
};

net_channel net_response_channel = {PTHREAD_MUTEX_INITIALIZER, -1};
net_channel net_event_channel = {PTHREAD_MUTEX_INITIALIZER, -1};
net_channel net_download_channel = {PTHREAD_MUTEX_INITIALIZER, -1};

int net_channel_attach(net_channel *channel, int fd, uint16_t port)
{
    pthread_mutex_lock(&channel->mutex);
    if (!net_tcp_client_is_current(fd, port)) {
        pthread_mutex_unlock(&channel->mutex);
        return -1;
    }
    if (channel->fd >= 0 && channel->fd != fd) {
        shutdown(channel->fd, SHUT_RDWR);
    }
    channel->fd = fd;
    pthread_mutex_unlock(&channel->mutex);
    return 0;
}

void net_channel_detach(net_channel *channel, int fd)
{
    pthread_mutex_lock(&channel->mutex);
    if (channel->fd == fd) channel->fd = -1;
    pthread_mutex_unlock(&channel->mutex);
}

int net_channel_is_current(net_channel *channel, int fd, uint16_t port)
{
    pthread_mutex_lock(&channel->mutex);
    int current = channel->fd == fd && net_tcp_client_is_current(fd, port);
    pthread_mutex_unlock(&channel->mutex);
    return current;
}

void net_channel_wait_for_disconnect(net_channel *channel, int fd, uint16_t port)
{
    net_tcp_configure_client(fd);
    if (net_channel_attach(channel, fd, port) != 0) return;

    uint8_t ignored[64];
    for (;;) {
        ssize_t received = recv(fd, ignored, sizeof(ignored), 0);
        if (received < 0 && errno == EINTR) continue;
        if (received <= 0) break;
    }
    net_channel_detach(channel, fd);
}

int net_channel_send_begin(net_channel *channel)
{
    pthread_mutex_lock(&channel->mutex);
    if (channel->fd < 0) {
        pthread_mutex_unlock(&channel->mutex);
        return -1;
    }
    return 0;
}

int net_channel_send_begin_for_peer(net_channel *channel, uint32_t peer_address)
{
    if (net_channel_send_begin(channel) != 0) return -1;
    if (net_tcp_peer_address(channel->fd) != peer_address) {
        net_channel_send_end(channel);
        return -1;
    }
    return 0;
}

void net_channel_send_end(net_channel *channel)
{
    pthread_mutex_unlock(&channel->mutex);
}

ssize_t net_channel_send_locked(net_channel *channel, const void *data, size_t length)
{
    if (channel->fd < 0) { errno = ENOTCONN; return -1; }
    ssize_t sent = net_tcp_send_all(channel->fd, data, length);
    if (sent < 0) {
        int saved = errno;
        shutdown(channel->fd, SHUT_RDWR);
        channel->fd = -1;
        errno = saved;
    }
    return sent;
}

ssize_t net_channel_send(net_channel *channel, const void *data, size_t length)
{
    pthread_mutex_lock(&channel->mutex);
    ssize_t result = net_channel_send_locked(channel, data, length);
    pthread_mutex_unlock(&channel->mutex);
    return result;
}
