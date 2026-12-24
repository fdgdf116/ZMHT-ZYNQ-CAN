#ifndef RS422_UPLOAD_PACKET_H
#define RS422_UPLOAD_PACKET_H

#include <arpa/inet.h>
#include <stdint.h>
#include <string.h>
#include "common.h"

/* 9014 wire header, including the channel field. / 9014 报文头，含通道号。 */
#define UPLOAD_DMA_PAYLOAD_MAX (1024u * 1024u)
#define FIFO_REQUEST_MAX (8u * 1024u * 1024u)
#define UPLOAD_FRAME_MAX (2u * UPLOAD_DMA_PAYLOAD_MAX)

typedef struct {
    uint32_t command;
    uint32_t length;
    uint16_t count;
    uint16_t type;
    uint16_t time;
    uint16_t crc;
    uint32_t channel;
} UploadHeader;

typedef struct {
    image_frame_info_t frame;
    UploadHeader headers[2];
} UploadFrame;

#ifdef __cplusplus
static_assert(sizeof(UploadHeader) == 20, "9014 header size");
#endif

/* Prepare headers before publishing the data slot. / 入队前准备协议头。 */
static inline int upload_frame_prepare(UploadFrame *packet, uint16_t type,
                                       uint32_t channel, uint32_t offset,
                                       uint32_t size)
{
    if (!packet || !size || (type != 3 && type != 6) ||
        size > (type == 6 ? FIFO_REQUEST_MAX : UPLOAD_FRAME_MAX))
        return -1;
    memset(packet, 0, sizeof(*packet));
    packet->frame.frame_offset = offset;
    packet->frame.frame_size = size;
    for (unsigned int i = 0; i < 2 && size; ++i) {
        // Only DMA is fragmented. One UART request has one wire header.
        uint32_t part = type == 3 && size > UPLOAD_DMA_PAYLOAD_MAX ? UPLOAD_DMA_PAYLOAD_MAX : size;
        packet->headers[i].command = htonl(0x01CCF0FFu);
        packet->headers[i].length = htonl(sizeof(uint32_t) + part);
        packet->headers[i].type = htons(type);
        packet->headers[i].channel = htonl(channel);
        size -= part;
    }
    return 0;
}

#endif
