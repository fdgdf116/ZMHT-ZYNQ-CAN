
#include "sync_send.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <errno.h>
#include <pthread.h>
#include <semaphore.h>
#include <time.h>
#include <sys/time.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <sys/mman.h>

#include <sys/types.h>
#include <sys/stat.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <termios.h>

#include "system.h"
#include "dma_buffer_mem.h"
#include "zmuav_wrmem.h"
#include "ringbuffer.h"
#include "xutils.h"
#include "dma_utils.h"
#include "zmuav_pl2ps_irq.h"

using namespace network;

#define ON_DMA_SIZE_MAX (2*1024*1024)

#define ON_DATA_SIZE_H (1*1024*1024)
#define DMA_SIZE_MAX_H (80*1024*1024)
#define DMA_DATA_PKG_MAX_H (80*1023)
#define DMARX_DATA_PKG_MAX_H (39)


#define ON_DATA_SIZE_L (1024)
#define DMA_DATA_PKG_MAX_L (32*1024)
// One extra slot protects the frame still being sent on 9014.
// 额外保留一个槽，避免覆盖 9014 正在分片发送的数据。
#define DMARX_DATA_PKG_MAX_L (16)
#define DMA_SIZE_MAX_L ((DMARX_DATA_PKG_MAX_L+1)*RECV_DMA_DATA_SIZE)

static_assert(DMA_SIZE_MAX_L <= 34u * 1024u * 1024u, "RX pool overflow");
static_assert(RECV_DMA_DATA_SIZE <= UPLOAD_FRAME_MAX, "9014 header capacity");

#define ZMUAV_PL2PS_IRQ_DEVICE_NAME "/dev/zmuav_pl2ps_irq_0"
#define ZMUAV_PS2PL_IRQ_DEVICE_NAME "/dev/zmuav_pl2ps_irq_1"
#define DMA_RINGBUFFER_NUM_MAX (4*1024)

#define VFIFI_CAPACITY (0x4000000)
#define VFIFO_NUM (16)
typedef struct {
    ring_buffer_t *dma_data_rb;
}data_stream_t;

static pthread_mutex_t data_mutex[SGDMA_NUM];
static bool data_mutex_initialized[SGDMA_NUM];
static int dma_shutdown_requested;
static int dma_fault;
static unsigned int dma_epoch;

int dma_workers_failed(void) {
    return __atomic_load_n(&dma_fault, __ATOMIC_ACQUIRE);
}
unsigned int network_dma_epoch(void) {
    return __atomic_load_n(&dma_epoch, __ATOMIC_ACQUIRE);
}
// Supervise unexpected worker exits without adding a polling thread.
// 由现有主循环监测工作线程异常退出。
struct DmaExitGuard {
    const char* name;
    ~DmaExitGuard() {
        if (!__atomic_load_n(&dma_shutdown_requested, __ATOMIC_ACQUIRE)) {
            fprintf(stderr, "[DMA] unexpected worker exit: %s\n", name);
            __atomic_store_n(&dma_fault, 1, __ATOMIC_RELEASE);
        }
    }
};
static pthread_t dma_tx_threads[SGDMA_NUM];
static bool dma_tx_started[SGDMA_NUM];
static pthread_t dma_cache_thread;
static bool dma_cache_started;
static pthread_t dma_rx_thread;
static bool dma_rx_started;
static bool synthetic_tx_busy[SGDMA_NUM];

static bool dma_workers_stopping(void)
{
    return __atomic_load_n(&dma_shutdown_requested, __ATOMIC_ACQUIRE) != 0;
}
static double dma_elapsed_ms(const struct timespec& start, const struct timespec& end);
// Production uses the network queue; synthetic TX is opt-in for tests.
#ifndef ENABLE_SYNTHETIC_DMA_TX
#define ENABLE_SYNTHETIC_DMA_TX 0
#endif
static const bool LOCAL_DMA_BENCHMARK_ENABLED = ENABLE_SYNTHETIC_DMA_TX;
static const bool NETWORK_DMA_TX_ENABLED = true;
static const unsigned int SYNTHETIC_TX_SIZE = 2 * 1024 * 1024;
static const unsigned int SYNTHETIC_FRAME_SIZE = 1024;
static const uint16_t SYNTHETIC_LOGICAL_CHANNEL = 0;
static const uint16_t SYNTHETIC_PHYSICAL_CHANNEL = 0;
static const uint16_t SYNTHETIC_LOGICAL_TYPE = 0;
static const uint16_t SYNTHETIC_PHYSICAL_TYPE = 0;

struct sgdma_data_info {
	struct sgdma_info sgdma_tx;
	data_stream_t data_stream;
	unsigned int ringbuf_offset;
    unsigned int protected_offset; // Oldest in-flight upload / 9014 正在发送的起点
	unsigned int ringbuf_count;
	unsigned int done_count;

	unsigned int dma_offset;
	unsigned int dma_size;
	unsigned int dma_flag;
	unsigned int dma_stop_flag;

};

static unsigned int dma_phy_size = 0x1000;
static unsigned int dma_phy_addr[SGDMA_NUM] = {0xa2001000};
static unsigned int rx_dma_phy_addr[SGDMA_NUM] = {0xa2000000};
static struct sgdma_data_info data_info[SGDMA_NUM];
static struct sgdma_data_info rx_data_info[SGDMA_NUM];
static unsigned int sgdma_tx_thread_chn[SGDMA_NUM];

static void dma_workers_prepare_start(void)
{
    bool active = dma_cache_started || dma_rx_started;
    for (int channel = 0; channel < SGDMA_NUM; ++channel)
        active = active || dma_tx_started[channel] ||
                 data_info[channel].data_stream.dma_data_rb ||
                 rx_data_info[channel].data_stream.dma_data_rb;
    if (!active) {
        __atomic_store_n(&dma_fault, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&dma_shutdown_requested, 0, __ATOMIC_RELEASE);
    }
}

// Exclusive receive benchmark access; unavailable if local DMA sending is enabled.
unsigned char* network_rx_dma_buffer(void)
{
    auto* dma = &data_info[0].sgdma_tx;
	
    if(dma_workers_stopping() || LOCAL_DMA_BENCHMARK_ENABLED || !dma->mem_vir_base ||
       dma->mem_vir_base == MAP_FAILED || dma->map_size < NETWORK_RX_RING_SIZE) {
 		 printf("network_rx_dma_buffer:dma->mem_vir_base=%p，dma->map_size:%u\n", dma->mem_vir_base, dma->map_size);
		 return NULL;
	   }
       
    return dma->mem_vir_base;
}

