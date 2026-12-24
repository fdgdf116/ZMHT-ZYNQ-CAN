#include "upgrade/upgrade_backend_internal.h"
#include "upgrade/upgrade_io.h"
#include "upgrade/upgrade_manager.h"
#include "upgrade/upgrade_store.h"
#include "network/net_protocol.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

enum {NORMAL, ERASE_FAIL, WRITE_FAIL, VERIFY_FAIL, THIRD_OK, ENV_FAIL, ENV_WARNING, RESTORE_FAIL, SAME_SIZE, SD_BOOT};
typedef struct {
    char root[PATH_MAX], work[PATH_MAX], input[PATH_MAX], target[PATH_MAX];
    unsigned mode, type, erase_calls, env_calls, verify_calls, block;
    uint32_t state, attempt, error, record_fail;
} fixture;

static void path(char out[PATH_MAX], const char *base, const char *name)
{
    assert(!upgrade_path(out, PATH_MAX, base, name));
}
static void mkdirs(const char *directory)
{
    char copy[PATH_MAX]; assert(strlen(directory) < sizeof(copy)); strcpy(copy, directory);
    for (char *p=copy+1; *p; ++p) if (*p == '/') {
        *p=0; assert(!mkdir(copy, 0700) || errno == EEXIST); *p='/';
    }
    assert(!mkdir(copy, 0700) || errno == EEXIST);
}
static void text_file(const char *name, const char *text)
{
    int fd=open(name, O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0600); assert(fd >= 0);
    size_t size=strlen(text); assert(write(fd, text, size) == (ssize_t)size); assert(!close(fd));
}
static void board_text(fixture *f, const char *name, const char *text)
{
    char name_path[PATH_MAX]; path(name_path, f->root, name); text_file(name_path, text);
}
static void damage(const char *name)
{
    int fd=open(name, O_RDWR | O_CLOEXEC); assert(fd >= 0);
    uint8_t byte; assert(pread(fd, &byte, 1, 0) == 1); byte ^= 0x7f;
    assert(pwrite(fd, &byte, 1, 0) == 1); close(fd);
}
static int progress(void *context, uint32_t state, uint32_t done, uint32_t attempt, uint32_t error)
{
    fixture *f=context; (void)done;
    f->state=state; f->attempt=attempt; f->error=error;
    if (state == f->record_fail) return -1;
    if (state == UPGRADE_WRITING && f->mode == WRITE_FAIL && attempt == 1) damage(f->input);
    if (state == UPGRADE_VERIFYING) {
        ++f->verify_calls;
        if (f->mode == VERIFY_FAIL || f->mode == RESTORE_FAIL || (f->mode == THIRD_OK && attempt < 3)) damage(f->target);
    }
    if (state == UPGRADE_RESTORING && f->mode == RESTORE_FAIL) {
        char name[PATH_MAX]; path(name, f->work, f->type < 3 ? "partition-before.bin" : "file-before"); damage(name);
    }
    return 0;
}
static int mtd_check(void *context, int fd, uint32_t size, uint32_t erase_size)
{
    fixture *f=context;
    struct stat st; assert(!fstat(fd, &st));
    return S_ISREG(st.st_mode) && st.st_size == size && erase_size == f->block ? 0 : -1;
}
static int command(void *context, char *const args[], int output, int error)
{
    fixture *f=context;
    if (!strcmp(args[0], "flash_erase")) {
        ++f->erase_calls;
        if (f->mode == ERASE_FAIL && f->state != UPGRADE_RESTORING) return -1;
        /* Only the temporary mock board's files can be touched by this adapter. */
        assert(!strncmp(args[1], f->root, strlen(f->root)));
        int fd=open(args[1], O_RDWR | O_CLOEXEC); assert(fd >= 0);
        struct stat st; assert(!fstat(fd, &st) && S_ISREG(st.st_mode));
        size_t blocks=(size_t)strtoul(args[3], NULL, 10);
        if (f->state != UPGRADE_RESTORING)
            assert(blocks == (123457U+f->block-1)/f->block);
        uint64_t size=blocks ? blocks*f->block : (uint64_t)st.st_size;
        assert(size <= (uint64_t)st.st_size);
        uint8_t buffer[65536]; memset(buffer, 0xff, sizeof(buffer));
        for (uint64_t offset=0; offset<size; offset+=sizeof(buffer)) {
            size_t count = size-offset < sizeof(buffer) ? size-offset : sizeof(buffer);
            assert(pwrite(fd, buffer, count, (off_t)offset) == (ssize_t)count);
        }
        close(fd); return 0;
    }
    if (!strcmp(args[0], "fw_setenv")) {
        ++f->env_calls;
        char name[PATH_MAX]; path(name, f->root, "dev/mtd1"); damage(name);
        return f->mode == ENV_FAIL ? -1 : 0;
    }
    assert(!strcmp(args[0], "fw_printenv"));
    assert(!strcmp(args[1], "-c"));
    FILE *cfg = fopen(args[2], "r"); assert(cfg);
    char line[PATH_MAX+80], expected[PATH_MAX+80];
    snprintf(expected, sizeof(expected), "%s/dev/mtd1 0x0 0x100000 0x%x 0x%x\n",
             f->root, f->block, 1048576U/f->block);
    assert(fgets(line, sizeof(line), cfg) && !strcmp(line, expected) && fgetc(cfg)==EOF);
    fclose(cfg);
    if (!args[3]) {
        assert(dprintf(output, "boot_source=%s\n", f->mode == SD_BOOT ? "sd" : "flash") > 0);
        const char text[]="bootcmd=run boot_flash\nboot_flash=sf read 0x20000000 0x1100000 ${pl_size} && "
            "fpga loadb 0 0x20000000 ${pl_size} && sf read 0x10000000 0x2100000 ${fit_size}\n";
        assert(write(output, text, sizeof(text)-1) == sizeof(text)-1);
        if (f->mode == SAME_SIZE) assert(dprintf(output, "pl_size=%x\n", 123457U)>0);
        if (f->mode == ENV_WARNING) assert(write(error, "bad CRC\n", 8) == 8);
    } else {
        struct stat st; assert(!stat(f->input, &st));
        assert(dprintf(output, "%s=%x\n", args[3], (unsigned)st.st_size) > 0);
    }
    return 0;
}
static void init_board(fixture *f)
{
    strcpy(f->root, "/tmp/zmht-backend-test.XXXXXX"); assert(mkdtemp(f->root));
    char name[PATH_MAX];
    path(name, f->root, "proc"); mkdirs(name);
    path(name, f->root, "run"); mkdirs(name);
    path(name, f->root, "dev"); mkdirs(name);
    path(name, f->root, "mnt/app"); mkdirs(name);
    board_text(f, "proc/mtd", "dev: size erasesize name\nmtd0: 01000000 00020000 \"boot\"\nmtd1: 00100000 00020000 \"bootenv\"\nmtd2: 01000000 00020000 \"pl\"\nmtd3: 01000000 00020000 \"kernel\"\nmtd4: 00f00000 00020000 \"app\"\n");
    board_text(f, "proc/mounts", "/dev/mtdblock4 /mnt/app jffs2 rw,relatime 0 0\n");
    const unsigned offsets[]={0,0x1000000,0x1100000,0x2100000,0x3100000};
    for (unsigned i=0; i<5; ++i) {
        char relative[100], value[30];
        snprintf(relative, sizeof(relative), "sys/class/mtd/mtd%u", i);
        path(name, f->root, relative); mkdirs(name);
        snprintf(relative, sizeof(relative), "sys/class/mtd/mtd%u/type", i); board_text(f, relative, "nor\n");
        snprintf(relative, sizeof(relative), "sys/class/mtd/mtd%u/offset", i);
        snprintf(value, sizeof(value), "%u\n", offsets[i]); board_text(f, relative, value);
    }
    for (unsigned i=1; i<=3; ++i) {
        char relative[32]; snprintf(relative, sizeof(relative), "dev/mtd%u", i); path(name, f->root, relative);
        int fd=open(name, O_CREAT | O_RDWR | O_CLOEXEC, 0600); assert(fd >= 0);
        assert(!ftruncate(fd, i == 1 ? 1048576 : 16777216));
        assert(pwrite(fd, "ORIGINAL", 8, 0) == 8); close(fd);
    }
    board_text(f, "mnt/app/start_app.sh", "#!/bin/sh\n# original\nexit 0\n");
    board_text(f, "mnt/app/devmem.sh", "#!/bin/sh\n# original\nexit 0\n");
    board_text(f, "mnt/app/tcp_server_can", "original application bytes\n");
}
static upgrade_request request(fixture *f, unsigned sequence, unsigned type, unsigned mode)
{
    f->type=type; f->mode=mode;
    f->erase_calls=f->env_calls=f->verify_calls=f->record_fail=0;
    f->state=f->attempt=f->error=0;
    char relative[40]; snprintf(relative, sizeof(relative), "job.%u", sequence);
    path(f->work, f->root, relative); mkdirs(f->work);
    snprintf(relative, sizeof(relative), "input.%u", sequence); path(f->input, f->root, relative);
    text_file(f->input, "#!/bin/sh\n# new version\nexit 0\n");
    int fd=open(f->input, O_RDWR | O_CLOEXEC); assert(fd >= 0);
    if (type < 3) assert(!ftruncate(fd, 123457));
    upgrade_request r={.type=type, .input=f->input, .work=f->work};
    struct stat st; assert(!fstat(fd, &st)); r.size=(uint32_t)st.st_size;
    assert(!upgrade_hash_fd(fd, r.digest)); close(fd);
    if (type < 3) path(f->target, f->root, type == 1 ? "dev/mtd2" : "dev/mtd3");
    else {
        const char *names[]={"mnt/app/tcp_server_can", "mnt/app/start_app.sh", "mnt/app/devmem.sh"};
        path(f->target, f->root, names[type-3]);
    }
    return r;
}
static void compare_files(const char *a, const char *b, uint64_t size)
{
    int first=open(a, O_RDONLY | O_CLOEXEC), second=open(b, O_RDONLY | O_CLOEXEC);
    assert(first >= 0 && second >= 0); assert(!upgrade_equal_fd(first, second, size));
    close(first); close(second);
}
static void check_result(fixture *f, upgrade_request *r, uint32_t state, uint32_t error)
{
    const upgrade_platform p={f->root, mtd_check, command, f};
    int result=upgrade_backend_run(r, progress, f, &p);
    if (f->state != state || f->error != error)
        fprintf(stderr, "type %u mode %u: expected %u/%u, got %u/%u\n", r->type, f->mode, state, error, f->state, f->error);
    assert(f->state == state && f->error == error);
    assert((result == 0) == (state == UPGRADE_PENDING_BOOT));
    if (state == UPGRADE_PENDING_BOOT) compare_files(r->input, f->target, r->size);
    if (state == UPGRADE_FAILED_RESTORED) {
        char name[PATH_MAX]; path(name, f->work, r->type < 3 ? "partition-before.bin" : "file-before");
        struct stat st; assert(!stat(name, &st)); compare_files(name, f->target, (uint64_t)st.st_size);
        if (f->env_calls) {
            char device[PATH_MAX]; path(name, f->work, "environment-before.bin");
            path(device, f->root, "dev/mtd1"); compare_files(name, device, 1048576);
        }
    }
}
static void check_boot_files(const char *bit, const char *env)
{
    int input = open(bit, O_RDONLY);
    struct stat st;
    uint8_t digest[32];
    assert(input >= 0 && !fstat(input, &st) && !upgrade_hash_fd(input, digest));
    close(input);
    assert(!upgrade_verify_pl_files(bit, env, st.st_size, digest));
    digest[0] ^= 1;
    assert(upgrade_verify_pl_files(bit, env, st.st_size, digest));
}

