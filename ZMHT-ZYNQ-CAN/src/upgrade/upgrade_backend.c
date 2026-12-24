/*
 * 升级执行后端：固定目标核对、备份、写入、回读和失败恢复。
 * Upgrade backend: fixed-target checks, backup, write, readback and restoration.
 * 由工作线程同步调用；成功写入仅进入待重启状态。
 * Called synchronously by the worker; a verified write only reaches pending boot.
 */
#include "upgrade_backend_internal.h"
#include "upgrade_io.h"
#include "upgrade_manager.h"
#include "upgrade_store.h"
#include "network/net_protocol.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mntent.h>
#include <mtd/mtd-user.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#define PARTITION_SIZE (16U*1024U*1024U)
#define ENVIRONMENT_SIZE (1024U*1024U)

typedef struct {
    const upgrade_request *request;
    const upgrade_platform *platform;
    upgrade_progress_fn progress;
    void *progress_context;
    char device[PATH_MAX], environment[PATH_MAX], app[PATH_MAX], target[PATH_MAX];
    char config[PATH_MAX];
    int input, raw, env, changed, env_changed;
    uint32_t erase_size, env_erase_size, erase_blocks, attempt, last_error;
    int env_size_matches;
    uint32_t state;
    uint8_t old_digest[32], env_digest[32];
} backend_context;

static int report(backend_context *c, uint32_t state, uint32_t error)
{
    c->state = state;
    uint32_t done = state == UPGRADE_PENDING_BOOT || state == UPGRADE_FAILED_RESTORED ? 10000 : 0;
    return c->progress(c->progress_context, state, done, c->attempt, error);
}

static int board_path(backend_context *c, char out[PATH_MAX], const char *name)
{
    return upgrade_path(out, PATH_MAX, c->platform->root, name);
}

static int work_path(backend_context *c, char out[PATH_MAX], const char *name)
{
    return upgrade_path(out, PATH_MAX, c->request->work, name);
}

static int regular_open(const char *path, int flags)
{
    int fd = open(path, flags | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode)) { close(fd); return -1; }
    return fd;
}

static int read_number(const char *path, uint32_t *value)
{
    int fd = regular_open(path, O_RDONLY);
    if (fd < 0) return -1;
    FILE *f = fdopen(fd, "r");
    if (!f) { close(fd); return -1; }
    unsigned long long number; char extra;
    int ok = fscanf(f, "%llu %c", &number, &extra) == 1 && number <= UINT32_MAX;
    fclose(f); if (ok) *value = (uint32_t)number;
    return ok ? 0 : -1;
}

static int check_layout(backend_context *c)
{
    static const char *labels[] = {"boot", "bootenv", "pl", "kernel", "app"};
    const uint32_t sizes[] = {PARTITION_SIZE, ENVIRONMENT_SIZE, PARTITION_SIZE, PARTITION_SIZE, 15U*ENVIRONMENT_SIZE};
    const uint32_t offsets[] = {0, 0x1000000, 0x1100000, 0x2100000, 0x3100000};
    char path[PATH_MAX];
    if (board_path(c, path, "proc/mtd")) return -1;
    FILE *f = fopen(path, "re");
    if (!f) return -1;
    char *line = NULL; size_t capacity = 0;
    unsigned found = 0, erase[5] = {0};
    int ok = 1;
    while (getline(&line, &capacity, f) >= 0) {
        unsigned node, size, block; char name[32], extra;
        int count = sscanf(line, "mtd%u: %x %x \"%31[^\"]\" %c", &node, &size, &block, name, &extra);
        if (count < 1 || node >= 5) continue;
        if (count != 4 || (found & (1U<<node)) || size != sizes[node] ||
            strcmp(name, labels[node]) || !block || size % block) { ok = 0; break; }
        found |= 1U<<node; erase[node] = block;
    }
    if (ferror(f)) ok = 0;
    free(line); fclose(f);
    if (!ok || found != 31) return -1;
    for (unsigned i = 0; i < 5; ++i) {
        char name[80], type[16]; uint32_t offset;
        snprintf(name, sizeof(name), "sys/class/mtd/mtd%u/offset", i);
        if (board_path(c, path, name) || read_number(path, &offset) || offset != offsets[i]) return -1;
        snprintf(name, sizeof(name), "sys/class/mtd/mtd%u/type", i);
        if (board_path(c, path, name)) return -1;
        f = fopen(path, "re");
        if (!f) return -1;
        char extra;
        ok = fscanf(f, "%15s %c", type, &extra) == 1 && !strcmp(type, "nor");
        fclose(f); if (!ok) return -1;
    }
    c->erase_size = erase[c->request->type == 1 ? 2 : 3];
    c->env_erase_size = erase[1];
    /* Only accept the known single-environment NOR geometries. Both devices
     * must also agree with MEMGETINFO before any backup or erase. */
    return c->request->type >= 3 || erase[1] == 4096 || erase[1] == 131072 ? 0 : -1;
}

