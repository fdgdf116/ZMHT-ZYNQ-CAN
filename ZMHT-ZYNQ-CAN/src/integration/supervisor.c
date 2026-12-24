/*
 * 单进程入口下保留业务进程边界；CAN 停止时等待其升级线程自然完成。
 * Preserve process boundaries and let the CAN upgrade worker finish on shutdown.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "supervisor.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define IO_STOP_GRACE_SECONDS 5

static int combined_can_child;

/* One lock-free word shared by the supervisor and its children. Only the
 * supervisor may grant PAUSED, and only after the entire I/O process exited. */
enum io_phase { STARTING, READY, REQUEST, STOPPING, PAUSED, RESUME, FAULT };
static int *io_phase;
static int phase(void) { return __atomic_load_n(io_phase, __ATOMIC_ACQUIRE); }
static void publish(int next) { __atomic_store_n(io_phase, next, __ATOMIC_RELEASE); }
static int transition(int from, int to)
{
    return __atomic_compare_exchange_n(io_phase, &from, to, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

void integration_mark_io_ready(void)
{
    if (io_phase && !combined_can_child) transition(STARTING, READY);
}

int integration_io_ready(void)
{
    return combined_can_child && io_phase && phase() == READY;
}

int integration_pause_io(void)
{
    if (!combined_can_child || !io_phase || !transition(READY, REQUEST)) return -1;
    for (unsigned i = 0; i < 1500; ++i) {
        int state = phase();
        if (state == PAUSED) return 0;
        if (state == FAULT) return -1;
        usleep(10000);
    }
    /* Never treat a missing acknowledgement as permission to erase. */
    transition(REQUEST, READY);
    transition(STOPPING, FAULT);
    return phase() == PAUSED ? 0 : -1;
}

void integration_resume_io(void)
{
    if (combined_can_child && io_phase) transition(PAUSED, RESUME);
}

int integration_instance_lock(const char *path)
{
    int fd = open(path, O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return -1;
    if (flock(fd, LOCK_EX | LOCK_NB) == 0) return fd;
    int error = errno;
    close(fd);
    errno = error;
    return -1;
}

int integration_422_active(void)
{
    return combined_can_child;
}

static pid_t start_child(integration_entry_fn entry, void *context,
                         const sigset_t *old_mask, int is_can)
{
    pid_t pid = fork();
    if (pid != 0) return pid;

    struct sigaction action = {0};
    action.sa_handler = SIG_DFL;
    sigemptyset(&action.sa_mask);
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGCHLD, &action, NULL);
    sigset_t child_mask = *old_mask;
    sigdelset(&child_mask, SIGINT);
    sigdelset(&child_mask, SIGTERM);
    sigdelset(&child_mask, SIGCHLD);
    sigprocmask(SIG_SETMASK, &child_mask, NULL);
    combined_can_child = is_can;
    int status = entry(context);
    fflush(NULL);
    _exit(status == 0 ? 0 : (status > 0 && status < 256 ? status : 1));
}

static void request_stop(pid_t pid)
{
    if (pid > 0 && kill(pid, SIGTERM) != 0 && errno != ESRCH)
        perror("supervisor: SIGTERM");
}

int integration_supervise(integration_entry_fn can_entry, void *can_context,
                          integration_entry_fn io_entry, void *io_context)
{
    if (!can_entry || !io_entry) { errno = EINVAL; return -1; }

    sigset_t watched, old_mask;
    sigemptyset(&watched);
    sigaddset(&watched, SIGCHLD);
    sigaddset(&watched, SIGINT);
    sigaddset(&watched, SIGTERM);
    if (sigprocmask(SIG_BLOCK, &watched, &old_mask) != 0) return -1;
    struct sigaction default_action = {0}, old_child, old_int, old_term;
    default_action.sa_handler = SIG_DFL;
    sigemptyset(&default_action.sa_mask);
    if (sigaction(SIGCHLD, &default_action, &old_child) != 0) {
        sigprocmask(SIG_SETMASK, &old_mask, NULL);
        return -1;
    }
    if (sigaction(SIGINT, &default_action, &old_int) != 0) {
        sigaction(SIGCHLD, &old_child, NULL);
        sigprocmask(SIG_SETMASK, &old_mask, NULL);
        return -1;
    }
    if (sigaction(SIGTERM, &default_action, &old_term) != 0) {
        sigaction(SIGINT, &old_int, NULL);
        sigaction(SIGCHLD, &old_child, NULL);
        sigprocmask(SIG_SETMASK, &old_mask, NULL);
        return -1;
    }

    io_phase = mmap(NULL, sizeof(*io_phase), PROT_READ | PROT_WRITE,
                    MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (io_phase == MAP_FAILED) {
        io_phase = NULL;
        sigaction(SIGTERM, &old_term, NULL);
        sigaction(SIGINT, &old_int, NULL);
        sigaction(SIGCHLD, &old_child, NULL);
        sigprocmask(SIG_SETMASK, &old_mask, NULL);
        return 1;
    }
    publish(STARTING);
    fflush(NULL);
    pid_t can_pid = start_child(can_entry, can_context, &old_mask, 1);
    pid_t io_pid = -1;
    if (can_pid > 0) io_pid = start_child(io_entry, io_context, &old_mask, 0);
    int failed = can_pid < 0 || io_pid < 0;
    if (failed) perror("supervisor: fork");
    int stopping = 0, io_wait_reported = 0;
    struct timespec stop_time = {0, 0};

    while (can_pid > 0 || io_pid > 0) {
        if (failed && !stopping) {
            stopping = 1;
            clock_gettime(CLOCK_MONOTONIC, &stop_time);
            request_stop(can_pid);
            request_stop(io_pid);
        }

        if (!stopping && io_pid > 0 && transition(REQUEST, STOPPING)) {
            fprintf(stderr, "[BIT] waiting for 422/DMA shutdown\n");
            request_stop(io_pid);
        }
        if (!stopping && io_pid < 0 && transition(RESUME, STARTING)) {
            io_pid = start_child(io_entry, io_context, &old_mask, 0);
            if (io_pid < 0) { publish(FAULT); failed = 1; }
        }
        pid_t *children[] = {&can_pid, &io_pid};
        const char *names[] = {"CAN", "422"};
        for (unsigned int i = 0; i < 2; ++i) {
            if (*children[i] <= 0) continue;
            int status;
            pid_t child = waitpid(*children[i], &status, WNOHANG);
            if (child > 0 || (child < 0 && errno == ECHILD)) {
                *children[i] = -1;
                if (i == 1 && !stopping && (phase() == STOPPING || phase() == FAULT)) {
                    if (child <= 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0 ||
                        !transition(STOPPING, PAUSED)) {
                        publish(FAULT);
                        fprintf(stderr, "[BIT] DMA stop unconfirmed, Flash blocked\n");
                    }
                    continue;
                }
                if (!stopping) {
                    fprintf(stderr, "supervisor: %s exited unexpectedly\n", names[i]);
                    failed = 1;
                } else if (child < 0 ||
                           (WIFEXITED(status) && WEXITSTATUS(status) != 0) ||
                           (WIFSIGNALED(status) && WTERMSIG(status) != SIGTERM)) {
                    fprintf(stderr, "supervisor: %s shutdown failed\n", names[i]);
                    failed = 1;
                }
            }
        }
        if (can_pid <= 0 && io_pid <= 0) break;
        if (failed && !stopping) continue;

        struct timespec delay = {0, 100000000};
        int sig = sigtimedwait(&watched, NULL, &delay);
        if ((sig == SIGINT || sig == SIGTERM) && !stopping) {
            stopping = 1;
            clock_gettime(CLOCK_MONOTONIC, &stop_time);
            request_stop(can_pid);
            request_stop(io_pid);
        } else if (sig < 0 && errno != EAGAIN && errno != EINTR) {
            perror("supervisor: sigtimedwait");
            failed = 1;
        }
        if (stopping && io_pid > 0 && !io_wait_reported) {
            struct timespec now;
            if (clock_gettime(CLOCK_MONOTONIC, &now) == 0 &&
                now.tv_sec - stop_time.tv_sec >= IO_STOP_GRACE_SECONDS) {
                fprintf(stderr, "supervisor: waiting for 422 shutdown\n");
                io_wait_reported = 1;
            }
        }
    }

    sigaction(SIGTERM, &old_term, NULL);
    sigaction(SIGINT, &old_int, NULL);
    sigaction(SIGCHLD, &old_child, NULL);
    sigprocmask(SIG_SETMASK, &old_mask, NULL);
    munmap(io_phase, sizeof(*io_phase));
    io_phase = NULL;
    return failed ? 1 : 0;
}
