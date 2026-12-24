#include <cassert>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "../src/hardware/fifo_engine.cpp"

static std::vector<unsigned char> transmitted[FIFO_NUM];
static unsigned int write_limit[FIFO_NUM];
static unsigned int unmap_count;
static unsigned int close_count;
static bool fail_payload_allocation;
static bool fail_bar_open;

extern "C" void *__real_malloc(size_t size);
extern "C" void *__wrap_malloc(size_t size)
{
    if (fail_payload_allocation && size == AXI_FIFO_DATA_SIZE) return NULL;
    return __real_malloc(size);
}

static unsigned int channel_of(stream_fifo_reg_t *reg)
{
    unsigned int channel = reg - g_axififo_info->fifo_reg;
    assert(channel < FIFO_NUM);
    return channel;
}

extern "C" unsigned int stream_fifo_read_data_len(stream_fifo_reg_t *) { return 0; }
extern "C" unsigned int stream_fifo_read_data(stream_fifo_reg_t *, unsigned char *, int)
{
    return 0;
}
extern "C" int stream_fifo_write_data(stream_fifo_reg_t *reg, unsigned char *data, int size)
{
    unsigned int channel = channel_of(reg);
    assert(size > 0 && size <= static_cast<int>(AXIFIFO_CHUNK_MAX));
    unsigned int available = reg->cfg->TDFV > 4 ? reg->cfg->TDFV - 4 : 0;
    unsigned int sent = static_cast<unsigned int>(size);
    if (sent > available) sent = available;
    if (write_limit[channel] && sent > write_limit[channel]) sent = write_limit[channel];
    transmitted[channel].insert(transmitted[channel].end(), data, data + sent);
    return sent;
}
extern "C" void stream_fifo_reset(stream_fifo_reg_t *) {}
extern "C" int pcie_bar_open(void) { return fail_bar_open ? -1 : 0; }
extern "C" void pcie_bar_close(void) { ++close_count; }
extern "C" void *pcie_bar_mmap(unsigned int, unsigned int size) { return calloc(1, size); }
extern "C" void pcie_bar_munmap(void *address, unsigned int)
{
    ++unmap_count;
    free(address);
}

static void make_fixture(unsigned int slots = 2)
{
    assert(!g_axififo_info && !fifo_recv_started && !fifo_send_started);
    __atomic_store_n(&fifo_stopping, 0, __ATOMIC_RELEASE);
    g_axififo_info = static_cast<axififo_info_t *>(calloc(1, sizeof(axififo_info_t)));
    assert(g_axififo_info);
    for (unsigned int channel = 0; channel < FIFO_NUM; ++channel) {
        fifo_data_info_t *directions[2] = {
            &g_axififo_info->fifo_data_info[channel],
            &g_axififo_info->fifo_tx_data_info[channel]
        };
        for (unsigned int direction = 0; direction < 2; ++direction) {
            fifo_data_info_t *fifo = directions[direction];
            fifo->map_size = (slots + 1) * AXI_FIFO_BUF_UNIT_SIZE;
            fifo->data = static_cast<unsigned char *>(calloc(1, fifo->map_size));
            unsigned int element_size = direction == 0 ? sizeof(UploadFrame) : sizeof(fifo_tx_chunk_t);
            fifo->fifo_data_rb = ringbuffer_create(slots * element_size, element_size);
            assert(fifo->data && fifo->fifo_data_rb);
        }
        g_axififo_info->fifo_reg[channel].cfg = static_cast<config_reg_t *>(calloc(1, sizeof(config_reg_t)));
        g_axififo_info->fifo_reg[channel].send_data = calloc(1, sizeof(uint32_t));
        assert(g_axififo_info->fifo_reg[channel].cfg && g_axififo_info->fifo_reg[channel].send_data);
        g_axififo_info->fifo_reg[channel].cfg->TDFV = 1024;
        transmitted[channel].clear();
        write_limit[channel] = 0;
    }
}

