/*
 * 共享状态存储：保留原初始值、互斥锁和条件变量的生命周期。
 * State storage: retain initial values and mutex/condition-variable lifetimes.
 */
#include "app_internal.h"

uint16_t data_counter = 0;
pthread_mutex_t data_counter_mutex = PTHREAD_MUTEX_INITIALIZER;
uint32_t channel_frame_count[6] = {0};
volatile sig_atomic_t running = 1;
int app_upgrade_gate;
struct axican axican_test[MAX_CHANNELS];
const char *axican_drv_name[] = {
    "/dev/axican_0x83c00000",
    "/dev/axican_0x83c10000",
    "/dev/axican_0x83c20000",
    "/dev/axican_0x83c30000",
    "/dev/axican_0x83c40000",
    "/dev/axican_0x83c50000"
};
CanDeviceConfig can_configs[AXICAN_MAX] = {0};
pthread_mutex_t can_rx_mode_mutex = PTHREAD_MUTEX_INITIALIZER;
PacketBuffer packet_buffers[AXICAN_MAX] = {0};
pthread_mutex_t download_process_mutex = PTHREAD_MUTEX_INITIALIZER;
RingBuffer32ChSet g_can_buf_set;
RingBuffer32ChSet g_poll_buf_set;
RingBuffer32ChSet g_bcast_group_buf_set;
BroadcastSchedulerConfig g_bcast_cfg = {0};
pthread_mutex_t bcast_cfg_mutex = PTHREAD_MUTEX_INITIALIZER;
pthread_mutex_t bcast_state_mutex = PTHREAD_MUTEX_INITIALIZER;
pthread_mutex_t can_write_mutex[AXICAN_MAX];
BroadcastChannelWake g_bcast_wake[AXICAN_MAX];
uint32_t g_bcast_group_id = 0;
pthread_mutex_t bcast_group_id_mutex = PTHREAD_MUTEX_INITIALIZER;
pthread_mutex_t bcast_rx_gate_mutex = PTHREAD_MUTEX_INITIALIZER;
uint8_t g_bcast_rx_gate_open = 0;
uint64_t g_bcast_rx_gate_until_ms = 0;
pthread_mutex_t app_command_mutex = PTHREAD_MUTEX_INITIALIZER;
