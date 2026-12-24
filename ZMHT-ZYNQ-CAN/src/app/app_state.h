/*
 * 仅应用内部共享状态；由app_state.c单点定义，不作为对外状态接口。
 * Internal shared state, defined once in app_state.c; not a public state API.
 */
#ifndef ZMHT_APP_STATE_H
#define ZMHT_APP_STATE_H

#include <signal.h>
#include "app_types.h"
#include "ringbuffer_channels.h"

extern uint16_t data_counter;
extern pthread_mutex_t data_counter_mutex;
extern uint32_t channel_frame_count[6];
extern volatile sig_atomic_t running;
extern int app_upgrade_gate;
extern struct axican axican_test[MAX_CHANNELS];
extern const char *axican_drv_name[];
extern CanDeviceConfig can_configs[AXICAN_MAX];
/* 数据模式切换与RX批量出队互斥；锁顺序为command -> mode，不得反向加锁。
 * Serialize mode changes and RX dequeue batches; lock order is command -> mode.
 * 网络发送及CAN写入必须在释放mode锁之后进行。
 * Send network replies and write CAN only after releasing the mode lock.
 */
extern pthread_mutex_t can_rx_mode_mutex;
extern PacketBuffer packet_buffers[AXICAN_MAX];
/* 保留连接替换与下载入队的串行范围，旧连接仅完成当前批次。
 * Retain replacement/enqueue serialization; an old connection finishes its current batch.
 */
extern pthread_mutex_t download_process_mutex;
extern RingBuffer32ChSet g_can_buf_set;
extern RingBuffer32ChSet g_poll_buf_set;
extern RingBuffer32ChSet g_bcast_group_buf_set;
extern BroadcastSchedulerConfig g_bcast_cfg;
extern pthread_mutex_t bcast_cfg_mutex;
/* 原广播锁顺序：state -> cfg/rx_gate/group_id/wake；禁止反向获取state。
 * Existing order: state -> cfg/rx_gate/group_id/wake; never acquire state in reverse.
 * CAN写入及网络应答仍在释放state后执行。
 * CAN writes and network replies still run after releasing state.
 */
extern pthread_mutex_t bcast_state_mutex;
extern pthread_mutex_t can_write_mutex[AXICAN_MAX];
extern BroadcastChannelWake g_bcast_wake[AXICAN_MAX];
extern uint32_t g_bcast_group_id;
extern pthread_mutex_t bcast_group_id_mutex;
extern pthread_mutex_t bcast_rx_gate_mutex;
extern uint8_t g_bcast_rx_gate_open;
extern uint64_t g_bcast_rx_gate_until_ms;
extern pthread_mutex_t app_command_mutex;

#endif /* ZMHT_APP_STATE_H */
