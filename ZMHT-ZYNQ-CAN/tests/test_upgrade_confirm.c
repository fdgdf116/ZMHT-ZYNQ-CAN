#include "upgrade/upgrade_manager.h"
#include "upgrade/upgrade_store.h"
#include "network/net_discovery.h"
#include <assert.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;
static const char *helper;
static int invoke(const char *base, const char *check, const char *arg)
{
    char *args[] = {(char *)helper, "--backup-dir", (char *)base, "--timeout", "1",
                   (char *)check, (char *)arg, NULL};
    pid_t child; assert(!posix_spawn(&child, helper, NULL, NULL, args, environ));
    int status; assert(waitpid(child, &status, 0) == child); assert(WIFEXITED(status));
    return WEXITSTATUS(status);
}
int main(int argc, char **argv)
{
    assert(argc == 2); helper = argv[1];
    char base[] = "/tmp/zmht-confirm-test.XXXXXX"; assert(mkdtemp(base));
    char work[512], file[600], marker[600], lock_path[600];
    snprintf(work, sizeof(work), "%s/job.health", base); assert(!mkdir(work, 0700));
    snprintf(file, sizeof(file), "%s/file-before", work);
    snprintf(marker, sizeof(marker), "%s/health.record", work);
    snprintf(lock_path, sizeof(lock_path), "%s/.health.lock", work);
    upgrade_task_record task = {.session=17, .type=4, .size=1, .received=1,
        .state=UPGRADE_PENDING_BOOT, .flags=UPGRADE_RECORD_DIRTY};
    assert(!net_discovery_read_identity(task.device_id, task.origin_boot)); task.task_id[0] = 1;
    assert(!upgrade_store_save_task(work, &task)); assert(!upgrade_store_publish_latest(base, work));
    int fd = open(file, O_CREAT | O_WRONLY, 0600); assert(fd >= 0); close(fd);
    assert(invoke(base, "/bin/true", NULL) == 2); assert(!access(file, F_OK));
    assert(access(marker, F_OK) == -1);
    task.origin_boot[0] ^= 1; assert(!upgrade_store_save_task(work, &task));
    int lock = open(lock_path, O_CREAT | O_WRONLY, 0600); assert(lock >= 0);
    assert(!flock(lock, LOCK_EX));
    assert(invoke(base, "/bin/true", NULL) == 3); assert(!access(file, F_OK)); close(lock);
    assert(invoke(base, "/bin/false", NULL) == 1); assert(!access(file, F_OK));
    upgrade_health_record health;
    assert(!upgrade_store_read_health(work, &health));
    assert(health.result == 1 && health.error == 17 && upgrade_store_health_matches(&task, &health));
    assert(invoke(base, "/bin/sleep", "2") == 1); assert(!access(file, F_OK));
    task.device_id[0] ^= 1; assert(!upgrade_store_save_task(work, &task));
    assert(invoke(base, "/bin/true", NULL) == 2); assert(!access(file, F_OK));
    task.device_id[0] ^= 1; assert(!upgrade_store_save_task(work, &task));
    assert(invoke(base, "/bin/true", NULL) == 0); assert(access(file, F_OK) == -1);
    assert(!upgrade_store_read_health(work, &health));
    assert(health.result == 0 && health.error == 0 && upgrade_store_health_matches(&task, &health));
    task.state = UPGRADE_SUCCESS; task.flags = 0;
    memcpy(task.checked_boot, health.checked_boot, 16);
    assert(!upgrade_store_save_task(work, &task));
    assert(invoke(base, "/bin/false", NULL) == 0);
    puts("local health confirmation, boot identity, failure, timeout, lock and backup retention passed");
}