// Queue descriptors contain offsets only; payload stays in the mapped DMA memory.
static const unsigned int NETWORK_DMA_BLOCKS = NETWORK_RX_RING_SIZE / NETWORK_TX_BLOCK_SIZE;
enum NetworkBlockState { BLOCK_FREE, BLOCK_FILLING, BLOCK_QUEUED, BLOCK_SYNCING, BLOCK_READY, BLOCK_IN_FLIGHT };
struct NetworkDescriptor { unsigned int offset; unsigned int length; };
static NetworkBlockState network_blocks[NETWORK_DMA_BLOCKS] = {};
static NetworkDescriptor network_queue[NETWORK_DMA_BLOCKS];
static unsigned int network_head = 0, network_tail = 0, network_count = 0;
static NetworkDescriptor network_ready_queue[NETWORK_DMA_BLOCKS];
static unsigned int network_ready_head = 0, network_ready_tail = 0, network_ready_count = 0;
static pthread_cond_t network_sync_cond = PTHREAD_COND_INITIALIZER;
static unsigned int network_cursor = 0, network_filled = 0;
static int network_filling = -1;
static bool network_dma_busy = false;

void dma_workers_request_stop(void)
{
    __atomic_store_n(&dma_shutdown_requested, 1, __ATOMIC_RELEASE);
    /* RX may start before the TX mutex exists, including partial-init failures.
     * RX先于TX初始化，失败清理时不得访问尚未初始化的互斥量。
     */
    if (data_mutex_initialized[0]) {
        pthread_mutex_lock(&data_mutex[0]);
        pthread_cond_broadcast(&network_sync_cond);
        pthread_mutex_unlock(&data_mutex[0]);
    }
}

int network_dma_reserve(unsigned char** address, unsigned int* length, unsigned int epoch)
{
    unsigned char* base = network_rx_dma_buffer();
    if(!base || !address || !length) return -1;
    pthread_mutex_lock(&data_mutex[0]);
    if(epoch != network_dma_epoch() || data_info[0].dma_stop_flag) {
        pthread_mutex_unlock(&data_mutex[0]);
        return 2; // discard this request, including any tail after restart
    }
    if(dma_workers_stopping() || dma_workers_failed()) {
        pthread_mutex_unlock(&data_mutex[0]);
        return 1;
    }
    if(network_filling < 0) {
        if(network_blocks[network_cursor] != BLOCK_FREE) {
            pthread_mutex_unlock(&data_mutex[0]);
            return 1;
        }
        network_filling = network_cursor;
        network_blocks[network_cursor] = BLOCK_FILLING;
        network_filled = 0;
    }
    *address = base + network_filling * NETWORK_TX_BLOCK_SIZE + network_filled;
    unsigned int available = NETWORK_TX_BLOCK_SIZE - network_filled;
    // The receiver further limits this span to the current request body.
    *length = available;
    pthread_mutex_unlock(&data_mutex[0]);
    return 0;
}

// Called under data_mutex[0]. One descriptor retains ownership of its entire slot.
// 持锁提交实际长度，尾块仍独占整个槽，直到 DMA 完成。
static void publish_tx_block_locked()
{
    network_queue[network_tail] = {static_cast<unsigned>(network_filling) * NETWORK_TX_BLOCK_SIZE,
                                   network_filled};
    network_tail = (network_tail + 1) % NETWORK_DMA_BLOCKS;
    ++network_count;
    network_blocks[network_filling] = BLOCK_QUEUED;
    network_cursor = (network_filling + 1) % NETWORK_DMA_BLOCKS;
    network_filling = -1;
    network_filled = 0;
    pthread_cond_signal(&network_sync_cond);
}

void network_dma_received(unsigned int bytes)
{
    pthread_mutex_lock(&data_mutex[0]);
    if (!dma_workers_stopping() && network_filling >= 0 &&
        bytes <= NETWORK_TX_BLOCK_SIZE - network_filled) {
        network_filled += bytes;
        if (network_filled == NETWORK_TX_BLOCK_SIZE) publish_tx_block_locked();
    }
    pthread_mutex_unlock(&data_mutex[0]);
}

void network_dma_flush_aligned(void)
{
    pthread_mutex_lock(&data_mutex[0]);
    // Match the original 422 DMA unit. Never pad a partial record.
    // 沿用原版 1024 字节粒度，残缺记录不补零。
    if (network_filling >= 0 && network_filled && network_filled % ON_DATA_SIZE == 0 &&
        !data_info[0].dma_stop_flag && !dma_workers_stopping() && !dma_workers_failed())
        publish_tx_block_locked();
    pthread_mutex_unlock(&data_mutex[0]);
}

void network_dma_abort_partial(void)
{
    pthread_mutex_lock(&data_mutex[0]);
    if(network_filling >= 0) network_blocks[network_filling] = BLOCK_FREE;
    network_filling = -1;
    network_filled = 0;
    pthread_mutex_unlock(&data_mutex[0]);
}

// The cache worker owns a filled block until it publishes it to the ready queue.
static NetworkDescriptor network_dma_sync_dequeue()
{
    pthread_mutex_lock(&data_mutex[0]);
    while(!dma_workers_stopping() && (!network_count || data_info[0].dma_stop_flag))
        pthread_cond_wait(&network_sync_cond, &data_mutex[0]);
    if (dma_workers_stopping()) {
        pthread_mutex_unlock(&data_mutex[0]);
        return NetworkDescriptor{};
    }
    NetworkDescriptor descriptor = network_queue[network_head];
    network_head = (network_head + 1) % NETWORK_DMA_BLOCKS;
    --network_count;
    network_blocks[descriptor.offset / NETWORK_TX_BLOCK_SIZE] = BLOCK_SYNCING;
    pthread_mutex_unlock(&data_mutex[0]);
    return descriptor;
}

static void network_dma_sync_publish(const NetworkDescriptor& descriptor)
{
    pthread_mutex_lock(&data_mutex[0]);
    if (dma_workers_stopping() || !descriptor.length) {
        pthread_mutex_unlock(&data_mutex[0]);
        return;
    }
    if (data_info[0].dma_stop_flag) {
        network_blocks[descriptor.offset / NETWORK_TX_BLOCK_SIZE] = BLOCK_FREE;
        pthread_mutex_unlock(&data_mutex[0]);
        return;
    }
    network_ready_queue[network_ready_tail] = descriptor;
    network_ready_tail = (network_ready_tail + 1) % NETWORK_DMA_BLOCKS;
    ++network_ready_count;
    network_blocks[descriptor.offset / NETWORK_TX_BLOCK_SIZE] = BLOCK_READY;
    pthread_mutex_unlock(&data_mutex[0]);
}

