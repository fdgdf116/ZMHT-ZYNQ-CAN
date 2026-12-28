/*
 * 应答反馈：保留事件、CAN回包及容量反馈的原有布局和锁范围。
 * Responses: retain event/CAN/capacity layouts and original lock scopes.
 */
#ifndef ZMHT_APP_RESPONSE_H
#define ZMHT_APP_RESPONSE_H

#include "app_types.h"
#include "ringbuffer_channels.h"

/*
 * 内部应用接口；参数及返回约定沿用原函数，调用方不得改变锁顺序。
 * Internal application API; retain original arguments, returns and lock order.
 */

/* msg仅在调用期间借用，保持原事件字段及发送锁范围。
 * Borrow msg for this call and retain the legacy event fields/send scope.
 */
void app_event_send(EventLevel level, EventID id, int32_t error_code, const char *msg);
void app_response_send_can_config(uint8_t can_id, uint32_t status);
void app_response_send_can_info(CanConfigParam *devices, uint8_t total_count);
/* Start before report producers. Stop after shutting down TCP, before joining producers. */
int can_upload_start(void);
void can_upload_stop(void);
void can_upload_log_pressure(void);
void app_response_send_can_tx(uint8_t can_id, uint8_t type, uint8_t status,
                              const struct axican_frame *frame);
void app_command_buffer_query(int sock, ReqPacket *req);
void app_response_send_start_stop(uint8_t status);
void app_response_send_broadcast_config(uint8_t status);
void app_response_send_version(uint16_t req_counter, uint32_t version);
/* 两个CAN反馈线程接管堆int通道号；容量线程不使用arg。
 * CAN report threads own heap int channel arguments; the capacity worker ignores arg.
 */
void* can_tx_report_run(void* parameter);
void* can_rx_report_run(void* parameter);
void *net_buffer_report_run(void *arg);

#endif /* ZMHT_APP_RESPONSE_H */