static int check_mounts(backend_context *c)
{
    char path[PATH_MAX], raw[32], block[32];
    if (board_path(c, path, "proc/mounts")) return -1;
    FILE *f = setmntent(path, "r");
    if (!f) return -1;
    unsigned node = c->request->type == 1 ? 2 : 3;
    snprintf(raw, sizeof(raw), "/dev/mtd%u", node);
    snprintf(block, sizeof(block), "/dev/mtdblock%u", node);
    int ok = c->request->type < 3;
    struct mntent entry; char buffer[8192];
    for (;;) {
        errno = 0;
        if (!getmntent_r(f, &entry, buffer, sizeof(buffer))) {
            if (errno == ERANGE || ferror(f)) ok = 0;
            break;
        }
        if (c->request->type < 3 && (!strcmp(entry.mnt_fsname, raw) || !strcmp(entry.mnt_fsname, block) ||
            !strcmp(entry.mnt_fsname, "/dev/mtd1") || !strcmp(entry.mnt_fsname, "/dev/mtdblock1"))) { ok = 0; break; }
        if (c->request->type >= 3 && !strcmp(entry.mnt_fsname, "/dev/mtdblock4") &&
            !strcmp(entry.mnt_dir, "/mnt/app") && !strcmp(entry.mnt_type, "jffs2") &&
            hasmntopt(&entry, "rw")) ok = 1;
    }
    if (ferror(f)) ok = 0;
    endmntent(f); return ok ? 0 : -1;
}

static int dma_active(backend_context *c)
{
    char path[PATH_MAX];
    if (board_path(c, path, "proc")) return -1;
    DIR *directory = opendir(path);
    if (!directory) return -1;
    struct dirent *entry; int result = 0;
    while ((entry = readdir(directory))) {
        if (!entry->d_name[0] || strspn(entry->d_name, "0123456789") != strlen(entry->d_name)) continue;
        char name[300], text[64];
        if (snprintf(name, sizeof(name), "proc/%s/comm", entry->d_name) >= (int)sizeof(name) ||
            board_path(c, path, name)) { result = -1; break; }
        FILE *f = fopen(path, "re");
        if (!f) { if (errno == ENOENT || errno == ESRCH) continue; result = -1; break; }
        if (!fgets(text, sizeof(text), f)) result = -1;
        else if (!strcmp(text, "pxie_dma_sample\n")) result = 1;
        fclose(f); if (result) break;
    }
    closedir(directory); return result;
}

static int tool(backend_context *c, char *const args[], const char *output, const char *error)
{
    char path[PATH_MAX];
    int out = -1, err = -1, result = -1;
    if (output) {
        if (work_path(c, path, output) || (out = regular_open(path, O_CREAT | O_TRUNC | O_WRONLY)) < 0) goto done;
    }
    if (error) {
        if (work_path(c, path, error) || (err = regular_open(path, O_CREAT | O_TRUNC | O_WRONLY)) < 0) goto done;
    }
    result = c->platform->command(c->platform->context, args, out, err);
done:
    if (out >= 0) close(out);
    if (err >= 0) close(err);
    return result;
}

static int hash_matches(int fd, const uint8_t expected[32])
{
    uint8_t actual[32];
    return upgrade_hash_fd(fd, actual) || memcmp(actual, expected, 32) ? -1 : 0;
}