static bool network_dma_dequeue(NetworkDescriptor* descriptor)
{
    pthread_mutex_lock(&data_mutex[0]);
    bool ready = !dma_workers_stopping() && network_ready_count &&
                 !network_dma_busy && !data_info[0].dma_stop_flag;
    if(ready) {
        *descriptor = network_ready_queue[network_ready_head];
        network_ready_head = (network_ready_head + 1) % NETWORK_DMA_BLOCKS;
        --network_ready_count;
        network_blocks[descriptor->offset / NETWORK_TX_BLOCK_SIZE] = BLOCK_IN_FLIGHT;
        network_dma_busy = true;
    }
    pthread_mutex_unlock(&data_mutex[0]);
    return ready;
}

static void network_dma_release(const NetworkDescriptor& descriptor)
{
    pthread_mutex_lock(&data_mutex[0]);
    network_blocks[descriptor.offset / NETWORK_TX_BLOCK_SIZE] = BLOCK_FREE;
    network_dma_busy = false;
    pthread_mutex_unlock(&data_mutex[0]);
}

/* 系统相关初始化 */
int data_stream_init(unsigned char chn_id, data_stream_t *data_stream,unsigned int ringbuffer_num)
{
    int ret;

    memset(data_stream, 0,sizeof(*data_stream));

    /* 初始化对应的ringbuffer  */
	data_stream->dma_data_rb = ringbuffer_create((ringbuffer_num)*sizeof(image_frame_info_t),sizeof(image_frame_info_t));
	if (!data_stream->dma_data_rb) {
		printf("XF:create pcie cl data rb buffer failed\n");
		ret = -2;
		goto dma_data_rb_err;
	}
    return 0;

dma_data_rb_err:
    return ret;
}

static bool dma_pending_locked(int chn) {
    if (network_dma_busy || synthetic_tx_busy[chn]) return true;
    for (auto state : network_blocks) if (state == BLOCK_SYNCING) return true;
    return false;
}

int sgdma_mm2s_start(int chn)
{
    if(chn < 0 || chn >= SGDMA_NUM || dma_workers_failed()) return -1;
    pthread_mutex_lock(&data_mutex[chn]);
    if (data_info[chn].dma_stop_flag && dma_pending_locked(chn)) {
        pthread_mutex_unlock(&data_mutex[chn]);
        return -1;
    }
    if (data_info[chn].dma_stop_flag) __atomic_add_fetch(&dma_epoch, 1u, __ATOMIC_RELEASE);
    data_info[chn].dma_stop_flag = 0;
    data_info[chn].dma_flag = 0;
    pthread_cond_signal(&network_sync_cond);
    pthread_mutex_unlock(&data_mutex[chn]);
    return 0;
}

void sgdma_mm2s_stop(int chn)
{
    if(chn < 0 || chn >= SGDMA_NUM) return;
    pthread_mutex_lock(&data_mutex[chn]);
    data_info[chn].dma_stop_flag = 1;
    __atomic_add_fetch(&dma_epoch, 1u, __ATOMIC_RELEASE);
    // Do not recycle a block owned by the cache worker or hardware.
    // 清除未提交的块，保留同步中和硬件在途块直到各自完成。
    network_head = network_tail = network_count = 0;
    network_ready_head = network_ready_tail = network_ready_count = 0;
    network_cursor = network_filled = 0;
    network_filling = -1;
    for (auto &state : network_blocks)
        if (state != BLOCK_IN_FLIGHT && state != BLOCK_SYNCING) state = BLOCK_FREE;
    data_info[chn].dma_flag = 0;
    pthread_mutex_unlock(&data_mutex[chn]);
}

int is_sgdma_mm2s_stop(int chn)
{
    if(chn < 0 || chn >= SGDMA_NUM) { errno = EINVAL; return -1; }
    struct timespec start, now;
    if (clock_gettime(CLOCK_MONOTONIC, &start) != 0) return -1;
    while(true) {
        if (dma_workers_stopping()) { errno = ECANCELED; return -1; }
        pthread_mutex_lock(&data_mutex[chn]);
        bool busy = dma_pending_locked(chn);
        pthread_mutex_unlock(&data_mutex[chn]);
        if (dma_workers_failed()) { errno = EIO; return -1; }
        if(!busy) break;
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return -1;
        if (dma_elapsed_ms(start, now) >= 3000.0) {
            errno = ETIMEDOUT;
            return -1;
        }
        usleep(100);
    }
	data_info[chn].ringbuf_offset = 0;
	data_info[chn].ringbuf_count = 0;

	printf("Debug ringbuffer ok \n");
    return 0;
}

int sgdma_mm2s_query_capacity(Cache_report_inf_t* capacity)
{
    pthread_mutex_lock(&data_mutex[0]);
    unsigned int available = 0;
    for(auto state : network_blocks) if(state == BLOCK_FREE) available += NETWORK_TX_BLOCK_SIZE;
    if(network_filling >= 0) available += NETWORK_TX_BLOCK_SIZE - network_filled;
    if(dma_workers_stopping() || dma_workers_failed() || data_info[0].dma_stop_flag) available = 0;
    pthread_mutex_unlock(&data_mutex[0]);
    for(int index = 0; index < FREE_SPACE_NUM_MAX; ++index)
        capacity[index].dmaddr_space = available / ON_DATA_SIZE;
    return 0;
}

int sgdma_vfifo_query_capacity(Cache_report_inf_t* capacity)
{
	int ret = 1;
	int fd = open("/dev/mem",O_RDWR);
	if(fd<0){
		perror("open /dev/mem fail\n");ret=-1;
		return ret;
	}
	unsigned long aligment_addr = (GENERAL_REG/4096)*4096;
	int* vir_addr = (int*)mmap(NULL,GENERAL_REG_SZIE,PROT_READ|PROT_WRITE,MAP_SHARED,fd,aligment_addr);
	if( vir_addr == MAP_FAILED ) {
		perror("mmap fail.!!!!!!\n");
        close(fd);
		return -1;
	}
	for(int chn_id = 0; chn_id < VFIFO_NUM; chn_id++)
	{
		uint32_t used = static_cast<uint32_t>(vir_addr[0xb0 / 4 + chn_id]);
        capacity[chn_id].vfifo_space = used <= VFIFI_CAPACITY / 4 ? VFIFI_CAPACITY - used * 4 : 0;

	}
	close(fd);
	munmap((void*)vir_addr,GENERAL_REG_SZIE);
	return 0;
}

