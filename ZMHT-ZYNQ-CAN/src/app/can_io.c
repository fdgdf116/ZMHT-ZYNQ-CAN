/*
 * CAN收发：保留驱动读取、普通发送及发送反馈监控流程。
 * CAN I/O: retain driver reads, normal transmission and TX-feedback monitoring.
 */
#include "app_internal.h"

/* 每次持续故障只打印一次。 Log once per continuous poll failure. */
static void can_poll_failure(int id, const char *role, bool *reported)
{
    int error = errno;
    if (error == EINTR) return;
    if (!*reported) {
        fprintf(stderr, "[CAN%d %s] poll failed: errno=%d (%s)\n",
                id, role, error, strerror(error));
        *reported = true;
    }
    usleep(10000);
}

/*
 * 本模块私有辅助函数。
 * Module-private helper functions.
 */
static int axican_read_data_t(int fd, int flags, int id, struct axican_frame *tecv_frame,
                     RingBuffer32ChSet *buf_set, uint8_t max_channel);
static int axican_read_data(int fd, int flags, int id, struct axican_frame *recv_frame,
                     RingBuffer32ChSet *buf_set, uint8_t max_channel);
static void can_send_frame(struct axican *axican_info, PC_ARM_DATA_DATA *curr_frame);
static bool ringbuffer_32ch_target_is_inited(RingBuffer32ChSet *set, uint8_t target_ch, uint32_t expected_elem_size);

uint32_t can_rx_take_frames(uint8_t can_id, uint8_t data_mode,
                            struct axican_frame *frames, uint32_t capacity) {
    if (can_id >= AXICAN_MAX || !frames || !capacity ||
        (data_mode != ALONG_MODE && data_mode != NORMAL_MODE)) return 0;

    uint32_t count = 0;
    pthread_mutex_lock(&can_rx_mode_mutex);
    if (__atomic_load_n(&can_configs[can_id].can_type, __ATOMIC_ACQUIRE) == data_mode &&
        (data_mode != NORMAL_MODE || can_configs[can_id].state == CAN_STATE_OPENED)) {
        uint32_t queued = ringbuffer_32ch_len(&g_can_buf_set, can_id, AXICAN_MAX);
        if (capacity > queued) capacity = queued;
        while (count < capacity &&
               ringbuffer_32ch_get(&g_can_buf_set, can_id, &frames[count], AXICAN_MAX) == 1)
            ++count;
    }
    pthread_mutex_unlock(&can_rx_mode_mutex);
    return count;
}

static int axican_read_data_t(int fd, int flags, int id, struct axican_frame *tecv_frame,
                     RingBuffer32ChSet *buf_set, uint8_t max_channel) {
    // 参数合法性检查（新增缓冲区相关校验）
    if (fd < 0 || !tecv_frame || !buf_set) {
        printf("[%s] 错误: 无效参数 (fd=%d, recv_frame=%p, buf_set=%p)\n",
               __func__, fd, (void*)tecv_frame, (void*)buf_set);
        return -1;
    }
    if (id < 0 || id >= max_channel) {
        printf("[%s] 错误: 通道号无效 (id=%d, 最大通道数=%d)\n",
               __func__, id, max_channel);
        return -1;
    }

    int i, rc, frame_count;
    frame_count = axican_get_frame_count(fd);
    if (frame_count <= 0) {
        return 0;
    }
    if(frame_count>=1024)
    {
        printf("frame_count>=1024,frame_count%d",frame_count);
    }
    uint32_t put_result;

    // 循环读取帧并写入环形缓冲区
    for (i = 0; i < frame_count; i++) {
        memset(tecv_frame, 0x0, sizeof(struct axican_frame));

        // 调用axican_read读取数据
        rc = axican_read(fd, flags, (unsigned char *)tecv_frame, sizeof(struct axican_frame));

        if (rc != sizeof(struct axican_frame)) {
            printf("[%s] can%d read count %d data error (实际读取:%d字节)\n",
                   __func__, id, i, rc);
            return i;  // 返回已成功处理的帧数
        }

        // 将数据写入环形缓冲区（指定通道为id）
        put_result = ringbuffer_32ch_put(&g_poll_buf_set, id, tecv_frame, max_channel);
        if (put_result == 0) {
            printf("[CAN%d] 警告: 缓冲区满，监控线程，第%d帧写入失败\n", id, i);
            // 可根据需求选择继续或退出
            // break;
        }
    }

    return frame_count;
}