static int backup_file(backend_context *c, int source, const char *name, uint64_t size, uint8_t digest[32])
{
    char path[PATH_MAX];
    if (work_path(c, path, name)) return -1;
    int fd = regular_open(path, O_CREAT | O_EXCL | O_RDWR);
    if (fd < 0) return -1;
    struct stat st;
    int result = fstat(source, &st) || upgrade_copy_fd(source, fd, size) ||
        (S_ISREG(st.st_mode) && fchmod(fd, st.st_mode & 0777)) || fsync(fd) ||
        upgrade_equal_fd(source, fd, size) || upgrade_hash_fd(fd, digest);
    close(fd);
    return result || upgrade_sync_directory(c->request->work) ? -1 : 0;
}

static int save_text(backend_context *c, const char *name, const char *text)
{
    char path[PATH_MAX];
    if (work_path(c, path, name)) return -1;
    int fd = regular_open(path, O_CREAT | O_EXCL | O_WRONLY);
    if (fd < 0) return -1;
    size_t length = strlen(text), used = 0;
    int result = 0;
    while (used < length) {
        ssize_t n = write(fd, text+used, length-used);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { result = -1; break; }
        used += (size_t)n;
    }
    if (fsync(fd)) result = -1;
    if (close(fd)) result = -1;
    return result || upgrade_sync_directory(c->request->work) ? -1 : 0;
}

static int save_digest(backend_context *c, const char *name, const uint8_t digest[32])
{
    char text[66];
    for (unsigned i = 0; i < 32; ++i) snprintf(text+2*i, 3, "%02x", digest[i]);
    text[64] = '\n'; text[65] = 0;
    return save_text(c, name, text);
}

/* Require the same Flash boot path before erase and after reboot. */
enum { PL_SOURCE = 1, PL_LOAD = 2, PL_BOOT = 4, PL_PATH = 7 };
static unsigned pl_boot_field(const char *v)
{
    if (!strcmp(v, "boot_source=flash")) return PL_SOURCE;
    if (!strncmp(v, "boot_flash=", 11) &&
        strstr(v, "sf read 0x20000000 0x1100000 ${pl_size}") &&
        strstr(v, "fpga loadb 0 0x20000000 ${pl_size}")) return PL_LOAD;
    if (!strcmp(v, "bootcmd=run boot_flash") ||
        !strcmp(v, "bootcmd=if test \"${boot_source}\" = \"sd\"; then run boot_sd; else run boot_flash; fi"))
        return PL_BOOT;
    return 0;
}

static int check_environment(backend_context *c, int after, const char *expected)
{
    char path[PATH_MAX]; struct stat st;
    if (work_path(c, path, after ? "environment-after.err" : "environment.err") ||
        stat(path, &st) || st.st_size) return -1;
    if (work_path(c, path, after ? "environment-after.txt" : "environment.txt")) return -1;
    FILE *f = fopen(path, "re");
    if (!f) return -1;
    char *line = NULL; size_t capacity = 0; unsigned found = 0, pl_path = 0;
    while (getline(&line, &capacity, f) >= 0) {
        line[strcspn(line, "\n")] = 0;
        if (after) {
            if (!strcmp(line, expected)) found |= 3;
        } else {
            pl_path |= pl_boot_field(line);
            if (!strcmp(line, expected)) c->env_size_matches = 1;
            if (strstr(line, "sf read 0x20000000 0x1100000 ${pl_size}")) found |= 1;
            if (strstr(line, "sf read 0x10000000 0x2100000 ${fit_size}")) found |= 2;
        }
    }
    int ok = !ferror(f) && found == 3;
    if (!after && c->request->type == 1 && pl_path != PL_PATH) {
        fprintf(stderr, "[BIT] unexpected Flash boot path, erase blocked\n");
        ok = 0;
    }
    free(line); fclose(f); return ok ? 0 : -1;
}

static int verify_raw(backend_context *c, int source, uint32_t size, const uint8_t digest[32])
{
    char path[PATH_MAX];
    if (work_path(c, path, "readback.bin")) return -1;
    int fd = regular_open(path, O_CREAT | O_TRUNC | O_RDWR);
    if (fd < 0) return -1;
    int result = upgrade_copy_fd(source, fd, size) || fsync(fd) || hash_matches(fd, digest);
    close(fd); return result ? -1 : 0;
}

