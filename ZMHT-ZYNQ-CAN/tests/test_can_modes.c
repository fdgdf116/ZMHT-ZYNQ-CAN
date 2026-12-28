/*
 * CAN模式回归：模拟驱动错误，并验证模式切换后的唯一RX消费者。
 * CAN mode regression: mock driver failures and verify exclusive RX ownership.
 */
#include "app/app_internal.h"
#include <assert.h>

static int baud_result;
static int mode_result;
static unsigned baud_calls;
static unsigned mode_calls;

int __wrap_axican_set_baud(int fd, uint32_t baud) {
    (void)fd;
    assert(baud == 250000);
    ++baud_calls;
    if (baud_result) errno = EIO;
    return baud_result;
}

int __wrap_axican_set_mode(int fd, uint32_t mode) {
    (void)fd;
    assert(mode == ZMUAV_XCAN_MODE_NORMAL || mode == ZMUAV_XCAN_MODE_LOOPBACK);
    ++mode_calls;
    if (mode_result) errno = EIO;
    return mode_result;
}

static void receive_bytes(int fd, void *buffer, size_t size) {
    size_t received = 0;
    while (received < size) {
        struct pollfd pfd = {.fd = fd, .events = POLLIN};
        assert(poll(&pfd, 1, 3000) == 1);
        ssize_t n = read(fd, (uint8_t *)buffer + received, size - received);
        assert(n > 0);
        received += (size_t)n;
    }
}

static void test_configuration(void) {
    int replies[2], events[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, replies) == 0);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, events) == 0);
    assert(net_channel_attach(&net_response_channel, replies[0], NET_RESPONSE_PORT) == 0);
    assert(net_channel_attach(&net_event_channel, events[0], NET_EVENT_PORT) == 0);

    uint8_t storage[sizeof(ReqPacket) + sizeof(CanConfigParam)] = {0};
    ReqPacket *request = (ReqPacket *)storage;
    CanConfigParam *param = (CanConfigParam *)request->data;
    param->head = PC_STATUS_HEAD;
    param->ch_id = 0;
    param->baud_rate = 250000;
    const uint8_t data_modes[] = {NORMAL_MODE, ALONG_MODE};
    const uint8_t driver_modes[] = {ZMUAV_XCAN_MODE_NORMAL, ZMUAV_XCAN_MODE_LOOPBACK};

    for (unsigned data = 0; data < 2; ++data) {
        for (unsigned mode = 0; mode < 2; ++mode) {
            for (unsigned failures = 0; failures < 4; ++failures) {
                can_configs[0] = (CanDeviceConfig){
                    .can_id = 0, .baud_rate = 500000, .mode = 0xff,
                    .can_type = INIT_MODE, .valid = 1,
                    .state = CAN_STATE_OPENED
                };
                param->CAN_DATA_MODE = data_modes[data];
                param->mode = driver_modes[mode];
                param->xor_checksum = calculate_xor_checksum(
                    (const uint8_t *)param, sizeof(*param) - sizeof(param->xor_checksum));
                baud_result = (failures & 1) ? -1 : 0;
                mode_result = (failures & 2) ? -1 : 0;
                baud_calls = mode_calls = 0;
                app_command_can_config(-1, request);
                assert(baud_calls == 1 && mode_calls == 1);

                CAN_Send_Response reply;
                receive_bytes(replies[1], &reply, sizeof(reply));
                assert(ntohl(reply.CAN_DATA_RE_HEAD) == ACK_SYNC_WORD);
                assert(ntohl(reply.CAN_DATA_RE_LENGTH) == sizeof(reply));
                assert(ntohs(reply.CAN_DATA_RE_COMMOND) == CMD_CAN_CONFIG);
                assert(reply.CAN_DATA_RE_STATUS == (failures ? 1u : 0u));
                assert(can_configs[0].can_type == (failures ? INIT_MODE : data_modes[data]));
                assert(can_configs[0].baud_rate == (baud_result ? 500000u : 250000u));
                assert(can_configs[0].mode == (mode_result ? 0xff : driver_modes[mode]));

                unsigned expected_events = !!baud_result + !!mode_result;
                for (unsigned i = 0; i < expected_events; ++i) {
                    EventPacket event;
                    receive_bytes(events[1], &event, sizeof(event));
                    assert(event.event_id == EVENT_CAN_SENT_FAILE);
                }
                struct pollfd pfd = {.fd = events[1], .events = POLLIN};
                assert(poll(&pfd, 1, 0) == 0); /* Loopback must not fall into default. */
            }
        }
    }

    net_channel_detach(&net_response_channel, replies[0]);
    net_channel_detach(&net_event_channel, events[0]);
    close(replies[0]);
    close(replies[1]);
    close(events[0]);
    close(events[1]);
}

