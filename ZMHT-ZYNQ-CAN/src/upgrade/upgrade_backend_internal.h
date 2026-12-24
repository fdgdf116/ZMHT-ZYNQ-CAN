/*
 * 后端内部接口：三次重试操作及受信任板端适配器，不暴露为网络配置。
 * Internal backend API: retry operations and trusted adapters, never wire config.
 */
#ifndef ZMHT_UPGRADE_BACKEND_INTERNAL_H
#define ZMHT_UPGRADE_BACKEND_INTERNAL_H

#include "upgrade_backend.h"

typedef struct {
    /* Steps return 0 on success, negative to retry, positive protocol error to abort. */
    int (*erase)(void *context);
    int (*write)(void *context);
    int (*verify)(void *context);
    upgrade_progress_fn progress;
    void *context;
} upgrade_retry_ops;
/* 擦除、写入、回读总共最多三次；输出实际次数和最后错误，返回0/-1。
 * Try erase/write/readback up to three times; output attempt/error and return 0/-1.
 */
int upgrade_retry_write(const upgrade_retry_ops *ops, uint32_t *attempt, uint32_t *error);

/* 受信任的板端适配器，生产始终使用固定Linux实现。
 * Trusted board adapter; production always uses the fixed Linux implementation.
 */
typedef struct {
    const char *root;
    int (*mtd_check)(void *context, int fd, uint32_t size, uint32_t erase_size);
    int (*command)(void *context, char *const args[], int output, int error);
    void *context;
} upgrade_platform;
/* 同步运行后端，指针在调用期间借用；返回0表示待重启，其他情况为-1。
 * Run synchronously with borrowed pointers; return 0 for pending boot, else -1.
 */
int upgrade_verify_pl_files(const char *pl, const char *env, uint32_t size, const uint8_t digest[32]);
int upgrade_backend_run(const upgrade_request *request, upgrade_progress_fn progress,
    void *context, const upgrade_platform *platform);

#endif
