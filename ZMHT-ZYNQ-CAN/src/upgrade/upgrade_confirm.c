/*
 * 开机健康确认工具：核对设备、任务和启动标识，限时执行真实检查。
 * Boot confirmation tool: bind device/task/boot identity and run a timed check.
 * 健康结果同步保存后才能清理旧备份；检查程序由实际部署提供。
 * Persist health before cleanup; deployment supplies the real board checker.
 */
#include "upgrade_manager.h"
#include "upgrade_store.h"
#include "network/net_discovery.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

static long long monotonic_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (long long)now.tv_sec*1000 + now.tv_nsec/1000000;
}

static int run_check(char **args, unsigned timeout)
{
    posix_spawnattr_t attr;
    if (posix_spawnattr_init(&attr)) return 1;
    int error = posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
    if (!error) error = posix_spawnattr_setpgroup(&attr, 0);
    pid_t child;
    if (!error) error = posix_spawn(&child, args[0], NULL, &attr, args, environ);
    posix_spawnattr_destroy(&attr);
    if (error) return 1;
    long long deadline = monotonic_ms() + timeout*1000;
    for (;;) {
        int status;
        pid_t result = waitpid(child, &status, WNOHANG);
        if (result == child) return !WIFEXITED(status) || WEXITSTATUS(status) != 0;
        if (result < 0 && errno != EINTR) return 1;
        if (monotonic_ms() >= deadline) {
            kill(-child, SIGKILL);
            while (waitpid(child, NULL, 0) < 0 && errno == EINTR) {}
            return 1;
        }
        struct timespec delay = {.tv_nsec=100000000};
        nanosleep(&delay, NULL);
    }
}

static int confirm(const char *base, unsigned timeout, char **checker)
{
    char work[PATH_MAX];
    upgrade_task_record task;
    uint8_t device[16], boot[16];
    if (net_discovery_read_identity(device, boot) ||
        upgrade_store_read_latest(base, work, sizeof(work), &task) ||
        memcmp(task.device_id, device, 16) || !memcmp(task.origin_boot, boot, 16)) {
        fprintf(stderr, "No valid task from an earlier boot on this device\n");
        return 2;
    }
    int dir = open(work, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (dir < 0) return 3;
    int lock = openat(dir, ".health.lock", O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    close(dir);
    struct stat st;
    if (lock < 0) return 3;
    if (fstat(lock, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
        (st.st_mode & 0022) || flock(lock, LOCK_EX | LOCK_NB)) {
        close(lock); return 3;
    }
    int result = 2;
    upgrade_task_record current;
    upgrade_health_record health = {0};
    if (upgrade_store_read_task(work, &current) || current.session != task.session ||
        memcmp(current.task_id, task.task_id, 16) || memcmp(current.device_id, device, 16)) goto done;
    task = current;
    if (task.state == UPGRADE_SUCCESS) {
        if (upgrade_store_read_health(work, &health) || health.result ||
            !upgrade_store_health_matches(&task, &health)) goto done;
    } else {
        if (task.state != UPGRADE_PENDING_BOOT && task.state != UPGRADE_HEALTH_FAILED) goto done;
        health.session = task.session;
        memcpy(health.task_id, task.task_id, 16); memcpy(health.device_id, device, 16);
        memcpy(health.checked_boot, boot, 16);
        health.result = run_check(checker, timeout); health.error = health.result ? 17 : 0;
        if (upgrade_store_read_task(work, &current) || current.session != task.session ||
            memcmp(current.task_id, task.task_id, 16) ||
            (current.state != UPGRADE_PENDING_BOOT && current.state != UPGRADE_HEALTH_FAILED)) goto done;
        if (upgrade_store_write_health(work, &health)) { result = 3; goto done; }
        upgrade_health_record saved;
        if (upgrade_store_read_health(work, &saved) ||
            !upgrade_store_health_matches(&task, &saved) || saved.result != health.result ||
            memcmp(saved.checked_boot, boot, 16)) { result = 3; goto done; }
        if (health.result) {
            fprintf(stderr, "Health check failed; backups retained\n");
            result = 1; goto done;
        }
    }
    /* The durable, task-bound health result must exist before deleting backups. */
    result = upgrade_store_cleanup_backups(work) ? 3 : 0;
done:
    close(lock);
    return result;
}

int main(int argc, char **argv)
{
    const char *base = "/upgrade/backup";
    unsigned timeout = 60;
    int index = 1;
    while (index < argc && !strncmp(argv[index], "--", 2)) {
        if (!strcmp(argv[index], "--backup-dir") && index+1 < argc) {
            base = argv[index+1]; index += 2;
        } else if (!strcmp(argv[index], "--timeout") && index+1 < argc) {
            char *end; errno = 0;
            unsigned long value = strtoul(argv[index+1], &end, 10);
            if (errno || *end || value < 1 || value > 300) return 2;
            timeout = (unsigned)value; index += 2;
        } else return 2;
    }
    if (base[0] != '/' || index >= argc || argv[index][0] != '/' || access(argv[index], X_OK)) {
        fprintf(stderr, "Usage: zynq-upgrade-confirm [--backup-dir PATH] [--timeout 1..300] /absolute/health-check [args]\n");
        return 2;
    }
    return confirm(base, timeout, argv+index);
}