static int axican_read_data(int fd, int flags, int id, struct axican_frame *recv_frame,
                     RingBuffer32ChSet *buf_set, uint8_t max_channel) {
    // 参数合法性检查（新增缓冲区相关校验）
    if (fd < 0 || !recv_frame || !buf_set) {
        printf("[%s] 错误: 无效参数 (fd=%d, recv_frame=%p, buf_set=%p)\n",
               __func__, fd, (void*)recv_frame, (void*)buf_set);
        return -1;
    }
    if (id < 0 || id >= max_channel) {
        printf("[%s] 错误: 通道号无效 (id=%d, 最大通道数=%d)\n",
               __func__, id, max_channel);
        return -1;
    }

    int i, rc, frame_count;
    frame_count = axican_get_frame_count(fd);
    if (frame_count <= 0) {
        return 0;
    }
    uint32_t put_result;

    // 循环读取帧并写入环形缓冲区
    for (i = 0; i < frame_count; i++) {
        memset(recv_frame, 0x0, sizeof(struct axican_frame));

        // 调用axican_read读取数据
        rc = axican_read(fd, flags, (unsigned char *)recv_frame, sizeof(struct axican_frame));

        if (rc != sizeof(struct axican_frame)) {
            printf("[%s] can%d read count %d data error (实际读取:%d字节)\n",
                   __func__, id, i, rc);
            return i;  // 返回已成功处理的帧数
        }

        // 将数据写入环形缓冲区（指定通道为id）
        put_result = ringbuffer_32ch_put(&g_can_buf_set, id, recv_frame, max_channel);
        if (put_result == 0) {
            printf("[CAN%d] 警告: 缓冲区满，第%d帧写入失败\n", id, i);
            // 可根据需求选择继续或退出
            // break;
        }
    }

    return frame_count;
}

void *can_rx_run(void* parameter) {
    int poll_rc;                  // poll返回值
    int read_rc;                  // 读数据返回值
    unsigned int poll_timeout = 100;
    bool poll_error = false;
    struct axican *axican_info = (struct axican *)parameter;
    int can_id = axican_info->id;
    // 假设fourByteFrames的定义和使用在handle_along_mode中有说明

    can_use_normal_sched(can_id, "RX", 0);

    printf("###### %s axican id:%d ######## \n", __func__, axican_info->id);
    // 参数合法性检查（避免空指针崩溃）
    if (axican_info == NULL) {
        printf("[CAN接收线程] 错误,参数axican_info为空,线程退出\n");
        return NULL;
    }

    while (running) {
        // --------------------------
        // 阶段1：等待CAN设备开启
        // --------------------------
        CanState current_state = can_configs[can_id].state;
        while(running && current_state != CAN_STATE_OPENED)
        {
            usleep(100000);
            current_state = can_configs[can_id].state;
        }
        if (!running) {
            break;
        }

        poll_rc = axican_poll2(axican_info->f_rd.fd, axican_info->f_rd.flags, poll_timeout);
        if (poll_rc >= 0) poll_error = false;

        if (!poll_rc) {
            // 读取CAN数据（axican_read_data返回：成功读取的帧数）
            read_rc = axican_read_data(axican_info->f_rd.fd, axican_info->f_rd.flags, can_id, &axican_info->rx_frame,&g_can_buf_set,AXICAN_MAX);
            // RX日志频率很高，需要排查接收数据时再打开。

            // 错误处理：读取失败（read_rc=0）
            if (read_rc < 0) {
                printf("[CAN%d接收线程] 读取函数错误 flag:%d\n", can_id, axican_info->f_rd.flags);
                usleep(10000); // 短暂休眠避免忙等
            }


        } else if (poll_rc < 0) {
            can_poll_failure(can_id, "RX", &poll_error);
        }

        // // 处理发送通道
        //     }
        // }
    }

    return NULL;
}

