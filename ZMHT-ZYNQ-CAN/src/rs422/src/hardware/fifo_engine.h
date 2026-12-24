#ifndef FIFO_ENGINE_H_
#define FIFO_ENGINE_H_


#ifdef __cplusplus
extern "C" {
#endif
#include "common.h"
#include "upload_packet.h"

#define RECV_PAK_OK    0x55
#define RECV_PAK_ERROR 0x5a
#define COMD_PROC_SUCCESS   0xaa
#define COMD_PROC_FAILED    0xa5
#define FIFO_NUM 16 // Active AXI FIFO channels: 0 through 15

#define AXIFIFO_RECV_DATA_SIZE (1024)
#define AXIFIFO_CHUNK_MAX (508)  // hardware transfer, independent of the UART packet size

int run_test();
int run_destory();
int axififo_data_init(void);
int axififo_recv(unsigned int fifo_id, unsigned char* data);
// RX queue occupancy in percent / 上传队列占用百分比
unsigned rx_fifo_usage(unsigned channel);
// A successful get borrows data until the next get on this channel.
int rx_fifo_upload_get(unsigned char chn_id, UploadFrame* packet, u_int8_t** data);
// Returns 0 on enqueue, 1 when full/busy, -1 for invalid input or shutdown.
// 按通道串行入队；队列满或生产锁忙返回1，参数错误或关闭时返回-1。
// First hardware chunk carries the original 9016 payload length. Continuations use 0.
int fifo_tx_try_chunk(unsigned char chn_id, unsigned char* data, int size, unsigned request_size);
int fifo_tx_try_memcpy_data(unsigned char chn_id, unsigned char* data, int size);
void fifo_tx_memcpy_data(unsigned char chn_id, unsigned char* data, int size);
int axififo_pure_data_send(int fifo_id ,unsigned char* data,int len);
void axififo_data_destory(void);
// Stop external network users before destroy; it joins both FIFO workers.
// 先停止外部网络访问，再销毁；本接口等待两条FIFO硬件线程退出后释放资源。
int axififo_query_capacity(Cache_report_inf_t* capacity);

#ifdef __cplusplus
}
#endif
#endif /* GPU_GPU_INTERFACE_H_ */