static void *take_along_frame(void *argument) {
    unsigned *count = argument;
    struct axican_frame frame;
    *count = can_rx_take_frames(0, ALONG_MODE, &frame, 1);
    return NULL;
}

static void test_dequeue_transition(void) {
    struct axican_frame input = {.can_id = 123}, output;
    can_configs[0].state = CAN_STATE_OPENED;
    __atomic_store_n(&can_configs[0].can_type, ALONG_MODE, __ATOMIC_RELEASE);
    assert(ringbuffer_32ch_put(&g_can_buf_set, 0, &input, AXICAN_MAX) == 1);
    assert(can_rx_take_frames(0, NORMAL_MODE, &output, 1) == 0);

    /* A consumer that saw ALONG earlier must recheck after a concurrent switch. */
    pthread_mutex_lock(&can_rx_mode_mutex);
    unsigned count = 99;
    pthread_t consumer;
    assert(pthread_create(&consumer, NULL, take_along_frame, &count) == 0);
    __atomic_store_n(&can_configs[0].can_type, NORMAL_MODE, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&can_rx_mode_mutex);
    assert(pthread_join(consumer, NULL) == 0);
    assert(count == 0);
    assert(can_rx_take_frames(0, NORMAL_MODE, &output, 1) == 1);
    assert(output.can_id == input.can_id);
}

static void wait_for_length(RingBuffer32ChSet *set, unsigned expected) {
    for (unsigned i = 0; i < 3000; ++i) {
        if (ringbuffer_32ch_len(set, 0, AXICAN_MAX) == expected) return;
        usleep(1000);
    }
    assert(!"timed out waiting for simulator queue");
}

static void test_simulator_batch_tail(void) {
    int replies[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, replies) == 0);
    assert(net_channel_attach(&net_response_channel, replies[0], NET_RESPONSE_PORT) == 0);
    PC_ARM_SIMULATOR_DATA rules[7] = {0};
    for (unsigned i = 0; i < 7; ++i) {
        rules[i].can_id = 5;
        rules[i].data_type = 0xaa;
        rules[i].rcv_len = 32; /* Existing rule: 32 / 8 - 1 = three command frames. */
    }
    rules[1].can_id = 6;
    rules[1].data_type = 0xbb;
    rules[1].rcv_len = 8;
    for (unsigned i = 0; i < 7; ++i)
        assert(ringbuffer_32ch_put(&g_simulator_buf_set, 0, &rules[i], 32) == 1);

    /* Prequeue the entire batch before starting its only consumer. */
    struct axican_frame input[4] = {
        {.can_id = 5u << 21, .data = {0xaa, 1}},
        {.can_id = 5u << 21, .data = {0xab, 2}},
        {.can_id = 5u << 21, .data = {0xac, 3}},
        {.can_id = 6u << 21, .data = {0xbb, 4}}
    };
    for (unsigned i = 0; i < 4; ++i)
        assert(ringbuffer_32ch_put(&g_can_buf_set, 0, &input[i], AXICAN_MAX) == 1);
    axican_test[0].id = 0;
    axican_test[0].f_wr.fd = 1; /* All rules have send_len=0; no device writes. */
    __atomic_store_n(&can_configs[0].can_type, ALONG_MODE, __ATOMIC_RELEASE);
    assert(can_upload_start() == 0);
    pthread_t simulator;
    assert(pthread_create(&simulator, NULL, can_simulator_run, &axican_test[0]) == 0);

    for (unsigned i = 0; i < 4; ++i) {
        ARM_PC_STATUS_DATA reply;
        receive_bytes(replies[1], &reply, sizeof(reply));
        assert(reply.type == 0x83 && reply.states == 1 && reply.ch_id == 0);
        assert(reply.idr == input[i].can_id);
        assert(reply.dw1r == input[i].data[0] && reply.dw2r == input[i].data[1]);
    }
    assert(ringbuffer_32ch_len(&g_can_buf_set, 0, AXICAN_MAX) == 0);
    running = 0;
    can_upload_stop();
    assert(pthread_join(simulator, NULL) == 0);
    running = 1;
    net_channel_detach(&net_response_channel, replies[0]);
    close(replies[0]);
    close(replies[1]);
}

