/*
 * 升级后端接口：按固定目标执行备份、写入、验证及失败恢复。
 * Upgrade backend: backup, write, verify and restore only fixed targets.
 */
#ifndef ZMHT_UPGRADE_BACKEND_H
#define ZMHT_UPGRADE_BACKEND_H

#include <stdint.h>

typedef struct {
    uint32_t type, size;
    const char *input, *work;
    uint8_t digest[32];
} upgrade_request;

/* 回调返回非0表示进度记录未保存；指针仅在本次同步调用期间借用。
 * Nonzero means progress persistence failed; pointers are borrowed for the call.
 */
typedef int (*upgrade_progress_fn)(void *context, uint32_t state,
    uint32_t progress, uint32_t attempt, uint32_t error);
typedef int (*upgrade_apply_fn)(const upgrade_request *request,
    upgrade_progress_fn progress, void *context);

/* 仅由升级工作线程调用；返回0只表示待重启，不等于升级成功。
 * Run only on the worker; 0 means PENDING_BOOT, not confirmed SUCCESS.
 * 实际成功仍由重启后健康检查确认。
 * Actual success requires health confirmation after reboot.
 */
int upgrade_verify_pl_boot(uint32_t size, const uint8_t digest[32]);
int upgrade_backend_apply(const upgrade_request *request,
    upgrade_progress_fn progress, void *context);

#endif
