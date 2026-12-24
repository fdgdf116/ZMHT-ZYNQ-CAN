/*
 * PPS广播：保留组队列、接收窗口、调度模式及原锁顺序。
 * PPS broadcast: retain groups, receive window, modes and lock ordering.
 */
#include "app_internal.h"

/*
 * 本模块私有辅助函数。
 * Module-private helper functions.
 */
static int validate_broadcast_mask(uint32_t mask);
static uint32_t next_broadcast_group_id(void);
static uint64_t monotonic_ms(void);
static int is_broadcast_rx_gate_open(void);
static int is_broadcast_pps_window_open(uint8_t ch);
static void pc_can_payload_to_axican_frame(const PC_ARM_DATA_DATA *src, struct axican_frame *dst);
static void notify_broadcast_channels(uint32_t mask);
static int send_broadcast_group_for_channel(uint8_t can_id, const BroadcastFrameGroup *group);

static int validate_broadcast_mask(uint32_t mask) {
    return ((mask & ~BCAST_CAN_MASK) == 0);
}

uint32_t broadcast_buffer_available(uint8_t ch) {
    pthread_mutex_lock(&bcast_state_mutex);
    uint32_t available = ringbuffer_32ch_avail(&g_bcast_group_buf_set, ch, AXICAN_MAX);
    pthread_mutex_unlock(&bcast_state_mutex);
    return available;
}

void reset_broadcast_buffers(void) {
    for (uint8_t ch = 0; ch < AXICAN_MAX; ch++) {
        ringbuffer_32ch_reset(&g_bcast_group_buf_set, ch, AXICAN_MAX);

        pthread_mutex_lock(&g_bcast_wake[ch].mutex);
        g_bcast_wake[ch].pending = 0;
        pthread_mutex_unlock(&g_bcast_wake[ch].mutex);
    }

    pthread_mutex_lock(&bcast_rx_gate_mutex);
    g_bcast_rx_gate_open = 0;
    g_bcast_rx_gate_until_ms = 0;
    pthread_mutex_unlock(&bcast_rx_gate_mutex);
}

void app_command_broadcast_config(int sock, ReqPacket *req) {
    (void)sock;

    if (!req || !req->data) {
        app_event_send(EVENT_LEVEL_ERROR, EVENT_CAN_SENT_FAILE, EINVAL, "broadcast config request invalid");
        app_response_send_broadcast_config(1);
        return;
    }

    BroadcastConfigParam *param = (BroadcastConfigParam *)req->data;
    if (param->head != PC_STATUS_HEAD || param->direction != 0 || param->length != sizeof(BroadcastConfigParam)) {
        app_event_send(EVENT_LEVEL_ERROR, EVENT_CAN_SENT_FAILE, EINVAL, "broadcast config header invalid");
        app_response_send_broadcast_config(1);
        return;
    }

    uint32_t expect_xor = calculate_xor_checksum((uint8_t *)param, sizeof(BroadcastConfigParam) - sizeof(param->xor_checksum));
    if (param->xor_checksum != expect_xor) {
        app_event_send(EVENT_LEVEL_ERROR, EVENT_CAN_SENT_FAILE, EINVAL, "broadcast config checksum invalid");
        app_response_send_broadcast_config(1);
        return;
    }

    if (param->enable != 0 && param->enable != BCAST_ENABLE) {
        app_event_send(EVENT_LEVEL_ERROR, EVENT_CAN_SENT_FAILE, EINVAL, "broadcast enable invalid");
        app_response_send_broadcast_config(1);
        return;
    }

    if (param->enable == BCAST_ENABLE &&
        (param->b_mode < BCAST_MODE_SIMULTANEOUS || param->b_mode > BCAST_MODE_AB_ALTERNATE)) {
        app_event_send(EVENT_LEVEL_ERROR, EVENT_CAN_SENT_FAILE, EINVAL, "broadcast mode invalid");
        app_response_send_broadcast_config(1);
        return;
    }

    if (!validate_broadcast_mask(param->active_mask) ||
        !validate_broadcast_mask(param->group_a_mask) ||
        !validate_broadcast_mask(param->group_b_mask) ||
        param->start_channel >= AXICAN_MAX ||
        param->start_group > 1) {
        app_event_send(EVENT_LEVEL_ERROR, EVENT_CAN_SENT_FAILE, EINVAL, "broadcast mask invalid");
        app_response_send_broadcast_config(1);
        return;
    }

    pthread_mutex_lock(&bcast_state_mutex);
    pthread_mutex_lock(&bcast_cfg_mutex);
    g_bcast_cfg.enable = param->enable;
    g_bcast_cfg.mode = param->b_mode;
    g_bcast_cfg.start_group = param->start_group;
    g_bcast_cfg.current_group = param->start_group;
    g_bcast_cfg.start_channel = param->start_channel;
    g_bcast_cfg.poll_next_channel = param->start_channel;
    g_bcast_cfg.active_mask = param->active_mask & BCAST_CAN_MASK;
    g_bcast_cfg.group_a_mask = param->group_a_mask & BCAST_CAN_MASK;
    g_bcast_cfg.group_b_mask = param->group_b_mask & BCAST_CAN_MASK;
    g_bcast_cfg.config_count = param->config_count;
    pthread_mutex_unlock(&bcast_cfg_mutex);

    reset_broadcast_buffers();
    pthread_mutex_unlock(&bcast_state_mutex);

    printf("[BCAST] config saved: enable=%u mode=%u active=0x%X A=0x%X B=0x%X start_ch=%u start_group=%u\n",
           param->enable, param->b_mode, param->active_mask, param->group_a_mask,
           param->group_b_mask, param->start_channel, param->start_group);
    app_response_send_broadcast_config(0);
}

