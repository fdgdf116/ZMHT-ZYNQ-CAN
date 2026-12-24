/*
 * 设备发现接口：广播/组播查询、单播应答及可选公告，不参与升级文件传输。
 * Device discovery: broadcast/multicast queries, unicast replies and announcements.
 */
#ifndef ZMHT_NET_DISCOVERY_H
#define ZMHT_NET_DISCOVERY_H

#include <stddef.h>
#include <stdint.h>

#define NET_DISCOVERY_PORT 39009U
#define NET_DISCOVERY_GROUP "239.255.39.9"
#define NET_DISCOVERY_RESPONSE_SIZE 116U
typedef struct {
    uint8_t device_id[16], boot_id[16];
    const char *model;
    const char *software_version;
    int announce;
    int upgrade_supported;
    uint32_t (*state)(void *context);
    void *context;
} net_discovery_config;

/* 读取稳定设备标识及本次启动标识，返回0成功、-1失败。
 * Read device and boot identity; return 0 on success or -1 on failure.
 */
int net_discovery_read_identity(uint8_t device_id[16], uint8_t boot_id[16]);
/* 启动UDP发现线程，返回0/-1；字符串、回调及context须保持有效至stop。
 * Start discovery (0/-1); strings, callbacks and context must outlive stop.
 */
int net_discovery_start(const net_discovery_config *config);
/* 停止线程并关闭发现socket；stop the thread and close the discovery socket. */
void net_discovery_stop(void);
/* 按原规则增减控制连接数，仅影响已启用的周期公告。
 * Adjust controller count; affect enabled periodic announcements only.
 */
void net_discovery_controller_change(int delta);
/* 校验查询并编码应答，IPv4/掩码为主机字节序；返回长度，拒绝时返回0。
 * Validate/encode a reply using host-order IPv4/mask; return size or 0.
 */
size_t net_discovery_encode(const net_discovery_config *config, const uint8_t *query,
    size_t query_size, uint32_t address, uint32_t netmask, uint8_t response[NET_DISCOVERY_RESPONSE_SIZE]);

#endif
