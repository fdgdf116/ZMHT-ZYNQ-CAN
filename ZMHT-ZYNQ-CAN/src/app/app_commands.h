/*
 * 控制命令：保留CAN配置、查询、启停及版本查询处理规则。
 * Commands: retain CAN configuration/query/start-stop and version handling.
 */
#ifndef ZMHT_APP_COMMANDS_H
#define ZMHT_APP_COMMANDS_H

#include "app_types.h"
#include "ringbuffer_channels.h"

/*
 * 内部应用接口；参数及返回约定沿用原函数，调用方不得改变锁顺序。
 * Internal application API; retain original arguments, returns and lock order.
 */

void app_command_can_config(int sock, ReqPacket *req);
void app_command_can_info(int sock, ReqPacket *req);
void app_command_version_query(int sock, ReqPacket *req);
void app_command_can_start_stop(int sock, ReqPacket *req);
size_t command_min_payload_size(uint16_t command);

#endif /* ZMHT_APP_COMMANDS_H */