static uint32_t next_broadcast_group_id(void) {
    uint32_t group_id;

    pthread_mutex_lock(&bcast_group_id_mutex);
    g_bcast_group_id = (g_bcast_group_id == 0xFFFFFFFFU) ? 1 : g_bcast_group_id + 1;
    group_id = g_bcast_group_id;
    pthread_mutex_unlock(&bcast_group_id_mutex);

    return group_id;
}

static uint64_t monotonic_ms(void) {
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }

    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

void set_broadcast_rx_gate(uint8_t open) {
    pthread_mutex_lock(&bcast_rx_gate_mutex);
    g_bcast_rx_gate_open = open ? 1 : 0;
    g_bcast_rx_gate_until_ms = open ? (monotonic_ms() + BCAST_PPS_RX_WINDOW_MS) : 0;
    pthread_mutex_unlock(&bcast_rx_gate_mutex);
}

static int is_broadcast_rx_gate_open(void) {
    int open;

    pthread_mutex_lock(&bcast_rx_gate_mutex);
    open = (g_bcast_rx_gate_open && monotonic_ms() <= g_bcast_rx_gate_until_ms);
    if (!open) {
        g_bcast_rx_gate_open = 0;
        g_bcast_rx_gate_until_ms = 0;
    }
    pthread_mutex_unlock(&bcast_rx_gate_mutex);

    return open;
}

static int is_broadcast_pps_window_open(uint8_t ch) {
    if (ch >= AXICAN_MAX) {
        return 0;
    }

    return is_broadcast_rx_gate_open();
}

static void pc_can_payload_to_axican_frame(const PC_ARM_DATA_DATA *src, struct axican_frame *dst) {
    memset(dst, 0, sizeof(*dst));
    dst->can_id = src->idr;
    dst->can_dlc = src->drcr;
    dst->data[0] = reverse_4bytes(src->dw1r);
    dst->data[1] = reverse_4bytes(src->dw2r);
    dst->timestamp = src->timestamp;
}

