/* Run production network startup on ephemeral loopback sockets only.
 * Interpose board storage and fail the test on any attempt to program Flash. */
#include "app/app_internal.h"
#include "upgrade/upgrade_network.h"
#include <assert.h>

static uint16_t ports[8], udp_port;
static int fail_upgrade, deny_stop, paused, applied, reboot_requested;
int integration_io_ready(void) { return !paused; }
int integration_pause_io(void) {
    assert(app_upgrade_gate && can_configs[0].state == CAN_STATE_CLOSED);
    usleep(150000);
    if (deny_stop) return -1;
    paused = 1;
    return 0;
}
void integration_resume_io(void) { paused = 0; }
void __wrap_upgrade_manager_reboot_after_reply(uint32_t peer)
{
    assert(peer && paused && applied == 1);
    reboot_requested = 1;
}

int integration_422_active(void) { return 1; }

/* Preserve the requested logical ports in the CAN listener ownership checks. */
int __real_getsockname(int, struct sockaddr *, socklen_t *);
int __wrap_getsockname(int fd, struct sockaddr *addr, socklen_t *size)
{
    int rc = __real_getsockname(fd, addr, size);
    if (!rc && addr->sa_family == AF_INET) {
        struct sockaddr_in *local = (struct sockaddr_in *)addr;
        for (int i=4; i<8; ++i)
            if (ntohs(local->sin_port) == ports[i]) local->sin_port = htons(9005+i);
    }
    return rc;
}

int __real_bind(int, const struct sockaddr *, socklen_t);
int __wrap_bind(int fd, const struct sockaddr *addr, socklen_t size)
{
    assert(addr->sa_family == AF_INET && size == sizeof(struct sockaddr_in));
    struct sockaddr_in local = *(const struct sockaddr_in *)addr;
    unsigned port = ntohs(local.sin_port);
    assert(port == 39009 || (port >= 9005 && port <= 9012 && port != 9008));
    if (fail_upgrade && port == 9007) { errno = EADDRINUSE; return -1; }
    local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    local.sin_port = 0;
    assert(!__real_bind(fd, (struct sockaddr *)&local, size));
    assert(!__real_getsockname(fd, (struct sockaddr *)&local, &size));
    if (port == 39009) udp_port = ntohs(local.sin_port);
    else ports[port-9005] = ntohs(local.sin_port);
    return 0;
}

int __real_mkdir(const char *, mode_t);
int __wrap_mkdir(const char *name, mode_t mode)
{
    return !strcmp(name, "/upgrade") ? 0 : __real_mkdir(name, mode);
}

int __wrap_net_discovery_read_identity(uint8_t *device, uint8_t *boot)
{
    memset(device, 1, 16);
    memset(boot, 2, 16);
    return 0;
}

static int mock_apply(const upgrade_request *request, upgrade_progress_fn progress, void *arg)
{
    assert(!deny_stop && paused && app_upgrade_gate && request->type == 1);
    assert(++applied == 1);
    assert(!progress(arg, UPGRADE_VERIFYING, 0, 1, 0));
    return progress(arg, UPGRADE_PENDING_BOOT, 10000, 1, 0);
}

int __real_upgrade_manager_start(const upgrade_config *);
int __wrap_upgrade_manager_start(const upgrade_config *config)
{
    upgrade_config local = *config;
    assert(!local.allow_reboot);
    local.staging_directory = "stage";
    local.backup_directory = "backup";
    assert(local.pause_bit && local.check_bit_boot);
    local.apply = mock_apply;
    local.bit_directory = "journal";
    return __real_upgrade_manager_start(&local);
}

int main(int argc, char **argv)
{
    fail_upgrade = argc > 1 && !strcmp(argv[1], "conflict");
    deny_stop = argc > 1 && !strcmp(argv[1], "deny");
    can_configs[0].state = CAN_STATE_OPENED;
    can_configs[1].can_type = ALONG_MODE;
    for (int i=0;i<AXICAN_MAX;++i) pthread_mutex_init(&can_write_mutex[i], NULL);
    assert(!app_network_start());
    assert(udp_port && !ports[3]);
    printf("%u", udp_port);
    for (int i=0; i<8; ++i) printf(" %u", ports[i]);
    puts(""); fflush(stdout);
    (void)getchar();
    upgrade_network_stop();
    if (deny_stop) assert(!applied && !app_upgrade_gate && can_configs[0].state == CAN_STATE_OPENED);
    else if (!fail_upgrade) assert(reboot_requested && paused && applied == 1);
    net_tcp_stop();
    net_discovery_stop();
    upgrade_manager_stop();
    return 0;
}