// Pack short blocks in the existing mapping. Never straddle its end, and
// reserve an entire transfer before arming S2MM. Keep a gap at wrap.
// 按实际长度推进，启动前保证整块可写。回绕时不得追上发送中的数据。
constexpr unsigned RX_ALIGN = 64u * 1024u;
static bool rx_reserve_range(sgdma_data_info& rx)
{
    const unsigned limit = rx.sgdma_tx.map_size;
    const unsigned tail = __atomic_load_n(&rx.protected_offset, __ATOMIC_ACQUIRE);
    unsigned& head = rx.ringbuf_offset;
    if (limit < RECV_DMA_DATA_SIZE || head > limit) return false;
    if (head < tail) return tail - head > RECV_DMA_DATA_SIZE;
    if (limit - head >= RECV_DMA_DATA_SIZE) return true;
    if (tail <= RECV_DMA_DATA_SIZE) return false;
    head = 0;
    return true;
}

int rx_sgdma_upload_get(unsigned char chn_id, UploadFrame* packet, u_int8_t** data)
{
	if (data) *data = NULL;
	if (chn_id >= SGDMA_NUM || !packet || !data) return 0;
	struct sgdma_info *sgdma_rx = &rx_data_info[chn_id].sgdma_tx;
	ring_buffer_t *rb = rx_data_info[chn_id].data_stream.dma_data_rb;
	if (!rb || !sgdma_rx->mem_vir_base || ringbuffer_is_empty(rb)) return 0;
	if (ringbuffer_get(rb, packet, sizeof(*packet)) != 1) return 0;
	const uint32_t offset = packet->frame.frame_offset;
	const uint32_t size = packet->frame.frame_size;
	if (size == 0 || size > RECV_DMA_DATA_SIZE || offset % RX_ALIGN != 0 ||
	    offset > sgdma_rx->map_size ||
	    size > sgdma_rx->map_size - offset) {
		fprintf(stderr, "[DMA RX] invalid upload descriptor: channel=%u offset=%u size=%u\n",
		        chn_id, offset, size);
		return 0;
	}
	for (uint32_t part = 0, left = size; left; ++part) {
		uint32_t bytes = left > UPLOAD_DMA_PAYLOAD_MAX ? UPLOAD_DMA_PAYLOAD_MAX : left;
		const UploadHeader& header = packet->headers[part];
		if (ntohl(header.command) != 0x01CCF0FFu || ntohs(header.type) != 3 ||
		    ntohl(header.channel) != chn_id || ntohl(header.length) != sizeof(uint32_t) + bytes)
			return 0;
		left -= bytes;
	}
    // Advance only after the previous frame (both fragments) has been sent.
    // 上一帧的分片全部发送后才能释放旧区域。
    __atomic_store_n(&rx_data_info[chn_id].protected_offset, offset, __ATOMIC_RELEASE);
	*data = sgdma_rx->mem_vir_base + packet->frame.frame_offset;
	return packet->frame.frame_size;
}

int sgdna_tx_init(unsigned char chn_id)
{
	int ret;
	size_t reserve_mem_size;
	struct dma_addr_info dma_addr;
	struct sgdma_info *sgdma_tx;
	if(chn_id >= SGDMA_NUM){
		printf("dma chn id error \n");
		return -1;
	}

	memset(&data_info[chn_id], 0x0, sizeof(data_info[chn_id]));

	ret = data_stream_init(chn_id, &data_info[chn_id].data_stream,DMA_DATA_PKG_MAX_L);
	if(ret != 0){
		printf("system init error \n");
		return -2;
	}

	sgdma_tx = &data_info[chn_id].sgdma_tx;

	dma_addr.phy_addr = dma_phy_addr[chn_id];
	dma_addr.size = dma_phy_size;

	reserve_mem_size = NETWORK_RX_RING_SIZE;

	ret = sgdma_init(chn_id, ZMUAV_PS2PL_IRQ_DEVICE_NAME, &dma_addr, reserve_mem_size, sgdma_tx);
	if(ret != 0){
		printf("sgdma%d init error \n", chn_id);
		ringbuffer_deinit(data_info[chn_id].data_stream.dma_data_rb);
		data_info[chn_id].data_stream.dma_data_rb = NULL;
		return -3;
	}

	return 0;
}




#if ENABLE_SYNTHETIC_DMA_TX
static void store_be32(unsigned char* dst, uint32_t value)
{
    value = htonl(value);
    memcpy(dst, &value, sizeof(value));
}

static void store_be16(unsigned char* dst, uint16_t value)
{
    value = htons(value);
    memcpy(dst, &value, sizeof(value));
}

static void init_synthetic_dma_block(unsigned char* buffer)
{
    static_assert(SYNTHETIC_TX_SIZE % SYNTHETIC_FRAME_SIZE == 0, "Whole frames required");
    for(unsigned int offset = 0; offset < SYNTHETIC_TX_SIZE; offset += SYNTHETIC_FRAME_SIZE) {
        unsigned char* frame = buffer + offset;
        memset(frame, 0, 64);
        store_be32(frame, 0x499602d2);
        store_be32(frame + 4, 960);
        store_be16(frame + 16, SYNTHETIC_LOGICAL_CHANNEL);
        store_be16(frame + 18, SYNTHETIC_PHYSICAL_CHANNEL);
        store_be16(frame + 20, SYNTHETIC_LOGICAL_TYPE);
        store_be16(frame + 22, SYNTHETIC_PHYSICAL_TYPE);
        store_be32(frame + 60, 0x499501d1);
        for(unsigned int i = 0; i < 960; ++i) frame[64 + i] = static_cast<unsigned char>(i);
    }
}

static void update_synthetic_dma_counters(unsigned char* buffer, uint64_t& frame_count)
{
    for(unsigned int offset = 0; offset < SYNTHETIC_TX_SIZE;
        offset += SYNTHETIC_FRAME_SIZE, ++frame_count) {
        unsigned char* frame = buffer + offset;
        store_be32(frame + 8, static_cast<uint32_t>(frame_count >> 32));
        store_be32(frame + 12, static_cast<uint32_t>(frame_count));
        store_be32(frame + 24, static_cast<uint32_t>(frame_count >> 32));
        store_be32(frame + 28, static_cast<uint32_t>(frame_count));
    }
}

#endif