int enqueue_broadcast_group(uint8_t target_ch, const PC_ARM_DATA_DATA *frames, size_t frame_count) {
    if (!frames || frame_count == 0 || frame_count > BCAST_MAX_FRAMES_PER_GROUP) {
        app_event_send(EVENT_LEVEL_ERROR, EVENT_CAN_SENT_FAILE, EINVAL, "broadcast group size invalid");
        return -EINVAL;
    }

    if (target_ch >= AXICAN_MAX || !can_configs[target_ch].valid) {
        printf("[BCAST] invalid packet channel %u\n", target_ch);
        app_event_send(EVENT_LEVEL_ERROR, EVENT_CAN_SENT_FAILE, EINVAL, "broadcast packet channel invalid");
        return -EINVAL;
    }

    pthread_mutex_lock(&bcast_state_mutex);
    if (!is_broadcast_pps_window_open(target_ch)) {
        pthread_mutex_unlock(&bcast_state_mutex);
        return -EINVAL;
    }

    if (ringbuffer_32ch_avail(&g_bcast_group_buf_set, target_ch, AXICAN_MAX) == 0) {
        pthread_mutex_unlock(&bcast_state_mutex);
        return -ENOMEM;
    }

    BroadcastFrameGroup group;
    memset(&group, 0, sizeof(group));
    group.group_id = next_broadcast_group_id();
    group.frame_count = (uint16_t)frame_count;

    for (size_t i = 0; i < frame_count; i++) {
        pc_can_payload_to_axican_frame(&frames[i], &group.frames[i]);
    }

    if (ringbuffer_32ch_put(&g_bcast_group_buf_set, target_ch, &group, AXICAN_MAX) != 1) {
        pthread_mutex_unlock(&bcast_state_mutex);
        return -ENOMEM;
    }

    pthread_mutex_unlock(&bcast_state_mutex);
    return 0;
}

uint32_t select_broadcast_mask_on_pps(void) {
    uint32_t mask = 0;

    pthread_mutex_lock(&bcast_cfg_mutex);
    if (g_bcast_cfg.enable != BCAST_ENABLE) {
        pthread_mutex_unlock(&bcast_cfg_mutex);
        return 0;
    }

    switch (g_bcast_cfg.mode) {
        case BCAST_MODE_SIMULTANEOUS:
            mask = g_bcast_cfg.active_mask;
            break;

        case BCAST_MODE_POLLING: {
            uint32_t active = g_bcast_cfg.active_mask & BCAST_CAN_MASK;
            for (uint8_t step = 0; step < AXICAN_MAX; step++) {
                uint8_t ch = (g_bcast_cfg.poll_next_channel + step) % AXICAN_MAX;
                if (active & (1U << ch)) {
                    mask = (1U << ch);
                    g_bcast_cfg.poll_next_channel = (ch + 1) % AXICAN_MAX;
                    break;
                }
            }
            break;
        }

        case BCAST_MODE_AB_ALTERNATE:
            if (g_bcast_cfg.current_group == 0) {
                mask = g_bcast_cfg.group_a_mask;
                g_bcast_cfg.current_group = 1;
            } else {
                mask = g_bcast_cfg.group_b_mask;
                g_bcast_cfg.current_group = 0;
            }
            break;

        default:
            mask = 0;
            break;
    }

    pthread_mutex_unlock(&bcast_cfg_mutex);
    return mask & BCAST_CAN_MASK;
}

static void notify_broadcast_channels(uint32_t mask) {
    for (uint8_t ch = 0; ch < AXICAN_MAX; ch++) {
        if ((mask & (1U << ch)) == 0) {
            continue;
        }

        pthread_mutex_lock(&g_bcast_wake[ch].mutex);
        g_bcast_wake[ch].pending++;
        pthread_cond_signal(&g_bcast_wake[ch].cond);
        pthread_mutex_unlock(&g_bcast_wake[ch].mutex);
    }
}

void process_broadcast_pps(void) {
    pthread_mutex_lock(&bcast_state_mutex);
    set_broadcast_rx_gate(1);
    uint32_t wake_mask = select_broadcast_mask_on_pps();
    if (wake_mask != 0) notify_broadcast_channels(wake_mask);
    pthread_mutex_unlock(&bcast_state_mutex);
}

void *can_pps_run(void *arg) {
    (void)arg;

    int fd = open(PPS_IRQ_DEV_PATH, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        printf("[PPS] open %s failed: %s\n", PPS_IRQ_DEV_PATH, strerror(errno));
        app_event_send(EVENT_LEVEL_ERROR, EVENT_CAN_INIT_FAILED, errno, "PPS irq device open failed");
        return NULL;
    }

    struct pollfd pfd;
    memset(&pfd, 0, sizeof(pfd));
    pfd.fd = fd;
    pfd.events = POLLIN | POLLRDNORM;

    while (running) {
        int ret = poll(&pfd, 1, 1000);
        if (ret == 0) {
            continue;
        }
        if (ret < 0) {
            if (errno == EINTR) {
                continue;
            }
            printf("[PPS] poll failed: %s\n", strerror(errno));
            break;
        }

        if (pfd.revents & (POLLIN | POLLRDNORM)) {
            unsigned int irq_count = 0;
            ioctl(fd, ZMUAV_PL2PS_IRQ_GET_IRQ_COUNT, &irq_count);

            process_broadcast_pps();
        }
    }

    close(fd);
    return NULL;
}