static int erase_raw(backend_context *c, const char *device, uint32_t blocks)
{
    char count[16]; snprintf(count, sizeof(count), "%u", blocks);
    char *args[] = {"flash_erase", (char *)device, "0", count, NULL};
    return tool(c, args, NULL, "erase.log");
}

static int retry_progress(void *context, uint32_t state, uint32_t progress, uint32_t attempt, uint32_t error)
{
    backend_context *c = context;
    c->attempt = attempt;
    c->state = state;
    return c->progress(c->progress_context, state, progress, attempt, error);
}
static int retry_erase(void *context)
{
    backend_context *c = context;
    if (c->platform->mtd_check(c->platform->context, c->raw, PARTITION_SIZE, c->erase_size))
        return 8;
    if (hash_matches(c->input, c->request->digest)) return 7;
    c->changed = 1;
    return erase_raw(c, c->device, c->erase_blocks);
}
static int retry_write(void *context)
{
    backend_context *c = context;
    if (hash_matches(c->input, c->request->digest) || upgrade_copy_fd(c->input, c->raw, c->request->size)) return -1;
    /* MTD writes are synchronous; char devices do not necessarily support fsync. */
    sync(); return 0;
}
static int retry_verify(void *context)
{
    backend_context *c = context;
    return verify_raw(c, c->raw, c->request->size, c->request->digest);
}

static int restore_raw_file(backend_context *c, const char *name, const uint8_t digest[32],
    int target, const char *device, uint32_t size)
{
    char path[PATH_MAX];
    if (work_path(c, path, name)) return -1;
    int fd = regular_open(path, O_RDONLY);
    if (fd < 0) return -1;
    int result = hash_matches(fd, digest) || erase_raw(c, device, 0) || upgrade_copy_fd(fd, target, size);
    close(fd); sync();
    return result || verify_raw(c, target, size, digest) ? -1 : 0;
}

static int install_file(backend_context *c, int source, uint64_t size,
    const uint8_t digest[32], mode_t mode, int *renamed)
{
    char temp[PATH_MAX];
    if (upgrade_path(temp, sizeof(temp), c->app, ".upgrade.XXXXXX")) return -1;
    int fd = mkostemp(temp, O_CLOEXEC);
    if (fd < 0) return -1;
    int result = upgrade_copy_fd(source, fd, size) || fchmod(fd, mode) || fsync(fd) || hash_matches(fd, digest);
    if (close(fd)) result = -1;
    if (!result) {
        if (rename(temp, c->target)) result = -1;
        else { *renamed = 1; if (upgrade_sync_directory(c->app)) result = -1; }
    }
    if (result) unlink(temp);
    return result ? -1 : 0;
}

