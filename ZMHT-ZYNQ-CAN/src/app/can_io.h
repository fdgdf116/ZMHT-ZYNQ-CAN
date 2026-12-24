/*
 * CAN收发：保留驱动读取、普通发送及发送反馈监控流程。
 * CAN I/O: retain driver reads, normal transmission and TX-feedback monitoring.
 */
#ifndef ZMHT_APP_CAN_IO_H
#define ZMHT_APP_CAN_IO_H

#include "app_types.h"
#include "ringbuffer_channels.h"

/*
 * 内部工作线程遵循原pthread参数所有权；协议与时序保持不变。
 * Worker entries retain original pthread argument ownership and timing.
 */

/* parameter借用全局struct axican，须在线程join前一直有效。
 * Borrow a global struct axican until its worker has been joined.
 */
void *can_rx_run(void* parameter);
void *can_tx_run(void* parameter);
void *can_tx_monitor_run(void* parameter);

/* 仅当前数据模式对应的消费者可领取RX帧，防止模式切换时竞争出队。
 * Only the current data-mode consumer may dequeue RX frames during transitions.
 */
uint32_t can_rx_take_frames(uint8_t can_id, uint8_t data_mode,
                            struct axican_frame *frames, uint32_t capacity);

#endif /* ZMHT_APP_CAN_IO_H */