static double dma_elapsed_ms(const struct timespec& start, const struct timespec& end)
{
    return (end.tv_sec - start.tv_sec) * 1000.0 + (end.tv_nsec - start.tv_nsec) / 1e6;
}

#if ENABLE_SYNTHETIC_DMA_TX
static void* sgdma_synthetic_tx_pthread(void* arg)
{
    const unsigned int chn = *static_cast<unsigned int*>(arg);
    if(chn >= SGDMA_NUM) return NULL;
    auto* dma = &data_info[chn].sgdma_tx;
    if(!dma->mem_vir_base || dma->mem_vir_base == MAP_FAILED || dma->map_size < 2 * SYNTHETIC_TX_SIZE) {
        printf("[DMA TX] chn=%u invalid DMA buffer\n", chn);
        return NULL;
    }
    init_synthetic_dma_block(dma->mem_vir_base);
    init_synthetic_dma_block(dma->mem_vir_base + SYNTHETIC_TX_SIZE);
    uint64_t frame_count = 0, packets = 0, total_packets = 0;
    unsigned int ready_offset = 0;
    update_synthetic_dma_counters(dma->mem_vir_base, frame_count);
    bool pending = false;
    double update_ms = 0, wait_ms = 0;
    unsigned int updates = 0, wait_calls = 0, timeouts = 0;
    struct timespec start, now;
    printf("[DMA TX] chn=%u synthetic data, block=%u bytes, double-buffered, auto-start\n",
           chn, SYNTHETIC_TX_SIZE);
    fflush(stdout);
    clock_gettime(CLOCK_MONOTONIC, &start);
    while(!dma_workers_stopping()) {
        pthread_mutex_lock(&data_mutex[chn]);
        bool stopped = data_info[chn].dma_stop_flag != 0;
        if(!pending && !stopped) synthetic_tx_busy[chn] = true;
        pthread_mutex_unlock(&data_mutex[chn]);
        if(!pending && !stopped) {
            __sync_synchronize();
            mm2s_dma_enable(dma);
            push_mm2s_dma(dma, ready_offset, SYNTHETIC_TX_SIZE);
            pending = true;
            ready_offset = SYNTHETIC_TX_SIZE - ready_offset;
            struct timespec before, after;
            clock_gettime(CLOCK_MONOTONIC, &before);
            update_synthetic_dma_counters(dma->mem_vir_base + ready_offset, frame_count);
            clock_gettime(CLOCK_MONOTONIC, &after);
            update_ms += dma_elapsed_ms(before, after);
            ++updates;
        }
        if(pending) {
            struct timespec before, after;
            clock_gettime(CLOCK_MONOTONIC, &before);
            int result = SelectBlock(dma);
            clock_gettime(CLOCK_MONOTONIC, &after);
            wait_ms += dma_elapsed_ms(before, after);
            ++wait_calls;
            if(result == 0) ++timeouts;
            if(result < 0) {
                perror("[DMA TX] interrupt wait failed");
                break;
            }
            // Timeout retains DMA ownership: never reuse the active buffer early.
            if(result > 0) {
                mm2s_dma_disable(dma);
                pending = false;
                ++packets;
                ++total_packets;
                pthread_mutex_lock(&data_mutex[chn]);
                synthetic_tx_busy[chn] = false;
                pthread_mutex_unlock(&data_mutex[chn]);
            }
        } else usleep(1000);
        clock_gettime(CLOCK_MONOTONIC, &now);
        double elapsed = dma_elapsed_ms(start, now) / 1000.0;
        if(elapsed >= 2.0) {
            pthread_mutex_lock(&data_mutex[chn]);
            stopped = data_info[chn].dma_stop_flag != 0;
            pthread_mutex_unlock(&data_mutex[chn]);
            double rate = packets * double(SYNTHETIC_TX_SIZE) / elapsed;
            printf("[DMA TX] chn=%u block=%u bytes %.2f MiB/s %.2f Mbit/s "
                   "packets=%llu total=%llu pending=%d stopped=%d "
                   "update_ms=%.3f update_avg_ms=%.3f updates=%u "
                   "wait_ms=%.3f wait_avg_ms=%.3f wait_calls=%u timeouts=%u\n",
                   chn, SYNTHETIC_TX_SIZE, rate / 1048576.0, rate * 8.0 / 1e6,
                   (unsigned long long)packets, (unsigned long long)total_packets, pending, stopped,
                   update_ms, updates ? update_ms / updates : 0.0, updates,
                   wait_ms, wait_calls ? wait_ms / wait_calls : 0.0, wait_calls, timeouts);
            fflush(stdout);
            packets = 0;
            update_ms = wait_ms = 0;
            updates = wait_calls = timeouts = 0;
            start = now;
        }
    }
    return NULL;
}

#endif

// Temporarily disable SD capture while testing cache sync and DMA transmission.
#ifndef ENABLE_NETWORK_DMA_SD_CAPTURE
#define ENABLE_NETWORK_DMA_SD_CAPTURE 0
#endif

#if ENABLE_NETWORK_DMA_SD_CAPTURE
// Diagnostic capture: persist the exact mapped range before submitting MM2S.
#ifndef NETWORK_DMA_CAPTURE_ROOT
#define NETWORK_DMA_CAPTURE_ROOT "/media/mmcblk0p1"
#endif
struct NetworkDmaCapture {
    int fd;
    unsigned int part;
    uint64_t bytes;
    char directory[512];
    NetworkDmaCapture() : fd(-1), part(0), bytes(0), directory{} {}
    ~NetworkDmaCapture() { if(fd >= 0) close(fd); }
};

static bool network_dma_capture(NetworkDmaCapture& capture, const unsigned char* data,
                                unsigned int length)
{
    const uint64_t part_limit = UINT64_C(1024) * 1024 * 1024;
    if(!capture.directory[0]) {
        int count = snprintf(capture.directory, sizeof(capture.directory),
                             "%s/dma_tx_capture_XXXXXX", NETWORK_DMA_CAPTURE_ROOT);
        if(count < 0 || static_cast<size_t>(count) >= sizeof(capture.directory)) {
            errno = ENAMETOOLONG;
            return false;
        }
        if(!mkdtemp(capture.directory)) return false;
        printf("[DMA CAPTURE] directory=%s, raw payload, 1 GiB per file\n", capture.directory);
        fflush(stdout);
    }
    if(capture.fd >= 0 && capture.bytes + length > part_limit) {
        int result = close(capture.fd);
        capture.fd = -1;
        if(result != 0) return false;
        ++capture.part;
        capture.bytes = 0;
    }
    if(capture.fd < 0) {
        char path[576];
        snprintf(path, sizeof(path), "%s/part_%06u.bin", capture.directory, capture.part);
        capture.fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
        if(capture.fd < 0) return false;
    }
    unsigned int written = 0;
    while(written < length) {
        ssize_t result = write(capture.fd, data + written, length - written);
        if(result < 0 && errno == EINTR) continue;
        if(result <= 0) {
            if(result == 0) errno = EIO;
            return false;
        }
        written += static_cast<unsigned int>(result);
    }
    int result;
    do { result = fsync(capture.fd); } while(result < 0 && errno == EINTR);
    if(result != 0) return false;
    capture.bytes += length;
    return true;
}
#endif