static void apply_file(backend_context *c)
{
    static const char *names[] = {"tcp_server_can", "start_app.sh", "devmem.sh"};
    if (board_path(c, c->app, "mnt/app") || upgrade_path(c->target, sizeof(c->target), c->app, names[c->request->type-3])) {
        report(c, UPGRADE_FAILED_UNCHANGED, 8); return;
    }
    int old = regular_open(c->target, O_RDONLY); struct stat st;
    if (old < 0) { report(c, UPGRADE_FAILED_UNCHANGED, 10); return; }
    if (fstat(old, &st)) { close(old); report(c, UPGRADE_FAILED_UNCHANGED, 10); return; }
    if (c->request->type != 3) {
        char *args[] = {"/bin/sh", "-n", "/proc/self/fd/9", NULL};
        if (upgrade_run_tool(args, -1, -1, c->input)) { close(old); report(c, UPGRADE_FAILED_UNCHANGED, 8); return; }
    }
    if (upgrade_space_available(c->request->work, (uint64_t)st.st_size+2U*ENVIRONMENT_SIZE) ||
        upgrade_space_available(c->app, c->request->size+2U*ENVIRONMENT_SIZE)) {
        close(old); report(c, UPGRADE_FAILED_UNCHANGED, 9); return;
    }
    int failed = backup_file(c, old, "file-before", (uint64_t)st.st_size, c->old_digest);
    close(old);
    if (failed) { report(c, UPGRADE_FAILED_UNCHANGED, 10); return; }
    c->last_error = 12;
    for (c->attempt = 1; c->attempt <= 3; ++c->attempt) {
        if (report(c, UPGRADE_WRITING, 0)) { c->last_error = UPGRADE_ERROR_STORAGE; break; }
        c->last_error = 12;
        if (install_file(c, c->input, c->request->size, c->request->digest, 0755, &c->changed)) continue;
        if (report(c, UPGRADE_VERIFYING, 0)) { c->last_error = UPGRADE_ERROR_STORAGE; break; }
        int fd = regular_open(c->target, O_RDONLY);
        int valid = fd >= 0 && !hash_matches(fd, c->request->digest);
        if (fd >= 0) close(fd);
        if (valid) {
            if (!report(c, UPGRADE_PENDING_BOOT, 0)) return;
            c->last_error = UPGRADE_ERROR_STORAGE; break;
        }
        c->last_error = 13;
    }
    if (c->attempt > 3) c->attempt = 3;
    if (!c->changed) { report(c, UPGRADE_FAILED_UNCHANGED, c->last_error); return; }
    report(c, UPGRADE_RESTORING, c->last_error);
    char path[PATH_MAX]; int fd = work_path(c, path, "file-before") ? -1 : regular_open(path, O_RDONLY);
    int renamed = 0;
    failed = fd < 0 || hash_matches(fd, c->old_digest) ||
        install_file(c, fd, (uint64_t)st.st_size, c->old_digest, st.st_mode & 0777, &renamed);
    if (fd >= 0) close(fd);
    fd = failed ? -1 : regular_open(c->target, O_RDONLY);
    failed = failed || fd < 0 || hash_matches(fd, c->old_digest);
    if (fd >= 0) close(fd);
    report(c, failed ? UPGRADE_FAILED_UNRECOVERED : UPGRADE_FAILED_RESTORED, failed ? 15 : c->last_error);
}

