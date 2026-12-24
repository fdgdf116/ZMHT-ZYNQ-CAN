/*
 * 拆分回归：固定原协议布局，并核对共享状态仍只初始化一次。
 * Split regression: retain legacy layouts and single-definition initial state.
 */
#include "app/app_internal.h"
#include <assert.h>

_Static_assert(sizeof(EventPacket) == 84, "legacy event layout");
_Static_assert(sizeof(CanConfigParam) == 48, "legacy CAN config layout");
_Static_assert(sizeof(BroadcastConfigParam) == 40, "legacy broadcast config layout");
_Static_assert(sizeof(CAN_Send_Response_r) == 16, "legacy information header");
_Static_assert(sizeof(CAN_Send_Response) == 20, "legacy status reply layout");
_Static_assert(sizeof(VersionQueryResponse) == 20, "legacy version reply layout");
_Static_assert(sizeof(PC_ARM_DATA_DATA) == 48, "legacy download frame layout");
_Static_assert(sizeof(ARM_PC_STATUS_DATA) == 68, "legacy TX feedback layout");
_Static_assert(sizeof(CAN_ARM_PC_DATA) == 68, "legacy RX feedback layout");
_Static_assert(sizeof(PC_ARM_SIMULATOR_DATA) == 288, "legacy simulator layout");
_Static_assert(sizeof(SecondPulseData) == 9, "legacy pulse layout");
_Static_assert(sizeof(DATA_ReqPacket) == 20, "legacy download header");
_Static_assert(sizeof(ReqPacket) == 16, "legacy command header");
_Static_assert(offsetof(CanConfigParam, timestamp) == 36, "legacy config timestamp");
_Static_assert(offsetof(PC_ARM_DATA_DATA, timestamp) == 36, "legacy CAN timestamp");
_Static_assert(offsetof(ARM_PC_STATUS_DATA, timestamp) == 56, "legacy TX timestamp");
_Static_assert(offsetof(CAN_ARM_PC_DATA, timestamp) == 56, "legacy RX timestamp");
_Static_assert(offsetof(PC_ARM_SIMULATOR_DATA, send_data) == 32, "legacy simulator data");
_Static_assert(offsetof(DATA_ReqPacket, data) == 20, "legacy download payload");
_Static_assert(offsetof(ReqPacket, data) == 16, "legacy command payload");

int main(void)
{
    assert(running == 1);
    assert(app_upgrade_gate == 0 && data_counter == 0);
    assert(g_bcast_group_id == 0 && g_bcast_rx_gate_open == 0);
    assert(g_bcast_rx_gate_until_ms == 0 && g_bcast_cfg.enable == 0);
    assert(g_can_buf_set.channels == NULL && g_poll_buf_set.channels == NULL);
    assert(g_bcast_group_buf_set.channels == NULL);
    for (unsigned ch = 0; ch < AXICAN_MAX; ++ch) {
        assert(can_configs[ch].valid == 0 && can_configs[ch].state == CAN_STATE_CLOSED);
        assert(channel_frame_count[ch] == 0 && !packet_buffers[ch].is_active);
        assert(g_bcast_wake[ch].pending == 0);
    }
    assert(pthread_mutex_lock(&data_counter_mutex) == 0);
    assert(pthread_mutex_unlock(&data_counter_mutex) == 0);
    puts("application layouts and shared initial state passed");
    return 0;
}