static void test_simulator_pause(void) {
    PC_ARM_SIMULATOR_DATA rule = {.can_id = 5, .data_type = 0xaa, .rcv_len = 8};
    for (unsigned i = 0; i < 7; ++i)
        assert(ringbuffer_32ch_put(&g_simulator_buf_set, 0, &rule, 32) == 1);
    axican_test[0].id = 0;
    axican_test[0].f_wr.fd = 1; /* send_len remains zero; no device writes occur. */
    __atomic_store_n(&can_configs[0].can_type, ALONG_MODE, __ATOMIC_RELEASE);
    pthread_t simulator;
    assert(pthread_create(&simulator, NULL, can_simulator_run, &axican_test[0]) == 0);
    wait_for_length(&g_simulator_buf_set, 0); /* Wait for the original seven-rule preload. */

    struct axican_frame input = {.can_id = 5u << 21, .data = {0xaa, 0}}, output;
    assert(ringbuffer_32ch_put(&g_can_buf_set, 0, &input, AXICAN_MAX) == 1);
    wait_for_length(&g_can_buf_set, 0); /* ALONG still matches and consumes commands. */

    pthread_mutex_lock(&can_rx_mode_mutex);
    __atomic_store_n(&can_configs[0].can_type, NORMAL_MODE, __ATOMIC_RELEASE);
    assert(ringbuffer_32ch_put(&g_can_buf_set, 0, &input, AXICAN_MAX) == 1);
    pthread_mutex_unlock(&can_rx_mode_mutex);
    usleep(30000);
    assert(ringbuffer_32ch_len(&g_can_buf_set, 0, AXICAN_MAX) == 1);
    assert(can_rx_take_frames(0, NORMAL_MODE, &output, 1) == 1);
    assert(output.can_id == input.can_id);

    __atomic_store_n(&can_configs[0].can_type, ALONG_MODE, __ATOMIC_RELEASE);
    assert(ringbuffer_32ch_put(&g_can_buf_set, 0, &input, AXICAN_MAX) == 1);
    wait_for_length(&g_can_buf_set, 0); /* Resuming uses the existing local preload. */
    running = 0;
    assert(pthread_join(simulator, NULL) == 0);
}

int main(void) {
    test_configuration();
    assert(ringbuffer_32ch_init(&g_can_buf_set, sizeof(struct axican_frame),
                               32, AXICAN_MAX) == 0);
    assert(ringbuffer_32ch_init(&g_simulator_buf_set, sizeof(PC_ARM_SIMULATOR_DATA),
                               32, 32) == 0);
    test_dequeue_transition();
    test_simulator_batch_tail();
    test_simulator_pause();
    ringbuffer_32ch_destroy(&g_can_buf_set, AXICAN_MAX);
    ringbuffer_32ch_destroy(&g_simulator_buf_set, 32);
    puts("CAN configuration status and RX mode ownership regression passed");
    return 0;
}
