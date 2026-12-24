/*
 * 升级管理接口：维护单任务、协议命令和工作线程，网络线程不直接擦写。
 * Upgrade manager: own one task, commands and worker; never erase on receive.
 */
#ifndef ZMHT_UPGRADE_MANAGER_H
#define ZMHT_UPGRADE_MANAGER_H

#include <stddef.h>
#include <stdint.h>
#include "upgrade_backend.h"

#define UPGRADE_FIRST_COMMAND 0x0200U
#define UPGRADE_LAST_COMMAND 0x0207U
#define UPGRADE_CHUNK_SIZE 2048U
#define UPGRADE_MAX_FILE_SIZE (16U * 1024U * 1024U - 1U)
#define UPGRADE_REPLY_SIZE 36U
#define UPGRADE_CAPABILITY_SIZE 88U

typedef enum {
    UPGRADE_IDLE, UPGRADE_RECEIVING, UPGRADE_VALIDATING, UPGRADE_READY,
    UPGRADE_BACKING_UP, UPGRADE_ERASING, UPGRADE_WRITING, UPGRADE_VERIFYING,
    UPGRADE_UPDATING_BOOT, UPGRADE_RESTORING, UPGRADE_PENDING_BOOT,
    UPGRADE_SUCCESS, UPGRADE_FAILED_RESTORED, UPGRADE_FAILED_UNRECOVERED,
    UPGRADE_CANCELLED, UPGRADE_FAILED_UNCHANGED, UPGRADE_HEALTH_FAILED
} upgrade_state;

typedef struct {
    const char *staging_directory;
    const char *backup_directory;
    /* NULL选择内置Linux后端，不允许网络指定路径。
     * NULL selects the built-in Linux backend; no network-selectable paths.
     */
    upgrade_apply_fn apply;
    uint8_t device_id[16];
    uint8_t boot_id[16];
    /* 擦写前必须拒绝仍活跃的CAN/DMA业务。
     * Reject active CAN/DMA before allowing destructive operations.
     */
    int (*prepare)(void *context);
    /* 恢复或健康检查异常后保持写入门禁。
     * Hold writes after a recovery or health fault.
     */
    void (*hold)(void *context);
    void (*release)(void *context);
    void *context;
    int allow_reboot;
    int backup_persistent;
    /* Combined BIT jobs only: run off the socket thread, before Flash access. */
    int (*pause_bit)(void);
    const char *bit_directory;
    int (*check_bit_boot)(uint32_t size, const uint8_t digest[32]);
} upgrade_config;

/* 初始化目录和最近任务并启动工作线程；返回0成功、-1失败。
 * Initialize storage/latest task and start the worker; return 0/-1.
 * 回调与context须保持有效至stop；callbacks/context must remain valid until stop.
 */
int upgrade_manager_start(const upgrade_config *config);
/* 等待已受理工作结束后停止，不中断进行中的擦写。
 * Stop after accepted work finishes; do not interrupt active flash writes.
 */
void upgrade_manager_stop(void);
/* peer为主机字节序IPv4；reply容量须不少于UPGRADE_CAPABILITY_SIZE。
 * peer is host-order IPv4; reply must hold UPGRADE_CAPABILITY_SIZE bytes.
 * 返回应答负载长度，受理不代表升级成功。
 * Return reply payload size; acceptance is not upgrade success.
 */
size_t upgrade_manager_handle_command(uint32_t peer, uint16_t command,
                                      const uint8_t *payload, size_t length,
                                      uint8_t reply[UPGRADE_CAPABILITY_SIZE]);
/* 返回非0表示业务门禁已生效；nonzero means the business gate is held. */
int upgrade_manager_busy(void);
/* 返回当前状态，并按既有规则检查健康确认记录。
 * Return current state after the existing health-confirmation check.
 */
uint32_t upgrade_manager_state(void);
/* 仅在重启应答完整发送后调用，仍需核对任务控制者。
 * Call only after the restart ACK was sent; controller ownership is checked.
 */
void upgrade_manager_reboot_after_reply(uint32_t peer);

#endif
