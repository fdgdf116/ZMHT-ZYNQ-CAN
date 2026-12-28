/*
 * 网络通道接口：封装连接发布、发送互斥和失效处理，不改变报文内容。
 * Network channels: encapsulate publication, send locking and failure handling.
 */
#ifndef ZMHT_NET_CHANNEL_H
#define ZMHT_NET_CHANNEL_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

typedef struct net_channel net_channel;

extern net_channel net_response_channel;
extern net_channel net_event_channel;
extern net_channel net_download_channel;

/* 发布当前连接；返回0成功、-1失败，调用者仍负责关闭socket。
 * Publish a connection; return 0/-1. The caller retains socket ownership.
 */
int net_channel_attach(net_channel *channel, int socket_fd, uint16_t port);
/* 仅撤下匹配的连接，不关闭描述符。
 * Unpublish only the matching connection without closing its descriptor.
 */
void net_channel_detach(net_channel *channel, int socket_fd);
/* 同时核对通道及监听器的当前连接，返回非0表示匹配。
 * Check channel and listener ownership; nonzero means current.
 */
int net_channel_is_current(net_channel *channel, int socket_fd, uint16_t port);
/* Lock-free snapshot for queued output. Zero means disconnected. Check again
 * inside the send scope so an fd reused after reconnect cannot receive old data. */
uint32_t net_channel_session(const net_channel *channel);

/* 发布上行通道，忽略输入直至断开后撤下；调用者负责最终close。
 * Publish an output channel, drain input until disconnect, then detach.
 * The caller remains responsible for the final close(socket_fd).
 */
void net_channel_wait_for_disconnect(net_channel *channel, int socket_fd, uint16_t port);

/* 自动加锁发送完整报文；返回发送长度，失败返回-1并撤下失效连接。
 * Lock and send a complete message; return its length or -1 and unpublish.
 */
ssize_t net_channel_send(net_channel *channel, const void *data, size_t length);

/* 发送事务：返回0时已持锁，必须配对send_end；返回-1时不持锁。
 * 组包、计数与发送在原锁范围内完成；持锁期间不能调用其他加锁接口。
 * Begin a send scope: 0 holds the lock and requires send_end; -1 holds none.
 * Keep construction/counters/send in scope; do not call locking APIs inside it.
 */
int net_channel_send_begin(net_channel *channel);
/* 在发送事务内额外核对上位机IPv4（主机字节序）；不匹配则释放锁。
 * Also match the peer IPv4 (host byte order); a mismatch releases the lock.
 */
int net_channel_send_begin_for_peer(net_channel *channel, uint32_t peer_address);
/* 仅在成功开始发送事务后调用；失败处理与net_channel_send一致。
 * Call only inside a successful send scope; failure handling matches send.
 */
ssize_t net_channel_send_locked(net_channel *channel, const void *data, size_t length);
/* 结束成功开始的发送事务，每次begin成功只能调用一次。
 * End a successful send scope exactly once.
 */
void net_channel_send_end(net_channel *channel);

#endif
