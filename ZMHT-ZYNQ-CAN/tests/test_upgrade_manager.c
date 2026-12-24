#include "upgrade/upgrade_manager.h"
#include "upgrade/upgrade_store.h"
#include "network/net_protocol.h"
#include <assert.h>
#include <glob.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static uint8_t reply[UPGRADE_CAPABILITY_SIZE];
static const uint32_t owner = 0x7f000001;
static int prepared, released;
static int backend_mode, backend_calls;
static int mock_apply(const upgrade_request *request, upgrade_progress_fn progress, void *context)
{
    assert(request->type == 4 && request->size > 0);
    __atomic_add_fetch(&backend_calls, 1, __ATOMIC_RELAXED);
    int mode = __atomic_load_n(&backend_mode, __ATOMIC_RELAXED);
    progress(context, UPGRADE_WRITING, 0, mode == 1 ? 3 : 1, 0);
    if (mode == 2) return -1;
    if (mode == 1) {
        progress(context, UPGRADE_RESTORING, 0, 3, 13);
        progress(context, UPGRADE_FAILED_RESTORED, 10000, 3, 13);
        return -1;
    }
    progress(context, UPGRADE_VERIFYING, 0, 1, 0);
    return progress(context, UPGRADE_PENDING_BOOT, 10000, 1, 0);
}
static int prepare(void *unused) { (void)unused; ++prepared; return 0; }
static void release(void *unused) { (void)unused; ++released; }
static uint32_t field(unsigned index) { return net_read_u32(reply+4*index); }
static void command(uint16_t cmd, const void *data, size_t size)
{
    assert(upgrade_manager_handle_command(owner, cmd, data, size, reply) ==
           (cmd == 0x0200 ? UPGRADE_CAPABILITY_SIZE : UPGRADE_REPLY_SIZE));
}
static void wait_state(uint32_t session, uint32_t expected)
{
    uint8_t query[4]; net_write_u32(query, session);
    for (unsigned i = 0; i < 5000; ++i) {
        command(0x0205, query, 4);
        if (field(2) == expected) { usleep(1000); return; }
        usleep(1000);
    }
    fprintf(stderr, "expected state %u got %u, error %u\n", expected, field(2), field(7));
    assert(0);
}

static void write_fixture(const char *path, const char *text)
{
    FILE *f = fopen(path, "w"); assert(f);
    assert(fputs(text, f) >= 0); assert(fclose(f) == 0);
}

static uint32_t transfer(int bad_digest)
{
    const char text[] = "#!/bin/sh\nexit 0\n";
    const char hex[] = "306c6ca7407560340797866e077e053627ad409277d1b9da58106fce4cf717cb";
    uint8_t begin[44] = {0}, chunk[16+sizeof(text)-1] = {0};
    net_write_u32(begin, 4); net_write_u32(begin+4, sizeof(text)-1);
    net_write_u32(begin+8, UPGRADE_CHUNK_SIZE);
    for (unsigned i = 0; i < 32; ++i) {
        unsigned byte; assert(sscanf(hex+2*i, "%2x", &byte) == 1);
        begin[12+i] = byte;
    }
    if (bad_digest) begin[12] ^= 1;
    command(0x0201, begin, sizeof(begin)); assert(field(1) == 0);
    uint32_t session = field(0); assert(session);
    net_write_u32(chunk, session); net_write_u32(chunk+8, sizeof(text)-1);
    memcpy(chunk+16, text, sizeof(text)-1);
    command(0x0202, chunk, sizeof(chunk)); assert(field(7) == 6 && field(3) == 0);
    net_write_u32(chunk+12, net_crc32(chunk+16, sizeof(text)-1));
    command(0x0202, chunk, sizeof(chunk)); assert(field(1) == 0 && field(3) == sizeof(text)-1);
    command(0x0202, chunk, sizeof(chunk)); assert(field(1) == 0);
    chunk[16] ^= 1;
    net_write_u32(chunk+12, net_crc32(chunk+16, sizeof(text)-1));
    command(0x0202, chunk, sizeof(chunk)); assert(field(7) == 5 && field(3) == sizeof(text)-1);
    uint8_t query[4]; net_write_u32(query, session);
    command(0x0203, query, 4); assert(field(1) == 1);
    wait_state(session, bad_digest ? UPGRADE_FAILED_UNCHANGED : UPGRADE_READY);
    if (bad_digest) assert(field(7) == 7);
    return session;
}

