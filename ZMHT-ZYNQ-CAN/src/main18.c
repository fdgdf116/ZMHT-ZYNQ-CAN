/*
 * 程序入口：只调用应用生命周期，业务实现位于app模块。
 * Program entry: call the application lifecycle; implementation lives in app modules.
 */
#include "app/app.h"
#include "integration/supervisor.h"
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int rs422_run(void);

static int run_can(void *context)
{
    (void)context;
    return app_run();
}

static int run_rs422(void *context)
{
    (void)context;
    return rs422_run();
}

int main(int argc, char **argv)
{
    int can_only = argc == 2 && strcmp(argv[1], "--can-only") == 0;
    if (argc != 1 && !can_only) {
        fprintf(stderr, "Usage: %s [--can-only]\n", argv[0]);
        return 2;
    }
    int instance = integration_instance_lock("/tmp/zmht-can-422.lock");
    if (instance < 0) {
        perror("Cannot acquire application instance lock");
        return 1;
    }
    int result = can_only ? app_run() :
        integration_supervise(run_can, NULL, run_rs422, NULL);
    close(instance);
    return result;
}
