/* Real processes and signals exercise the combined service lifecycle. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "integration/supervisor.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static void test_instance_lock(void)
{
    char path[] = "/tmp/zmht-instance-test.XXXXXX";
    int temporary = mkstemp(path);
    assert(temporary >= 0);
    close(temporary);
    int first = integration_instance_lock(path);
    assert(first >= 0);
    assert((fcntl(first, F_GETFD) & FD_CLOEXEC) != 0);
    assert(integration_instance_lock(path) == -1);
    assert(errno == EWOULDBLOCK || errno == EAGAIN);
    close(first);
    int replacement = integration_instance_lock(path);
    assert(replacement >= 0);
    close(replacement);
    assert(unlink(path) == 0);
    assert(symlink("/dev/null", path) == 0);
    assert(integration_instance_lock(path) == -1 && errno == ELOOP);
    assert(unlink(path) == 0);
}

static volatile sig_atomic_t interrupted;

static void stop_handler(int sig)
{
    (void)sig;
    interrupted = 1;
}

typedef struct {
    int events;
    int release;
    int fail_io;
    int fail_can;
} test_context;

static void delay_seconds(int seconds)
{
    struct timespec remaining = {seconds, 0};
    while (nanosleep(&remaining, &remaining) != 0) assert(errno == EINTR);
}

static void send_event(int fd, char value)
{
    if (write(fd, &value, 1) != 1) _exit(90);
}

static void setup_handler(void)
{
    struct sigaction action = {0};
    action.sa_handler = stop_handler;
    sigemptyset(&action.sa_mask);
    assert(sigaction(SIGTERM, &action, NULL) == 0);
}

static int can_worker(void *argument)
{
    test_context *context = argument;
    assert(integration_422_active() == 1);
    setup_handler();
    send_event(context->events, 'C');
    if (context->fail_can) {
        char value;
        if (read(context->release, &value, 1) != 1) return 2;
        return 8;
    }
    while (!interrupted) pause();
    send_event(context->events, 'c');
    /* Model a CAN upgrade worker that must finish before the process exits. */
    delay_seconds(2);
    send_event(context->events, 'F');
    return 0;
}

static int io_worker(void *argument)
{
    test_context *context = argument;
    assert(integration_422_active() == 0);
    test_instance_lock();
    setup_handler();
    send_event(context->events, 'I');
    if (context->fail_io) {
        char value;
        if (read(context->release, &value, 1) != 1) return 2;
        return 7;
    }
    while (!interrupted) pause();
    send_event(context->events, 'i');
    return 0;
}

static void run_case(int stop_signal, int fail_io, int fail_can)
{
    int events[2], release[2];
    assert(pipe(events) == 0 && pipe(release) == 0);
    pid_t supervisor = fork();
    assert(supervisor >= 0);
    if (supervisor == 0) {
        close(events[0]);
        close(release[1]);
        /* Shells and service managers may launch with inherited dispositions. */
        signal(SIGCHLD, SIG_IGN);
        signal(SIGINT, SIG_IGN);
        test_context context = {events[1], release[0], fail_io, fail_can};
        int result = integration_supervise(can_worker, &context, io_worker, &context);
        _exit(result);
    }
    close(events[1]);
    close(release[0]);
    char event;
    int can_ready = 0, io_ready = 0, can_stopped = 0, can_finished = 0, io_stopped = 0;
    while (!can_ready || !io_ready) {
        assert(read(events[0], &event, 1) == 1);
        if (event == 'C') can_ready = 1;
        else if (event == 'I') io_ready = 1;
        else assert(0);
    }
    if (fail_io || fail_can) assert(write(release[1], "x", 1) == 1);
    else assert(kill(supervisor, stop_signal) == 0);
    while ((!fail_can && !can_finished) || (!fail_io && !io_stopped)) {
        assert(read(events[0], &event, 1) == 1);
        if (event == 'c') can_stopped = 1;
        else if (event == 'F') { assert(can_stopped); can_finished = 1; }
        else if (event == 'i') io_stopped = 1;
        else assert(0);
    }
    int status;
    assert(waitpid(supervisor, &status, 0) == supervisor);
    assert(WIFEXITED(status));
    assert(WEXITSTATUS(status) == ((fail_io || fail_can) ? 1 : 0));
    close(events[0]);
    close(release[1]);
}

static int maintenance_io(void *context)
{
    setup_handler();
    integration_mark_io_ready();
    while (!interrupted) usleep(10000);
    return *(int *)context;
}

static int maintenance_can(void *context)
{
    for (int i=0; i<200 && !integration_io_ready(); ++i) usleep(10000);
    assert(integration_io_ready());
    int failed = *(int *)context;
    assert((integration_pause_io() != 0) == failed);
    assert(!integration_io_ready());
    if (!failed) {
        integration_resume_io();
        for (int i=0; i<200 && !integration_io_ready(); ++i) usleep(10000);
        assert(integration_io_ready());
        assert(!integration_pause_io());
    }
    setup_handler();
    kill(getppid(), SIGTERM);
    while (!interrupted) usleep(10000);
    return 0;
}

int main(void)
{
    alarm(25);
    for (int fail=0; fail<2; ++fail)
        assert(!integration_supervise(maintenance_can, &fail, maintenance_io, &fail));
    assert(integration_422_active() == 0);
    run_case(SIGTERM, 0, 0);
    run_case(SIGINT, 0, 0);
    run_case(0, 1, 0);
    run_case(0, 0, 1);
    puts("supervisor lifecycle tests passed");
    return 0;
}
