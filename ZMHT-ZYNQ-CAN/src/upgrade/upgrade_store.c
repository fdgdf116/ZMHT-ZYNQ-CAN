/*
 * 升级记录存储：版本化编解码、CRC检查、临时文件替换及目录同步。
 * Record storage: versioned encoding, CRC, file replacement and directory sync.
 * 仅持久化事实，不将记录存在或网络恢复视为升级成功。
 * Persist facts; record presence or network recovery alone is not success.
 */
#include "upgrade_store.h"
#include "upgrade_manager.h"
#include "network/net_protocol.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define TASK_MAGIC 0x5a555047U
#define HEALTH_MAGIC 0x5a484c54U

static int path_join(char *out, size_t capacity, const char *base, const char *name)
{
    size_t a = strlen(base), b = strlen(name);
    if (a+b+2 > capacity) { errno = ENAMETOOLONG; return -1; }
    memcpy(out, base, a); out[a] = '/'; memcpy(out+a+1, name, b+1);
    return 0;
}

static int directory_open(const char *path)
{
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) || st.st_uid != geteuid() || (st.st_mode & 0022)) {
        close(fd); errno = EPERM; return -1;
    }
    return fd;
}

static int read_file(const char *directory, const char *name, void *out,
                      size_t capacity, size_t *length)
{
    int dir = directory_open(directory);
    if (dir < 0) return -1;
    int fd = openat(dir, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    int saved = errno; close(dir); errno = saved;
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
        (st.st_mode & 0022) || st.st_size < 0 || (uint64_t)st.st_size > capacity) {
        close(fd); errno = EBADMSG; return -1;
    }
    size_t used = 0;
    while (used < (size_t)st.st_size) {
        ssize_t n = read(fd, (uint8_t *)out+used, (size_t)st.st_size-used);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { close(fd); errno = EBADMSG; return -1; }
        used += (size_t)n;
    }
    close(fd); *length = used;
    return 0;
}

static int write_atomic(const char *directory, const char *name,
                         const void *data, size_t length)
{
    int dir = directory_open(directory);
    if (dir < 0) return -1;
    char temp[PATH_MAX];
    if (path_join(temp, sizeof(temp), directory, ".record.XXXXXX")) { close(dir); return -1; }
    int fd = mkostemp(temp, O_CLOEXEC);
    if (fd < 0) { close(dir); return -1; }
    const uint8_t *p = data;
    size_t used = 0;
    int ok = 1;
    while (used < length) {
        ssize_t n = write(fd, p+used, length-used);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { ok = 0; break; }
        used += (size_t)n;
    }
    if (ok && fsync(fd)) ok = 0;
    int saved = errno;
    if (close(fd) && ok) { ok = 0; saved = errno; }
    errno = saved;
    const char *leaf = strrchr(temp, '/')+1;
    if (ok && renameat(dir, leaf, dir, name)) ok = 0;
    if (ok && fsync(dir)) ok = 0;
    saved = errno;
    if (!ok) unlinkat(dir, leaf, 0);
    close(dir); errno = saved;
    return ok ? 0 : -1;
}

int upgrade_store_probe(const char *directory)
{
    static const char value[] = "upgrade-store-v1\n";
    if (write_atomic(directory, ".storage-probe", value, sizeof(value)-1)) return -1;
    int fd = directory_open(directory);
    if (fd < 0) return -1;
    int ok = unlinkat(fd, ".storage-probe", 0) == 0 && fsync(fd) == 0;
    close(fd); return ok ? 0 : -1;
}

int upgrade_store_random_id(uint8_t id[16])
{
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    size_t used = 0;
    while (used < 16) {
        ssize_t n = read(fd, id+used, 16-used);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { close(fd); return -1; }
        used += (size_t)n;
    }
    close(fd); return 0;
}

static int nonzero(const uint8_t *bytes, size_t count)
{
    uint8_t value = 0;
    for (size_t i = 0; i < count; ++i) value |= bytes[i];
    return value != 0;
}

static int task_valid(const upgrade_task_record *r)
{
    return r->session && r->type >= 1 && r->type <= 5 && r->size &&
           r->size <= UPGRADE_MAX_FILE_SIZE && r->received <= r->size &&
           r->state >= UPGRADE_RECEIVING && r->state <= UPGRADE_HEALTH_FAILED && r->progress <= 10000 &&
           r->attempt <= 3 && !(r->flags & ~UPGRADE_RECORD_DIRTY) &&
           nonzero(r->device_id, 16) && nonzero(r->origin_boot, 16) && nonzero(r->task_id, 16);
}

int upgrade_store_save_task(const char *work, const upgrade_task_record *r)
{
    if (!task_valid(r)) { errno = EINVAL; return -1; }
    uint8_t bytes[UPGRADE_TASK_RECORD_SIZE] = {0};
    net_write_u32(bytes, TASK_MAGIC); net_write_u32(bytes+4, 1);
    net_write_u32(bytes+8, sizeof(bytes));
    uint32_t fields[] = {r->session, r->owner, r->type, r->size, r->received,
                         r->state, r->progress, r->attempt, r->error};
    for (unsigned i = 0; i < 9; ++i) net_write_u32(bytes+12+4*i, fields[i]);
    memcpy(bytes+48, r->device_id, 16); memcpy(bytes+64, r->origin_boot, 16);
    memcpy(bytes+80, r->digest, 32); memcpy(bytes+112, r->task_id, 16);
    net_write_u32(bytes+128, r->flags); memcpy(bytes+132, r->checked_boot, 16);
    net_write_u32(bytes+148, net_crc32(bytes, 148));
    return write_atomic(work, "task.record", bytes, sizeof(bytes));
}

