/* Exercise production worker startup/stop/join against simulated DMA allocations.
 * 使用模拟DMA分配，验证实际线程在空队列、缓存失败、满队列及IRQ等待时退出。
 */
#include <cassert>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "../src/system/system.cpp"
#undef min
#undef max

static std::atomic<unsigned> sync_calls[2];
static std::atomic<unsigned> irq_calls;
static std::atomic<bool> sync_failure(true);
static unsigned allocations[2], releases[2], resets[2];
static std::atomic<bool> fail_irq(false);
// Inject a halted RX engine, stale IRQ and real completion. / 模拟停机、旧中断和有效完成。
static std::atomic<unsigned> scenario(0), events(0), recoveries_test(0);
static bool fail_tx_init;
static bool fail_shutdown;

extern "C" int sgdma_init(int, const char* device, struct dma_addr_info* address,
                            unsigned size, struct sgdma_info* dma)
{
    std::memset(dma, 0, sizeof(*dma));
    dma->fd = dma->mem_fd = -1;
    const unsigned direction = std::strstr(device, "irq_0") ? 1 : 0;
    if (!direction && fail_tx_init) return -1;
    dma->fd = dma->mem_fd = static_cast<int>(direction + 10);
    dma->dma_base_addr = static_cast<int*>(std::calloc(1, 4096));
    dma->mem_vir_base = static_cast<unsigned char*>(std::calloc(1, size));
    dma->map_size = size;
    dma->addr_info = *address;
    assert(dma->dma_base_addr && dma->mem_vir_base);
    ++allocations[direction];
    return 0;
}

extern "C" int sgdma_channel_shutdown(struct sgdma_info* dma, int receive)
{
    assert(dma && dma->mem_vir_base);
    if (receive && scenario.load() && !dma_workers_stopping()) {
        ++recoveries_test;
        dma->dma_base_addr[0x34/4] = 0;
        return 0;
    }
    if (receive) assert(!dma_rx_started);
    else assert(!dma_tx_started[0] && !dma_cache_started);
    if (fail_shutdown) { errno = ETIMEDOUT; return -1; }
    ++resets[receive ? 1 : 0];
    return 0;
}

extern "C" void sgdma_exit(struct sgdma_info* dma)
{
    const unsigned direction = dma->mem_fd == 11 ? 1 : 0;
    assert(resets[direction] == releases[direction] + 1);
    if (direction) assert(!dma_rx_started);
    else assert(!dma_tx_started[0] && !dma_cache_started);
    std::free(dma->mem_vir_base);
    std::free(dma->dma_base_addr);
    dma->mem_vir_base = NULL;
    dma->dma_base_addr = NULL;
    dma->map_size = 0;
    dma->fd = dma->mem_fd = -1;
    ++releases[direction];
}

extern "C" int do_sync(int fd, unsigned long, uint32_t, uint32_t, uint64_t*)
{
    assert(fd == 10 || fd == 11);
    ++sync_calls[fd - 10];
    if (!sync_failure.load()) return 0;
    errno = EIO;
    return -1;
}

extern "C" int SelectBlock(struct sgdma_info* dma)
{
    assert(dma && dma->mem_vir_base);
    if (fail_irq.load()) { errno = EIO; return -1; }
    if (scenario.load() == 3) {
        // Old IRQ while busy, then completion with no IRQ / 先旧中断，后无中断完成。
        unsigned n = ++events;
        dma->dma_base_addr[1] = n == 1 ? 0 : 2;
        return n == 1;
    }
    if (scenario.load()) {
        unsigned n = ++events;
        dma->dma_base_addr[0x34/4] = scenario.load()==2 || n==1 ? 0x11 : n==3 ? 2 : 0;
        usleep(1000);
        return n <= 2 ? 1 : 0;
    }
    ++irq_calls;
    usleep(1000);
    return 0;
}
extern "C" void mm2s_dma_enable(struct sgdma_info*) {}
extern "C" void mm2s_dma_disable(struct sgdma_info*) {}
extern "C" void s2mm_dma_enable(struct sgdma_info*) {}
extern "C" void s2mm_dma_disable(struct sgdma_info*) {}
extern "C" void push_mm2s_dma(struct sgdma_info*, unsigned, int) {}
extern "C" void get_s2mm_dma(struct sgdma_info*, unsigned, int) {}
extern "C" unsigned getdatacount(struct sgdma_info*) { return RECV_DMA_DATA_SIZE; }

