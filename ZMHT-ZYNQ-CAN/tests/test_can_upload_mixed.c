/* Real CAN report producers and sender, simulated driver rings and slow host. */
#include "app/app_internal.h"
#include <assert.h>

static unsigned batches, max_batch;
ssize_t __real_net_tcp_send_all(int fd, const void *buf, size_t len);
ssize_t __wrap_net_tcp_send_all(int fd, const void *buf, size_t len)
{
    assert(len && len % 68 == 0 && len <= 128 * 68);
    ++batches;
    if (len / 68 > max_batch) max_batch = len / 68;
    return __real_net_tcp_send_all(fd, buf, len);
}

static void connect_pair(int pair[2])
{
    int small = 4096;
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    assert(!setsockopt(pair[0], SOL_SOCKET, SO_SNDBUF, &small, sizeof(small)));
    assert(!net_channel_attach(&net_response_channel, pair[0], NET_RESPONSE_PORT));
}

static void feed(unsigned base, unsigned count)
{
    for (unsigned i = base; i < base + count; ++i)
        for (unsigned ch = 0; ch < AXICAN_MAX; ++ch) {
            struct axican_frame f = {.can_id = ch << 21, .can_dlc = 8u << 28,
                .data = {i, ~i}, .timestamp = 0x1122334400000000LL + i};
            assert(ringbuffer_32ch_put(&g_can_buf_set, ch, &f, AXICAN_MAX) == 1);
            assert(ringbuffer_32ch_put(&g_poll_buf_set, ch, &f, AXICAN_MAX) == 1);
        }
}

static void check_drained(void)
{
    for (unsigned i = 0; i < 2000; ++i) {
        unsigned queued = 0;
        for (unsigned ch = 0; ch < AXICAN_MAX; ++ch) {
            queued += ringbuffer_32ch_len(&g_can_buf_set, ch, AXICAN_MAX);
            queued += ringbuffer_32ch_len(&g_poll_buf_set, ch, AXICAN_MAX);
        }
        if (!queued) return;
        usleep(1000);
    }
    assert(!"report producers blocked behind network lock");
}

static void consume(int fd, unsigned base, unsigned count)
{
    unsigned seen[AXICAN_MAX][2] = {{0}};
    unsigned left = count * 2 * AXICAN_MAX;
    while (left) {
        ARM_PC_STATUS_DATA buf[61]; /* deliberately cross batch boundaries */
        unsigned n = left < 61 ? left : 61;
        size_t size = n * sizeof(*buf);
        assert(recv(fd, buf, size, MSG_WAITALL) == (ssize_t)size);
        for (unsigned i = 0; i < n; ++i) {
            ARM_PC_STATUS_DATA *r = buf + i;
            unsigned ch = r->ch_id;
            assert(ch < AXICAN_MAX && (r->type == 0x80 || r->type == 0x81));
            int rx = r->type == 0x81;
            assert(r->PC_arm_head == PC_ARM_STATUS_WORD && ntohl(r->PC_arm_length) == 48);
            assert(ntohl(r->pc_arm_chind) == ch && r->head == PC_STATUS_HEAD);
            assert(r->direction == 1 && r->length == 48 && r->idr == ch << 21);
            assert(r->ch_count == 2 * base + seen[ch][0] + seen[ch][1] + 1);
            unsigned seq = base + seen[ch][rx]++;
            assert(r->dw1r == seq && r->dw2r == ~seq);
            assert(r->drcr == (rx ? 8 : 8u << 28));
            assert(r->states == !rx && r->xor_states == !rx);
            if (rx) assert(r->timestamp == 0x1122334400000000ULL + seq);
            assert(r->xor_checksum == calculate_xor_checksum((uint8_t *)r, sizeof(*r) - 4));
        }
        left -= n;
    }
    for (unsigned ch = 0; ch < AXICAN_MAX; ++ch)
        assert(seen[ch][0] == count && seen[ch][1] == count);
}

int main(int argc, char **argv)
{
    unsigned rounds = argc > 1 ? atoi(argv[1]) : 2;
    assert(!ringbuffer_32ch_init(&g_can_buf_set, sizeof(struct axican_frame), 32768, AXICAN_MAX));
    assert(!ringbuffer_32ch_init(&g_poll_buf_set, sizeof(struct axican_frame), 32768, AXICAN_MAX));
    int pair[2];
    connect_pair(pair);
    assert(!can_upload_start());
    pthread_t workers[2 * AXICAN_MAX];
    assert(!net_channel_send_begin(&net_response_channel));
    for (unsigned i = 0; i < 2 * AXICAN_MAX; ++i) {
        int *arg = malloc(sizeof(*arg));
        assert(arg);
        *arg = i % AXICAN_MAX;
        if (i < AXICAN_MAX) {
            can_configs[i].can_type = NORMAL_MODE;
            can_configs[i].state = CAN_STATE_OPENED;
        }
        assert(!pthread_create(&workers[i], NULL,
            i < AXICAN_MAX ? can_rx_report_run : can_tx_report_run, arg));
    }
    feed(0, 1024);
    check_drained();
    net_channel_send_end(&net_response_channel);
    consume(pair[1], 0, 1024);
    unsigned base = 1024;
    for (unsigned i = 0; i < rounds; ++i) {
        feed(base, 32768);
        if (!i) usleep(100000);
        consume(pair[1], base, 32768);
        base += 32768;
    }
    running = 0;
    for (unsigned i = 0; i < 2 * AXICAN_MAX; ++i) pthread_join(workers[i], NULL);
    can_upload_stop();
    assert(max_batch == 128);
    printf("PASS CAN duplex %u reports, %u batches, max %u\n",
           base * 2 * AXICAN_MAX, batches, max_batch);

    /* Fill the old socket, then disconnect with a queue still pending. */
    running = 1;
    assert(!can_upload_start());
    uint32_t session = net_channel_session(&net_response_channel);
    struct axican_frame f = {.can_id = 123};
    for (unsigned i = 0; i < 4096; ++i) app_response_send_can_tx(0, 0x80, 1, &f);
    close(pair[1]);
    net_channel_detach(&net_response_channel, pair[0]);
    close(pair[0]);
    connect_pair(pair);
    assert(net_channel_session(&net_response_channel) != session);
    f.can_id = 456;
    app_response_send_can_tx(1, 0x80, 0, &f);
    ARM_PC_STATUS_DATA marker;
    assert(recv(pair[1], &marker, sizeof(marker), MSG_WAITALL) == sizeof(marker));
    assert(marker.ch_id == 1 && marker.idr == 456 && !marker.states);
    can_upload_stop();
    net_channel_detach(&net_response_channel, pair[0]);
    close(pair[0]); close(pair[1]);
    ringbuffer_32ch_destroy(&g_can_buf_set, AXICAN_MAX);
    ringbuffer_32ch_destroy(&g_poll_buf_set, AXICAN_MAX);
    puts("PASS 9010 reconnect with pending reports");
}
