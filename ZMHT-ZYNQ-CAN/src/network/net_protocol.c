/*
 * 协议工具实现：按原包头规则组包、检查和同步分发，不直接访问硬件。
 * Protocol implementation: frame, validate and dispatch using existing headers.
 * 收包缓冲区属于接收循环，业务回调不得保存其中帧指针。
 * Receive storage belongs to the loop; handlers must not retain frame pointers.
 */
#include "net_protocol.h"
#include <errno.h>
#include <string.h>
#include <sys/socket.h>

uint16_t net_read_u16(const void *p)
{
    const uint8_t *b = p;
    return (uint16_t)((uint16_t)b[0] << 8 | b[1]);
}

uint32_t net_read_u32(const void *p)
{
    const uint8_t *b = p;
    return (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 |
           (uint32_t)b[2] << 8 | b[3];
}

void net_write_u16(void *p, uint16_t v)
{
    uint8_t *b = p;
    b[0] = (uint8_t)(v >> 8); b[1] = (uint8_t)v;
}

void net_write_u32(void *p, uint32_t v)
{
    uint8_t *b = p;
    b[0] = (uint8_t)(v >> 24); b[1] = (uint8_t)(v >> 16);
    b[2] = (uint8_t)(v >> 8); b[3] = (uint8_t)v;
}

void net_header_checksum(uint8_t *h)
{
    for (unsigned i = 0; i < 4; ++i) h[12+i] = h[i] ^ h[i+4] ^ h[i+8];
}

void net_build_header(uint8_t *h, uint32_t sync, uint32_t length,
                      uint16_t counter, uint16_t command)
{
    net_write_u32(h, sync); net_write_u32(h+4, length);
    net_write_u16(h+8, counter); net_write_u16(h+10, command);
    net_header_checksum(h);
}

int net_frame_peek(const uint8_t *b, size_t used, size_t capacity,
                   uint32_t sync, size_t *frame_size)
{
    if (!b || !frame_size || capacity < NET_HEADER_SIZE) return -3;
    *frame_size = 0;
    if (used < NET_HEADER_SIZE) return 0;
    if (net_read_u32(b) != sync) return -1;
    for (unsigned i = 0; i < 4; ++i)
        if (b[12+i] != (uint8_t)(b[i] ^ b[i+4] ^ b[i+8])) return -2;
    uint32_t length = net_read_u32(b+4);
    if (length > capacity - NET_HEADER_SIZE) return -3;
    *frame_size = NET_HEADER_SIZE + length;
    return used >= *frame_size;
}

uint32_t net_crc32(const void *data, size_t length)
{
    const uint8_t *b = data;
    uint32_t crc = UINT32_MAX;
    while (length--) {
        crc ^= *b++;
        for (unsigned i = 0; i < 8; ++i)
            crc = (crc >> 1) ^ (0xedb88320U & (0U - (crc & 1U)));
    }
    return crc ^ UINT32_MAX;
}

int net_command_receive(int fd, net_frame_handler_fn handler, void *context)
{
    union { uint64_t alignment; uint8_t bytes[NET_COMMAND_CAPACITY]; } storage;
    size_t used = 0;
    for (;;) {
        ssize_t n = recv(fd, storage.bytes + used, sizeof(storage.bytes) - used, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return n < 0 ? -1 : 0;
        used += (size_t)n;
        for (;;) {
            size_t length;
            int status = net_frame_peek(storage.bytes, used, sizeof(storage.bytes),
                                        NET_REQUEST_SYNC, &length);
            if (status == 0) break;
            size_t consume = status < 0 ? 1 : length;
            if (status > 0 && handler(fd, storage.bytes, length, context) != 0) return -1;
            used -= consume;
            memmove(storage.bytes, storage.bytes + consume, used);
        }
    }
}
