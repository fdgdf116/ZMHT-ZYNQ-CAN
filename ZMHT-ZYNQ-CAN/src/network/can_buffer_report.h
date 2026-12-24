/*
 * 容量报文接口：只构造既有32路报文，不读取硬件，也不负责网络发送。
 * Capacity reports: build the legacy 32-channel layout without hardware or I/O.
 */
#ifndef ZMHT_CAN_BUFFER_REPORT_H
#define ZMHT_CAN_BUFFER_REPORT_H

#include <stdint.h>

#define CAN_REPORT_CHANNELS 32U
#define CAN_REPORT_ACTIVE_CHANNELS 6U
#pragma pack(push, 1)
typedef struct {
    uint8_t channel;
    uint32_t normal_buf_remaining, pulse_buf_remaining, sim_buf_remaining;
    uint32_t dmaddr_space, vfifo_space, axififo_space;
} CanBufRemainingResponse;
typedef struct {
    uint32_t tcp_buffer_head, tcp_buffer_length;
    uint16_t tcp_buffer_count, tcp_buffer_commond;
    uint32_t tcp_buffer_checksum;
    CanBufRemainingResponse channels[CAN_REPORT_CHANNELS];
} MultiChannelBufResponse;
#pragma pack(pop)

/* 依次填写正常、广播、模拟、DMA、虚拟FIFO、AXI FIFO六类余量。
 * Fill normal, broadcast, simulator, DMA, virtual FIFO and AXI FIFO capacity.
 */
typedef void (*can_buffer_snapshot_fn)(uint8_t channel, uint32_t values[6], void *context);
/* 保留两种既有线格式：periodic非0为周期上报，0保留查询的零外层头。
 * Preserve both layouts: nonzero periodic report, or query with a zero header.
 */
void can_buffer_report_build(MultiChannelBufResponse *report, int periodic,
                             can_buffer_snapshot_fn snapshot, void *context);

#endif
