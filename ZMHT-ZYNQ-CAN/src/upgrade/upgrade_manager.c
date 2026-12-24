/*
 * 升级任务管理：串行维护会话、接收进度、工作线程和健康确认状态。
 * Upgrade manager: serialize session, receive progress, work and health state.
 * 命令受理与任务成功分开，网络断开不取消已受理的擦写操作。
 * Acceptance is not success; disconnect does not cancel accepted flash work.
 */
#include "upgrade_manager.h"
#include "upgrade_store.h"
#include "upgrade_io.h"
#include "network/net_protocol.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/statfs.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;
typedef struct {
    uint32_t session, owner, type, size, received, state, progress, attempt, error;
    uint8_t digest[32], origin_boot[16], task_id[16], checked_boot[16];
    uint32_t flags;
    int bit_started;
    char input[PATH_MAX], work[PATH_MAX];
    time_t activity;
} upgrade_job;
static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wake = PTHREAD_COND_INITIALIZER;
static pthread_t worker;
static upgrade_config settings;
static char staging[PATH_MAX-32], backup[PATH_MAX-32];
static upgrade_job job;
static int initialized, stopping, operation, worker_active, cancel_pending, prepared;
static int persistence_ok, storage_fault, reboot_authorized;
static uint32_t next_session;
static int bit_store_ready, bit_paused;
enum { VALIDATE = 1, APPLY, REBOOT, CHECK_BIT_BOOT };

static int managed_bit(void)
{
    return settings.pause_bit && job.type == 1;
}

static int write_bytes(int fd, const void *data, size_t length)
{
    const uint8_t *p = data;
    while (length) {
        ssize_t n = write(fd, p, length);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        length -= (size_t)n; p += n;
    }
    return 0;
}

static int ensure_directory(const char *path)
{
    struct stat st;
    if (mkdir(path, 0700) != 0 && errno != EEXIST) return -1;
    if (lstat(path, &st) || !S_ISDIR(st.st_mode) || st.st_uid != geteuid() ||
        (st.st_mode & 0022)) return -1;
    return 0;
}

static upgrade_task_record job_record(void)
{
    upgrade_task_record r = {
        .session=job.session, .owner=job.owner, .type=job.type, .size=job.size,
        .received=job.received, .state=job.state, .progress=job.progress,
        .attempt=job.attempt, .error=job.error, .flags=job.flags
    };
    memcpy(r.device_id, settings.device_id, 16);
    memcpy(r.origin_boot, job.origin_boot, 16); memcpy(r.digest, job.digest, 32);
    memcpy(r.task_id, job.task_id, 16); memcpy(r.checked_boot, job.checked_boot, 16);
    return r;
}

static int persist_locked(void)
{
    if (!job.session) return 0;
    upgrade_task_record record = job_record();
    /* Only a small task record goes to JFFS2. Never copy the partition there. */
    int mirror = job.bit_started && managed_bit();
    if ((job.work[0] && upgrade_store_save_task(job.work, &record)) ||
        (mirror && (!bit_store_ready || upgrade_store_save_task(settings.bit_directory, &record)))) {
        storage_fault = 1;
        return -1;
    }
    return 0;
}

static void hold_business_locked(void)
{
    if (prepared) return;
    if (settings.hold) settings.hold(settings.context);
    else if (settings.prepare) settings.prepare(settings.context);
    prepared = 1;
}

static void health_failure_locked(uint32_t error)
{
    if (job.state != UPGRADE_HEALTH_FAILED || job.error != error) {
        job.state = UPGRADE_HEALTH_FAILED; job.error = error;
        job.flags |= UPGRADE_RECORD_DIRTY;
        persist_locked();
    }
    hold_business_locked();
}

