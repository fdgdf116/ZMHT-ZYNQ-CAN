#include <stdint.h>
#include <sched.h>
#include <sys/resource.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <string.h>
#include <poll.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <linux/fb.h>
#include <memory.h>
#include <pthread.h>
#include <unistd.h>
#include <semaphore.h>
#include <arpa/inet.h>
#include <inttypes.h>
#include <sys/time.h>
#include <mutex>
#include <chrono>
#include <errno.h>

#include "stream_fifo.h"
#include "fifo_engine.h"
#include "ringbuffer.h"
#include "sync_send.h"
#include "xutils.h"
#include "pcie_reg_rw.h"
#include "worker_schedule.h"

using namespace network;

#define FPGA_PCIE_AXIFIFO_PHY (0x83c60000)
#define FPGA_PCIE_AXIFIFO_LEN (0x20000)
#define FPGA_PCIE_AXIFIFO_INTERVAL (0x40000)


#define FPGA_PCIE_DATA_PHY (0x83c80000)
#define FPGA_PCIE_DATA_LEN (0x20000)
#define FPGA_PCIE_READ_DATA_OFFSET (0x1000)

#define PCIE_AXIFIFO_BUF_SIZE_MAX (1024)
#define AXIFIFO_HEAD_SIZE (2)
#define AXIFIFO_LENGH_SIZE (1)
#define AXI_FIFO_DATA_SIZE ((16*1024+1)*512)
#define AXI_FIFO_BUF_SIZE (16*1024)
#define AXI_FIFO_BUF_UNIT_SIZE (512)
struct fifo_data_info_t {
	u_int8_t* data;
	ring_buffer_t *fifo_data_rb;
	unsigned int map_size;
	unsigned int ringbuf_offset;
	unsigned int ringbuf_count;
	unsigned int done_count;

	unsigned int dma_offset;
	unsigned int dma_size;
	unsigned int dma_flag;
	unsigned int dma_stop_flag;
};

struct fifo_tx_chunk_t {
    image_frame_info_t frame;
    uint32_t request_size;  // first fragment only
};

struct fifo_pending_tx_t {
    fifo_tx_chunk_t chunk;
	unsigned int sent;
	bool active;
};

// TX only supplies lengths. RX always returns bytes read from hardware.
struct fifo_length_t {
    uint32_t size, sent_ms;
};
static const unsigned LENGTH_DEPTH = 1024;
// UART is a byte stream. Bound waits for a missing echo or a truncated response.
static const uint32_t ECHO_IDLE_MS = 2000;
struct fifo_rx_t {
    fifo_length_t lengths[LENGTH_DEPTH];
    unsigned first, count;
    uint32_t target, used, last_ms;
    // Producer owns ringbuf_offset. Consumer releases a contiguous range
    // only on its next dequeue, after 9014 has finished with the previous one.
    uint32_t released, held_end;
};

typedef struct {
    fifo_rx_t rx[FIFO_NUM];
	struct fifo_data_info_t fifo_data_info[FIFO_NUM];
	struct fifo_data_info_t fifo_tx_data_info[FIFO_NUM];
	uint8_t axififo_data[1024];
	stream_fifo_reg_t fifo_reg[FIFO_NUM];
	fifo_pending_tx_t pending_tx[FIFO_NUM];
    // Only written by the RX thread. 仅由接收线程维护积压和背压计数。
    uint32_t full_polls[FIFO_NUM];
    uint32_t peak_pending[FIFO_NUM];
    unsigned first_rx;
    unsigned peak_usage[FIFO_NUM];
    uint64_t received_bytes[FIFO_NUM];
} axififo_info_t;

static axififo_info_t *g_axififo_info;
static std::mutex fifo_tx_producer_mutex[FIFO_NUM];
static std::mutex length_mutex[FIFO_NUM];

