/*
 * 升级存储接口：任务和健康记录的版本、CRC及原子落盘，不提供身份认证。
 * Upgrade storage: versioned records, CRC and durable replacement, not authentication.
 */
#ifndef ZMHT_UPGRADE_STORE_H
#define ZMHT_UPGRADE_STORE_H

#include <stddef.h>
#include <stdint.h>

#define UPGRADE_TASK_RECORD_SIZE 152U
#define UPGRADE_HEALTH_RECORD_SIZE 76U
#define UPGRADE_FEATURE_PERSISTENT 1U
#define UPGRADE_FEATURE_RESTART_QUERY 2U
#define UPGRADE_RECORD_DIRTY 1U
#define UPGRADE_ERROR_RECORD 21U
#define UPGRADE_ERROR_STORAGE 22U

typedef struct {
    uint32_t session, owner, type, size, received, state, progress, attempt, error;
    uint8_t device_id[16], origin_boot[16], digest[32], task_id[16];
    uint32_t flags;
    uint8_t checked_boot[16];
} upgrade_task_record;

typedef struct {
    uint32_t session;
    uint8_t task_id[16], device_id[16], checked_boot[16];
    uint32_t result, error;
} upgrade_health_record;

/* 下列读写/探测接口除另行说明外返回0成功、-1失败，路径由本机管理。
 * Unless noted otherwise, storage operations return 0/-1 and use local paths.
 */
/* 检查文件及目录同步能力；probe file and directory persistence operations. */
int upgrade_store_probe(const char *directory);
/* 保存任务记录；save the task record. */
int upgrade_store_save_task(const char *work, const upgrade_task_record *record);
/* 读取并校验任务记录；read and validate the task record. */
int upgrade_store_read_task(const char *work, upgrade_task_record *record);
/* 更新最近任务索引；publish the latest-task index. */
int upgrade_store_publish_latest(const char *directory, const char *work);
/* 0找到、1无最近任务、-1记录无效或不可读；work由调用者提供capacity容量。
 * Return 0 found, 1 absent, -1 invalid/unreadable; work has capacity bytes.
 */
int upgrade_store_read_latest(const char *directory, char *work, size_t capacity,
                              upgrade_task_record *record);
/* 保存健康检查结果；save the health-check result. */
int upgrade_store_write_health(const char *work, const upgrade_health_record *record);
/* 读取并校验健康记录；read and validate the health record. */
int upgrade_store_read_health(const char *work, upgrade_health_record *record);
/* 核对任务与健康记录身份，返回非0表示匹配。
 * Match task/health identity; nonzero means a match.
 */
int upgrade_store_health_matches(const upgrade_task_record *task,
                                  const upgrade_health_record *health);
/* 生成16字节随机任务标识；generate a 16-byte random task identifier. */
int upgrade_store_random_id(uint8_t id[16]);
/* 仅清理已知旧备份，保留任务、健康及审计记录。
 * Remove only known old backups; retain task, health and audit records.
 */
int upgrade_store_cleanup_backups(const char *work);

#endif