static void can_send_frame(struct axican *axican_info, PC_ARM_DATA_DATA *curr_frame) {
    struct axican_frame send_frame;
    int rc;

    memset(&send_frame, 0, sizeof(send_frame));
    send_frame.can_id = curr_frame->idr;
    // send_frame.can_dlc = curr_frame->drcr << 28;
    send_frame.can_dlc = curr_frame->drcr;
    send_frame.data[0] = reverse_4bytes(curr_frame->dw1r);
    send_frame.data[1] = reverse_4bytes(curr_frame->dw2r);
    // 设置时间戳
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) == 0) {
        send_frame.timestamp = (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    } else {
        send_frame.timestamp = 0;
        printf("[CAN%d发送线程] 警告：获取时间戳失败\n", axican_info->id);
    }



    // 发送数据
    // 普通数据是高频发送路径，禁止逐帧打印，避免串口/SSH 日志阻塞发送线程。
    //        axican_info->id, send_frame.can_id, send_frame.can_dlc,
    //        send_frame.data[0], send_frame.data[1], send_frame.timestamp);
    pthread_mutex_lock(&can_write_mutex[axican_info->id]);
    if (__atomic_load_n(&app_upgrade_gate, __ATOMIC_ACQUIRE)) {
        pthread_mutex_unlock(&can_write_mutex[axican_info->id]);
        return;
    }
    rc = write(axican_info->f_wr.fd, &send_frame, sizeof(send_frame));
    pthread_mutex_unlock(&can_write_mutex[axican_info->id]);
    if (rc != sizeof(send_frame)) {
        app_response_send_can_tx(axican_info->id,0x80, 0, &send_frame);
        printf("[CAN%d发送线程] 错误：发送失败 - 写入 %d/%zu 字节\n",
               axican_info->id, rc, sizeof(send_frame));
        app_event_send(EVENT_LEVEL_ERROR, EVENT_CAN_SENT_FAILE, errno, "CAN data send failed");
    } else {
        ++axican_info->w_count;
    }
}

static bool ringbuffer_32ch_target_is_inited(RingBuffer32ChSet *set, uint8_t target_ch, uint32_t expected_elem_size) {
    // 1. 基础参数校验
    if (set == NULL) {
        printf("[RingBuffer] Check failed: Buffer set is NULL\n");
        return false;
    }

    if (target_ch >= 32) {
        printf("[RingBuffer] Check failed: Invalid target channel %u (must be 0-31)\n", target_ch);
        return false;
    }

    // 2. 校验元素大小匹配（确保缓冲区存储正确的数据类型）
    if (set->elem_size != expected_elem_size) {
        printf("[RingBuffer] Check failed: Elem size mismatch for channel %u (exp: %u, act: %u)\n",
               target_ch, expected_elem_size, set->elem_size);
        return false;
    }

    // 3. 校验目标通道的缓冲区是否已创建且有效
    if (set->channels[target_ch] == NULL) {
        printf("[RingBuffer] Check failed: Channel %u buffer not created\n", target_ch);
        return false;
    }

    // 4. 校验目标通道缓冲区的实际数据存储区是否分配成功
    if (set->channels[target_ch]->data == NULL) {
        printf("[RingBuffer] Check failed: Channel %u data buffer is NULL\n", target_ch);
        return false;
    }

    // 5. 校验目标通道缓冲区的基础参数合理性
    ring_buffer_t *target_rb = set->channels[target_ch];
    if (target_rb->esize != expected_elem_size) {
        printf("[RingBuffer] Check failed: Channel %u elem size mismatch (exp: %u, act: %u)\n",
               target_ch, expected_elem_size, target_rb->esize);
        return false;
    }

    if (target_rb->mask + 1 == 0) {  // mask = 容量 - 1，容量为0时 mask = -1（无符号下为最大值）
        printf("[RingBuffer] Check failed: Channel %u has zero capacity\n", target_ch);
        return false;
    }

    // 所有检查通过
    //        target_ch, expected_elem_size, target_rb->mask + 1);
    return true;
}