// Refresh only completed network blocks; never expose an unsynced block to DMA.
static void* sgdma_network_cache_pthread(void* arg)
{
    (void)arg;
    pthread_setname_np(pthread_self(), "422_dma_cache");
    DmaExitGuard guard{"422_dma_cache"};
    auto* dma = &data_info[0].sgdma_tx;
    while(!dma_workers_stopping()) {
        NetworkDescriptor descriptor = network_dma_sync_dequeue();
        if (dma_workers_stopping() || !descriptor.length) break;
        unsigned attempts = 0;
        while(!dma_workers_stopping() &&
              do_sync(dma->mem_fd, AXIS_FIFO_SYNC_FOR_DEVICE,
                      descriptor.offset, descriptor.length, NULL) != 0) {
            pthread_mutex_lock(&data_mutex[0]);
            bool stopping = data_info[0].dma_stop_flag;
            pthread_mutex_unlock(&data_mutex[0]);
            if (stopping) break;
            if (++attempts == 1 || attempts % 100 == 0) {
                perror("[DMA TX] cache sync failed; retaining block and retrying");

            }
            usleep(10000);
        }
        if (dma_workers_stopping()) break;
        network_dma_sync_publish(descriptor);
    }
    return NULL;
}

static void* sgdma_network_queue_pthread(void* arg)
{
    pthread_setname_np(pthread_self(), "422_dma_tx");
    DmaExitGuard guard{"422_dma_tx"};
    auto* dma = &data_info[0].sgdma_tx;
    NetworkDescriptor descriptor = {};
#if ENABLE_NETWORK_DMA_SD_CAPTURE
    NetworkDmaCapture capture;
#endif
    bool pending = false;
    while(!dma_workers_stopping()) {
        if(!pending && network_dma_dequeue(&descriptor)) {
#if ENABLE_NETWORK_DMA_SD_CAPTURE
            if(!network_dma_capture(capture, dma->mem_vir_base + descriptor.offset,
                                    descriptor.length)) {
                perror("[DMA CAPTURE] SD write failed; DMA worker stopped, block retained");
                return NULL;
            }
#endif
            // STOP and submission are serialized at the hardware handoff.
            // 停止命令与硬件提交互斥，未提交的描述符不再启动。
            pthread_mutex_lock(&data_mutex[0]);
            if (!data_info[0].dma_stop_flag && !dma_workers_stopping()) {
                mm2s_dma_enable(dma);
                push_mm2s_dma(dma, descriptor.offset, descriptor.length);
                pending = true;
            }
            pthread_mutex_unlock(&data_mutex[0]);
            if (!pending) network_dma_release(descriptor);
        }
        if(pending) {
            int result = SelectBlock(dma);
            if (result < 0) {
                perror("[DMA TX] interrupt wait failed; retaining active block");
                break;
            }
            // A wake-up alone cannot release a live buffer. Check even on timeout.
            // 防止旧中断提前释放，超时也检查硬件完成状态。
            const volatile int* regs = dma->dma_base_addr;
            const unsigned status = regs[1];
            if (status & 0x771U) {
                fprintf(stderr, "[DMA TX] stopped status=0x%x, retaining block\n", status);
                break;
            }
            if (status & 2U) {
                mm2s_dma_disable(dma);
                network_dma_release(descriptor);
                pending = false;
            }
        } else usleep(100);
    }
    return NULL;
}

int system_init(void)
{
	int ret;
	int num;
    dma_workers_prepare_start();
    if (dma_workers_stopping()) { errno = ECANCELED; return 1; }
    if (dma_cache_started || data_info[0].data_stream.dma_data_rb) {
        errno = EALREADY;
        return 1;
    }

	pthread_attr_t attr;
	ret = rs422_worker_attributes_init(&attr);
	if (ret != 0) {
		fprintf(stderr, "DMA worker attributes failed: %s\n", strerror(ret));
		return 1;
	}

	for(num = 0; num < SGDMA_NUM; num++){
        if (!data_mutex_initialized[num]) {
            ret = pthread_mutex_init(&data_mutex[num], NULL);
            if (ret != 0) {
                pthread_attr_destroy(&attr);
                errno = ret;
                return 2;
            }
            data_mutex_initialized[num] = true;
        }
        pthread_mutex_lock(&data_mutex[num]);
        memset(network_blocks, 0, sizeof(network_blocks));
        network_head = network_tail = network_count = 0;
        network_ready_head = network_ready_tail = network_ready_count = 0;
        network_cursor = network_filled = 0;
        network_filling = -1;
        network_dma_busy = synthetic_tx_busy[num] = false;
        pthread_mutex_unlock(&data_mutex[num]);
		ret = sgdna_tx_init(num);
		if(ret < 0){
			printf("sgdma%d tx init error \n", num);
			pthread_attr_destroy(&attr);
            system_exit();
			return 2;
		} else if(!ret && (LOCAL_DMA_BENCHMARK_ENABLED || NETWORK_DMA_TX_ENABLED)){
			sgdma_tx_thread_chn[num] = (unsigned int)num;
#if ENABLE_SYNTHETIC_DMA_TX
            auto worker = sgdma_synthetic_tx_pthread;
#else
            auto worker = sgdma_network_queue_pthread;
#endif
#if !ENABLE_SYNTHETIC_DMA_TX
            // One cache worker serves the single network DMA ring (channel 0).
            if(num == 0) {
                ret = pthread_create(&dma_cache_thread, &attr, sgdma_network_cache_pthread, NULL);
                if(ret != 0) {
                    printf("[DMA TX] cache worker create error: %d\n", ret);
                    pthread_attr_destroy(&attr);
                    system_exit();
                    return 3;
                }
                dma_cache_started = true;
            }
#endif
            ret = pthread_create(&dma_tx_threads[num], &attr, worker, &sgdma_tx_thread_chn[num]);
            if(ret != 0) {
                printf("[DMA TX] worker create error: %d\n", ret);
                pthread_attr_destroy(&attr);
                system_exit();
                return 3;
            }
            dma_tx_started[num] = true;
		}
		usleep(10000);
	}

	pthread_attr_destroy(&attr);
	return 0;
}

