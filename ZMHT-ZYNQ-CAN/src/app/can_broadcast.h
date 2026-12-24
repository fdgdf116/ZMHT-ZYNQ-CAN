/*
 * PPS广播：保留组队列、接收窗口、调度模式及原锁顺序。
 * PPS broadcast: retain groups, receive window, modes and lock ordering.
 */
#ifndef ZMHT_APP_CAN_BROADCAST_H
#define ZMHT_APP_CAN_BROADCAST_H

#include "app_types.h"
#include "ringbuffer_channels.h"

/*
 * 内部工作线程遵循原pthread参数所有权；协议与时序保持不变。
 * Worker entries retain original pthread argument ownership and timing.
 */

uint32_t broadcast_buffer_available(uint8_t ch);
/* 调用方必须已持有bcast_state_mutex；不自行改变外层锁范围。
 * The caller must hold bcast_state_mutex; retain the outer lock scope.
 */
void reset_broadcast_buffers(void);
void app_command_broadcast_config(int sock, ReqPacket *req);
void set_broadcast_rx_gate(uint8_t open);
/* 自行按原顺序获取广播锁；0成功，负值表示原校验或容量错误。
 * Acquire broadcast locks in the existing order; return 0 or a legacy negative error.
 */
int enqueue_broadcast_group(uint8_t target_ch, const PC_ARM_DATA_DATA *frames, size_t frame_count);
uint32_t select_broadcast_mask_on_pps(void);
void process_broadcast_pps(void);
void *can_pps_run(void *arg);
/* 自行保护领取唤醒和取组事务；返回1取到组、0没有可用组。
 * Lock wakeup/group consumption; return 1 for a group or 0 when unavailable.
 */
uint32_t take_broadcast_group(uint8_t can_id, BroadcastFrameGroup *group);
void *can_broadcast_tx_run(void *parameter);

#endif /* ZMHT_APP_CAN_BROADCAST_H */