static void apply_raw(backend_context *c)
{
    if (board_path(c, c->device, c->request->type == 1 ? "dev/mtd2" : "dev/mtd3") ||
        board_path(c, c->environment, "dev/mtd1") || work_path(c, c->config, "fw_env.config")) {
        report(c, UPGRADE_FAILED_UNCHANGED, 8); return;
    }
    c->raw = open(c->device, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    c->env = open(c->environment, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (c->raw < 0 || c->env < 0 || c->platform->mtd_check(c->platform->context, c->raw, PARTITION_SIZE, c->erase_size) ||
        c->platform->mtd_check(c->platform->context, c->env, ENVIRONMENT_SIZE, c->env_erase_size)) {
        report(c, UPGRADE_FAILED_UNCHANGED, 8); return;
    }
    c->erase_blocks = (c->request->size+c->erase_size-1)/c->erase_size;
    if ((uint64_t)c->erase_blocks*c->erase_size > PARTITION_SIZE) { report(c, UPGRADE_FAILED_UNCHANGED, 5); return; }
    if (upgrade_space_available(c->request->work, 36U*ENVIRONMENT_SIZE)) { report(c, UPGRADE_FAILED_UNCHANGED, 9); return; }
    char text[PATH_MAX+80];
    /* Xilinx 2019.1 fw_env.c parses sector count with %lx. */
    snprintf(text, sizeof(text), "%s 0x0 0x%x 0x%x 0x%x\n", c->environment, ENVIRONMENT_SIZE,
             c->env_erase_size, ENVIRONMENT_SIZE / c->env_erase_size);
    if (save_text(c, "fw_env.config", text)) { report(c, UPGRADE_FAILED_UNCHANGED, 10); return; }
    char *read_env[] = {"fw_printenv", "-c", c->config, NULL};
    char hex[16], expected[40];
    char *variable = c->request->type == 1 ? "pl_size" : "fit_size";
    snprintf(hex, sizeof(hex), "%x", c->request->size);
    snprintf(expected, sizeof(expected), "%s=%s", variable, hex);
    if (tool(c, read_env, "environment.txt", "environment.err") || check_environment(c, 0, expected)) {
        report(c, UPGRADE_FAILED_UNCHANGED, 8); return;
    }
    if (backup_file(c, c->raw, "partition-before.bin", PARTITION_SIZE, c->old_digest) ||
        backup_file(c, c->env, "environment-before.bin", ENVIRONMENT_SIZE, c->env_digest) ||
        save_digest(c, "partition-before.sha256", c->old_digest) || save_digest(c, "environment-before.sha256", c->env_digest)) {
        report(c, UPGRADE_FAILED_UNCHANGED, 10); return;
    }
    upgrade_retry_ops retry = {retry_erase, retry_write, retry_verify, retry_progress, c};
    if (!upgrade_retry_write(&retry, &c->attempt, &c->last_error)) {
        if (report(c, UPGRADE_UPDATING_BOOT, 0)) c->last_error = UPGRADE_ERROR_STORAGE;
        else {
            char *write_env[] = {"fw_setenv", "-c", c->config, variable, hex, NULL};
            char *verify_env[] = {"fw_printenv", "-c", c->config, variable, NULL};
            /* A same-size BIT needs verification only, no bootenv erase. */
            c->env_changed = !c->env_size_matches;
            if ((c->env_changed && tool(c, write_env, NULL, "environment-write.err")) ||
                tool(c, verify_env, "environment-after.txt", "environment-after.err") || check_environment(c, 1, expected)) c->last_error = 14;
            else {
                sync();
                if (!report(c, UPGRADE_PENDING_BOOT, 0)) return;
                c->last_error = UPGRADE_ERROR_STORAGE;
            }
        }
    }
    if (!c->changed) { report(c, UPGRADE_FAILED_UNCHANGED, c->last_error); return; }
    report(c, UPGRADE_RESTORING, c->last_error);
    int failed = restore_raw_file(c, "partition-before.bin", c->old_digest, c->raw, c->device, PARTITION_SIZE);
    if (!failed && c->env_changed)
        failed = restore_raw_file(c, "environment-before.bin", c->env_digest, c->env, c->environment, ENVIRONMENT_SIZE);
    report(c, failed ? UPGRADE_FAILED_UNRECOVERED : UPGRADE_FAILED_RESTORED, failed ? 15 : c->last_error);
}

int upgrade_backend_run(const upgrade_request *request, upgrade_progress_fn progress,
    void *context, const upgrade_platform *platform)
{
    if (!request || !progress || !platform || !platform->root || !platform->command || !platform->mtd_check) return -1;
    backend_context c = {.request=request, .platform=platform, .progress=progress,
        .progress_context=context, .input=-1, .raw=-1, .env=-1};
    int lock = -1;
    struct stat st;
    uint32_t error = 20;
    if (request->type < 1 || request->type > 5) { error = 4; goto done; }
    if (!request->input || !request->work || !request->size || request->size > UPGRADE_MAX_FILE_SIZE) { error = 5; goto done; }
    if (lstat(request->work, &st) || !S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 0022)) goto done;
    c.input = regular_open(request->input, O_RDONLY);
    if (c.input < 0 || fstat(c.input, &st) || st.st_size != request->size) goto done;
    if (hash_matches(c.input, request->digest)) { error = 7; goto done; }
    char path[PATH_MAX];
    if (board_path(&c, path, "run/zmht-upgrade.lock")) goto done;
    lock = open(path, O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (lock < 0 || fstat(lock, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 0022) ||
        flock(lock, LOCK_EX | LOCK_NB)) { error = 1; goto done; }
    if (report(&c, UPGRADE_BACKING_UP, 0)) { error = UPGRADE_ERROR_STORAGE; goto done; }
    int dma = dma_active(&c);
    if (dma) { error = dma > 0 ? 16 : 20; goto done; }
    if (check_layout(&c) || check_mounts(&c)) { error = 8; goto done; }
    if (request->type >= 3) apply_file(&c); else apply_raw(&c);
    error = 0;
done:
    if (error) report(&c, UPGRADE_FAILED_UNCHANGED, error);
    if (c.input >= 0) close(c.input);
    if (c.raw >= 0) close(c.raw);
    if (c.env >= 0) close(c.env);
    if (lock >= 0) close(lock);
    return error || c.state != UPGRADE_PENDING_BOOT ? -1 : 0;
}

static int linux_mtd_check(void *context, int fd, uint32_t size, uint32_t erase_size)
{
    (void)context;
    struct stat st; struct mtd_info_user info;
    return fstat(fd, &st) || !S_ISCHR(st.st_mode) || ioctl(fd, MEMGETINFO, &info) ||
        info.type != MTD_NORFLASH || !(info.flags & MTD_WRITEABLE) || info.size != size ||
        info.erasesize != erase_size ? -1 : 0;
}
static int linux_command(void *context, char *const args[], int output, int error)
{
    (void)context;
    return upgrade_run_tool(args, output, error, -1);
}

int upgrade_backend_apply(const upgrade_request *request, upgrade_progress_fn progress, void *context)
{
    int tools = upgrade_tool_available("sha256sum");
    if (request && request->type < 3)
        tools = tools && upgrade_tool_available("flash_erase") && upgrade_tool_available("fw_printenv") && upgrade_tool_available("fw_setenv");
    else tools = tools && access("/bin/sh", X_OK) == 0;
    if (geteuid() != 0 || !tools) {
        if (progress) progress(context, UPGRADE_FAILED_UNCHANGED, 0, 0, 20);
        return -1;
    }
    const upgrade_platform platform = {"", linux_mtd_check, linux_command, NULL};
    return upgrade_backend_run(request, progress, context, &platform);
}

/* After a fresh boot, verify the stored PL image and the board's Flash boot
 * path. The running FPGA does not expose a build hash on this board. */
int upgrade_verify_pl_files(const char *pl, const char *env, uint32_t size,
                            const uint8_t digest[32])
{
    if (!size || size > PARTITION_SIZE) return -1;
    int source = open(env, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (source < 0) return -1;
    uint8_t *buf = malloc(ENVIRONMENT_SIZE);
    if (!buf) { close(source); return -1; }
    size_t used = 0;
    while (used < ENVIRONMENT_SIZE) {
        ssize_t n = read(source, buf+used, ENVIRONMENT_SIZE-used);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        used += n;
    }
    close(source);
    if (used != ENVIRONMENT_SIZE) { free(buf); return -1; }
    uint32_t crc;
    memcpy(&crc, buf, sizeof(crc)); /* little-endian Zynq environment */
    if (crc != net_crc32(buf+4, used-4)) { free(buf); return -1; }
    char expected[40];
    snprintf(expected, sizeof(expected), "pl_size=%x", size);
    unsigned pl_path = 0;
    int length_ok = 0;
    for (size_t i = 4; i < used && buf[i]; ) {
        const char *v = (const char *)buf+i;
        size_t n = strnlen(v, used-i);
        if (n == used-i) { free(buf); return -1; }
        if (!strcmp(v, expected)) length_ok = 1;
        pl_path |= pl_boot_field(v);
        i += n+1;
    }
    free(buf);
    if (!length_ok || pl_path != PL_PATH) return -1;
    source = open(pl, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (source < 0) return -1;
    char tmp[] = "/tmp/bit-readback.XXXXXX";
    int copy = mkostemp(tmp, O_CLOEXEC);
    if (copy >= 0) unlink(tmp);
    int bad = copy < 0 || upgrade_copy_fd(source, copy, size) || hash_matches(copy, digest);
    if (copy >= 0) close(copy);
    close(source);
    return bad ? -1 : 0;
}

int upgrade_verify_pl_boot(uint32_t size, const uint8_t digest[32])
{
    if (upgrade_verify_pl_files("/dev/mtd2", "/dev/mtd1", size, digest)) {
        fprintf(stderr, "[BIT] boot environment or PL readback mismatch\n");
        return -1;
    }
    FILE *fpga = fopen("/sys/class/fpga_manager/fpga0/state", "re");
    if (!fpga) {
        if (errno != ENOENT) return -1;
        fprintf(stderr, "[BIT] FPGA manager absent; verified Flash boot path and application initialization only\n");
        return 0;
    }
    char state[64];
    int ok = fgets(state, sizeof(state), fpga) && !strcmp(state, "operating\n");
    fclose(fpga);
    return ok ? 0 : -1;
}