static bool dma_worker_join(pthread_t worker, bool* started, const char* name)
{
    if (!*started) return true;
    int result = pthread_join(worker, NULL);
    if (result != 0) {
        fprintf(stderr, "[DMA] join %s failed: %s; resources retained\n", name, strerror(result));
        return false;
    }
    *started = false;
    return true;
}

int system_exit(void)
{
    dma_workers_request_stop();
    bool joined = dma_worker_join(dma_cache_thread, &dma_cache_started, "cache");
    for (int channel = 0; channel < SGDMA_NUM; ++channel)
        joined = dma_worker_join(dma_tx_threads[channel], &dma_tx_started[channel], "TX") && joined;
    if (!joined) return -1;
	int status = 0;
    struct sgdma_info *sgdma_tx;
	for(int num = 0; num < SGDMA_NUM; num++){
		sgdma_tx = &data_info[num].sgdma_tx;
		if (sgdma_tx->dma_base_addr && sgdma_tx->dma_base_addr != MAP_FAILED &&
            sgdma_channel_shutdown(sgdma_tx, 0) != 0) {
            perror("[DMA TX] reset did not finish; resources retained");
            status = -1;
            continue;
        }

		if(data_info[num].data_stream.dma_data_rb) {
			ringbuffer_deinit(data_info[num].data_stream.dma_data_rb);
			data_info[num].data_stream.dma_data_rb = NULL;
		}

		if(sgdma_tx->mem_vir_base){
			sgdma_exit(sgdma_tx);
		}
	}
    return status;
}

static bool rx_cache_sync_retry(struct sgdma_info* dma,
                                unsigned long direction,
                                unsigned int offset,
                                unsigned int size,
                                const char* phase)
{
    unsigned int attempts = 0;
    while(!dma_workers_stopping()) {
        if (do_sync(dma->mem_fd, direction, offset, size, NULL) == 0) return true;
        ++attempts;
        if(attempts == 1 || (attempts % 100) == 0) {
            fprintf(stderr,
                    "[DMA RX] %s cache sync failed: offset=0x%x size=%u "
                    "attempt=%u errno=%d (%s)\n",
                    phase, offset, size, attempts, errno, strerror(errno));
        }
        usleep(10000);
    }
    return false;
}

static void *zmuav_pl2ps_irq_recv_pthread(void* parameter)
{
    (void)parameter;
    pthread_setname_np(pthread_self(), "422_dma_rx");
    DmaExitGuard guard{"422_dma_rx"};
    const unsigned int data_size = RECV_DMA_DATA_SIZE;
    struct sgdma_info* sgdma_rx = &rx_data_info[0].sgdma_tx;
    ring_buffer_t *rb = rx_data_info[0].data_stream.dma_data_rb;
    unsigned recoveries = 0;
    const volatile int *regs = sgdma_rx->dma_base_addr;
    unsigned long ringbuffer_full_cnt = 0;

    fprintf(stderr,
            "[DMA RX] receiver started: fd=%d mem_fd=%d map_size=%u\n",
            sgdma_rx->fd, sgdma_rx->mem_fd, sgdma_rx->map_size);

    while(!dma_workers_stopping()) {
        while(!dma_workers_stopping() &&
              (ringbuffer_is_full(rb) || !rx_reserve_range(rx_data_info[0]))) {
            ++ringbuffer_full_cnt;
            if(ringbuffer_full_cnt >= 40000) {
                printf("[%s]ringbuffer is full.!!!!!!!!!!\n", __func__);
                ringbuffer_full_cnt = 0;
            }
            usleep(50);
        }
        if (dma_workers_stopping()) break;

        const unsigned int offset = rx_data_info[0].ringbuf_offset;
        int ret = 0;

        /* Return the target RX range to the device before S2MM overwrites it. */
        if (!rx_cache_sync_retry(sgdma_rx,
                            AXIS_FIFO_SYNC_FOR_DEVICE,
                            offset,
                            data_size,
                            "SYNC_FOR_DEVICE before S2MM")) break;

        s2mm_dma_enable(sgdma_rx);
        get_s2mm_dma(sgdma_rx, offset, data_size);

        // IRQ may already be acknowledged by the driver. Idle also proves completion
        // in direct mode. Never publish the programmed length after an error.
        // 驱动可能已清中断，直接模式下也检查空闲位。故障时禁止上传预设长度。
        constexpr unsigned halted = 1U, idle = 2U, errors = 0x770U, ioc = 0x1000U;
        unsigned status = 0;
        while (!dma_workers_stopping()) {
            ret = SelectBlock(sgdma_rx);
            if (ret < 0) break;
            status = regs[0x34 / 4];
            if (status & (halted | errors | idle | ioc)) break;
        }
        if (dma_workers_stopping()) break;
        if (ret < 0) {
            perror("[DMA RX] interrupt wait failed");
            break;
        }
        if (status & (halted | errors)) {
            // Separate RX core at 0xA2000000. Keep completed slots and retry this slot.
            // 只复位独立接收核，保留已完成队列，复用故障槽。故障块无法补回。
            fprintf(stderr, "[DMA RX] fault status=0x%08x offset=%u resets=%u; block invalid\n",
                    status, offset, recoveries);
            if (recoveries >= 3 || (status & errors & ~0x10U)) break;
            if (sgdma_channel_shutdown(sgdma_rx, 1) != 0) {
                perror("[DMA RX] reset failed");
                break;
            }
            ++recoveries;
            continue;
        }
        {
            unsigned int recv_count = getdatacount(sgdma_rx);
            if (!recv_count || recv_count > data_size) {
                fprintf(stderr, "[DMA RX] invalid completion length: %u (max %u)\n",
                        recv_count, data_size);
                break;
            }
            recoveries = 0;
            /* Make the completed RX range visible to the CPU before 9014 reads it. */
            if (!rx_cache_sync_retry(sgdma_rx,
                                AXIS_FIFO_SYNC_FOR_CPU,
                                offset,
                                recv_count,
                                "SYNC_FOR_CPU before upload")) break;

            UploadFrame packet;
            if (upload_frame_prepare(&packet, 3, 0, offset, recv_count) != 0) break;
            // Retain this completed slot under backpressure / 队列忙时保留已完成的槽。
            while (ringbuffer_put(rb, &packet, sizeof(packet)) != 1) {
                if (dma_workers_stopping()) return NULL;
                usleep(50);
            }
            rx_data_info[0].ringbuf_offset += (recv_count + RX_ALIGN - 1) / RX_ALIGN * RX_ALIGN;
            s2mm_dma_disable(sgdma_rx);
        }
    }
    return NULL;
}