static void test_invalid_descriptors()
{
    make_fixture();
    fifo_data_info_t &rx = g_axififo_info->fifo_data_info[0];
    UploadFrame valid;
    assert(upload_frame_prepare(&valid, 6, 0, 0, 12) == 0);
    const unsigned int offsets[] = {UINT32_MAX - 7u, rx.map_size, 1, 0, 0, 0};
    const unsigned int sizes[] = {12, 12, 12, 0, rx.map_size + 1, 12};
    for (unsigned int i = 0; i < 6; ++i) {
        UploadFrame invalid = valid;
        invalid.frame.frame_offset = offsets[i];
        invalid.frame.frame_size = sizes[i];
        if (i == 5) invalid.headers[0].channel = htonl(1);
        assert(ringbuffer_put(rx.fifo_data_rb, &invalid, sizeof(invalid)) == 1);
        unsigned char *data = reinterpret_cast<unsigned char *>(1);
        UploadFrame output;
        assert(rx_fifo_upload_get(0, &output, &data) == 0 && data == NULL);
        assert(ringbuffer_is_empty(rx.fifo_data_rb));
    }
    memset(rx.data, 0x5a, 12);
    assert(ringbuffer_put(rx.fifo_data_rb, &valid, sizeof(valid)) == 1);
    unsigned char *data = NULL;
    UploadFrame output;
    assert(rx_fifo_upload_get(0, &output, &data) == 12 && data == rx.data);
    assert(fifo_memcpy_rb_avail(255) == 0);
    assert(fifo_tx_try_memcpy_data(255, rx.data, 12) == -1);
    fifo_tx_memcpy_data(255, rx.data, 12);

    fifo_tx_chunk_t bad_tx = {{12, UINT32_MAX - 7u}, 12};
    assert(ringbuffer_put(g_axififo_info->fifo_tx_data_info[0].fifo_data_rb,
                         &bad_tx, sizeof(bad_tx)) == 1);
    assert(axififo_transmit_round() == 0);
    assert(!g_axififo_info->pending_tx[0].active && transmitted[0].empty());
    axififo_data_destory();
}

static void test_blocked_channel_and_slot_lifetime()
{
    make_fixture();
    std::vector<unsigned char> first(508, 0x13);
    std::vector<unsigned char> second(508, 0x27);
    std::vector<unsigned char> third(508, 0x39);
    assert(fifo_tx_try_memcpy_data(0, first.data(), first.size()) == 0);
    assert(fifo_tx_try_memcpy_data(1, second.data(), second.size()) == 0);
    assert(fifo_tx_try_memcpy_data(15, third.data(), 34) == 0);
    write_limit[0] = 7;
    g_axififo_info->fifo_reg[0].cfg->TDFV = 507;
    assert(axififo_transmit_round() == 508 + 34);
    g_axififo_info->fifo_reg[0].cfg->TDFV = 508;
    assert(axififo_transmit_round() == 7);
    assert(g_axififo_info->pending_tx[0].active && g_axififo_info->pending_tx[0].sent == 7);
    assert(g_axififo_info->rx[0].count == 1);
    g_axififo_info->fifo_reg[0].cfg->TDFV = 4;
    assert(fifo_tx_try_memcpy_data(0, second.data(), second.size()) == 0);
    assert(fifo_tx_try_memcpy_data(0, third.data(), third.size()) == 0);
    assert(fifo_tx_try_memcpy_data(0, first.data(), first.size()) == 1);
    assert(axififo_transmit_round() == 0);
    assert(fifo_tx_try_memcpy_data(15, first.data(), 77) == 0);
    assert(axififo_transmit_round() == 77);
    assert(transmitted[0].size() == 7 && transmitted[15].size() == 34 + 77);

    g_axififo_info->fifo_reg[0].cfg->TDFV = 1024;
    unsigned int rounds = 0;
    while (g_axififo_info->pending_tx[0].active ||
           !ringbuffer_is_empty(g_axififo_info->fifo_tx_data_info[0].fifo_data_rb)) {
        assert(++rounds < 300);
        assert(axififo_transmit_round() > 0);
    }
    std::vector<unsigned char> expected = first;
    expected.insert(expected.end(), second.begin(), second.end());
    expected.insert(expected.end(), third.begin(), third.end());
    assert(transmitted[0] == expected);
    assert(g_axififo_info->rx[0].count == 3);  // no duplicate lengths on short writes
    axififo_data_destory();
}