static void test_boot_readback(void)
{
    char base[] = "/tmp/zmht-boot.XXXXXX"; assert(mkdtemp(base));
    char bit[PATH_MAX], env[PATH_MAX];
    path(bit, base, "pl"); path(env, base, "env");
    text_file(bit, "0123456789");
    uint8_t *buf = calloc(1, 1<<20); assert(buf);
    const char data[] = "boot_source=flash\0pl_size=a\0bootcmd=run boot_flash\0"
        "boot_flash=sf read 0x20000000 0x1100000 ${pl_size} && fpga loadb 0 0x20000000 ${pl_size}\0";
    memcpy(buf+4, data, sizeof(data));
    uint32_t crc = net_crc32(buf+4, (1<<20)-4);
    memcpy(buf, &crc, sizeof(crc));
    int fd = open(env, O_CREAT | O_WRONLY, 0600);
    assert(fd >= 0 && write(fd, buf, 1<<20) == (1<<20));
    close(fd); free(buf);
    check_boot_files(bit, env);
    uint8_t digest[32];
    fd = open(bit, O_RDONLY);
    assert(fd >= 0 && !upgrade_hash_fd(fd, digest)); close(fd);
    assert(upgrade_verify_pl_files(bit, env, 9, digest));
    damage(env);
    assert(upgrade_verify_pl_files(bit, env, 10, digest));
    assert(!unlink(bit) && !unlink(env) && !rmdir(base));
    if (getenv("ZMHT_TEST_ENV") && getenv("ZMHT_TEST_BIT"))
        check_boot_files(getenv("ZMHT_TEST_BIT"), getenv("ZMHT_TEST_ENV"));
}