#if DATA_PORT_BENCHMARK_MODE
static void *synthetic_dma_rx_pthread(void* parameter)
{
	(void)parameter;
	const unsigned int frame_size = RECV_DMA_DATA_SIZE;
	struct sgdma_info* sgdma_rx = &rx_data_info[0].sgdma_tx;
	ring_buffer_t *rb = rx_data_info[0].data_stream.dma_data_rb;

	if(rb == NULL || sgdma_rx->mem_vir_base == NULL ||
	   sgdma_rx->map_size < frame_size) {
		printf("[DMA TEST] synthetic buffer is not initialized\n");
		return NULL;
	}

	/* Fill the DMA mapping once. The producer only queues descriptors later. */
	memset(sgdma_rx->mem_vir_base, 0x5a, sgdma_rx->map_size);
	printf("[DMA TEST] synthetic producer started, frame: %u bytes, map: %u bytes\n",
		   frame_size, sgdma_rx->map_size);

	while(!dma_workers_stopping()) {
		while(!dma_workers_stopping() && ringbuffer_is_full(rb)) {
			usleep(50);
		}
        if (dma_workers_stopping()) break;

		if(rx_data_info[0].ringbuf_offset + frame_size > sgdma_rx->map_size) {
			rx_data_info[0].ringbuf_offset = 0;
		}

		UploadFrame packet;
		upload_frame_prepare(&packet, 3, 0, rx_data_info[0].ringbuf_offset, frame_size);
		ringbuffer_put(rb, &packet, sizeof(packet));
		rx_data_info[0].ringbuf_offset += frame_size;
	}

	return NULL;
}

#endif

int sgdna_rx_init(unsigned char chn_id)
{
	int ret;
	size_t reserve_mem_size;
	struct dma_addr_info dma_addr;
	struct sgdma_info *sgdma_rx;
	if(chn_id >= SGDMA_NUM){
		printf("dma chn id error \n");
		return -1;
	}

	memset(&rx_data_info[chn_id], 0x0, sizeof(rx_data_info[chn_id]));

	rx_data_info[chn_id].data_stream.dma_data_rb = ringbuffer_create(
		(DATA_PORT_BENCHMARK_MODE ? DMARX_DATA_PKG_MAX_L : DMA_SIZE_MAX_L / RX_ALIGN) * sizeof(UploadFrame), sizeof(UploadFrame));
	if(!rx_data_info[chn_id].data_stream.dma_data_rb){
		printf("system init error \n");
		return -2;
	}

	sgdma_rx = &rx_data_info[chn_id].sgdma_tx;

	dma_addr.phy_addr = rx_dma_phy_addr[chn_id];
	dma_addr.size = dma_phy_size;

	reserve_mem_size = DMA_SIZE_MAX_L;
	

	ret = sgdma_init(chn_id, ZMUAV_PL2PS_IRQ_DEVICE_NAME,&dma_addr, reserve_mem_size, sgdma_rx);
	if(ret != 0){
		printf("sgdma%d init error \n", chn_id);
		ringbuffer_deinit(rx_data_info[chn_id].data_stream.dma_data_rb);
		rx_data_info[chn_id].data_stream.dma_data_rb = NULL;
		return -3;
	}

	return 0;
}

int recv_dma_exit(void)
{
    dma_workers_request_stop();
    if (!dma_worker_join(dma_rx_thread, &dma_rx_started, "RX")) return -1;
	int status = 0;
    struct sgdma_info *sgdma_rx;
	for(int num = 0; num < SGDMA_NUM; num++){
		sgdma_rx = &rx_data_info[num].sgdma_tx;
        if (sgdma_rx->dma_base_addr && sgdma_rx->dma_base_addr != MAP_FAILED &&
            sgdma_channel_shutdown(sgdma_rx, 1) != 0) {
            perror("[DMA RX] reset did not finish; resources retained");
            status = -1;
            continue;
        }

		if(rx_data_info[num].data_stream.dma_data_rb) {
			ringbuffer_deinit(rx_data_info[num].data_stream.dma_data_rb);
			rx_data_info[num].data_stream.dma_data_rb = NULL;
		}

		if(sgdma_rx->mem_vir_base){
			sgdma_exit(sgdma_rx);
		}
	}
    return status;
}

int recv_dma_init(void)
{
    int ret = 0;
    dma_workers_prepare_start();
    if (dma_workers_stopping()) { errno = ECANCELED; return 1; }
    if (dma_rx_started || rx_data_info[0].data_stream.dma_data_rb) {
        errno = EALREADY;
        return 1;
    }
	pthread_attr_t attr;
	int num;
	// fp_write_test = fopen("/tmp/recv_dma.raw", "wb+");
	// fp_net_dma_tx = fopen("/tmp/fp_net_dma_tx.raw", "wb+");
	// 初始化线程属性
    ret = rs422_worker_attributes_init(&attr);
    if (ret != 0) {
        perror("pthread_attr_init 失败");
        return 1;
    }

	for(num = 0; num < SGDMA_NUM; num++){
		ret = sgdna_rx_init(num);
		if(ret < 0){
			printf("sgdma%d rx init error \n", num);
			pthread_attr_destroy(&attr);
            recv_dma_exit();
			return 2;
		}
	}
#if DATA_PORT_BENCHMARK_MODE
	for(num = 0; num < SGDMA_NUM; ++num) {
		s2mm_dma_disable(&rx_data_info[num].sgdma_tx);
	}
	ret = pthread_create(&dma_rx_thread, &attr, synthetic_dma_rx_pthread, NULL);
	if (ret != 0) {
		printf("synthetic dma producer pthread_create error \n");
		pthread_attr_destroy(&attr);
        recv_dma_exit();
		return 3;
	}
#else
	ret = pthread_create(&dma_rx_thread, &attr, zmuav_pl2ps_irq_recv_pthread, NULL);
    if (ret != 0) {
        printf("irq recv pthread_create error \n");
		pthread_attr_destroy(&attr);
        recv_dma_exit();
        return 3;
    }
#endif
    dma_rx_started = true;
	pthread_attr_destroy(&attr);
    return 0;
}
