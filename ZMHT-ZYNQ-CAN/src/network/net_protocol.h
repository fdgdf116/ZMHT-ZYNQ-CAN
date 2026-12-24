/*
 * 网络协议接口：显式字节序、包头校验、流式组包和CRC，不定义CAN业务。
 * Protocol utilities: byte order, header checks, stream framing and CRC.
 */
#ifndef ZMHT_NET_PROTOCOL_H
#define ZMHT_NET_PROTOCOL_H

#include <stddef.h>
#include <stdint.h>

#define NET_COMMAND_PORT 9009
#define NET_RESPONSE_PORT 9010
#define NET_EVENT_PORT 9011
#define NET_DOWNLOAD_PORT 9012
#define NET_REQUEST_SYNC 0x03CCF0FFU
#define NET_RESPONSE_SYNC 0x05CCF0FFU
#define NET_HEADER_SIZE 16U
#define NET_COMMAND_CAPACITY 4096U

/* 读写网络大端整数；调用者保证指针范围有效。
 * Read/write big-endian integers; the caller supplies valid buffer ranges.
 */
uint16_t net_read_u16(const void *p);
uint32_t net_read_u32(const void *p);
void net_write_u16(void *p, uint16_t value);
void net_write_u32(void *p, uint32_t value);
/* 构造或更新16字节外层头；不改变旧协议的业务负载。
 * Build/update the 16-byte header without changing legacy payloads.
 */
void net_header_checksum(uint8_t *header);
void net_build_header(uint8_t *header, uint32_t sync, uint32_t length,
                      uint16_t counter, uint16_t command);
/* 只检查缓冲区，不消费数据；1完整、0未完整、-1同步、-2校验、-3长度。
 * Inspect without consuming: 1 complete, 0 incomplete, -1 sync,
 * -2 XOR checksum, -3 length.
 */
int net_frame_peek(const uint8_t *bytes, size_t used, size_t capacity,
                   uint32_t sync, size_t *frame_size);
/* 返回原CRC-32/ISO-HDLC结果，仅用于内容校验，不提供身份认证。
 * Compute CRC-32/ISO-HDLC for integrity, not authentication.
 */
uint32_t net_crc32(const void *data, size_t length);

typedef int (*net_frame_handler_fn)(int socket_fd, const uint8_t *frame,
                                   size_t length, void *context);
/* 持续接收并同步分发完整帧；回调内的frame仅在本次调用中有效。
 * Receive and dispatch frames synchronously; frame storage is callback-scoped.
 * 返回0表示对端关闭，-1表示接收或回调失败；不关闭socket。
 * Return 0 on peer close or -1 on receive/callback failure; do not close fd.
 */
int net_command_receive(int socket_fd, net_frame_handler_fn handler, void *context);

#endif
