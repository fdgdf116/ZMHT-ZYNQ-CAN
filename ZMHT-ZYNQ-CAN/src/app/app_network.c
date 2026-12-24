/*
 * 网络适配：CAN 与升级使用独立的 TCP 监听和应答。
 * Separate TCP listeners and responses for CAN and maintenance.
 */
#include "app_internal.h"
#include "upgrade/upgrade_network.h"
#ifdef ZMHT_COMBINED_RUNTIME
#include "integration/supervisor.h"
#include <sys/vfs.h>
#include <linux/magic.h>
#endif

/*
 * 本模块私有辅助函数。
 * Module-private helper functions.
 */
static void *net_client_handle_response(void *client_socket);
static void *net_client_handle_event(void *client_socket);
static void app_upgrade_hold(void *context);
static int app_upgrade_prepare(void *context);
static void app_upgrade_release(void *context);
static int app_network_dispatch(int fd, const uint8_t *frame, size_t length, void *context);
static uint32_t app_discovery_state(void *context);

static void *net_client_handle_response(void *client_socket) {
    int fd = *(int *)client_socket;
    free(client_socket);
    net_channel_wait_for_disconnect(&net_response_channel, fd, NET_RESPONSE_PORT);
    close(fd);
    return NULL;
}

static void *net_client_handle_event(void *client_socket) {
    int fd = *(int *)client_socket;
    free(client_socket);
    net_channel_wait_for_disconnect(&net_event_channel, fd, NET_EVENT_PORT);
    close(fd);
    return NULL;
}

static void app_upgrade_hold(void *context) {
    (void)context;
    pthread_mutex_lock(&download_process_mutex);
    __atomic_store_n(&app_upgrade_gate, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&download_process_mutex);
    for (unsigned i = 0; i < AXICAN_MAX; ++i) {
        pthread_mutex_lock(&can_write_mutex[i]);
        pthread_mutex_unlock(&can_write_mutex[i]);
    }
}

#ifdef ZMHT_COMBINED_RUNTIME
static CanState saved_state[AXICAN_MAX];
static int can_paused;

/* BIT only. Serialize with configuration and the final 9012 enqueue, then
 * drain ordinary, broadcast and simulator writes through their existing locks. */
static int pause_for_bit(void)
{
    struct timespec deadline;
    if (!integration_io_ready() || clock_gettime(CLOCK_REALTIME, &deadline)) return -1;
    deadline.tv_sec += 5;
    if (pthread_mutex_timedlock(&app_command_mutex, &deadline)) return -1;
    if (pthread_mutex_timedlock(&download_process_mutex, &deadline)) {
        pthread_mutex_unlock(&app_command_mutex);
        return -1;
    }
    __atomic_store_n(&app_upgrade_gate, 1, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < AXICAN_MAX; ++i) {
        saved_state[i] = can_configs[i].state;
        can_configs[i].state = CAN_STATE_CLOSED;
    }
    can_paused = 1;
    pthread_mutex_unlock(&download_process_mutex);
    pthread_mutex_unlock(&app_command_mutex);
    for (unsigned i = 0; i < AXICAN_MAX; ++i) {
        if (pthread_mutex_timedlock(&can_write_mutex[i], &deadline)) return -1;
        pthread_mutex_unlock(&can_write_mutex[i]);
    }
    if (!running || integration_pause_io() || !running) return -1;
    fprintf(stderr, "[BIT] CAN writes paused, 422/DMA stopped\n");
    return 0;
}

static int check_bit_boot(uint32_t size, const uint8_t digest[32])
{
    /* app_network_start runs only after all six CAN nodes were initialized. */
    for (unsigned i = 0; running && i < 300 && !integration_io_ready(); ++i)
        usleep(100000);
    if (!running || !integration_io_ready() || upgrade_verify_pl_boot(size, digest)) return -1;
    fprintf(stderr, "[BIT] new boot: PL partition verified, CAN and 422 initialized\n");
    return integration_io_ready() ? 0 : -1;
}
#endif

static int app_upgrade_prepare(void *context) {
#ifdef ZMHT_COMBINED_RUNTIME
    /* Keep the existing policy for all non-BIT file types. */
    if (integration_422_active()) {
        fprintf(stderr, "Upgrade refused: 422 is active; use --can-only maintenance mode\n");
        return -1;
    }
#endif
    /* Serialize the transition with CAN configuration, never with file transfer. */
    pthread_mutex_lock(&app_command_mutex);
    /* Closing channels is explicit: no CAN configuration is silently rewritten. */
    for (unsigned i = 0; i < AXICAN_MAX; ++i)
        if (can_configs[i].state != CAN_STATE_CLOSED ||
            __atomic_load_n(&can_configs[i].can_type, __ATOMIC_ACQUIRE) == ALONG_MODE) {
            pthread_mutex_unlock(&app_command_mutex);
            return -1;
        }
    app_upgrade_hold(context);
    pthread_mutex_unlock(&app_command_mutex);
    return 0;
}

static void app_upgrade_release(void *context) {
    (void)context;
#ifdef ZMHT_COMBINED_RUNTIME
    if (can_paused && running) {
        integration_resume_io();
        for (unsigned i = 0; i < AXICAN_MAX; ++i) can_configs[i].state = saved_state[i];
        can_paused = 0;
    }
#endif
    __atomic_store_n(&app_upgrade_gate, 0, __ATOMIC_RELEASE);
}