int main(void)
{
    test_boot_readback();
    fixture f={.block=131072}; init_board(&f); unsigned sequence=0;
    upgrade_request r=request(&f, ++sequence, 1, SD_BOOT);
    check_result(&f, &r, UPGRADE_FAILED_UNCHANGED, 8); assert(!f.erase_calls);
    r=request(&f, ++sequence, 1, NORMAL);
    check_result(&f, &r, UPGRADE_PENDING_BOOT, 0); assert(f.erase_calls == 1 && f.attempt == 1);
    r=request(&f, ++sequence, 2, THIRD_OK);
    check_result(&f, &r, UPGRADE_PENDING_BOOT, 0); assert(f.erase_calls == 3 && f.attempt == 3);
    for (unsigned mode=ERASE_FAIL; mode<=VERIFY_FAIL; ++mode) {
        r=request(&f, ++sequence, 1, mode);
        if (mode == WRITE_FAIL) {
            /* Input changed after the first erase. No second image erase. */
            check_result(&f, &r, UPGRADE_FAILED_RESTORED, 7); assert(f.erase_calls == 2);
        } else {
            check_result(&f, &r, UPGRADE_FAILED_RESTORED, 10+mode); assert(f.erase_calls == 4 && f.attempt == 3);
        }
    }
    r=request(&f, ++sequence, 1, ENV_FAIL);
    check_result(&f, &r, UPGRADE_FAILED_RESTORED, 14); assert(f.env_calls == 1 && f.erase_calls == 3);
    r=request(&f, ++sequence, 2, ENV_WARNING);
    check_result(&f, &r, UPGRADE_FAILED_UNCHANGED, 8); assert(!f.erase_calls);
    r=request(&f, ++sequence, 1, RESTORE_FAIL);
    check_result(&f, &r, UPGRADE_FAILED_UNRECOVERED, 15);
    r=request(&f, ++sequence, 1, NORMAL); f.record_fail=UPGRADE_ERASING;
    check_result(&f, &r, UPGRADE_FAILED_UNCHANGED, UPGRADE_ERROR_STORAGE); assert(!f.erase_calls);
    r=request(&f, ++sequence, 1, NORMAL); f.record_fail=UPGRADE_PENDING_BOOT;
    check_result(&f, &r, UPGRADE_FAILED_RESTORED, UPGRADE_ERROR_STORAGE);
    for (unsigned type=3; type<=5; ++type) {
        r=request(&f, ++sequence, type, NORMAL); check_result(&f, &r, UPGRADE_PENDING_BOOT, 0);
        assert(!f.erase_calls); struct stat st; assert(!stat(f.target, &st) && (st.st_mode & 0777) == 0755);
    }
    r=request(&f, ++sequence, 4, VERIFY_FAIL); check_result(&f, &r, UPGRADE_FAILED_RESTORED, 13);
    r=request(&f, ++sequence, 4, WRITE_FAIL); check_result(&f, &r, UPGRADE_FAILED_UNCHANGED, 12);
    r=request(&f, ++sequence, 3, NORMAL); f.record_fail=UPGRADE_PENDING_BOOT;
    check_result(&f, &r, UPGRADE_FAILED_RESTORED, UPGRADE_ERROR_STORAGE);
    r=request(&f, ++sequence, 4, NORMAL); r.digest[0]^=1;
    check_result(&f, &r, UPGRADE_FAILED_UNCHANGED, 7);
    char name[PATH_MAX]; path(name, f.root, "run/zmht-upgrade.lock");
    int lock=open(name, O_RDWR | O_CLOEXEC); assert(lock >= 0); assert(!flock(lock, LOCK_EX));
    r=request(&f, ++sequence, 4, NORMAL); check_result(&f, &r, UPGRADE_FAILED_UNCHANGED, 1); close(lock);
    path(name, f.root, "proc/123"); mkdirs(name); board_text(&f, "proc/123/comm", "pxie_dma_sample\n");
    r=request(&f, ++sequence, 1, NORMAL); check_result(&f, &r, UPGRADE_FAILED_UNCHANGED, 16);
    path(name, f.root, "proc/123/comm"); assert(!unlink(name)); path(name, f.root, "proc/123"); assert(!rmdir(name));
    board_text(&f, "sys/class/mtd/mtd2/offset", "0\n");
    r=request(&f, ++sequence, 1, NORMAL); check_result(&f, &r, UPGRADE_FAILED_UNCHANGED, 8); assert(!f.erase_calls);
    board_text(&f, "sys/class/mtd/mtd2/offset", "17825792\n");
    board_text(&f, "proc/mounts", "/dev/mtdblock2 /mounted jffs2 rw 0 0\n/dev/mtdblock4 /mnt/app jffs2 rw 0 0\n");
    r=request(&f, ++sequence, 1, NORMAL); check_result(&f, &r, UPGRADE_FAILED_UNCHANGED, 8); assert(!f.erase_calls);
    board_text(&f, "proc/mounts", "/dev/mtdblock4 /mnt/app jffs2 ro 0 0\n");
    r=request(&f, ++sequence, 4, NORMAL); check_result(&f, &r, UPGRADE_FAILED_UNCHANGED, 8);
    board_text(&f, "proc/mounts", "/dev/mtdblock4 /mnt/app jffs2 rw 0 0\n");
    r=request(&f, ++sequence, 1, NORMAL);
    path(name, f.work, "partition-before.bin"); text_file(name, "preserve existing backup\n");
    check_result(&f, &r, UPGRADE_FAILED_UNCHANGED, 10); assert(!f.erase_calls);
    struct stat st; assert(!stat(name, &st) && st.st_size == 25);
    r=request(&f, ++sequence, 4, NORMAL);
    text_file(f.input, "#!/bin/sh\nif\n");
    int fd=open(f.input, O_RDONLY | O_CLOEXEC); assert(fd >= 0);
    assert(!fstat(fd, &st)); r.size=(uint32_t)st.st_size; assert(!upgrade_hash_fd(fd, r.digest)); close(fd);
    check_result(&f, &r, UPGRADE_FAILED_UNCHANGED, 8);
    r=request(&f, ++sequence, 4, NORMAL);
    char saved[PATH_MAX]; path(saved, f.root, "saved-app"); assert(!rename(f.target, saved));
    assert(!symlink(saved, f.target)); check_result(&f, &r, UPGRADE_FAILED_UNCHANGED, 10);
    assert(!unlink(f.target)); assert(!rename(saved, f.target));
    r=request(&f, ++sequence, 1, NORMAL);
    assert(!unlink(f.input)); assert(!symlink(f.target, f.input));
    check_result(&f, &r, UPGRADE_FAILED_UNCHANGED, 20); assert(!f.erase_calls);
    r=request(&f, ++sequence, 1, NORMAL); r.type=6;
    check_result(&f, &r, UPGRADE_FAILED_UNCHANGED, 4); assert(!f.erase_calls);
    board_text(&f, "proc/mtd", "mtd0: 01000000 00001000 \"boot\"\nmtd1: 00100000 00001000 \"bootenv\"\n"
        "mtd2: 01000000 00001000 \"pl\"\nmtd3: 01000000 00001000 \"kernel\"\nmtd4: 00f00000 00001000 \"app\"\n");
    r=request(&f, ++sequence, 1, NORMAL);
    check_result(&f, &r, UPGRADE_FAILED_UNCHANGED, 8); assert(!f.erase_calls);
    f.block=4096;
    r=request(&f, ++sequence, 1, SAME_SIZE);
    check_result(&f, &r, UPGRADE_PENDING_BOOT, 0); assert(f.erase_calls==1 && !f.env_calls);
    r=request(&f, ++sequence, 1, NORMAL);
    check_result(&f, &r, UPGRADE_PENDING_BOOT, 0); assert(f.env_calls==1);
    r=request(&f, ++sequence, 2, ENV_FAIL);
    check_result(&f, &r, UPGRADE_FAILED_RESTORED, 14); assert(f.env_calls==1 && f.erase_calls==3);
    puts("built-in C backend: firmware/app, three attempts, full recovery, env recovery and safety checks passed");
}
