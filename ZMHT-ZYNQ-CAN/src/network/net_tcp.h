/*
 * TCP服务接口：统一监听、连接替换及发送，保留各端口的原有业务用途。
 * TCP service: centralize listeners, connection replacement and complete sends.
 */
#ifndef ZMHT_NETWORK_TCP_H
#define ZMHT_NETWORK_TCP_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

typedef void *(*net_client_handler_fn)(void *socket_pointer);
typedef struct {
    uint16_t port;
    net_client_handler_fn handler;
} net_tcp_endpoint;

/* 同步绑定所有端口；返回0成功、-1失败，失败时回收已启动的监听器。
 * Bind all endpoints; return 0/-1 and roll back listeners on failure.
 * 处理函数负责释放int指针及最终close；handler owns the int pointer and fd.
 */
int net_tcp_start(const net_tcp_endpoint *endpoints, size_t count);
/* 停止监听并唤醒连接，等待处理线程退出。
 * Stop listeners, wake connections and wait for handlers to finish.
 */
void net_tcp_stop(void);
/* 保持原3秒整包期限；返回完整长度或-1，不接管socket所有权。
 * Preserve the 3-second message deadline; return size/-1 without owning fd.
 */
ssize_t net_tcp_send_all(int socket_fd, const void *data, size_t size);
/* 设置既有保活、发送超时及关闭继承属性。
 * Apply existing keepalive, send timeout and close-on-exec settings.
 */
void net_tcp_configure_client(int socket_fd);
/* 获取对端IPv4，使用主机字节序；读取失败或非IPv4连接返回0。
 * Return peer IPv4 in host byte order, or 0 if unavailable/non-IPv4.
 */
uint32_t net_tcp_peer_address(int socket_fd);
/* 返回非0表示连接仍为该端口的当前连接。
 * Return nonzero if this is the port's current connection.
 */
int net_tcp_client_is_current(int socket_fd, uint16_t port);
/* 返回监听器实际绑定端口；下标无效时返回0。
 * Return the listener's bound port, or 0 for an invalid index.
 */
uint16_t net_tcp_bound_port(size_t index);

#endif