int main(void)
{
    char directory[] = "/tmp/zmht-upgrade-test.XXXXXX"; assert(mkdtemp(directory));
    char stage[256], backup[256];
    snprintf(stage, sizeof(stage), "%s/staging", directory);
    snprintf(backup, sizeof(backup), "%s/backup", directory);
    upgrade_config config = {.staging_directory=stage, .backup_directory=backup,
        .apply=mock_apply, .prepare=prepare, .release=release};
    config.boot_id[0] = 1; config.device_id[0] = 1;
    assert(upgrade_manager_start(&config) == 0);
    command(0x0200, NULL, 0); assert(field(1) == 0 && net_read_u32(reply+76) == 2048);
    uint8_t latest[4] = {0};
    command(0x0204, latest, 4); assert(field(1) == 2 && field(7) == 2);
    transfer(0);
    char pattern[300];
    snprintf(pattern, sizeof(pattern), "%s/input.*", stage);
    glob_t paths;
    assert(!glob(pattern, 0, NULL, &paths) && paths.gl_pathc == 1);
    assert(!unlink(paths.gl_pathv[0]));
    globfree(&paths);
    command(0x0205, latest, 4);
    assert(field(2) == UPGRADE_FAILED_UNCHANGED && field(7) == 18 && !prepared);
    transfer(1);
    uint32_t session = transfer(0);
    uint8_t query[4]; net_write_u32(query, session);
    upgrade_manager_handle_command(owner+1, 0x0204, query, 4, reply); assert(field(7) == 2);
    command(0x0204, query, 4); assert(field(1) == 1);
    wait_state(session, UPGRADE_PENDING_BOOT);
    command(0x0204, query, 4); assert(field(1) == 1 && prepared == 1);
    command(0x0206, query, 4); assert(field(7) == 3);
    assert(upgrade_manager_busy()); upgrade_manager_stop(); assert(released == 1);
    config.boot_id[0] = 2;
    assert(upgrade_manager_start(&config) == 0);
    command(0x0205, query, 4); assert(field(2) == UPGRADE_PENDING_BOOT);
    char work[512]; upgrade_task_record task;
    assert(upgrade_store_read_latest(backup, work, sizeof(work), &task) == 0);
    upgrade_health_record health = {.session=session};
    memcpy(health.task_id, task.task_id, 16); memcpy(health.device_id, task.device_id, 16);
    memcpy(health.checked_boot, config.boot_id, 16);
    assert(upgrade_store_write_health(work, &health) == 0);
    command(0x0205, query, 4); assert(field(2) == UPGRADE_SUCCESS);
    __atomic_store_n(&backend_mode, 1, __ATOMIC_RELAXED);
    session = transfer(0); net_write_u32(query, session);
    command(0x0204, query, 4); wait_state(session, UPGRADE_FAILED_RESTORED);
    assert(field(6) == 3 && field(7) == 13 && !upgrade_manager_busy());
    command(0x0204, query, 4);
    assert(field(1) == 0 && field(2) == UPGRADE_FAILED_RESTORED && field(7) == 13);
    assert(__atomic_load_n(&backend_calls, __ATOMIC_RELAXED) == 2);
    session = transfer(0); net_write_u32(query, session);
    command(0x0206, query, 4); assert(field(2) == UPGRADE_CANCELLED);
    session = transfer(0); net_write_u32(query, session);
    assert(!upgrade_store_read_latest(backup, work, sizeof(work), &task));
    char saved_work[600]; snprintf(saved_work, sizeof(saved_work), "%s.saved", work);
    assert(!rename(work, saved_work)); write_fixture(work, "not a directory\n");
    int calls_before = __atomic_load_n(&backend_calls, __ATOMIC_RELAXED);
    command(0x0204, query, 4);
    assert(field(1) == 2 && field(7) == UPGRADE_ERROR_STORAGE);
    assert(field(2) == UPGRADE_FAILED_UNCHANGED && !upgrade_manager_busy());
    assert(__atomic_load_n(&backend_calls, __ATOMIC_RELAXED) == calls_before);
    command(0x0200, NULL, 0); assert(net_read_u32(reply+84) == 0);
    upgrade_manager_stop(); assert(!unlink(work)); assert(!rename(saved_work, work));
    assert(!upgrade_manager_start(&config));
    command(0x0205, query, 4); assert(field(2) == UPGRADE_FAILED_UNCHANGED);
    __atomic_store_n(&backend_mode, 2, __ATOMIC_RELAXED);
    session = transfer(0); net_write_u32(query, session);
    command(0x0204, query, 4); wait_state(session, UPGRADE_FAILED_UNRECOVERED);
    assert(upgrade_manager_busy() && field(7) == 20);
    upgrade_manager_stop();
    puts("upgrade transfer, CRC/SHA, ownership, async apply, restore and restart query passed");
}