struct TxToken {
    uint32_t source;
    uint32_t sequence;
    unsigned char payload[56];
};
struct ProducerContext { uint32_t source; unsigned int *completed; };

static void *produce_tokens(void *argument)
{
    ProducerContext *context = static_cast<ProducerContext *>(argument);
    for (unsigned int sequence = 0; sequence < 4000; ++sequence) {
        TxToken token;
        memset(&token, sequence & 255, sizeof(token));
        token.source = context->source;
        token.sequence = sequence;
        fifo_tx_memcpy_data(0, reinterpret_cast<unsigned char *>(&token), sizeof(token));
    }
    __atomic_add_fetch(context->completed, 1, __ATOMIC_RELEASE);
    return NULL;
}

static void test_two_network_producers()
{
    make_fixture(128);
    pthread_t producers[2];
    unsigned int completed = 0;
    ProducerContext contexts[2] = {{0, &completed}, {1, &completed}};
    for (unsigned int i = 0; i < 2; ++i)
        assert(pthread_create(&producers[i], NULL, produce_tokens, &contexts[i]) == 0);
    do {
        if (!axififo_transmit_round()) sched_yield();
    } while (__atomic_load_n(&completed, __ATOMIC_ACQUIRE) != 2 ||
             g_axififo_info->pending_tx[0].active ||
             !ringbuffer_is_empty(g_axififo_info->fifo_tx_data_info[0].fifo_data_rb));
    for (unsigned int i = 0; i < 2; ++i) assert(pthread_join(producers[i], NULL) == 0);
    assert(transmitted[0].size() == 8000 * sizeof(TxToken));
    unsigned int next_sequence[2] = {};
    for (unsigned int offset = 0; offset < transmitted[0].size(); offset += sizeof(TxToken)) {
        TxToken token;
        memcpy(&token, transmitted[0].data() + offset, sizeof(token));
        assert(token.source < 2 && token.sequence == next_sequence[token.source]++);
        for (unsigned int i = 0; i < sizeof(token.payload); ++i)
            assert(token.payload[i] == (token.sequence & 255));
    }
    assert(next_sequence[0] == 4000 && next_sequence[1] == 4000);
    axififo_data_destory();
}

static void test_worker_shutdown_and_failure_cleanup()
{
    unsigned int closes_before_initialization = close_count;
    axififo_data_destory();
    assert(close_count == closes_before_initialization && !g_axififo_info);
    fail_bar_open = true;
    assert(axififo_data_init() != 0);
    axififo_data_destory();
    assert(close_count == closes_before_initialization && !g_axififo_info);
    fail_bar_open = false;
    make_fixture();
    std::vector<unsigned char> payload(508, 0x51);
    assert(fifo_tx_try_memcpy_data(0, payload.data(), payload.size()) == 0);
    write_limit[0] = 7;
    assert(axififo_transmit_round() == 7);
    g_axififo_info->fifo_reg[0].cfg->TDFV = 4;
    unsigned int previous_unmaps = unmap_count;
    assert(pthread_create(&fifo_recv_thread, NULL, axififo_recv_data_pthread, NULL) == 0);
    fifo_recv_started = true;
    assert(pthread_create(&fifo_send_thread, NULL, axififo_send_data_pthread, NULL) == 0);
    fifo_send_started = true;
    axififo_data_destory();
    assert(!g_axififo_info && !fifo_recv_started && !fifo_send_started);
    assert(unmap_count == previous_unmaps + 2 * FIFO_NUM);
    axififo_data_destory();

    unsigned int previous_closes = close_count;
    fail_payload_allocation = true;
    assert(axififo_data_init() != 0);
    fail_payload_allocation = false;
    assert(!g_axififo_info && !fifo_recv_started && !fifo_send_started && !fifo_bar_opened);
    assert(close_count == previous_closes + 1);
}

int main()
{
    test_invalid_descriptors();
    test_blocked_channel_and_slot_lifetime();
    test_two_network_producers();
    test_worker_shutdown_and_failure_cleanup();
    puts("FIFO stability tests passed: descriptors, fairness, slot lifetime, two producers and shutdown");
    return 0;
}