static int app_network_dispatch(int fd, const uint8_t *frame, size_t length, void *context) {
    (void)context;
    ReqPacket *request = (ReqPacket *)frame;
    uint16_t command = net_read_u16(frame+10);
    pthread_mutex_lock(&app_command_mutex);
    if (!net_tcp_client_is_current(fd, NET_COMMAND_PORT)) {
        pthread_mutex_unlock(&app_command_mutex);
        return -1;
    }
    if (__atomic_load_n(&app_upgrade_gate, __ATOMIC_ACQUIRE) &&
               command != CMD_CAN_INFO_QUERY && command != CMD_CAN_BUF_QUERY &&
               command != CMD_VERSION_QUERY) {
        app_event_send(EVENT_LEVEL_ERROR, EVENT_CAN_SENT_FAILE, EBUSY, "upgrade in progress");
    } else if (length-NET_HEADER_SIZE >= command_min_payload_size(command)) {
        switch (command) {
            case CMD_CAN_CONFIG: app_command_can_config(fd, request); break;
            case CMD_CAN_INFO_QUERY: app_command_can_info(fd, request); break;
            case CMD_CAN_BUF_QUERY: app_command_buffer_query(fd, request); break;
            case CMD_CAN_START_STOP: app_command_can_start_stop(fd, request); break;
            case CMD_CAN_BROADCAST_CONFIG: app_command_broadcast_config(fd, request); break;
            case CMD_VERSION_QUERY: app_command_version_query(fd, request); break;
            default:
                app_event_send(EVENT_LEVEL_ERROR, EVENT_CAN_SENT_FAILE, EINVAL, "Unknown CAN command");
                break;
        }
    }
    pthread_mutex_unlock(&app_command_mutex);
    return 0;
}

void *net_client_handle_command(void *client_socket) {
    int fd = *(int *)client_socket;
    free(client_socket);
    net_tcp_configure_client(fd);
    net_discovery_controller_change(1);
    net_command_receive(fd, app_network_dispatch, NULL);
    net_discovery_controller_change(-1);
    close(fd);
    return NULL;
}

static uint32_t app_discovery_state(void *context) {
    (void)context;
    uint32_t state = upgrade_manager_state();
    if (state == UPGRADE_PENDING_BOOT) return 3;
    if (state == UPGRADE_FAILED_UNRECOVERED || state == UPGRADE_HEALTH_FAILED) return 4;
    if (state >= UPGRADE_RECEIVING && state <= UPGRADE_RESTORING) return 2;
    for (unsigned i = 0; i < AXICAN_MAX; ++i)
        if (can_configs[i].state == CAN_STATE_OPENED) return 1;
    return 0;
}

int app_network_start(void) {
    net_discovery_config discovery = {
        .model = "ZMHT-ZYNQ-CAN", .software_version = "20260701",
        .state = app_discovery_state, .announce = 0
    };
    int identity_ok = net_discovery_read_identity(discovery.device_id, discovery.boot_id) == 0;
    const char *announce = getenv("ZMHT_DISCOVERY_ANNOUNCE");
    discovery.announce = announce && !strcmp(announce, "1");
    upgrade_config config = {
        .staging_directory = "/tmp/zmht-upgrade",
        .backup_directory = "/upgrade/backup",
        .prepare = app_upgrade_prepare, .hold = app_upgrade_hold, .release = app_upgrade_release,
        .allow_reboot = 1
    };
#ifdef ZMHT_COMBINED_RUNTIME
    if (integration_422_active()) {
        config.allow_reboot = 0; /* Only a completed BIT pause can authorize reboot. */
        config.pause_bit = pause_for_bit;
        config.check_bit_boot = check_bit_boot;
        struct statfs fs;
        /* PetaLinux ramfs can report zero blocks. Use the sized tmpfs for
         * transient backups when the root has no space accounting. */
        if (!statfs("/", &fs) && !fs.f_blocks && !statfs("/run", &fs) &&
            fs.f_type == TMPFS_MAGIC)
            config.backup_directory = "/run/zmht-upgrade-backup";
        if (!statfs("/mnt/app", &fs) && fs.f_type == JFFS2_SUPER_MAGIC)
            config.bit_directory = "/mnt/app/.bit-upgrade";
    }
#endif
    memcpy(config.device_id, discovery.device_id, 16);
    memcpy(config.boot_id, discovery.boot_id, 16);
    const char *persistent = getenv("ZMHT_BACKUP_PERSISTENT");
    config.backup_persistent = persistent && !strcmp(persistent, "1");
    if (identity_ok && (mkdir("/upgrade", 0700) == 0 || errno == EEXIST) &&
        upgrade_manager_start(&config) == 0) discovery.upgrade_supported = 1;
    else fprintf(stderr, "Upgrade service unavailable; original TCP/CAN service remains enabled\n");
    const net_tcp_endpoint endpoints[] = {
        {NET_COMMAND_PORT, net_client_handle_command},
        {NET_RESPONSE_PORT, net_client_handle_response},
        {NET_EVENT_PORT, net_client_handle_event},
        {NET_DOWNLOAD_PORT, net_client_handle_download}
    };
    if (net_tcp_start(endpoints, sizeof(endpoints)/sizeof(endpoints[0])) != 0) {
        upgrade_manager_stop(); return -1;
    }
    if (discovery.upgrade_supported && upgrade_network_start()) {
        discovery.upgrade_supported = 0;
        fprintf(stderr, "Upgrade listeners unavailable; CAN remains enabled\n");
    }
    if (!identity_ok || net_discovery_start(&discovery) != 0)
        fprintf(stderr, "UDP discovery unavailable; direct TCP connections remain enabled\n");
    return 0;
}
