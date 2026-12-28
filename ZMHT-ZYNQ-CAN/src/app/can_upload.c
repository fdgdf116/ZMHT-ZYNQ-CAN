/* CAN 9010: driver readers -> report workers -> per-channel queues -> one sender.
 * Only the sender takes the network lock. Control replies share that lock so they
 * can run between batches, never in the middle of a CAN record.
 */
#include "app_internal.h"

enum {
    UPLOAD_DEPTH = 16384,   /* independent RX + TX report budget per CAN channel */
    UPLOAD_WARN_LEVEL = (UPLOAD_DEPTH * 90 + 99) / 100,
    UPLOAD_BATCH = 128,
    UPLOAD_QUANTUM = 16,
    UPLOAD_NICE = -2
};

typedef struct {
    struct axican_frame frame;
    uint8_t channel, type, status;
} PendingReport;

typedef struct {
    PendingReport items[UPLOAD_DEPTH];
    unsigned head, count, peak;
} UploadQueue;

static UploadQueue queues[AXICAN_MAX];
static pthread_mutex_t queue_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ready = PTHREAD_COND_INITIALIZER;
static pthread_cond_t space = PTHREAD_COND_INITIALIZER;
static pthread_t sender;
static bool active;
static unsigned pending, next_channel;
static uint32_t queue_session;

/* Called once per second by the main loop. Never print in the driver readers
 * or with a queue/socket lock held. Drop counters cover software ring puts only. */
void can_upload_log_pressure(void)
{
    unsigned peaks[AXICAN_MAX];
    pthread_mutex_lock(&queue_lock);
    for (unsigned ch = 0; ch < AXICAN_MAX; ++ch) {
        /* Only a queue still near full at sampling time warrants a log. */
        peaks[ch] = queues[ch].count >= UPLOAD_WARN_LEVEL ? queues[ch].peak : 0;
        queues[ch].peak = queues[ch].count;
    }
    pthread_mutex_unlock(&queue_lock);
    for (unsigned ch = 0; ch < AXICAN_MAX; ++ch) {
        unsigned rx = __atomic_exchange_n(&axican_test[ch].rx_report_drops, 0, __ATOMIC_RELAXED);
        unsigned tx = __atomic_exchange_n(&axican_test[ch].tx_report_drops, 0, __ATOMIC_RELAXED);
        if (!peaks[ch]) continue;
        fprintf(stderr, "[CAN 9010] ch=%u upload_peak=%u/%u rx_pending=%u tx_pending=%u "
                "rx_ring_drops=%u tx_ring_drops=%u\n", ch, peaks[ch], UPLOAD_DEPTH,
                ringbuffer_32ch_len(&g_can_buf_set, ch, AXICAN_MAX),
                ringbuffer_32ch_len(&g_poll_buf_set, ch, AXICAN_MAX), rx, tx);
    }
}

/* Called under queue_lock. Reports from a replaced connection are never replayed. */
static void select_session(uint32_t session)
{
    if (queue_session == session) return;
    for (unsigned ch = 0; ch < AXICAN_MAX; ++ch)
        queues[ch].head = queues[ch].count = 0;
    queue_session = session;
    pending = 0;
    pthread_cond_broadcast(&space);
}

static void enqueue_reports(uint32_t session, uint8_t ch, uint8_t type, uint8_t status,
                            const struct axican_frame *frames, unsigned count)
{
    if (!session || !count || ch >= AXICAN_MAX) return;
    UploadQueue *q = &queues[ch];
    pthread_mutex_lock(&queue_lock);
    while (active && session == net_channel_session(&net_response_channel)) {
        select_session(session);
        if (UPLOAD_DEPTH - q->count >= count) {
            for (unsigned i = 0; i < count; ++i) {
                unsigned tail = (q->head + q->count) % UPLOAD_DEPTH;
                q->items[tail] = (PendingReport){frames[i], ch, type, status};
                ++q->count;
            }
            if (q->count > q->peak) q->peak = q->count;
            if (!pending) pthread_cond_signal(&ready);
            pending += count;
            break;
        }
        /* Only this channel is full. Release the queue lock and retain this
         * batch locally. Driver readers continue to use the original rings. */
        pthread_cond_wait(&space, &queue_lock);
    }
    pthread_mutex_unlock(&queue_lock);
}

/* Simulator responses and failed writes use the same ordered stream. */
void app_response_send_can_tx(uint8_t ch, uint8_t type, uint8_t status,
                              const struct axican_frame *frame)
{
    enqueue_reports(net_channel_session(&net_response_channel), ch, type, status, frame, 1);
}

static unsigned take_batch(PendingReport *batch, uint32_t *session)
{
    unsigned n = 0;
    pthread_mutex_lock(&queue_lock);
    while (active && !pending) pthread_cond_wait(&ready, &queue_lock);
    *session = queue_session;
    while (active && pending && n < UPLOAD_BATCH) {
        UploadQueue *q = &queues[next_channel];
        next_channel = (next_channel + 1) % AXICAN_MAX;
        for (unsigned i = 0; i < UPLOAD_QUANTUM && q->count && n < UPLOAD_BATCH; ++i) {
            batch[n++] = q->items[q->head];
            q->head = (q->head + 1) % UPLOAD_DEPTH;
            --q->count;
            --pending;
        }
    }
    pthread_cond_broadcast(&space);
    pthread_mutex_unlock(&queue_lock);
    return n;
}