static uint32_t fifo_now_ms()
{
    return static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

// A receive-only UART must not depend on a corresponding transmit. Drop
// stale length hints (never payload) if TX runs without a loopback peer.
static void record_length_locked(unsigned ch, uint32_t size, uint32_t now)
{
    auto& rx = g_axififo_info->rx[ch];
    if (rx.count == LENGTH_DEPTH) {
        rx.first = (rx.first + 1) % LENGTH_DEPTH;
        --rx.count;
    }
    rx.lengths[(rx.first + rx.count) % LENGTH_DEPTH] = {size, now};
    ++rx.count;
}

static uint32_t next_length(unsigned ch)
{
    std::lock_guard<std::mutex> lock(length_mutex[ch]);
    auto& rx = g_axififo_info->rx[ch];
    const uint32_t now = fifo_now_ms();
    while (rx.count) {
        const auto hint = rx.lengths[rx.first];
        rx.first = (rx.first + 1) % LENGTH_DEPTH;
        --rx.count;
        if (now - hint.sent_ms < ECHO_IDLE_MS) return hint.size;
    }
    return 0;
}

static unsigned int fifo_stopping;
static pthread_t fifo_recv_thread;
static pthread_t fifo_send_thread;
static bool fifo_recv_started;
static bool fifo_send_started;
static bool fifo_bar_opened;

static bool axififo_is_stopping()
{
	return __atomic_load_n(&fifo_stopping, __ATOMIC_ACQUIRE) != 0;
}

static bool axififo_tx_valid(const fifo_data_info_t *fifo,
                                const image_frame_info_t *frame)
{
	const unsigned int offset = frame->frame_offset;
	const unsigned int size = frame->frame_size;
	return fifo->data && size > 0 && size <= AXIFIFO_CHUNK_MAX &&
	       offset % AXI_FIFO_BUF_UNIT_SIZE == 0 && offset < fifo->map_size &&
	       size <= fifo->map_size - offset;
}

static unsigned int axififo_count = 0;
static unsigned int axififo_index = 0;
static unsigned char msg_head_1 = 0xec;
static unsigned char msg_head_2 = 0x91;
static unsigned char local_buffer[PCIE_AXIFIFO_BUF_SIZE_MAX];

static unsigned int upgrade_num;
static unsigned int upgrade_size;
static unsigned char* upgrade_buffer = NULL;
static char upgrade_file_name[128];
static FILE * upgrade_fp;
static FILE * fp_fifo_rx;
static unsigned int upgrade_state;

typedef struct {
	unsigned short head;
	unsigned int len;
	unsigned char mode;
	unsigned char data;
	unsigned char sum;
}uartlist_send_info_t;

static int axififo_data_send(int fifo_id, unsigned char mode, unsigned char* data,int len);

/****************************************************************************************/
/*
	函数: static void axififo_send(unsigned char mode, unsigned int data)
	作用: axififo 发送函数
	参数:
		mode：帧类型
		data:发送的数据
	返回值:
		无
*/
static void axififo_send(int fifo_id, unsigned char mode, unsigned int data)
{
	int ret;
	unsigned int send_size;
	uartlist_send_info_t send_info;

	send_info.head = htons(0xec91);
	send_info.len = htonl(1);
	send_info.mode = mode;
	send_info.data = data;
	send_info.sum = check_sum((unsigned char*)&send_info.data, sizeof(send_info.data));

	send_size = 0;
	while(1){
		ret = stream_fifo_write_data(&g_axififo_info->fifo_reg[fifo_id],(uint8_t *)(&send_info + send_size),sizeof(send_info) - send_size);
		if(ret == (sizeof(send_info) - send_size)){
			break;
		}
		send_size += ret;
		//usleep(1000);
		xt_nanosleep(0, 100);
	}
	printf("send: ");
	for(int i = 0;i < sizeof(send_info);i++)
	{
		printf("%x ",*((uint8_t *)&send_info + i));
	}
	printf("\n");

	return ;
}

/****************************************************************************************/
/*
	函数: static void axififo_data_send( unsigned int* data,int len)
	作用: axififo 发送任意长度数据函数
	参数:
		mode：帧类型
		data:发送的数据
	返回值:
		无
*/
static int axififo_data_send(int fifo_id, unsigned char mode, unsigned char* data,int len)
{
	int ret;
	unsigned int send_size;
	uint8_t* buff = (uint8_t*)malloc(len + 8);
	uartlist_send_info_t* send_info = (uartlist_send_info_t*)buff;

	send_info->head = htons(0xec91);
	send_info->len = htonl(len);
	send_info->mode = mode;
	memcpy(&send_info->data,data,len);
	*(buff + 7 + len) = check_sum((unsigned char*)&send_info->data,len);

	send_size = 0;
	while(1){
		ret = stream_fifo_write_data(&g_axififo_info->fifo_reg[fifo_id],(uint8_t *)(buff + send_size),len + 8 - send_size);
		if(ret == (len + 8 - send_size)){
			break;
		}
		send_size += ret;
		//usleep(1000);
		xt_nanosleep(0, 100);
	}

	return 0;
}

int axififo_get_send_size(int fifo_id)
{
	if (!g_axififo_info || fifo_id < 0 || fifo_id >= FIFO_NUM ||
	    axififo_is_stopping() || !g_axififo_info->fifo_reg[fifo_id].cfg)
		return 0;
	unsigned int free_size = g_axififo_info->fifo_reg[fifo_id].cfg->TDFV;
	return free_size;
}

int axififo_pure_data_send(int fifo_id, unsigned char* data,int len)
{
	int ret;
	unsigned int send_size;

	if (!g_axififo_info || fifo_id < 0 || fifo_id >= FIFO_NUM || !data || len <= 0)
		return -1;
	send_size = 0;
	while(!axififo_is_stopping()){
		ret = stream_fifo_write_data(&g_axififo_info->fifo_reg[fifo_id],(uint8_t *)(data + send_size),len - send_size);
		// fwrite(data + send_size, 1, ret, fp_fifo_rx);
		// fflush(fp_fifo_rx);
		if(ret == (len - send_size)){
			return 0;
		}
		if (ret < 0 || ret > len - send_size)
			return -1;
		send_size += ret;
		if(ret <= 0){
			usleep(10);
		}
		// xt_nanosleep(0, 100);
	}

	return send_size == static_cast<unsigned int>(len) ? 0 : -1;
}

/*
	函数: axififo_frame_data_analyse(unsigned char* frame_buffer, unsigned int frame_size)
	作用: 完整大帧的解析
	参数:
		frame_buffer:完整大帧的数据buffer
		frame_size:完整大帧的数据长度
	返回值:
		无
*/
static void axififo_frame_data_analyse(unsigned char* frame_buffer, unsigned int frame_size)
{
}
/******************************************************************************************/

/*
	函数: axififo_recv_data_analysis(unsigned char *buffer, unsigned int length)
	作用: 对接收到的数据进行解析，解析出来一帧完整帧，在做判断
	参数:
		buffer:接收到的数据
		length:接收到的数据长度
	返回值:
		返回0表示有一帧完整帧，其他表示没有完整帧
*/
static int axififo_recv_data_analysis(unsigned char *buffer, unsigned int length)
{

	uint8_t sum;
	unsigned int cmd_val;
	int i = 0, j = 0, index = 0;
	int ret = -1;
	unsigned char frame_length;
	unsigned char *frame_buff;
	
	for(index = 0; index < length; index++) {
		local_buffer[(axififo_count + index) % PCIE_AXIFIFO_BUF_SIZE_MAX] = buffer[index];
	}

	axififo_count += length;

	if((axififo_count - axififo_index) < (AXIFIFO_HEAD_SIZE + AXIFIFO_LENGH_SIZE)){
		return 4;
	}

	for(i = axififo_index; i < (axififo_count - 2); i++) {
		if(local_buffer[i % PCIE_AXIFIFO_BUF_SIZE_MAX] == msg_head_1 && local_buffer[(i + 1) % PCIE_AXIFIFO_BUF_SIZE_MAX] == msg_head_2) {    
			frame_length = (local_buffer[(i + 2) % PCIE_AXIFIFO_BUF_SIZE_MAX] << 24) + (local_buffer[(i + 3) % PCIE_AXIFIFO_BUF_SIZE_MAX] << 16) + (local_buffer[(i + 4) % PCIE_AXIFIFO_BUF_SIZE_MAX] << 8) + local_buffer[(i + 5) % PCIE_AXIFIFO_BUF_SIZE_MAX];
			if(frame_length < (axififo_count - i - 6)){
			
				frame_buff = g_axififo_info->axififo_data;
				for(j = 0; j < frame_length; j++){
					frame_buff[j] = local_buffer[(i + j + 6) % PCIE_AXIFIFO_BUF_SIZE_MAX];
				}

				sum = check_sum(frame_buff, frame_length);
				if(sum == local_buffer[(i + frame_length + 6) % PCIE_AXIFIFO_BUF_SIZE_MAX]){
					axififo_frame_data_analyse(frame_buff, frame_length);
				} else {
					printf("uartlist frame data sum error,len:%d sum(0x%x 0x%x) \n", frame_length, \
						sum, local_buffer[(i + frame_length + 6) % PCIE_AXIFIFO_BUF_SIZE_MAX]);
					cmd_val = RECV_PAK_ERROR;
					axififo_send(0,frame_buff[0], cmd_val);
				}
	 
				axififo_index = i + frame_length + 7;
				i = axififo_index - 1;
				ret = 0;
			} else {
				axififo_index = i;
				ret = 2;
				break;
			}
			
		} else {
			ret = 3;
		}
	}

	return ret;
}

unsigned rx_fifo_usage(unsigned channel)
{
    if (!g_axififo_info || channel >= FIFO_NUM || axififo_is_stopping()) return 0;
    auto* rb = g_axififo_info->fifo_data_info[channel].fifo_data_rb;
    if (!rb) return 0;
    const unsigned capacity = ringbuffer_cap(rb);
    return capacity ? static_cast<uint64_t>(ringbuffer_len(rb)) * 100 / capacity : 0;
}

int rx_fifo_upload_get(unsigned char chn_id, UploadFrame* packet, u_int8_t** data)
{
    ring_buffer_t *rb;
    if (data) *data = NULL;
    if(!g_axififo_info || chn_id >= FIFO_NUM || !packet || !data || axififo_is_stopping()) {
        return 0;
    }
    struct fifo_data_info_t *fifo_data_info = &g_axififo_info->fifo_data_info[chn_id];
    
    rb = fifo_data_info->fifo_data_rb;
    if(!rb) {
        printf("Ring buffer not initialized\n");
        return 0;
    }
    
    auto& rx = g_axififo_info->rx[chn_id];
    if (rx.held_end) {
        __atomic_store_n(&rx.released, rx.held_end, __ATOMIC_RELEASE);
        rx.held_end = 0;
    }
    if (!fifo_data_info->data || ringbuffer_get(rb, packet, sizeof(*packet)) != 1)
        return 0;
    const uint32_t offset = packet->frame.frame_offset, size = packet->frame.frame_size;
    if (!size || size > FIFO_REQUEST_MAX || (offset & 3u) ||
        offset >= fifo_data_info->map_size || size > fifo_data_info->map_size - offset ||
        ntohl(packet->headers[0].command) != 0x01CCF0FFu ||
        ntohs(packet->headers[0].type) != 6 ||
        ntohl(packet->headers[0].channel) != chn_id ||
        ntohl(packet->headers[0].length) != sizeof(uint32_t) + packet->frame.frame_size) {
        fprintf(stderr, "[FIFO RX] rejected invalid descriptor on channel %u\n", chn_id);
        return 0;
    }
    rx.held_end = offset + ((size + 3u) & ~3u);
    *data = fifo_data_info->data + offset;
    return packet->frame.frame_size;
}

int fifo_memcpy_rb_avail(unsigned char chn_id)
{
	if (!g_axififo_info || chn_id >= FIFO_NUM || axififo_is_stopping())
		return 0;
	struct fifo_data_info_t *fifo_data_info = &g_axififo_info->fifo_data_info[chn_id];
	return ringbuffer_avail(fifo_data_info->fifo_data_rb);
}

// Reserve one contiguous range in the existing per-channel RX allocation.
// Keep the end-of-buffer sentinel distinct from zero. A wrapped allocation
// must end strictly before the consumer, including the packet held for retry.
static bool rx_reserve(unsigned ch, unsigned size)
{
    auto& fifo = g_axififo_info->fifo_data_info[ch];
    auto& rx = g_axififo_info->rx[ch];
    if (!fifo.data || !size || size > FIFO_REQUEST_MAX || !fifo_memcpy_rb_avail(ch)) return false;
    const unsigned span = (size + 3u) & ~3u;
    if (span > fifo.map_size) return false;
    const unsigned tail = __atomic_load_n(&rx.released, __ATOMIC_ACQUIRE);
    auto& head = fifo.ringbuf_offset;
    if (head < tail) return span < tail - head;
    if (span <= fifo.map_size - head) return true;
    if (head == tail) {
        // Empty, including no packet held by the uploader.
        __atomic_store_n(&rx.released, 0u, __ATOMIC_RELEASE);
    } else if (span >= tail) {
        return false;
    }
    head = 0;
    return true;
}

static bool rx_publish(unsigned ch, unsigned size)
{
    auto& fifo = g_axififo_info->fifo_data_info[ch];
    UploadFrame packet;
    if (upload_frame_prepare(&packet, 6, ch, fifo.ringbuf_offset, size) ||
        ringbuffer_put(fifo.fifo_data_rb, &packet, sizeof(packet)) != 1) return false;
    fifo.ringbuf_offset += (size + 3u) & ~3u;
    ++fifo.ringbuf_count;
    return true;
}

int fifo_tx_try_memcpy_data(unsigned char chn_id, unsigned char* data, int size)
{
    return fifo_tx_try_chunk(chn_id, data, size, size);
}

int fifo_tx_try_chunk(unsigned char chn_id, unsigned char* data, int size, unsigned request_size)
{
    if (chn_id >= FIFO_NUM || !data || size <= 0 || size > AXIFIFO_CHUNK_MAX ||
       request_size > FIFO_REQUEST_MAX || (request_size && request_size < static_cast<unsigned>(size)))
        return -1;
    std::unique_lock<std::mutex> lock(fifo_tx_producer_mutex[chn_id], std::try_to_lock);
    if (!lock.owns_lock()) return 1;
    if(!g_axififo_info || axififo_is_stopping()) return -1;
    struct fifo_data_info_t* fifo = &g_axififo_info->fifo_tx_data_info[chn_id];
    ring_buffer_t* rb = fifo->fifo_data_rb;
    if(!rb || !fifo->data || fifo->map_size < AXI_FIFO_BUF_UNIT_SIZE) return -1;
    if(ringbuffer_is_full(rb)) return 1;
    if(fifo->ringbuf_offset > fifo->map_size - AXI_FIFO_BUF_UNIT_SIZE)
        fifo->ringbuf_offset = 0;
    memcpy(fifo->data + fifo->ringbuf_offset, data, (size_t)size);
    fifo_tx_chunk_t frame_info = {};
    frame_info.frame.frame_offset = fifo->ringbuf_offset;
    frame_info.frame.frame_size = size;
    frame_info.request_size = request_size;
    if (ringbuffer_put(rb, &frame_info, sizeof(frame_info)) != 1) return 1;
    fifo->ringbuf_offset += AXI_FIFO_BUF_UNIT_SIZE;
    ++fifo->ringbuf_count;
    return 0;
}

void fifo_tx_memcpy_data(unsigned char chn_id, unsigned char* data, int size)
{
	/* Serialize both network producers without sleeping while holding a lock.
	 * 两个网络入口按通道串行入队，等待空间时不持有生产锁。 */
	while (!axififo_is_stopping()) {
		if (fifo_tx_try_memcpy_data(chn_id, data, size) <= 0) return;
		usleep(10);
	}
}

// Read immediately, but publish one descriptor per echoed UART request.
// Bound work per channel so a busy stream cannot starve the other UARTs.
static int axififo_receive_round()
{
    if (!g_axififo_info || axififo_is_stopping()) return 0;
    int total = 0;
    const unsigned first = g_axififo_info->first_rx++ % FIFO_NUM;
    for (unsigned i = 0; i < FIFO_NUM; ++i) {
        const unsigned ch = (first + i) % FIFO_NUM;
        auto& rx = g_axififo_info->rx[ch];
        auto& fifo = g_axififo_info->fifo_data_info[ch];
        auto* hw = &g_axififo_info->fifo_reg[ch];
        const unsigned usage = rx_fifo_usage(ch);
        auto& peak = g_axififo_info->peak_usage[ch];
        if (usage > peak) peak = usage;
        if (!fifo_memcpy_rb_avail(ch)) {
            ++g_axififo_info->full_polls[ch];
            continue;
        }
        unsigned ready = stream_fifo_read_data_len(hw);
        auto& pending = g_axififo_info->peak_pending[ch];
        if (ready > pending) pending = ready;
        // Preserve a short response if the sender stops before the expected length.
        if (rx.used && (rx.used == rx.target ||
                       (!ready && fifo_now_ms() - rx.last_ms >= ECHO_IDLE_MS))) {
            if (!rx_publish(ch, rx.used)) continue;
            rx.used = rx.target = 0;
        }
        if (ready > AXIFIFO_RECV_DATA_SIZE) ready = AXIFIFO_RECV_DATA_SIZE;
        for (unsigned n = 0; ready && n < 8; ++n) {
            if (!rx.used) {
                if (!fifo_memcpy_rb_avail(ch)) break;
                if (!rx.target) rx.target = next_length(ch);
                // Unsolicited hardware data retains the original immediate delivery.
                if (!rx.target) rx.target = ready > AXIFIFO_CHUNK_MAX ? AXIFIFO_CHUNK_MAX : ready;
                if (!rx_reserve(ch, rx.target)) {
                    ++g_axififo_info->full_polls[ch];
                    break;
                }
            }
            unsigned want = rx.target - rx.used;
            if (want > ready) want = ready;
            if (want > AXIFIFO_CHUNK_MAX) want = AXIFIFO_CHUNK_MAX;
            unsigned got = stream_fifo_read_data(hw, fifo.data + fifo.ringbuf_offset + rx.used, want);
            if (!got || got > want) break;
            rx.used += got;
            ready -= got;
            total += got;
            g_axififo_info->received_bytes[ch] += got;
            if (rx.used == rx.target) {
                if (!rx_publish(ch, rx.used)) break;
                rx.used = rx.target = 0;
            } else {
                rx.last_ms = fifo_now_ms();
            }
            if (got < want) break;
        }
    }
    return total;
}

static void *axififo_recv_data_pthread(void* parameter)
{
    pthread_setname_np(pthread_self(), "422_fifo_rx");
    // On Linux nice is per thread. Keep SCHED_OTHER and never lower an existing boost.
    errno = 0;
    const int current = getpriority(PRIO_PROCESS, 0);
    if (errno || (current > -3 && setpriority(PRIO_PROCESS, 0, -3) != 0))
        fprintf(stderr, "[FIFO RX] keeping inherited priority: %s\n", strerror(errno));
    auto next_report = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while(!axififo_is_stopping()) {
        const int received = axififo_receive_round();
        auto now = std::chrono::steady_clock::now();
        if (now >= next_report && g_axififo_info) {
            next_report = now + std::chrono::seconds(5);
            for (unsigned ch = 0; ch < FIFO_NUM; ++ch) {
                auto& polls = g_axififo_info->full_polls[ch];
                auto& peak = g_axififo_info->peak_pending[ch];
                auto& usage = g_axififo_info->peak_usage[ch];
                auto& bytes = g_axififo_info->received_bytes[ch];
                if (polls || peak > AXIFIFO_RECV_DATA_SIZE || usage >= 75)
                    fprintf(stderr, "[FIFO RX] ch=%u full_polls=%u peak_pending=%u peak_usage=%u%% rx_bytes=%llu\n",
                            ch, polls, peak, usage, (unsigned long long)bytes);
                polls = peak = usage = 0;
                bytes = 0;
            }
        }
        if (!received) usleep(100);  // Back off only when the whole round was idle.
	}
	return NULL;
}

int axififo_recv(unsigned int fifo_id, unsigned char* data)
{
	if(g_axififo_info == NULL || data == NULL || fifo_id >= FIFO_NUM) {
		return 0;
	}
		/*
		读fifo长度
		./reg_rw /dev/xdma0_control 0x40024
		*/
		int recv_cnt = stream_fifo_read_data_len(&g_axififo_info->fifo_reg[fifo_id]);
		if(recv_cnt > 0){
			if(recv_cnt > AXIFIFO_RECV_DATA_SIZE) {
				recv_cnt = AXIFIFO_RECV_DATA_SIZE;
			}
			/*
			读数据
			./reg_rw /dev/xdma0_control 0x51000
			*/
			stream_fifo_read_data(&g_axififo_info->fifo_reg[fifo_id], data, recv_cnt);
			// printf("recv: ");
			// for(int i = 0;i<recv_cnt;i++)
			// {
			// 	printf("%x ",RecvBuffer[i]);
			// }
			// printf("\n");
			// axififo_recv_data_analysis(RecvBuffer,recv_cnt);
		}
		return recv_cnt;
}

/*
	函数: static void *axififo_send_data_pthread(void* parameter)
	作用: 数据接收线程
	参数:
		parameter:线程参数
	返回值:
		线程返回值
*/
/* Keep one pending descriptor per channel until its entire payload is sent.
 * 每通道最多持有一个待发描述符，完整发送前不出队下一项，保留额外槽的生命周期。 */
static int axififo_transmit_round()
{
	if (!g_axififo_info || axififo_is_stopping()) return 0;
	int total_sent = 0;
	for (int channel = 0; channel < FIFO_NUM; ++channel) {
		fifo_data_info_t *fifo = &g_axififo_info->fifo_tx_data_info[channel];
		fifo_pending_tx_t *pending = &g_axififo_info->pending_tx[channel];
		if (!fifo->fifo_data_rb || !fifo->data) continue;
		if (!pending->active) {
			if (ringbuffer_get(fifo->fifo_data_rb, &pending->chunk, sizeof(pending->chunk)) != 1)
				continue;
			if (!axififo_tx_valid(fifo, &pending->chunk.frame) || pending->chunk.request_size > FIFO_REQUEST_MAX) {
				fprintf(stderr, "[FIFO TX] rejected invalid descriptor on channel %d\n", channel);
				continue;
			}
			pending->sent = 0;
			pending->active = true;
		}
		// Match 101_app TX water mark. Keep the suffix on a short write.
        // 对齐原版发送水位，短写后仅续写剩余部分。
        const int available = axififo_get_send_size(channel);
        if (available <= 4 || (!pending->sent && available < AXIFIFO_CHUNK_MAX)) continue;
		unsigned int remaining = pending->chunk.frame.frame_size - pending->sent;
		const bool first = !pending->sent && pending->chunk.request_size;
        // A fast echo can arrive before write_data returns. Serialize only
        // the first write and its length hint with this channel's next_length.
        std::unique_lock<std::mutex> lock(length_mutex[channel], std::defer_lock);
        if (first) lock.lock();
        int sent = stream_fifo_write_data(&g_axififo_info->fifo_reg[channel],
		                                 fifo->data + pending->chunk.frame.frame_offset + pending->sent,
		                                 remaining);
		if (sent > 0 && static_cast<unsigned int>(sent) <= remaining) {
			if (first) record_length_locked(channel, pending->chunk.request_size, fifo_now_ms());
			pending->sent += sent;
			total_sent += sent;
			if (pending->sent == pending->chunk.frame.frame_size) pending->active = false;
		}
	}
	return total_sent;
}

static void *axififo_send_data_pthread(void* parameter)
{
	(void)parameter;
	pthread_setname_np(pthread_self(), "422_fifo_tx");
	unsigned int busy_rounds = 0;
	while (!axififo_is_stopping()) {
		if (axififo_transmit_round() == 0) {
			busy_rounds = 0;
			usleep(50);
		} else if (++busy_rounds >= 8) {
			busy_rounds = 0;
			usleep(50);
		}
	}
	return NULL;
}

/*
	函数: int axififo_data_init(void)
	作用: axi-fifo相关的资源初始化
	参数:
		无
	返回值:
		正常返回0，错误返回其他
*/
int axififo_data_init(void)
{
	int ret;
	pthread_attr_t attr;
	bool attributes_ready = false;
	if (g_axififo_info || fifo_recv_started || fifo_send_started) return -EBUSY;
	__atomic_store_n(&fifo_stopping, 0, __ATOMIC_RELEASE);

	// fp_fifo_rx = fopen("/tmp/fifo_rx.raw","wb+");
	// if(fp_fifo_rx == NULL){
	// 	printf("[ERROR] open fifo_rx.raw error \n");
	// 	return -1;
	// }

	ret = pcie_bar_open();
	if(ret != 0){
		printf("[ERROR] pcie bar mmap error \n");
		__atomic_store_n(&fifo_stopping, 1, __ATOMIC_RELEASE);
		return -1;
	}
	fifo_bar_opened = true;

	g_axififo_info = (axififo_info_t*)malloc(sizeof(axififo_info_t));
	if(NULL == g_axififo_info){
		printf("[ERROR] axififo info malloc error \n");
		ret = 1;
		goto err_1;
	}

	memset(g_axififo_info, 0, sizeof(axififo_info_t));
	ret = rs422_worker_attributes_init(&attr);
	if (ret != 0) {
		fprintf(stderr, "[FIFO] worker attribute initialization failed: %d\n", ret);
		goto err_1;
	}
	attributes_ready = true;

	/*初始化axi-fifo的配置地址*/
	for(int fifo_id = 0;fifo_id < FIFO_NUM;fifo_id++){
		g_axififo_info->fifo_data_info[fifo_id].ringbuf_count = 0;
		g_axififo_info->fifo_data_info[fifo_id].ringbuf_offset = 0;
		g_axififo_info->fifo_data_info[fifo_id].map_size = AXI_FIFO_DATA_SIZE;
		g_axififo_info->fifo_data_info[fifo_id].data = (u_int8_t*)malloc(g_axififo_info->fifo_data_info[fifo_id].map_size);
		if(g_axififo_info->fifo_data_info[fifo_id].data == NULL){
			printf("[ERROR] axififo data malloc error \n");
			ret = 2;
			goto err_2;
		}
		g_axififo_info->fifo_data_info[fifo_id].fifo_data_rb = ringbuffer_create(AXI_FIFO_BUF_SIZE*sizeof(UploadFrame),sizeof(UploadFrame));
		if(g_axififo_info->fifo_data_info[fifo_id].fifo_data_rb == NULL){
			printf("[ERROR] axififo data ringbuffer create error \n");
			ret = 3;
			goto err_3;
		}

		g_axififo_info->fifo_tx_data_info[fifo_id].ringbuf_count = 0;
		g_axififo_info->fifo_tx_data_info[fifo_id].ringbuf_offset = 0;
		g_axififo_info->fifo_tx_data_info[fifo_id].map_size = AXI_FIFO_DATA_SIZE;
		g_axififo_info->fifo_tx_data_info[fifo_id].data = (u_int8_t*)malloc(g_axififo_info->fifo_tx_data_info[fifo_id].map_size);
		if(g_axififo_info->fifo_tx_data_info[fifo_id].data == NULL){
			printf("[ERROR] axififo data malloc error \n");
			ret = 2;
			goto err_2;
		}
		g_axififo_info->fifo_tx_data_info[fifo_id].fifo_data_rb = ringbuffer_create(AXI_FIFO_BUF_SIZE*sizeof(fifo_tx_chunk_t),sizeof(fifo_tx_chunk_t));
		if(g_axififo_info->fifo_tx_data_info[fifo_id].fifo_data_rb == NULL){
			printf("[ERROR] axififo data ringbuffer create error \n");
			ret = 3;
			goto err_3;
		}

		g_axififo_info->fifo_reg[fifo_id].cfg = (config_reg_t *)pcie_bar_mmap(FPGA_PCIE_AXIFIFO_PHY + fifo_id * FPGA_PCIE_AXIFIFO_INTERVAL, FPGA_PCIE_AXIFIFO_LEN);
		if(g_axififo_info->fifo_reg[fifo_id].cfg == NULL){
			printf("[ERROR] pcie axififo config reg error \n");
			ret = 4;
			goto err_4;
		}

#if 1
		/*初始化axi-fifo的发送数据的buffer地址*/
		g_axififo_info->fifo_reg[fifo_id].send_data = (config_reg_t *)pcie_bar_mmap(FPGA_PCIE_DATA_PHY + fifo_id * FPGA_PCIE_AXIFIFO_INTERVAL, FPGA_PCIE_DATA_LEN);
		if(g_axififo_info->fifo_reg[fifo_id].send_data == NULL){
			printf("[ERROR] pcie axififo data reg error \n");
			ret = 5;
			goto err_5;
		}

		/*初始化axi-fifo的接收数据的buffer地址*/
		g_axififo_info->fifo_reg[fifo_id].recv_data = (void*)((unsigned long)g_axififo_info->fifo_reg[fifo_id].send_data + FPGA_PCIE_READ_DATA_OFFSET);
		stream_fifo_reset(&g_axififo_info->fifo_reg[fifo_id]);
#else
		g_axififo_info->fifo_reg[fifo_id].send_data = g_axififo_info->fifo_reg[fifo_id].cfg->TDFD;
		g_axififo_info->fifo_reg[fifo_id].recv_data = g_axififo_info->fifo_reg[fifo_id].cfg->RDFD;
#endif
	}

	ret = pthread_create(&fifo_recv_thread,&attr,axififo_recv_data_pthread,NULL);
	if (ret != 0) {
		printf("[ERROR] Create axififo_recv_data_pthread thread failed %d\n",ret);
		ret = 6;
		goto err_6;
	}
	fifo_recv_started = true;

	ret = pthread_create(&fifo_send_thread, &attr, axififo_send_data_pthread,NULL);
	if(ret != 0){
		printf("[Debug] sgdma_h_tx_pthread create error \n");
		ret = 7;
		goto err_6;
	}
	fifo_send_started = true;

	pthread_attr_destroy(&attr);

	return 0;
err_6:
err_5:
err_4:
err_3:
err_2:
err_1:
	if (attributes_ready) pthread_attr_destroy(&attr);
	axififo_data_destory();

	return ret;
}

/*
	函数: void axififo_data_destory(void)
	作用: axi-fifo相关的资源释放
	参数:
		无
	返回值:
		无
*/
void axififo_data_destory(void)
{
	int fifo_id;
	__atomic_store_n(&fifo_stopping, 1, __ATOMIC_RELEASE);
	if (fifo_recv_started) {
		int result = pthread_join(fifo_recv_thread, NULL);
		if (result != 0) {
			fprintf(stderr, "[FIFO] RX join failed: %d\n", result);
			return;
		}
		fifo_recv_started = false;
	}
	if (fifo_send_started) {
		int result = pthread_join(fifo_send_thread, NULL);
		if (result != 0) {
			fprintf(stderr, "[FIFO] TX join failed: %d\n", result);
			return;
		}
		fifo_send_started = false;
	}
	if(NULL != g_axififo_info){
		for(fifo_id = 0; fifo_id < FIFO_NUM; fifo_id++){
			if (g_axififo_info->fifo_reg[fifo_id].send_data) {
				pcie_bar_munmap(g_axififo_info->fifo_reg[fifo_id].send_data, FPGA_PCIE_DATA_LEN);
			}
			if (g_axififo_info->fifo_reg[fifo_id].cfg) {
				pcie_bar_munmap(g_axififo_info->fifo_reg[fifo_id].cfg, FPGA_PCIE_AXIFIFO_LEN);   
			}
			if(g_axififo_info->fifo_data_info[fifo_id].data){
				free(g_axififo_info->fifo_data_info[fifo_id].data);
			}
			if(g_axififo_info->fifo_data_info[fifo_id].fifo_data_rb){
				ringbuffer_deinit(g_axififo_info->fifo_data_info[fifo_id].fifo_data_rb);
			}
			free(g_axififo_info->fifo_tx_data_info[fifo_id].data);
			ringbuffer_deinit(g_axififo_info->fifo_tx_data_info[fifo_id].fifo_data_rb);
		}
		free(g_axififo_info);
		g_axififo_info = NULL;
	}
	if (fifo_bar_opened) {
		pcie_bar_close();
		fifo_bar_opened = false;
	}
	return ;
}

int axififo_query_capacity(Cache_report_inf_t* capacity)
{
	if (!g_axififo_info || !capacity || axififo_is_stopping()) return -1;
	int ret = 1;
	struct fifo_data_info_t* fifo_data_info = NULL;

	ring_buffer_t *rb;
	unsigned int ringbuff_num;
	for(int chn_id = 0; chn_id < FIFO_NUM; chn_id++){
		fifo_data_info = &g_axififo_info->fifo_tx_data_info[chn_id];
		rb = fifo_data_info->fifo_data_rb;
		ringbuff_num = ringbuffer_avail(rb);

		capacity[chn_id].axififo_space = ringbuff_num*AXI_FIFO_BUF_UNIT_SIZE;
	}
	return 0;
}
