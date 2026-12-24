/* 以采样轮次验证 9012 反馈，避免依赖主机时钟精度。
 * Count sample rounds, independent of the host's scheduling latency. */
#include "app/app_internal.h"
#include <assert.h>

static unsigned ticks;
static int receiver;
static MultiChannelBufResponse reports[14];
int __wrap_usleep(useconds_t delay)
{
    if (delay == 100000) return 0;
    assert(delay == 500);
    assert(ticks < 14);
    assert(recv(receiver, reports + ticks, sizeof reports[0], MSG_WAITALL) == sizeof reports[0]);
    if (++ticks == 12) {
        PC_ARM_DATA_DATA frame = {0};
        assert(ringbuffer_32ch_put(&g_data_buf_set, 0, &frame, 32) == 1);
    }
    if (ticks == 14) running = 0;
    return 0;
}

int main(void)
{
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    assert(net_channel_attach(&net_download_channel, sockets[0], NET_DOWNLOAD_PORT) == 0);
    assert(!ringbuffer_32ch_init(&g_data_buf_set, sizeof(PC_ARM_DATA_DATA), 8, 32));
    assert(!ringbuffer_32ch_init(&g_simulator_buf_set, sizeof(PC_ARM_SIMULATOR_DATA), 8, 32));
    assert(!ringbuffer_32ch_init(&g_bcast_group_buf_set, sizeof(BroadcastFrameGroup), 8, AXICAN_MAX));
    receiver = sockets[1];
    running = 1;
    net_buffer_report_run(NULL);
    for (int i = 1; i < 12; ++i) assert(!memcmp(reports, reports + i, sizeof reports[0]));
    assert(!memcmp(reports + 12, reports + 13, sizeof reports[0]));
    assert(reports[12].channels[0].normal_buf_remaining + 1 ==
           reports[11].channels[0].normal_buf_remaining);
    assert(recv(sockets[1], reports, 1, MSG_DONTWAIT) < 0 && errno == EAGAIN);
    net_channel_detach(&net_download_channel, sockets[0]);
    close(sockets[0]);
    close(sockets[1]);
    ringbuffer_32ch_destroy(&g_data_buf_set, 32);
    ringbuffer_32ch_destroy(&g_simulator_buf_set, 32);
    ringbuffer_32ch_destroy(&g_bcast_group_buf_set, AXICAN_MAX);
    return 0;
}
