/*
 * 网络适配：CAN 与升级使用独立的 TCP 监听和应答。
 * Separate TCP listeners and responses for CAN and maintenance.
 */
#ifndef ZMHT_APP_NETWORK_H
#define ZMHT_APP_NETWORK_H

#include "app_types.h"
#include "ringbuffer_channels.h"

/*
 * 内部应用接口；参数及返回约定沿用原函数，调用方不得改变锁顺序。
 * Internal application API; retain original arguments, returns and lock order.
 */

/* 线程入口接管堆int指针及对应socket，保持原控制连接计数。
 * Own the heap int/socket argument and retain controller-count handling.
 */
void *net_client_handle_command(void *client_socket);
/* 0表示TCP启动成功，-1表示失败；发现/升级不可用仍保留原降级策略。
 * 0 means TCP startup succeeded, -1 failed; retain discovery/upgrade degradation.
 */
int app_network_start(void);

#endif /* ZMHT_APP_NETWORK_H */
