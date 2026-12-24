/*
 * 公共辅助：计数、字节序、校验及原线程调度设置。
 * Shared helpers: counters, byte order, checksum and existing scheduling.
 */
#ifndef ZMHT_APP_COMMON_H
#define ZMHT_APP_COMMON_H

#include "app_types.h"
#include "ringbuffer_channels.h"

/*
 * 内部应用接口；参数及返回约定沿用原函数，调用方不得改变锁顺序。
 * Internal application API; retain original arguments, returns and lock order.
 */

/* 按原16位计数语义递增或预读，自行保护计数器锁。
 * Increment/peek with original 16-bit counter semantics and internal locking.
 */
uint32_t app_counter_next(void);
uint32_t app_counter_peek_next(void);
/* 保留原普通调度及nice设置，不引入实时调度。
 * Retain normal scheduling and nice values without adding realtime policy.
 */
void can_use_normal_sched(int can_id, const char *name, int nice_value);
uint16_t reverse_2bytes(uint16_t value);
uint32_t reverse_4bytes(uint32_t value);
/* 对len字节执行原本机字节序32位异或，不使用升级CRC替代。
 * Apply the legacy native-order 32-bit XOR over len bytes, not upgrade CRC.
 */
uint32_t calculate_xor_checksum(const uint8_t *data, uint32_t len);

#endif /* ZMHT_APP_COMMON_H */
