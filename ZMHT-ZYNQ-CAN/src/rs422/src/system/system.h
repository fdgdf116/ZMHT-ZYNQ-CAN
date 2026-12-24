#ifndef _SYSTEM_H
#define _SYSTEM_H

#ifdef __cplusplus
extern "C" {
#endif
#include "common.h"
#include "upload_packet.h"

#define SGDMA_NUM (1)
#define ON_DATA_SIZE (1024)
#define RECV_DMA_DATA_SIZE (2u * 1024u * 1024u)
// 9016 TX submission size; independent of the RX DMA transfer size.
#define NETWORK_TX_BLOCK_SIZE (2u * 1024u * 1024u)

#define NETWORK_RX_RING_SIZE (32u * 1024u * 1024u)
unsigned char* network_rx_dma_buffer(void);
// Single producer: acquire writable span, commit actual bytes, abort partial on disconnect.
// Each 9016 DMA request belongs to one run. Stop invalidates its remaining bytes.
// 停止后丢弃旧请求的剩余字节，保留同一连接上的 FIFO 请求。
unsigned int network_dma_epoch(void);
int network_dma_reserve(unsigned char** address, unsigned int* length, unsigned int epoch);
int dma_workers_failed(void);
void network_dma_received(unsigned int bytes);
void network_dma_flush_aligned(void);
void network_dma_abort_partial(void);

int system_init(void);
int system_exit(void);
int recv_dma_init(void);
int recv_dma_exit(void);
/* Stop all DMA workers and wake waits; exit APIs join before releasing resources.
 * 通知全部DMA线程停止并唤醒等待，退出接口会先join再释放资源。
 */
void dma_workers_request_stop(void);
int sgdma_mm2s_start(int chn);
void sgdma_mm2s_stop(int chn);
int rx_sgdma_upload_get(unsigned char chn_id, UploadFrame* packet, u_int8_t** data);

/* 0: stopped; -1: invalid channel, shutdown, or a three-second timeout.
 * 0表示静止，-1表示通道无效、正在退出或等待超过三秒。
 */
int is_sgdma_mm2s_stop(int chn);
int sgdma_mm2s_query_capacity(Cache_report_inf_t* capacity);
int sgdma_vfifo_query_capacity(Cache_report_inf_t* capacity);

#ifdef __cplusplus
}
#endif
#endif
