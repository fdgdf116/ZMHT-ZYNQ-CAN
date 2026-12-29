/* Use the real producer and sender threads with simulated driver queues. */
#define main can_application_main
#include "../src/main18.c"
#undef main
#include <assert.h>

static unsigned reads;
int __wrap_axican_get_frame_count(int fd)
{
    assert(fd == 8);
    return 128;
}

int __wrap_axican_read(int fd, int flags, unsigned char *buf, unsigned length)
{
    assert(fd == 8 && length == sizeof(struct axican_frame));
    assert(flags == AXICAN_READ_FLAG || flags == AXICAN_WRITE_FLAG);
    memset(buf, 0, length);
    ++reads;
    return (int)length;
}

static void check_full_rings(void)
{
    struct axican_frame f = {0};
    for (unsigned i = 0; i < 32768; ++i) {
        assert(ringbuffer_32ch_put(&g_can_buf_set, 0, &f, AXICAN_MAX));
        assert(ringbuffer_32ch_put(&g_poll_buf_set, 0, &f, AXICAN_MAX));
    }
    for (unsigned i = 0; i < 8; ++i) {
        assert(axican_read_data(8, AXICAN_READ_FLAG, 0, &f, &g_can_buf_set, AXICAN_MAX) == 128);
        assert(axican_read_data_t(8, AXICAN_WRITE_FLAG, 0, &f, &g_poll_buf_set, AXICAN_MAX) == 128);
    }
    assert(reads == 2048 && rx_drops[0] == 1024 && tx_drops[0] == 1024);
    can_upload_log_pressure();
    assert(!rx_drops[0] && !tx_drops[0]);
    can_upload_log_pressure();
    ringbuffer_32ch_reset(&g_can_buf_set, 0, AXICAN_MAX);
    ringbuffer_32ch_reset(&g_poll_buf_set, 0, AXICAN_MAX);
}

static unsigned calls, max_batch;
ssize_t __real_send(int, const void *, size_t, int);
ssize_t __wrap_send(int fd, const void *p, size_t size, int flags)
{
    assert(size && size <= 128 * 68);
    if (size / 68 > max_batch) max_batch = size / 68;
    /* Interrupt, temporary backpressure and a short send inside a record. */
    if (++calls == 1) { errno = EINTR; return -1; }
    if (calls == 2) { errno = EAGAIN; return -1; }
    return __real_send(fd, p, calls == 3 ? 17 : size, flags);
}

static void set_client(int fd)
{
    pthread_mutex_lock(&data_upload_mutex);
    upload_connect_locked(fd);
    pthread_mutex_unlock(&data_upload_mutex);
}

