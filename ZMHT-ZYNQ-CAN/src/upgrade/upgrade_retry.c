/*
 * 擦写重试编排：保留含首次最多三次的擦除、写入和回读顺序。
 * Flash retry orchestration: retain erase/write/readback, at most three attempts.
 * 旧版本恢复由后端独立执行，不计入新版本尝试次数。
 * The backend restores the old version separately from new-version attempts.
 */
#include "upgrade_backend_internal.h"
#include "upgrade_manager.h"
#include "upgrade_store.h"

int upgrade_retry_write(const upgrade_retry_ops *ops, uint32_t *attempt, uint32_t *error)
{
    *error = 0;
    for (*attempt = 1; *attempt <= 3; ++*attempt) {
        uint32_t states[] = {UPGRADE_ERASING, UPGRADE_WRITING, UPGRADE_VERIFYING};
        int (*steps[])(void *) = {ops->erase, ops->write, ops->verify};
        unsigned step;
        for (step = 0; step < 3; ++step) {
            if (ops->progress(ops->context, states[step], 0, *attempt, 0)) {
                *error = UPGRADE_ERROR_STORAGE; return -1;
            }
            int rc = steps[step](ops->context);
            if (rc > 0) { *error = (uint32_t)rc; return -1; }
            if (rc < 0) { *error = 11+step; break; }
        }
        if (step == 3) { *error = 0; return 0; }
    }
    *attempt = 3;
    return -1;
}