static int send_broadcast_group_for_channel(uint8_t can_id, const BroadcastFrameGroup *group) {
    if (!group || can_id >= AXICAN_MAX) {
        return -EINVAL;
    }
    if (can_configs[can_id].state != CAN_STATE_OPENED) {
        printf("[BCAST] CAN%u closed, skip group %u\n", can_id, group->group_id);
        return -EINVAL;
    }

    uint16_t written_frames = 0;
    for (uint16_t i = 0; i < group->frame_count; i++) {
        //        can_id, group->group_id, i,
        //        group->frames[i].can_id,
        //        group->frames[i].can_dlc,
        //        group->frames[i].data[0],
        //        group->frames[i].data[1],
        //        group->frames[i].timestamp);

        pthread_mutex_lock(&can_write_mutex[can_id]);
        if (__atomic_load_n(&app_upgrade_gate, __ATOMIC_ACQUIRE)) {
            pthread_mutex_unlock(&can_write_mutex[can_id]);
            return -EBUSY;
        }
        int rc = write(axican_test[can_id].f_wr.fd, &group->frames[i], sizeof(struct axican_frame));
        pthread_mutex_unlock(&can_write_mutex[can_id]);

        if (rc != sizeof(struct axican_frame)) {
            printf("[BCAST] CAN%u send group %u frame %u failed: %d/%zu\n",
                   can_id, group->group_id, i, rc, sizeof(struct axican_frame));
            app_event_send(EVENT_LEVEL_ERROR, EVENT_CAN_SENT_FAILE, errno, "broadcast CAN send failed");
            return -EIO;
        }
        written_frames++;
    }

    //        can_id, group->group_id, group->frame_count, written_frames);
    return 0;
}

uint32_t take_broadcast_group(uint8_t can_id, BroadcastFrameGroup *group) {
    if (can_id >= AXICAN_MAX || !group) return 0;
    uint32_t result = 0;
    pthread_mutex_lock(&bcast_state_mutex);
    pthread_mutex_lock(&g_bcast_wake[can_id].mutex);
    if (g_bcast_wake[can_id].pending != 0) {
        g_bcast_wake[can_id].pending--;
        if (can_configs[can_id].state == CAN_STATE_OPENED) {
            result = ringbuffer_32ch_get(&g_bcast_group_buf_set, can_id, group, AXICAN_MAX);
        }
    }
    pthread_mutex_unlock(&g_bcast_wake[can_id].mutex);
    pthread_mutex_unlock(&bcast_state_mutex);
    return result;
}

void *can_broadcast_tx_run(void *parameter) {
    struct axican *axican_info = (struct axican *)parameter;
    if (!axican_info) {
        return NULL;
    }

    uint8_t can_id = axican_info->id;
    can_use_normal_sched(can_id, "BCAST", 0);

    while (running) {
        pthread_mutex_lock(&g_bcast_wake[can_id].mutex);
        while (running && g_bcast_wake[can_id].pending == 0) {
            pthread_cond_wait(&g_bcast_wake[can_id].cond, &g_bcast_wake[can_id].mutex);
        }
        if (!running) {
            pthread_mutex_unlock(&g_bcast_wake[can_id].mutex);
            break;
        }
        pthread_mutex_unlock(&g_bcast_wake[can_id].mutex);

        BroadcastFrameGroup group;
        memset(&group, 0, sizeof(group));
        uint32_t get_ret = take_broadcast_group(can_id, &group);
        if (get_ret != 1) {
            continue;
        }

        send_broadcast_group_for_channel(can_id, &group);
    }

    printf("[BCAST] CAN%u broadcast thread exited\n", can_id);
    return NULL;
}
