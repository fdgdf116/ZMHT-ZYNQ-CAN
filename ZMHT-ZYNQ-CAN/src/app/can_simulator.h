/*
 * 单机模拟：保留匹配规则、等待帧数和模拟响应发送顺序。
 * Simulator: retain matching, frame waits and response transmission order.
 */
#ifndef ZMHT_APP_CAN_SIMULATOR_H
#define ZMHT_APP_CAN_SIMULATOR_H

#include "app_types.h"
#include "ringbuffer_channels.h"

/*
 * 内部工作线程遵循原pthread参数所有权；协议与时序保持不变。
 * Worker entries retain original pthread argument ownership and timing.
 */

/* 借用struct axican，不释放参数；响应规则及发送顺序保持原样。
 * Borrow struct axican without freeing it; retain response rules and ordering.
 */
void *can_simulator_run(void* parameter);

#endif /* ZMHT_APP_CAN_SIMULATOR_H */