static void wait_for_calls(const std::atomic<unsigned>& count, unsigned previous)
{
    for (unsigned i = 0; i < 2000; ++i) {
        if (count.load() > previous) return;
        usleep(1000);
    }
    assert(!"worker did not reach the expected wait");
}

static void assert_clean(void)
{
    assert(!dma_rx_started && !dma_cache_started && !dma_tx_started[0]);
    assert(!data_info[0].data_stream.dma_data_rb);
    assert(!rx_data_info[0].data_stream.dma_data_rb);
    assert(!data_info[0].sgdma_tx.mem_vir_base);
    assert(!rx_data_info[0].sgdma_tx.mem_vir_base);
    assert(allocations[0] == releases[0] && allocations[1] == releases[1]);
}

int main(void)
{
    // 64 KiB records fit beyond sixteen slots without overwriting an in-flight frame.
    sgdma_data_info rx = {};
    rx.sgdma_tx.map_size = DMA_SIZE_MAX_L;
    unsigned slots = 0;
    while (rx_reserve_range(rx)) {
        rx.ringbuf_offset += RX_ALIGN;
        assert(++slots <= 544);
    }
    assert(slots == 513);
    rx.protected_offset = RECV_DMA_DATA_SIZE;
    assert(!rx_reserve_range(rx));
    rx.protected_offset += RX_ALIGN;
    assert(rx_reserve_range(rx) && rx.ringbuf_offset == 0);
    rx.ringbuf_offset += RX_ALIGN;
    assert(!rx_reserve_range(rx));

    /* No TX mutex exists during early RX failure cleanup. */
    assert(!data_mutex_initialized[0]);
    dma_workers_request_stop();
    system_exit();
    recv_dma_exit();
    assert_clean();
    unsigned previous = sync_calls[1].load();
    assert(recv_dma_init() == 0);
    wait_for_calls(sync_calls[1], previous);
    assert(!data_mutex_initialized[0]);
    recv_dma_exit();
    assert_clean();

    /* RX retries a failing cache ioctl while the TX cache waits on an empty queue. */
    previous = sync_calls[1].load();
    assert(recv_dma_init() == 0);
    assert(system_init() == 0);
    wait_for_calls(sync_calls[1], previous);
    system_exit();
    recv_dma_exit();
    assert_clean();

    /* A TX cache block must not make shutdown wait forever for a successful ioctl. */
    assert(system_init() == 0);
    unsigned char* span = NULL;
    unsigned length = 0;
    assert(network_dma_reserve(&span, &length, network_dma_epoch()) == 0 && length == NETWORK_TX_BLOCK_SIZE);
    previous = sync_calls[0].load();
    network_dma_received(length);
    wait_for_calls(sync_calls[0], previous);
    system_exit();
    assert_clean();

    // Purge a synchronizing block, queued data and a partial producer span.
    assert(system_init() == 0);
    unsigned epoch = network_dma_epoch();
    previous = sync_calls[0].load();
    for (int i=0; i<3; ++i) {
        assert(network_dma_reserve(&span, &length, epoch) == 0);
        network_dma_received(i==2 ? 20 : length);
    }
    wait_for_calls(sync_calls[0], previous);
    sgdma_mm2s_stop(0);
    assert(is_sgdma_mm2s_stop(0) == 0);
    assert(!network_count && !network_ready_count && network_filling == -1);
    for (auto state : network_blocks) assert(state == BLOCK_FREE);
    assert(sgdma_mm2s_start(0) == 0);
    assert(network_dma_reserve(&span, &length, epoch) == 2);
    assert(network_dma_reserve(&span, &length, network_dma_epoch()) == 0);
    assert(length == NETWORK_TX_BLOCK_SIZE);
    system_exit();
    assert_clean();

    /* Never release a mapping while reset still reports an active DMA engine. */
    assert(system_init() == 0);
    fail_shutdown = true;
    assert(system_exit() != 0);
    assert(!dma_cache_started && !dma_tx_started[0]);
    assert(data_info[0].sgdma_tx.mem_vir_base && data_info[0].data_stream.dma_data_rb);
    fail_shutdown = false;
    system_exit();
    assert_clean();

    /* A full RX descriptor queue must observe stop without needing a consumer. */
    dma_workers_prepare_start();
    assert(sgdna_rx_init(0) == 0);
    UploadFrame packet;
    assert(upload_frame_prepare(&packet, 3, 0, 0, 1) == 0);
    ring_buffer_t* queue = rx_data_info[0].data_stream.dma_data_rb;
    while (!ringbuffer_is_full(queue))
        assert(ringbuffer_put(queue, &packet, sizeof(packet)) == 1);
    assert(pthread_create(&dma_rx_thread, NULL, zmuav_pl2ps_irq_recv_pthread, NULL) == 0);
    dma_rx_started = true;
    usleep(10000);
    recv_dma_exit();
    assert_clean();

    /* IRQ waits and a never-completing TX have bounded control/stop paths. */
    sync_failure.store(false);
    assert(recv_dma_init() == 0);
    previous = irq_calls.load();
    wait_for_calls(irq_calls, previous);
    recv_dma_exit();
    assert_clean();
    assert(system_init() == 0);
    assert(network_dma_reserve(&span, &length, network_dma_epoch()) == 0);
    previous = irq_calls.load();
    network_dma_received(length);
    wait_for_calls(irq_calls, previous);
    sgdma_mm2s_stop(0);
    assert(is_sgdma_mm2s_stop(0) == -1 && errno == ETIMEDOUT);
    system_exit();
    assert_clean();

    assert(!dma_workers_failed());
    fail_irq = true;
    assert(recv_dma_init() == 0);
    for (int i=0; i<2000 && !dma_workers_failed(); ++i) usleep(1000);
    assert(dma_workers_failed());
    recv_dma_exit();
    fail_irq = false;
    assert_clean();

    scenario = 3;
    assert(system_init() == 0);
    assert(network_dma_reserve(&span, &length, network_dma_epoch()) == 0);
    network_dma_received(length);
    wait_for_calls(events, 0);
    for (unsigned i=0; i<2000; ++i) {
        pthread_mutex_lock(&data_mutex[0]);
        bool released = !network_dma_busy;
        pthread_mutex_unlock(&data_mutex[0]);
        if (released) break;
        usleep(1000);
    }
    assert(events.load()==2 && !dma_workers_failed());
    system_exit();
    assert_clean();
    events = 0;
    scenario = 1;
    assert(recv_dma_init() == 0);
    for (int i=0; i<2000 && events.load()<4; ++i) usleep(1000);
    assert(events.load()>=4 && recoveries_test.load()==1);
    UploadFrame frame;
    unsigned char *ptr = NULL;
    assert(rx_sgdma_upload_get(0, &frame, &ptr)==RECV_DMA_DATA_SIZE);
    assert(frame.frame.frame_offset==0 && rx_sgdma_upload_get(0, &frame, &ptr)==0);
    recv_dma_exit();
    assert_clean();
    scenario = 2;
    recoveries_test = 0;
    assert(recv_dma_init() == 0);
    for (int i=0; i<2000 && !dma_workers_failed(); ++i) usleep(1000);
    assert(dma_workers_failed() && recoveries_test.load()==3);
    assert(rx_sgdma_upload_get(0, &frame, &ptr)==0);
    recv_dma_exit();
    scenario = 0;
    assert_clean();

    /* Partial TX init must clean its queue and stop the already-running RX group. */
    sync_failure.store(true);
    assert(recv_dma_init() == 0);
    fail_tx_init = true;
    assert(system_init() == 2);
    recv_dma_exit();
    assert_clean();
    assert(is_sgdma_mm2s_stop(-1) == -1 && errno == EINVAL);
    assert(is_sgdma_mm2s_stop(0) == -1 && errno == ECANCELED);
    puts("DMA shutdown: early init, empty/full queues, cache failure, IRQ and TX timeout passed");
}