static void connect_pair(int pair[2])
{
    int small = 4096;
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    assert(!setsockopt(pair[0], SOL_SOCKET, SO_SNDBUF, &small, sizeof(small)));
    set_client(pair[0]);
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

/* The sender may have taken one batch before blocking on the socket lock. */
static void check_upload_queues_filled(void)
{
    for (unsigned i = 0; i < 2000; ++i) {
        pthread_mutex_lock(&queue_lock);
        bool filled = pending >= AXICAN_MAX * UPLOAD_DEPTH - UPLOAD_BATCH;
        if (filled) {
            for (unsigned ch = 0; ch < AXICAN_MAX; ++ch)
                assert(queues[ch].count >= UPLOAD_DEPTH - UPLOAD_BATCH);
        }
        pthread_mutex_unlock(&queue_lock);
        if (filled) return;
        usleep(1000);
    }
    assert(!"report producers blocked behind network lock");
}

static void consume(int fd, unsigned base, unsigned count)
{
    unsigned seen[AXICAN_MAX][2] = {{0}};
    unsigned left = count * 2 * AXICAN_MAX;
    /* Exercise both a 1 MiB host read that splits records and smaller reads.
     * MSG_WAITALL forces exact test boundaries; the final read is capped. */
    size_t chunk = base == 0 ? 1024 * 1024 : 61 * sizeof(ARM_PC_STATUS_DATA);
    size_t carry = 0;
    ARM_PC_STATUS_DATA *buf = malloc(chunk + sizeof(*buf));
    assert(buf);
    while (left) {
        size_t size = left * sizeof(*buf) - carry;
        if (size > chunk) size = chunk;
        assert(recv(fd, (uint8_t *)buf + carry, size, MSG_WAITALL) == (ssize_t)size);
        unsigned n = (size + carry) / sizeof(*buf);
        carry = (size + carry) % sizeof(*buf);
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
        if (carry) memmove(buf, buf + n, carry);
        left -= n;
    }
    assert(!carry);
    free(buf);
    for (unsigned ch = 0; ch < AXICAN_MAX; ++ch)
        assert(seen[ch][0] == count && seen[ch][1] == count);
}

int main(int argc, char **argv)
{
    unsigned rounds = argc > 1 ? atoi(argv[1]) : 2;
    assert(!ringbuffer_32ch_init(&g_can_buf_set, sizeof(struct axican_frame), 32768, AXICAN_MAX));
    assert(!ringbuffer_32ch_init(&g_poll_buf_set, sizeof(struct axican_frame), 32768, AXICAN_MAX));
    int pair[2];
    check_full_rings();
    connect_pair(pair);
    /* Distinguish the 90% sample from a peak already drained. */
    assert(sizeof(queues[0].items) == 2 * 1024 * 1024);
    assert(UPLOAD_DEPTH == 65536 && UPLOAD_WARN_LEVEL == 58983);
    assert(CAN_NICE_UPLOAD < CAN_NICE_DRIVER_READ);
    assert(CAN_NICE_DRIVER_READ < CAN_NICE_REPORT && CAN_NICE_REPORT < CAN_NICE_DEFAULT);
    queues[0].peak = UPLOAD_DEPTH;
    queues[0].count = UPLOAD_WARN_LEVEL - 1;
    can_upload_log_pressure();
    queues[0].peak = queues[0].count = UPLOAD_WARN_LEVEL;
    can_upload_log_pressure();
    queues[0].count = 0;
    can_upload_log_pressure();
    assert(!can_upload_start());
    pthread_t workers[2 * AXICAN_MAX];
    pthread_mutex_lock(&data_upload_mutex);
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
    /* Hold the socket lock until all six channels have drained both 32K rings. */
    feed(0, 32768);
    check_upload_queues_filled();
    pthread_mutex_unlock(&data_upload_mutex);
    consume(pair[1], 0, 32768);
    unsigned base = 32768;
    for (unsigned i = 0; i < rounds; ++i) {
        feed(base, 32768);
        if (!i) usleep(100000);
        consume(pair[1], base, 32768);
        base += 32768;
    }
    running = 0;
    for (unsigned i = 0; i < 2 * AXICAN_MAX; ++i) pthread_join(workers[i], NULL);
    pthread_mutex_lock(&data_upload_mutex);
    assert(max_batch == 128);
    printf("PASS CAN duplex %u reports, %u send calls, max %u\n",
           base * 2 * AXICAN_MAX, calls, max_batch);

    pthread_mutex_unlock(&data_upload_mutex);

    /* Fill the old socket, then disconnect with a queue still pending. */
    uint32_t session = upload_session();
    struct axican_frame f = {.can_id = 123};
    for (unsigned i = 0; i < 4096; ++i) send_can_transmit_response(0, 0x80, 1, &f);
    close(pair[1]);
    set_client(-1);
    close(pair[0]);
    connect_pair(pair);
    assert(upload_session() != session);
    f.can_id = 456;
    send_can_transmit_response(1, 0x80, 0, &f);
    ARM_PC_STATUS_DATA marker;
    assert(recv(pair[1], &marker, sizeof(marker), MSG_WAITALL) == sizeof(marker));
    assert(marker.ch_id == 1 && marker.idr == 456 && !marker.states);
    /* A stalled peer must not own the upload lock indefinitely. */
    for (unsigned i = 0; i < 1024; ++i) send_can_transmit_response(1, 0x80, 1, &f);
    for (unsigned i = 0; i < 5000 && upload_session(); ++i) usleep(1000);
    assert(!upload_session());
    can_upload_stop();
    close(pair[0]); close(pair[1]);
    ringbuffer_32ch_destory(&g_can_buf_set, AXICAN_MAX);
    ringbuffer_32ch_destory(&g_poll_buf_set, AXICAN_MAX);
    puts("PASS 9010 reconnect with pending reports");
}
