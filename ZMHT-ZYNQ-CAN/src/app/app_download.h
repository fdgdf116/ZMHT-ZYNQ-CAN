/*
 * 下载解析：每条连接独享半包缓存，保留原校验与入队顺序。
 * Downloads: retain per-connection framing, validation and enqueue order.
 */
#ifndef ZMHT_APP_DOWNLOAD_H
#define ZMHT_APP_DOWNLOAD_H

#include "app_types.h"
#include "ringbuffer_channels.h"

/*
 * 内部应用接口；参数及返回约定沿用原函数，调用方不得改变锁顺序。
 * Internal application API; retain original arguments, returns and lock order.
 */

/* 同步消费流缓冲并按原路径入队；网络调用仍持download_process_mutex。
 * Consume/enqueue synchronously; network callers retain download_process_mutex.
 */
void app_download_parse(DownloadStream *stream);
/* 线程入口接管堆分配的int指针，并在退出时关闭该连接socket。
 * The thread owns the heap int argument and closes its connection on exit.
 */
void *net_client_handle_download(void *client_socket);

#endif /* ZMHT_APP_DOWNLOAD_H */