/* Both legacy layouts are 20-byte headers followed by 48-byte CAN records.
 * RX uses a decoded DLC and the hardware timestamp. TX retains the raw DLC,
 * status bytes and host timestamp. Assign counters in actual wire order.
 */
_Static_assert(sizeof(ARM_PC_STATUS_DATA) == 68 && sizeof(CAN_ARM_PC_DATA) == 68,
               "CAN 9010 wire size");
static void encode_report(ARM_PC_STATUS_DATA *out, const PendingReport *item)
{
    const struct axican_frame *frame = &item->frame;
    bool rx = item->type == 0x81;
    *out = (ARM_PC_STATUS_DATA){
        .PC_arm_head = PC_ARM_STATUS_WORD,
        .PC_arm_length = reverse_4bytes(sizeof(*out) - 20),
        .pc_arm_chind = reverse_4bytes(item->channel),
        .head = PC_STATUS_HEAD,
        .direction = 1,
        .type = item->type,
        .length = 0x30,
        .ch_id = item->channel,
        .total_count = rx ? app_counter_next() : app_counter_peek_next(),
        .ch_count = __atomic_add_fetch(&channel_frame_count[item->channel], 1, __ATOMIC_RELAXED),
        .idr = frame->can_id,
        .drcr = rx ? frame->can_dlc >> 28 : frame->can_dlc,
        .dw1r = frame->data[0],
        .dw2r = frame->data[1],
        .states = item->status,
        .xor_states = item->status,
        .timestamp = frame->timestamp
    };
    if (!rx) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        out->timestamp = (uint64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
    }
    out->xor_checksum = calculate_xor_checksum((const uint8_t *)out, sizeof(*out) - 4);
}

static void *upload_run(void *unused)
{
    (void)unused;
    pthread_setname_np(pthread_self(), "can_9010_tx");
    can_use_normal_sched(-1, "CAN 9010 TX", UPLOAD_NICE);
    PendingReport batch[UPLOAD_BATCH];
    ARM_PC_STATUS_DATA wire[UPLOAD_BATCH];
    uint32_t session;
    unsigned count;
    while ((count = take_batch(batch, &session)) != 0) {
        if (net_channel_send_begin(&net_response_channel) != 0) continue;
        /* Check after acquiring the send lock, including when an fd was reused. */
        if (session == net_channel_session(&net_response_channel)) {
            for (unsigned i = 0; i < count; ++i) encode_report(&wire[i], &batch[i]);
            if (net_channel_send_locked(&net_response_channel, wire, count * sizeof(*wire)) < 0)
                perror("[CAN 9010] batch send");
        }
        net_channel_send_end(&net_response_channel);
    }
    return NULL;
}

int can_upload_start(void)
{
    pthread_mutex_lock(&queue_lock);
    if (active) {
        pthread_mutex_unlock(&queue_lock);
        return EALREADY;
    }
    int rc = pthread_create(&sender, NULL, upload_run, NULL);
    active = (rc == 0);
    pthread_mutex_unlock(&queue_lock);
    return rc;
}

void can_upload_stop(void)
{
    pthread_mutex_lock(&queue_lock);
    bool join = active;
    active = false;
    select_session(0);
    pthread_cond_signal(&ready);
    pthread_mutex_unlock(&queue_lock);
    if (join) pthread_join(sender, NULL);
}

static void *report_run(void *parameter, bool rx)
{
    if (!parameter) return NULL;
    int ch = *(int *)parameter;
    free(parameter);
    if (ch < 0 || ch >= AXICAN_MAX) return NULL;
    can_use_normal_sched(ch, rx ? "RX REPORT" : "TX REPORT", 0);
    struct axican_frame frames[DEQUEUE_BATCH_SIZE];
    while (running) {
        uint32_t session = net_channel_session(&net_response_channel);
        unsigned n = 0;
        uint8_t type;
        if (rx) {
            /* Mode check and dequeue remain atomic with the simulator. */
            n = can_rx_take_frames(ch, NORMAL_MODE, frames, DEQUEUE_BATCH_SIZE);
            type = 0x81;
        } else {
            while (n < DEQUEUE_BATCH_SIZE &&
                   ringbuffer_32ch_get(&g_poll_buf_set, ch, &frames[n], AXICAN_MAX) == 1)
                ++n;
            type = __atomic_load_n(&can_configs[ch].can_type, __ATOMIC_ACQUIRE) == ALONG_MODE
                       ? 0x82 : 0x80;
        }
        if (n) enqueue_reports(session, ch, type, rx ? 0 : 1, frames, n);
        else usleep(1000);
    }
    return NULL;
}

void *can_tx_report_run(void *parameter) { return report_run(parameter, false); }
void *can_rx_report_run(void *parameter) { return report_run(parameter, true); }
