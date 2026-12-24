#include "upgrade/upgrade_manager.h"
#include "upgrade/upgrade_store.h"
#include "network/net_protocol.h"
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <unistd.h>

static uint8_t reply[UPGRADE_CAPABILITY_SIZE];
static int held, released;
static void hold(void *unused) { (void)unused; ++held; }
static void release(void *unused) { (void)unused; ++released; }
static uint32_t field(unsigned index) { return net_read_u32(reply+4*index); }
static void query(void)
{
    const uint8_t latest[4] = {0};
    upgrade_manager_handle_command(999, 0x0205, latest, sizeof(latest), reply);
    assert(field(1) == 0);
}
static void expect(uint32_t state, uint32_t error)
{
    query(); assert(field(2) == state && field(7) == error);
}
static void touch(const char *work, const char *name)
{
    char path[1024]; assert(snprintf(path, sizeof(path), "%s/%s", work, name) < (int)sizeof(path));
    int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0600); assert(fd >= 0);
    assert(write(fd, "backup", 6) == 6); close(fd);
}

static int boot_result, boot_checks;
static int unexpected_pause(void) { abort(); }
static int verify_bit(uint32_t size, const uint8_t digest[32])
{
    assert(size == 100 && digest[0] == 0x72);
    ++boot_checks;
    return boot_result;
}

static void bit_restart(void)
{
    /* Only the JFFS2 record survives. No /upgrade/backup/latest, input or SD. */
    char base[] = "/tmp/zmht-bit-restart.XXXXXX"; assert(mkdtemp(base));
    char journal[256]; snprintf(journal, sizeof(journal), "%s/bit", base);
    assert(!mkdir(journal, 0700));
    upgrade_config config = {.staging_directory=base, .backup_directory=base,
        .bit_directory=journal, .pause_bit=unexpected_pause, .check_bit_boot=verify_bit};
    config.device_id[0] = config.boot_id[0] = 1;
    upgrade_task_record task = {.session=123, .owner=42, .type=1, .size=100,
        .received=100, .state=UPGRADE_PENDING_BOOT, .progress=10000, .attempt=1,
        .flags=UPGRADE_RECORD_DIRTY};
    task.device_id[0] = task.origin_boot[0] = task.task_id[0] = 1;
    task.digest[0] = 0x72;
    assert(!upgrade_store_save_task(journal, &task));
    assert(!upgrade_manager_start(&config));
    expect(UPGRADE_PENDING_BOOT, 0);
    upgrade_manager_handle_command(42, 0x0200, NULL, 0, reply);
    assert(net_read_u32(reply+84) == UPGRADE_FEATURE_RESTART_QUERY);
    upgrade_manager_stop();
    assert(!boot_checks);
    config.boot_id[0] = 2;
    for (int failed=0; failed<=1; ++failed) {
        boot_result = failed;
        assert(!upgrade_store_save_task(journal, &task));
        assert(!upgrade_manager_start(&config));
        for (int i=0; i<1000 && upgrade_manager_state()==UPGRADE_PENDING_BOOT; ++i)
            usleep(1000);
        expect(failed ? UPGRADE_HEALTH_FAILED : UPGRADE_SUCCESS, failed ? 17 : 0);
        assert(upgrade_manager_busy() == failed);
        upgrade_manager_stop();
        upgrade_task_record saved;
        assert(!upgrade_store_read_task(journal, &saved));
        assert(saved.session == 123 && saved.checked_boot[0] == (failed ? 0 : 2));
        assert(!upgrade_manager_start(&config));
        expect(failed ? UPGRADE_HEALTH_FAILED : UPGRADE_SUCCESS, failed ? 17 : 0);
        upgrade_manager_stop();
        assert(boot_checks == failed+1);
    }
}