void *can_tx_run(void* parameter) {
    struct axican *axican_info = (struct axican *)parameter;
    if (!axican_info || (unsigned)axican_info->id >= AXICAN_MAX) return NULL;
    uint8_t can_id = axican_info->id;
    uint32_t elem_size = sizeof(PC_ARM_DATA_DATA);
    PC_ARM_DATA_DATA curr_frame;  // 单帧数据缓冲区

    can_use_normal_sched(can_id, "TX", 0);


    // 检查缓冲区初始化状态
    bool is_ready = ringbuffer_32ch_target_is_inited(
        &g_data_buf_set, can_id, elem_size
    );
    if (!is_ready) {
        printf("[CAN%d发送线程] 错误：缓冲区未初始化，线程退出\n", can_id);
        return NULL;
    }

    while (running) {

        // 等待CAN通道就绪且有数据
        while (running && (can_configs[can_id].state != CAN_STATE_OPENED ||
                          ringbuffer_32ch_len(&g_data_buf_set, can_id,32) == 0)) {
            usleep(1000);

        }

        if (!running) break;

        // 每次只提取1帧数据
        uint32_t get_ret = ringbuffer_32ch_get(
            &g_data_buf_set, can_id, &curr_frame,32
        );

        // 提取失败时等待并重试
        if (get_ret != 1) {
            printf("[CAN%d发送线程] 提取数据失败\n", can_id);
            usleep(1000);
            continue;
        }

        // 校验同步字
        if (curr_frame.head != PC_STATUS_HEAD) {
            printf("[CAN%d发送线程] 无效帧：同步字不匹配（实际:0x%08X,预期:0x%08X)\n",
                   can_id, curr_frame.head, PC_STATUS_HEAD);
            app_event_send(EVENT_LEVEL_ERROR, EVENT_CAN_SENT_FAILE, EINVAL, "Invalid sync word");
            continue;
        }

        // 校验通道匹配性
        uint8_t frame_can_id = curr_frame.ch_id;
        if (frame_can_id != can_id) {
            printf("[CAN%d发送线程] 无效帧：通道不匹配（帧通道:%d,线程通道:%d)\n",
                   can_id, frame_can_id, can_id);
            app_event_send(EVENT_LEVEL_ERROR, EVENT_CAN_SENT_FAILE, EINVAL, "Channel mismatch");
            continue;
        }

        uint8_t sequence = curr_frame.packets_no;
        uint8_t total_packets = curr_frame.packets_sum;

        // 单包数据直接发送
        if (total_packets == 1) {
            can_send_frame(axican_info, &curr_frame);
            continue;
        }

        // One TX worker owns each channel. Shared-driver writes still use can_write_mutex.
        // 每路发送线程独占本路组包缓存，共用驱动的同通道写入仍串行。
        PacketBuffer *pkt_buf = &packet_buffers[can_id];
        time_t current_time = time(NULL);

        // 检查超时并重置
        if (pkt_buf->is_active &&
            (current_time - pkt_buf->last_receive_time) * 1000 > PACKET_TIMEOUT) {
            printf("[CAN%d发送线程] 警告：数据包超时（重置缓冲区)\n", can_id);
            memset(pkt_buf, 0, sizeof(PacketBuffer));
        }

        // 处理第一个包（初始化缓冲区）
        if (sequence == 0) {
            if (total_packets <= 0 || total_packets > DEQUEUE_BATCH_SIZE_1) {
                printf("[CAN%d发送线程] 无效帧：总包数非法（总包数:%d)\n",
                       can_id, total_packets);
                continue;
            }
            memset(pkt_buf, 0, sizeof(PacketBuffer));
            pkt_buf->total_packets = total_packets;
            pkt_buf->is_active = true;
        }

        // 校验数据包状态
        if (!pkt_buf->is_active || sequence >= pkt_buf->total_packets) {
            printf("[CAN%d发送线程] 无效帧：数据包未激活或序号非法（序号:%d,总包数:%d)\n",
                   can_id, sequence, pkt_buf->total_packets);
            continue;
        }

        // 检查包连续性
        if (sequence != pkt_buf->received_packets) {
            printf("[CAN%d发送线程] 无效帧：数据包不连续（序号:%d,已接收包数:%d）\n",
                   can_id, sequence, pkt_buf->received_packets);
            memset(pkt_buf, 0, sizeof(PacketBuffer)); // 重置不连续的包
            continue;
        }

        // 存储当前包
        pkt_buf->frames[sequence] = curr_frame;
        pkt_buf->received_packets++;
        pkt_buf->last_receive_time = current_time;

        // 所有包接收完成，逐帧发送
        if (pkt_buf->received_packets == pkt_buf->total_packets) {
            for (uint8_t j = 0; j < pkt_buf->total_packets; j++) {

                can_send_frame(axican_info, &pkt_buf->frames[j]);
                //usleep(1000);
            }
            memset(pkt_buf, 0, sizeof(PacketBuffer)); // 重置缓冲区
        }

    }

    printf("[CAN%d发送线程] 线程退出\n", can_id);
    return NULL;
}