static void check_confirmation_locked(void)
{
    if (managed_bit()) return;
    if (!job.work[0] || (job.state != UPGRADE_PENDING_BOOT &&
        job.state != UPGRADE_SUCCESS && job.state != UPGRADE_HEALTH_FAILED)) return;
    /* Restarting the application in the original boot cannot confirm firmware. */
    if (!memcmp(settings.boot_id, job.origin_boot, 16)) {
        if (job.state == UPGRADE_SUCCESS) health_failure_locked(UPGRADE_ERROR_RECORD);
        return;
    }
    upgrade_task_record task = job_record();
    upgrade_health_record health;
    if (upgrade_store_read_health(job.work, &health)) {
        if (errno != ENOENT || job.state == UPGRADE_SUCCESS)
            health_failure_locked(UPGRADE_ERROR_RECORD);
        return;
    }
    if (!upgrade_store_health_matches(&task, &health)) {
        health_failure_locked(UPGRADE_ERROR_RECORD);
        return;
    }
    if (health.result) {
        health_failure_locked(17);
        return;
    }
    if (job.state != UPGRADE_SUCCESS || memcmp(job.checked_boot, health.checked_boot, 16)) {
        job.state = UPGRADE_SUCCESS; job.error = 0; job.progress = 10000;
        job.flags &= ~UPGRADE_RECORD_DIRTY;
        memcpy(job.checked_boot, health.checked_boot, 16);
        persist_locked();
    }
    if (prepared) {
        if (settings.release) settings.release(settings.context);
        prepared = 0;
    }
}

static void load_latest_locked(void)
{
    upgrade_task_record r;
    char work[PATH_MAX];
    int result = upgrade_store_read_latest(backup, work, sizeof(work), &r);
    if (result == 1 && bit_store_ready) {
        work[0] = 0;
        result = upgrade_store_read_task(settings.bit_directory, &r);
        if (result && errno == ENOENT) return;
        if (!result && r.type != 1) result = -1;
    }
    if (result == 1) return;
    if (result < 0 || memcmp(r.device_id, settings.device_id, 16)) {
        job.state = UPGRADE_FAILED_UNRECOVERED; job.error = UPGRADE_ERROR_RECORD;
        storage_fault = 1;
        return;
    }
    job.session = r.session; job.owner = r.owner; job.type = r.type; job.size = r.size;
    job.bit_started = managed_bit() && r.state >= UPGRADE_BACKING_UP;
    job.received = r.received; job.state = r.state; job.progress = r.progress;
    job.attempt = r.attempt; job.error = r.error; job.flags = r.flags;
    memcpy(job.origin_boot, r.origin_boot, 16); memcpy(job.digest, r.digest, 32);
    memcpy(job.task_id, r.task_id, 16); memcpy(job.checked_boot, r.checked_boot, 16);
    snprintf(job.work, sizeof(job.work), "%s", work);
    if (job.state >= UPGRADE_RECEIVING && job.state <= UPGRADE_READY) {
        job.state = UPGRADE_FAILED_UNCHANGED; job.error = 18;
        job.flags = 0; persist_locked();
    } else if (job.state >= UPGRADE_BACKING_UP && job.state <= UPGRADE_RESTORING) {
        job.state = UPGRADE_FAILED_UNRECOVERED; job.error = 15;
        job.flags |= UPGRADE_RECORD_DIRTY; persist_locked();
    }
    if (managed_bit() && job.state == UPGRADE_PENDING_BOOT) {
        if (memcmp(settings.boot_id, job.origin_boot, 16)) operation = CHECK_BIT_BOOT;
        else hold_business_locked();
    }
    check_confirmation_locked();
}

static int file_matches_digest(const char *path, const uint8_t digest[32])
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return 0;
    uint8_t actual[32];
    int valid = !upgrade_hash_fd(fd, actual) && !memcmp(actual, digest, 32);
    close(fd); return valid;
}