int upgrade_store_read_task(const char *work, upgrade_task_record *r)
{
    uint8_t bytes[UPGRADE_TASK_RECORD_SIZE]; size_t length;
    if (read_file(work, "task.record", bytes, sizeof(bytes), &length)) return -1;
    if (length != sizeof(bytes) || net_read_u32(bytes) != TASK_MAGIC ||
        net_read_u32(bytes+4) != 1 || net_read_u32(bytes+8) != sizeof(bytes) ||
        net_read_u32(bytes+148) != net_crc32(bytes, 148)) { errno = EBADMSG; return -1; }
    *r = (upgrade_task_record){
        .session=net_read_u32(bytes+12), .owner=net_read_u32(bytes+16),
        .type=net_read_u32(bytes+20), .size=net_read_u32(bytes+24),
        .received=net_read_u32(bytes+28), .state=net_read_u32(bytes+32),
        .progress=net_read_u32(bytes+36), .attempt=net_read_u32(bytes+40),
        .error=net_read_u32(bytes+44), .flags=net_read_u32(bytes+128)
    };
    memcpy(r->device_id, bytes+48, 16); memcpy(r->origin_boot, bytes+64, 16);
    memcpy(r->digest, bytes+80, 32); memcpy(r->task_id, bytes+112, 16);
    memcpy(r->checked_boot, bytes+132, 16);
    if (!task_valid(r)) { errno = EBADMSG; return -1; }
    return 0;
}

static int work_path_valid(const char *directory, const char *work)
{
    size_t prefix = strlen(directory);
    return !strncmp(work, directory, prefix) && !strncmp(work+prefix, "/job.", 5) &&
           work[prefix+5] && !strchr(work+prefix+1, '/') &&
           !strstr(work+prefix+1, "..") && !strchr(work, '\n');
}

int upgrade_store_publish_latest(const char *directory, const char *work)
{
    if (!work_path_valid(directory, work)) { errno = EINVAL; return -1; }
    return write_atomic(directory, "latest", work, strlen(work));
}

int upgrade_store_read_latest(const char *directory, char *work, size_t capacity,
                              upgrade_task_record *record)
{
    size_t length;
    if (!capacity) { errno = EINVAL; return -1; }
    if (read_file(directory, "latest", work, capacity-1, &length)) return errno == ENOENT ? 1 : -1;
    if (!length || memchr(work, 0, length)) { errno = EBADMSG; return -1; }
    work[length] = 0;
    if (length && work[length-1] == '\n') work[--length] = 0;
    if (!work_path_valid(directory, work)) { errno = EBADMSG; return -1; }
    return upgrade_store_read_task(work, record);
}

int upgrade_store_write_health(const char *work, const upgrade_health_record *r)
{
    if (!r->session || r->result > 1 || r->error != (r->result ? 17U : 0U) ||
        !nonzero(r->task_id, 16) || !nonzero(r->device_id, 16) || !nonzero(r->checked_boot, 16)) {
        errno = EINVAL; return -1;
    }
    uint8_t bytes[UPGRADE_HEALTH_RECORD_SIZE] = {0};
    net_write_u32(bytes, HEALTH_MAGIC); net_write_u32(bytes+4, 1);
    net_write_u32(bytes+8, sizeof(bytes)); net_write_u32(bytes+12, r->session);
    memcpy(bytes+16, r->task_id, 16); memcpy(bytes+32, r->device_id, 16);
    memcpy(bytes+48, r->checked_boot, 16); net_write_u32(bytes+64, r->result);
    net_write_u32(bytes+68, r->error); net_write_u32(bytes+72, net_crc32(bytes, 72));
    return write_atomic(work, "health.record", bytes, sizeof(bytes));
}

int upgrade_store_read_health(const char *work, upgrade_health_record *r)
{
    uint8_t bytes[UPGRADE_HEALTH_RECORD_SIZE]; size_t length;
    if (read_file(work, "health.record", bytes, sizeof(bytes), &length)) return -1;
    if (length != sizeof(bytes) || net_read_u32(bytes) != HEALTH_MAGIC ||
        net_read_u32(bytes+4) != 1 || net_read_u32(bytes+8) != sizeof(bytes) ||
        net_read_u32(bytes+72) != net_crc32(bytes, 72)) { errno = EBADMSG; return -1; }
    memset(r, 0, sizeof(*r)); r->session = net_read_u32(bytes+12);
    memcpy(r->task_id, bytes+16, 16); memcpy(r->device_id, bytes+32, 16);
    memcpy(r->checked_boot, bytes+48, 16); r->result = net_read_u32(bytes+64);
    r->error = net_read_u32(bytes+68);
    if (!r->session || r->result > 1 || r->error != (r->result ? 17U : 0U)) { errno = EBADMSG; return -1; }
    return 0;
}

int upgrade_store_health_matches(const upgrade_task_record *t, const upgrade_health_record *h)
{
    return t->session == h->session && !memcmp(t->task_id, h->task_id, 16) &&
           !memcmp(t->device_id, h->device_id, 16) && nonzero(h->checked_boot, 16) &&
           memcmp(t->origin_boot, h->checked_boot, 16) != 0;
}

int upgrade_store_cleanup_backups(const char *work)
{
    static const char *files[] = {"partition-before.bin", "environment-before.bin",
        "file-before", "readback.bin", "environment-after.bin"};
    int fd = directory_open(work);
    if (fd < 0) return -1;
    int ok = 1;
    for (unsigned i = 0; i < sizeof(files)/sizeof(files[0]); ++i)
        if (unlinkat(fd, files[i], 0) && errno != ENOENT) ok = 0;
    if (fsync(fd)) ok = 0;
    close(fd); return ok ? 0 : -1;
}