void *can_tx_monitor_run(void* parameter) {
    struct axican *axican_info = (struct axican *)parameter;
    int can_id = axican_info->id;
    int fd = axican_info->f_wr.fd;
    int flags = axican_info->f_wr.flags;

    // Match the legacy TX monitor without CPU pinning. / 恢复原版发送监控优先级，不绑核。
    struct sched_param param = {0};
    param.sched_priority = sched_get_priority_max(SCHED_FIFO);
    int err = param.sched_priority < 0 ? errno :
              pthread_setschedparam(pthread_self(), SCHED_FIFO, &param);
    if (err != 0) {
        fprintf(stderr, "[CAN%d TX MONITOR] SCHED_FIFO failed: %s, fallback to SCHED_OTHER\n",
                can_id, strerror(err));
        can_use_normal_sched(can_id, "TX MONITOR", 0);
    } else {
        printf("[CAN%d TX MONITOR] SCHED_FIFO priority=%d\n", can_id, param.sched_priority);
    }

    bool poll_error = false;
    while (running) {

        // Finite polling lets shutdown join the monitor thread.
        int rc = axican_poll2(fd, flags, POLL_TIMEOUT_MS);

        if (rc >= 0) poll_error = false;
        if (!rc) {
            // 直接传入栈上缓冲区，避免成员访问开销
            int read_count = axican_read_data_t(axican_info->f_wr.fd, axican_info->f_wr.flags, can_id, &axican_info->tx_frame,&g_can_buf_set,AXICAN_MAX);
            if (read_count < 0) {
                fprintf(stderr, "[CAN%d] 读取错误 (code: %d)\n", can_id, read_count);
            }
            if (read_count > 0) axican_info->count += read_count;
            // POLLOUT 在设备可写时可能持续就绪，无监控帧时休眠避免空转。
            if (read_count <= 0) {
                usleep(100);
            }
        }else if (rc < 0) {
            can_poll_failure(can_id, "TX MONITOR", &poll_error);
        }

    }
    return NULL;
}
