#include "app/app_internal.h"
#include <assert.h>

int main(void)
{
    enum { FRAMES = 64 };
    assert(ringbuffer_32ch_init(&g_poll_buf_set, sizeof(struct axican_frame), 128, AXICAN_MAX) == 0);
    int pair[2]; assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    assert(net_channel_attach(&net_response_channel, pair[0], NET_RESPONSE_PORT) == 0);
    assert(can_upload_start() == 0);
    pthread_t threads[AXICAN_MAX];
    for (int ch = 0; ch < AXICAN_MAX; ++ch) {
        can_configs[ch].can_type = ch % 2 ? ALONG_MODE : NORMAL_MODE;
        for (unsigned i = 0; i < FRAMES; ++i) {
            struct axican_frame frame = {.can_id=i, .can_dlc=8U << 28};
            assert(ringbuffer_32ch_put(&g_poll_buf_set, ch, &frame, AXICAN_MAX) == 1);
        }
        int *argument = malloc(sizeof(*argument)); assert(argument); *argument = ch;
        assert(pthread_create(&threads[ch], NULL, can_tx_report_run, argument) == 0);
    }
    unsigned counts[AXICAN_MAX] = {0};
    for (unsigned i = 0; i < AXICAN_MAX * FRAMES; ++i) {
        ARM_PC_STATUS_DATA report;
        size_t used = 0;
        while (used < sizeof(report)) {
            struct pollfd pfd = {pair[1], POLLIN, 0};
            assert(poll(&pfd, 1, 3000) > 0);
            ssize_t n = recv(pair[1], (uint8_t *)&report+used, sizeof(report)-used, 0);
            assert(n > 0); used += n;
        }
        unsigned ch = report.ch_id; assert(ch < AXICAN_MAX);
        assert(report.type == (ch % 2 ? 0x82 : 0x80));
        assert(report.ch_count == ++counts[ch]);
        assert(report.xor_checksum == calculate_xor_checksum((const uint8_t *)&report, sizeof(report)-4));
    }
    running = 0;
    for (unsigned ch = 0; ch < AXICAN_MAX; ++ch) {
        pthread_join(threads[ch], NULL); assert(counts[ch] == FRAMES);
    }
    can_upload_stop();
    net_channel_detach(&net_response_channel, pair[0]);
    close(pair[0]); close(pair[1]);
    ringbuffer_32ch_destroy(&g_poll_buf_set, AXICAN_MAX);
    puts("six-channel report type, counter and checksum concurrency passed");
}