static int input_format_valid(void)
{
    uint8_t h[512];
    int fd = open(job.input, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return 0;
    ssize_t n = read(fd, h, sizeof(h)); close(fd);
    if (n < 4) return 0;
    if (job.type == 1) {
        const uint8_t magic[] = {0,9,15,240,15,240,15,240,15,240,0,0,1};
        if (n < 13 || memcmp(h, magic, 13)) return 0;
        size_t offset = 13;
        for (uint8_t tag = 'a'; tag <= 'd'; ++tag) {
            if (offset+3 > (size_t)n || h[offset++] != tag) return 0;
            size_t size = net_read_u16(h+offset); offset += 2;
            if (size > (size_t)n-offset) return 0;
            if (tag == 'b' && (size < 5 || memcmp(h+offset, "7z045", 5))) return 0;
            offset += size;
        }
        if (offset+5 > (size_t)n || h[offset++] != 'e') return 0;
        uint32_t data_size = net_read_u32(h+offset); offset += 4;
        return data_size && job.size == offset+data_size;
    }
    if (job.type == 2) {
        if (n < 40 || net_read_u32(h) != 0xd00dfeedU ||
            net_read_u32(h+4) > job.size || net_read_u32(h+4) < 40) return 0;
        /* Use the deployed U-Boot tool to validate FIT structure. */
        posix_spawn_file_actions_t actions;
        posix_spawn_file_actions_init(&actions);
        posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
        posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
        char *args[] = {"dumpimage", "-l", job.input, NULL};
        pid_t child;
        int ret = posix_spawnp(&child, args[0], &actions, NULL, args, environ);
        posix_spawn_file_actions_destroy(&actions);
        if (ret) return 0;
        int status;
        while (waitpid(child, &status, 0) < 0) if (errno != EINTR) return 0;
        return WIFEXITED(status) && WEXITSTATUS(status) == 0;
    }
    if (job.type == 3) return n >= 20 && !memcmp(h, "\177ELF\1\1", 6) &&
                               h[18] == 40 && h[19] == 0;
    return h[0] == '#' && h[1] == '!';
}

static int backend_progress(void *context, uint32_t state, uint32_t progress,
    uint32_t attempt, uint32_t error)
{
    (void)context;
    if (progress > 10000 || attempt > 3 || state < UPGRADE_BACKING_UP ||
        state > UPGRADE_FAILED_UNCHANGED || state == UPGRADE_SUCCESS || state == UPGRADE_CANCELLED) return -1;
    pthread_mutex_lock(&mutex);
    job.state = state; job.progress = progress; job.attempt = attempt; job.error = error;
    if (state == UPGRADE_FAILED_UNCHANGED || state == UPGRADE_FAILED_RESTORED)
        job.flags &= ~UPGRADE_RECORD_DIRTY;
    int result = persist_locked();
    if (result && state == UPGRADE_PENDING_BOOT) {
        /* The backend still has to restore the old image. Never show a
         * rebootable state if the confirmation record could not be saved. */
        job.state = UPGRADE_RESTORING;
        job.error = UPGRADE_ERROR_STORAGE;
    }
    pthread_mutex_unlock(&mutex);
    return result;
}

static void run_backend(void)
{
    upgrade_request request = {.type=job.type, .size=job.size, .input=job.input, .work=job.work};
    memcpy(request.digest, job.digest, 32);
    int result = settings.apply(&request, backend_progress, NULL);
    pthread_mutex_lock(&mutex);
    int terminal = job.state == UPGRADE_PENDING_BOOT || job.state == UPGRADE_FAILED_RESTORED ||
        job.state == UPGRADE_FAILED_UNRECOVERED || job.state == UPGRADE_FAILED_UNCHANGED;
    if (!terminal || (result && job.state == UPGRADE_PENDING_BOOT)) {
        job.state = UPGRADE_FAILED_UNRECOVERED; job.error = 20; persist_locked();
    }
    pthread_mutex_unlock(&mutex);
}

static void discard_input_locked(void)
{
    if (job.input[0]) { unlink(job.input); job.input[0] = 0; }
}

/* A reconnect can resume only while the acknowledged bytes still exist.
 * Never report a stale READY after temporary storage has been cleared. */
static void check_input_locked(void)
{
    if (job.state != UPGRADE_RECEIVING && job.state != UPGRADE_READY) return;
    struct stat st;
    if (!lstat(job.input, &st) && S_ISREG(st.st_mode) && st.st_size == job.received) return;
    job.state = UPGRADE_FAILED_UNCHANGED;
    job.error = 18;
    discard_input_locked();
    persist_locked();
}

static void *upgrade_worker_run(void *unused)
{
    (void)unused;
    pthread_mutex_lock(&mutex);
    for (;;) {
        while (!operation && !stopping) {
            struct timespec timeout;
            clock_gettime(CLOCK_REALTIME, &timeout); ++timeout.tv_sec;
            pthread_cond_timedwait(&wake, &mutex, &timeout);
            check_confirmation_locked();
            if (job.state == UPGRADE_RECEIVING && time(NULL) - job.activity >= 120) {
                job.state = UPGRADE_FAILED_UNCHANGED; job.error = 18;
                discard_input_locked(); persist_locked();
            }
        }
        if (stopping && !operation) break;
        int action = operation; operation = 0; worker_active = 1;
        pthread_mutex_unlock(&mutex);
        if (action == VALIDATE) {
            int valid = file_matches_digest(job.input, job.digest);
            int format = valid && input_format_valid();
            pthread_mutex_lock(&mutex);
            job.state = cancel_pending ? UPGRADE_CANCELLED :
                        format ? UPGRADE_READY : UPGRADE_FAILED_UNCHANGED;
            job.error = cancel_pending ? 19 : !valid ? 7 : !format ? 8 : 0;
            job.progress = 10000;
            if (job.state != UPGRADE_READY) discard_input_locked();
            cancel_pending = 0; persist_locked();
            pthread_mutex_unlock(&mutex);
        } else if (action == APPLY) {
            /* No manager mutex while the supervisor drains hardware. Status
             * queries and duplicate APPLY stay responsive throughout. */
            if (managed_bit() && settings.pause_bit()) {
                backend_progress(NULL, UPGRADE_FAILED_UNCHANGED, 0, 0, 16);
            } else {
                pthread_mutex_lock(&mutex);
                bit_paused = managed_bit();
                pthread_mutex_unlock(&mutex);
                run_backend();
            }
            pthread_mutex_lock(&mutex);
            /* Keep the business gate closed until reboot or explicit recovery. */
            if (job.state == UPGRADE_FAILED_UNCHANGED || job.state == UPGRADE_FAILED_RESTORED) {
                bit_paused = 0;
                if (prepared && settings.release) settings.release(settings.context);
                prepared = 0;
            }
            discard_input_locked();
            pthread_mutex_unlock(&mutex);
        } else if (action == CHECK_BIT_BOOT) {
            int ok = settings.check_bit_boot && !settings.check_bit_boot(job.size, job.digest);
            pthread_mutex_lock(&mutex);
            if (!ok) health_failure_locked(17);
            else {
                job.state = UPGRADE_SUCCESS;
                job.flags = 0;
                job.progress = 10000;
                job.error = 0;
                memcpy(job.checked_boot, settings.boot_id, 16);
                if (persist_locked()) health_failure_locked(UPGRADE_ERROR_STORAGE);
            }
            pthread_mutex_unlock(&mutex);
        } else if (action == REBOOT) {
            sleep(1);
            char *args[] = {"/sbin/reboot", NULL};
            pid_t child;
            int status = 0;
            pid_t waited = -1;
            sync();
            if (!posix_spawn(&child, args[0], NULL, NULL, args, environ)) {
                do { waited = waitpid(child, &status, 0); } while (waited < 0 && errno == EINTR);
            }
            if (waited < 0 || !WIFEXITED(status) || WEXITSTATUS(status)) {
                fprintf(stderr, "[upgrade] reboot command failed, still pending boot\n");
                pthread_mutex_lock(&mutex);
                job.error = 20;
                pthread_mutex_unlock(&mutex);
            }
        }
        pthread_mutex_lock(&mutex); worker_active = 0;
    }
    pthread_mutex_unlock(&mutex);
    return NULL;
}

int upgrade_manager_start(const upgrade_config *config)
{
    if (!config || initialized || !config->staging_directory || !config->backup_directory) return -1;
    if (strlen(config->staging_directory) > sizeof(staging)-32 ||
        strlen(config->backup_directory) > sizeof(backup)-32) return -1;
    if (snprintf(staging, sizeof(staging), "%s", config->staging_directory) >= (int)sizeof(staging) ||
        snprintf(backup, sizeof(backup), "%s", config->backup_directory) >= (int)sizeof(backup)) return -1;
    if (ensure_directory(staging) || ensure_directory(backup)) return -1;
    settings = *config; memset(&job, 0, sizeof(job));
    if (!settings.apply) settings.apply = upgrade_backend_apply;
    stopping = operation = worker_active = cancel_pending = prepared = reboot_authorized = 0;
    struct statfs fs;
    persistence_ok = config->backup_persistent && !statfs(backup, &fs) &&
                     fs.f_type != 0x01021994 && fs.f_type != 0x858458f6;
    storage_fault = upgrade_store_probe(backup) != 0;
    bit_paused = 0;
    bit_store_ready = config->pause_bit && config->bit_directory &&
        !ensure_directory(config->bit_directory);
    next_session = net_read_u32(config->boot_id) ^ (uint32_t)time(NULL);
    load_latest_locked();
    if (job.session == next_session) ++next_session;
    if (job.state == UPGRADE_FAILED_UNRECOVERED || job.state == UPGRADE_HEALTH_FAILED)
        hold_business_locked();
    initialized = 1;
    if (pthread_create(&worker, NULL, upgrade_worker_run, NULL)) { initialized = 0; return -1; }
    return 0;
}

void upgrade_manager_stop(void)
{
    if (!initialized) return;
    pthread_mutex_lock(&mutex); stopping = 1; pthread_cond_signal(&wake); pthread_mutex_unlock(&mutex);
    pthread_join(worker, NULL);
    pthread_mutex_lock(&mutex);
    discard_input_locked();
    if (prepared && settings.release) settings.release(settings.context);
    prepared = 0; initialized = 0;
    pthread_mutex_unlock(&mutex);
}

int upgrade_manager_busy(void)
{
    pthread_mutex_lock(&mutex);
    int busy = initialized && prepared;
    pthread_mutex_unlock(&mutex);
    return busy;
}

uint32_t upgrade_manager_state(void)
{
    pthread_mutex_lock(&mutex);
    if (initialized) check_confirmation_locked();
    uint32_t state = job.state; pthread_mutex_unlock(&mutex);
    return state;
}

static uint32_t receive_chunk_locked(const uint8_t *p, size_t length)
{
    if (job.state != UPGRADE_RECEIVING) return 3;
    if (length < 16) return 5;
    uint32_t offset = net_read_u32(p+4), count = net_read_u32(p+8);
    if (!count || count > UPGRADE_CHUNK_SIZE || length != 16U + count ||
        offset > job.size || count > job.size-offset || offset > job.received ||
        offset % UPGRADE_CHUNK_SIZE || count != (job.size-offset < UPGRADE_CHUNK_SIZE ?
        job.size-offset : UPGRADE_CHUNK_SIZE)) return 5;
    if (net_crc32(p+16, count) != net_read_u32(p+12)) return 6;
    int fd = open(job.input, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return 20;
    uint32_t error = 0;
    if (offset < job.received) {
        uint8_t previous[UPGRADE_CHUNK_SIZE];
        if (count > job.received-offset || pread(fd, previous, count, offset) != (ssize_t)count ||
            memcmp(previous, p+16, count)) error = 5;
    } else {
        if (lseek(fd, offset, SEEK_SET) < 0 || write_bytes(fd, p+16, count)) error = 20;
        else job.received += count;
    }
    close(fd); job.activity = time(NULL);
    job.progress = (uint32_t)((uint64_t)job.received * 10000 / job.size);
    return error;
}

size_t upgrade_manager_handle_command(uint32_t peer, uint16_t command, const uint8_t *p,
                                      size_t length, uint8_t reply[UPGRADE_CAPABILITY_SIZE])
{
    uint32_t error = 0, result = 0;
    pthread_mutex_lock(&mutex);
    if (initialized) check_confirmation_locked();
    if (initialized && (command == 0x0205 || command == 0x0204 || command == 0x0203))
        check_input_locked();
    if (!initialized) error = 20;
    else if (command < UPGRADE_FIRST_COMMAND || command > UPGRADE_LAST_COMMAND) error = 4;
    else if (storage_fault && (command == 0x0201 || command == 0x0204 || command == 0x0207))
        error = UPGRADE_ERROR_STORAGE;
    else if (command == 0x0200) { if (length) error = 5; }
    else if (command == 0x0201) {
        if (length != 44) error = 5;
        else if (prepared || worker_active || operation || job.state == UPGRADE_HEALTH_FAILED ||
                 (job.state >= UPGRADE_RECEIVING && job.state <= UPGRADE_PENDING_BOOT)) error = 1;
        else if (net_read_u32(p) < 1 || net_read_u32(p) > 5) error = 4;
        else if (!net_read_u32(p+4) || net_read_u32(p+4) > UPGRADE_MAX_FILE_SIZE || net_read_u32(p+8) != UPGRADE_CHUNK_SIZE) error = 5;
        else {
            struct statvfs space;
            if (statvfs(staging, &space) || (uint64_t)space.f_bavail * space.f_frsize < net_read_u32(p+4) + 2ULL*1024*1024) error = 9;
            else {
                discard_input_locked(); memset(&job, 0, sizeof(job));
                if (++next_session == 0) ++next_session;
                job.session = next_session; job.owner = peer; job.type = net_read_u32(p);
                job.size = net_read_u32(p+4); memcpy(job.digest, p+12, 32);
                memcpy(job.origin_boot, settings.boot_id, 16);
                if (upgrade_store_random_id(job.task_id)) error = UPGRADE_ERROR_STORAGE;
                snprintf(job.input, sizeof(job.input), "%s/input.XXXXXX", staging);
                snprintf(job.work, sizeof(job.work), "%s/job.XXXXXX", backup);
                int fd = mkostemp(job.input, O_CLOEXEC);
                if (fd < 0 || !mkdtemp(job.work)) { error = 9; discard_input_locked(); job.work[0] = 0; }
                if (fd >= 0) close(fd);
                job.state = error ? UPGRADE_FAILED_UNCHANGED : UPGRADE_RECEIVING;
                job.activity = time(NULL);
                if (!error && (persist_locked() || upgrade_store_publish_latest(backup, job.work))) {
                    error = UPGRADE_ERROR_STORAGE; storage_fault = 1; job.error = error; job.state = UPGRADE_FAILED_UNCHANGED;
                    discard_input_locked(); persist_locked();
                }
            }
        }
    } else if (length < 4 || (command != 0x0202 && length != 4)) error = 5;
    else if ((!job.session && command != 0x0205) ||
             (net_read_u32(p) != job.session && !(command == 0x0205 && net_read_u32(p) == 0)) ||
             (job.session && job.owner != peer && command != 0x0205)) error = 2;
    else if (command == 0x0202) error = receive_chunk_locked(p, length);
    else if (command == 0x0203) {
        if (job.state == UPGRADE_VALIDATING) result = 1;
        else if (job.state == UPGRADE_READY) result = 0;
        else if (job.state != UPGRADE_RECEIVING || job.received != job.size) error = 3;
        else { job.state = UPGRADE_VALIDATING; job.progress = 0; operation = VALIDATE; result = 1; pthread_cond_signal(&wake); }
    } else if (command == 0x0204) {
        if ((prepared && job.state >= UPGRADE_BACKING_UP && job.state <= UPGRADE_RESTORING) ||
            job.state == UPGRADE_PENDING_BOOT) result = 1;
        else if (job.state == UPGRADE_SUCCESS || job.state == UPGRADE_FAILED_RESTORED ||
                 job.state == UPGRADE_FAILED_UNRECOVERED || job.state == UPGRADE_HEALTH_FAILED ||
                 (job.state == UPGRADE_FAILED_UNCHANGED && job.attempt)) result = 0;
        else if (job.state != UPGRADE_READY || worker_active) error = 3;
        else if (managed_bit() && !bit_store_ready) error = UPGRADE_ERROR_STORAGE;
        else if (!managed_bit() && settings.prepare && settings.prepare(settings.context)) error = 16;
        else {
            job.bit_started = managed_bit();
            prepared = 1; job.state = UPGRADE_BACKING_UP; job.progress = 0;
            job.flags |= UPGRADE_RECORD_DIRTY;
            /* Save destructive intent before the backend can erase anything. */
            if (persist_locked()) {
                error = UPGRADE_ERROR_STORAGE; job.state = UPGRADE_FAILED_UNCHANGED;
                job.flags = 0; job.error = error;
                if (settings.release) settings.release(settings.context);
                prepared = 0;
            } else { operation = APPLY; result = 1; pthread_cond_signal(&wake); }
        }
    } else if (command == 0x0206) {
        if (job.state == UPGRADE_VALIDATING) { cancel_pending = 1; result = 1; }
        else if (job.state == UPGRADE_RECEIVING || job.state == UPGRADE_READY) {
            job.state = UPGRADE_CANCELLED; job.error = 19; discard_input_locked(); persist_locked();
        } else error = 3;
    } else if (command == 0x0207) {
        if (job.state != UPGRADE_PENDING_BOOT || worker_active || operation ||
            (!settings.allow_reboot && !(managed_bit() && prepared && !memcmp(
                job.origin_boot, settings.boot_id, 16) && bit_paused))) error = 3;
        else { job.error = 0; reboot_authorized = 1; result = 1; }
    }
    if (error) result = 2;
    memset(reply, 0, UPGRADE_CAPABILITY_SIZE);
    uint32_t fields[] = {job.session, result, job.state, job.received, job.received,
                         job.progress, job.attempt, error ? error : job.error ? job.error : storage_fault ? UPGRADE_ERROR_STORAGE : 0, job.size};
    for (unsigned i = 0; i < 9; ++i) net_write_u32(reply+4*i, fields[i]);
    if (command == 0x0200) {
        net_write_u32(reply+36, 1); memcpy(reply+40, settings.device_id, 16);
        memcpy(reply+56, settings.boot_id, 16); net_write_u32(reply+72, initialized ? 0x1f : 0);
        net_write_u32(reply+76, UPGRADE_CHUNK_SIZE); net_write_u32(reply+80, UPGRADE_MAX_FILE_SIZE);
        /* The small BIT journal enables queries, never automatic rollback. */
        uint32_t features = persistence_ok ?
            UPGRADE_FEATURE_PERSISTENT | UPGRADE_FEATURE_RESTART_QUERY : 0;
        if (bit_store_ready) features |= UPGRADE_FEATURE_RESTART_QUERY;
        net_write_u32(reply+84, initialized && !storage_fault ? features : 0);
    }
    pthread_mutex_unlock(&mutex);
    return command == 0x0200 ? UPGRADE_CAPABILITY_SIZE : UPGRADE_REPLY_SIZE;
}

void upgrade_manager_reboot_after_reply(uint32_t peer)
{
    pthread_mutex_lock(&mutex);
    if (initialized && reboot_authorized && peer == job.owner && !worker_active && !operation) {
        reboot_authorized = 0; operation = REBOOT; pthread_cond_signal(&wake);
    }
    pthread_mutex_unlock(&mutex);
}