int main(void)
{
    bit_restart();
    char base[] = "/tmp/zmht-restart-test.XXXXXX"; assert(mkdtemp(base));
    char stage[512], work[512], path[600];
    snprintf(stage, sizeof(stage), "%s/staging", base);
    snprintf(work, sizeof(work), "%s/job.restart", base); assert(!mkdir(work, 0700));
    upgrade_config config = {.staging_directory=stage, .backup_directory=base,
        .hold=hold, .release=release};
    config.device_id[0] = 1; config.boot_id[0] = 1;
    upgrade_task_record task = {.session=123, .owner=42, .type=4, .size=100,
        .received=100, .state=UPGRADE_PENDING_BOOT, .progress=10000, .attempt=1,
        .flags=UPGRADE_RECORD_DIRTY};
    task.device_id[0] = task.origin_boot[0] = task.task_id[0] = 1;
    assert(!upgrade_store_save_task(work, &task));
    assert(!upgrade_store_publish_latest(base, work));
    touch(work, "confirmed"); touch(work, "file-before");
    assert(!upgrade_manager_start(&config));
    expect(UPGRADE_PENDING_BOOT, 0);
    upgrade_manager_handle_command(42, 0x0200, NULL, 0, reply); assert(net_read_u32(reply+84) == 0);
    upgrade_manager_stop();
    /* A forged old session-only marker cannot turn a process restart into success. */
    config.boot_id[0] = 2; config.backup_persistent = 1;
    assert(!upgrade_manager_start(&config)); expect(UPGRADE_PENDING_BOOT, 0);
    struct statfs fs; assert(!statfs(base, &fs));
    upgrade_manager_handle_command(42, 0x0200, NULL, 0, reply);
    assert(net_read_u32(reply+84) == (fs.f_type == 0x01021994 || fs.f_type == 0x858458f6 ? 0U : 3U));
    upgrade_health_record health = {.session=task.session};
    memcpy(health.device_id, task.device_id, 16); memcpy(health.task_id, task.task_id, 16);
    memcpy(health.checked_boot, config.boot_id, 16);
    health.task_id[0] ^= 2;
    assert(!upgrade_store_write_health(work, &health));
    expect(UPGRADE_HEALTH_FAILED, UPGRADE_ERROR_RECORD); assert(upgrade_manager_busy());
    health.task_id[0] ^= 2; health.result = 1; health.error = 17;
    assert(!upgrade_store_write_health(work, &health)); expect(UPGRADE_HEALTH_FAILED, 17);
    snprintf(path, sizeof(path), "%s/file-before", work); assert(!access(path, F_OK));
    assert(held == 1); upgrade_manager_stop();
    assert(!upgrade_manager_start(&config)); expect(UPGRADE_HEALTH_FAILED, 17);
    health.result = health.error = 0;
    assert(!upgrade_store_write_health(work, &health)); expect(UPGRADE_SUCCESS, 0);
    assert(!upgrade_manager_busy()); assert(released == 2);
    upgrade_manager_stop(); config.boot_id[0] = 3;
    assert(!upgrade_manager_start(&config)); expect(UPGRADE_SUCCESS, 0); upgrade_manager_stop();
    /* A SUCCESS task without its independently durable health record is not trusted. */
    snprintf(path, sizeof(path), "%s/health.record", work); assert(!unlink(path));
    assert(!upgrade_manager_start(&config)); expect(UPGRADE_HEALTH_FAILED, UPGRADE_ERROR_RECORD);
    upgrade_manager_stop();

    for (unsigned state = UPGRADE_RECEIVING; state <= UPGRADE_RESTORING; ++state) {
        task.state = state; task.flags = state >= UPGRADE_BACKING_UP ? UPGRADE_RECORD_DIRTY : 0;
        assert(!upgrade_store_save_task(work, &task));
        assert(!upgrade_manager_start(&config));
        expect(state <= UPGRADE_READY ? UPGRADE_FAILED_UNCHANGED : UPGRADE_FAILED_UNRECOVERED,
               state <= UPGRADE_READY ? 18 : 15);
        assert(upgrade_manager_busy() == (state >= UPGRADE_BACKING_UP));
        upgrade_manager_stop();
    }
    task.state = UPGRADE_PENDING_BOOT; task.flags = UPGRADE_RECORD_DIRTY;
    task.device_id[0] = 2; assert(!upgrade_store_save_task(work, &task));
    assert(!upgrade_manager_start(&config)); expect(UPGRADE_FAILED_UNRECOVERED, UPGRADE_ERROR_RECORD);
    assert(upgrade_manager_busy()); upgrade_manager_stop();
    task.device_id[0] = 1; assert(!upgrade_store_save_task(work, &task));
    snprintf(path, sizeof(path), "%s/task.record", work);
    int fd = open(path, O_WRONLY); assert(fd >= 0);
    assert(pwrite(fd, "X", 1, 20) == 1); close(fd);
    assert(!upgrade_manager_start(&config)); expect(UPGRADE_FAILED_UNRECOVERED, UPGRADE_ERROR_RECORD);
    upgrade_manager_handle_command(42, 0x0200, NULL, 0, reply); assert(net_read_u32(reply+84) == 0);
    upgrade_manager_stop();
    assert(!upgrade_store_save_task(work, &task));
    assert(!truncate(path, 20));
    upgrade_task_record readback; assert(upgrade_store_read_task(work, &readback) == -1);
    assert(upgrade_store_publish_latest(base, "/tmp/job.outside") == -1);

    /* A memory-backed directory never advertises cross-boot support, even if opted in. */
    char memory[] = "/dev/shm/zmht-restart-test.XXXXXX";
    if (access("/dev/shm", W_OK) == 0) {
        assert(mkdtemp(memory)); config.backup_directory = memory; config.backup_persistent = 1;
        assert(!upgrade_manager_start(&config));
        upgrade_manager_handle_command(42, 0x0200, NULL, 0, reply); assert(net_read_u32(reply+84) == 0);
        upgrade_manager_stop(); assert(!rmdir(memory));
    }
    puts("restart records, health failure, replay, corruption, identity and volatile capabilities passed");
}
