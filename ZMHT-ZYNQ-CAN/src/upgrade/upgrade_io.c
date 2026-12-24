/*
 * 升级I/O实现：精确复制、比较、SHA及固定参数的系统工具调用。
 * Upgrade I/O implementation: exact copy/compare, SHA and fixed-argv tool calls.
 * 不关闭调用方传入的描述符，不将网络输入拼接为shell命令。
 * Do not close borrowed descriptors or interpolate network input into a shell.
 */
#include "upgrade_io.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/statvfs.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

int upgrade_tool_available(const char *name)
{
    const char *environment = getenv("PATH");
    char *paths = strdup(environment ? environment : "/usr/sbin:/usr/bin:/sbin:/bin");
    if (!paths) return 0;
    char *cursor = paths, *part;
    int found = 0;
    while ((part = strsep(&cursor, ":"))) {
        char path[PATH_MAX]; struct stat st;
        if (!upgrade_path(path, sizeof(path), *part ? part : ".", name) &&
            !stat(path, &st) && S_ISREG(st.st_mode) && !access(path, X_OK)) { found = 1; break; }
    }
    free(paths); return found;
}

int upgrade_path(char *out, size_t capacity, const char *directory, const char *name)
{
    int n = snprintf(out, capacity, "%s/%s", directory, name);
    if (n < 0 || (size_t)n >= capacity) { errno = ENAMETOOLONG; return -1; }
    return 0;
}

int upgrade_run_tool(char *const args[], int output, int error, int input)
{
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    if (posix_spawn_file_actions_init(&actions)) return -1;
    if (posix_spawnattr_init(&attr)) { posix_spawn_file_actions_destroy(&actions); return -1; }
    int result = output < 0 ? posix_spawn_file_actions_addopen(&actions, 1, "/dev/null", O_WRONLY, 0) :
        posix_spawn_file_actions_adddup2(&actions, output, 1);
    if (!result) result = error < 0 ? posix_spawn_file_actions_addopen(&actions, 2, "/dev/null", O_WRONLY, 0) :
        posix_spawn_file_actions_adddup2(&actions, error, 2);
    int passed = input < 0 ? -1 : fcntl(input, F_DUPFD_CLOEXEC, 20);
    if (input >= 0 && passed < 0) result = errno;
    if (!result && passed >= 0) result = posix_spawn_file_actions_adddup2(&actions, passed, 9);
    sigset_t mask;
    sigemptyset(&mask); sigaddset(&mask, SIGINT); sigaddset(&mask, SIGTERM); sigaddset(&mask, SIGHUP);
    if (!result) result = posix_spawnattr_setsigmask(&attr, &mask);
    if (!result) result = posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK);
    pid_t child;
    if (!result) result = posix_spawnp(&child, args[0], &actions, &attr, args, environ);
    if (passed >= 0) close(passed);
    posix_spawn_file_actions_destroy(&actions); posix_spawnattr_destroy(&attr);
    if (result) { errno = result; return -1; }
    int status;
    while (waitpid(child, &status, 0) < 0) if (errno != EINTR) return -1;
    return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : -1;
}

int upgrade_hash_fd(int fd, uint8_t digest[32])
{
    int pipefd[2];
    if (pipe2(pipefd, O_CLOEXEC)) return -1;
    /* sha256sum emits a bounded line for this fixed descriptor path. */
    char *args[] = {"sha256sum", "/proc/self/fd/9", NULL};
    int result = upgrade_run_tool(args, pipefd[1], -1, fd);
    close(pipefd[1]);
    char text[66] = {0}; size_t used = 0;
    while (!result && used < 65) {
        ssize_t n = read(pipefd[0], text+used, 65-used);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        used += (size_t)n;
    }
    close(pipefd[0]);
    if (result || used != 65 || text[64] != ' ') return -1;
    for (unsigned i = 0; i < 32; ++i) {
        unsigned byte; int consumed = 0;
        if (sscanf(text+2*i, "%2x%n", &byte, &consumed) != 1 || consumed != 2) return -1;
        digest[i] = (uint8_t)byte;
    }
    return 0;
}

static int read_exact(int fd, void *data, size_t size, uint64_t offset)
{
    size_t used = 0;
    while (used < size) {
        ssize_t n = pread(fd, (uint8_t *)data+used, size-used, (off_t)(offset+used));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        used += (size_t)n;
    }
    return 0;
}

int upgrade_copy_fd(int input, int output, uint64_t size)
{
    uint8_t buffer[65536];
    for (uint64_t offset = 0; offset < size;) {
        size_t count = size-offset > sizeof(buffer) ? sizeof(buffer) : (size_t)(size-offset);
        if (read_exact(input, buffer, count, offset)) return -1;
        size_t used = 0;
        while (used < count) {
            ssize_t n = pwrite(output, buffer+used, count-used, (off_t)(offset+used));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return -1;
            used += (size_t)n;
        }
        offset += count;
    }
    return 0;
}

int upgrade_equal_fd(int a, int b, uint64_t size)
{
    uint8_t first[32768], second[32768];
    for (uint64_t offset = 0; offset < size;) {
        size_t count = size-offset > sizeof(first) ? sizeof(first) : (size_t)(size-offset);
        if (read_exact(a, first, count, offset) || read_exact(b, second, count, offset) ||
            memcmp(first, second, count)) return -1;
        offset += count;
    }
    return 0;
}

int upgrade_sync_directory(const char *directory)
{
    int fd = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    int result = fsync(fd); close(fd); return result;
}

int upgrade_space_available(const char *directory, uint64_t bytes)
{
    struct statvfs fs;
    return statvfs(directory, &fs) || (uint64_t)fs.f_bavail*fs.f_frsize < bytes ? -1 : 0;
}
