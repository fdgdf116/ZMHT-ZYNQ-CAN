/*
 * 应答反馈：保留事件、CAN回包及容量反馈的原有布局和锁范围。
 * Responses: retain event/CAN/capacity layouts and original lock scopes.
 */
#include "app_internal.h"

/*
 * 本模块私有辅助函数。
 * Module-private helper functions.
 */
static void app_response_send_status(CAN_Send_Response *response);
static void app_buffer_snapshot(uint8_t ch, uint32_t values[6], void *context);
static void app_build_buffer_report(MultiChannelBufResponse *report, int periodic);
static void app_response_send_can_rx(int can_id, const struct axican_frame* frame);

void app_event_send(EventLevel level, EventID id, int32_t error_code, const char *msg) {
    (void)error_code;
    if (net_channel_send_begin(&net_event_channel) != 0) return;

    EventPacket event;
    memset(&event, 0, sizeof(event));

    // 填充事件包字段
    event.sync_word = EVNET_SYNC_WORD;
    event.data_len = sizeof(EventPacket);  // 数据总长度
    event.event_level = level;             // 事件级别
    event.event_id = id;                   // 事件ID

    // 获取时间戳（使用当前系统时间）
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    event.timestamp = (uint64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;

    // 复制描述信息
    strncpy(event.description, msg, sizeof(event.description) - 1);

    // 计算校验和（不包含校验和字段本身）
    event.checksum = calculate_xor_checksum((uint8_t *)&event, sizeof(EventPacket) - sizeof(event.checksum));

    // 发送事件包
    ssize_t sent = net_channel_send_locked(&net_event_channel, &event, sizeof(event));
    if (sent != sizeof(event)) {
        perror("Failed to send event");
    } else {
        printf("Sent event (level 0x%04X, id 0x%04X): %s\n", level, id, msg);
    }

    net_channel_send_end(&net_event_channel);
}

void app_response_send_can_config(uint8_t can_id, uint32_t status) {
    if (net_channel_send_begin(&net_response_channel) != 0) {
        printf("No data client connected on port %d, cannot send config response\n", TCP_PORT2);
        return;
    }

    CAN_Send_Response response;
    memset(&response, 0, sizeof(response));
    uint16_t counter = (uint16_t)app_counter_next();
    uint32_t req_sync_length = reverse_4bytes(sizeof(response));
    response.CAN_DATA_RE_HEAD = reverse_4bytes(ACK_SYNC_WORD);
    response.CAN_DATA_RE_LENGTH = req_sync_length;
    response.CAN_DATA_RE_COUNT = counter;
    response.CAN_DATA_RE_COMMOND = htons(0x0101);

    response.CAN_DATA_RE_Checksum = calculate_xor_checksum(
        (const uint8_t*)&response,
        sizeof(response) - sizeof(response.CAN_DATA_RE_Checksum)
    );
    response.CAN_DATA_RE_STATUS = status;

    ssize_t sent = net_channel_send_locked(&net_response_channel, &response, sizeof(response));
    if (sent != sizeof(response)) {
        perror("Failed to send CAN config response");
    } else {
        printf("Sent CAN config response via port %d: CAN ID=%d, Status=%d\n",
               TCP_PORT2, can_id, status);
    }

    net_channel_send_end(&net_response_channel);
}

void app_response_send_can_info(CanConfigParam *devices, uint8_t total_count) {
    if (net_channel_send_begin(&net_response_channel) != 0) {
        printf("No data client connected on port %d, cannot send info response\n", TCP_PORT2);
        return;
    }

    // 计算需要的大小 - 使用实际传入的total_count而非固定的AXICAN_MAX
    size_t response_size = sizeof(CAN_Send_Response_r) + (total_count * sizeof(CanConfigParam));
    printf("CAN SEND: %zu,config:%zu,sizeof(CanConfigParam):%zu\n",sizeof(CAN_Send_Response_r),(total_count * sizeof(CanConfigParam)),sizeof(CanConfigParam));
    // 开辟空间，分配内存
    CAN_Send_Response_r *response = malloc(response_size);
    if (!response) {
        printf("Failed to allocate memory for response");
        net_channel_send_end(&net_response_channel);
        return;
    }
    memset(response, 0, response_size);

    // 填充公共头
    response->CAN_DATA_RE_HEAD = reverse_4bytes(ACK_SYNC_WORD);
    response->CAN_DATA_RE_LENGTH = reverse_4bytes(response_size);

    response->CAN_DATA_RE_COUNT = (uint16_t)app_counter_next();

    response->CAN_DATA_RE_COMMOND = reverse_2bytes(0x0102);
    // 使用实际数量复制数据，避免越界
    memcpy(response->CAN_RE_DATA, devices, total_count * sizeof(CanConfigParam));

    // 修正校验和计算 - 使用正确的大小和指针
    response->CAN_DATA_RE_Checksum = calculate_xor_checksum(
        (uint8_t *)response,
        response_size - sizeof(response->CAN_DATA_RE_Checksum)
    );

    // 打印发送的数据内容（调试用）
    printf("=== 发送的CAN响应数据 ===\n");
    printf("头部: 0x%X\n", response->CAN_DATA_RE_HEAD);
    printf("长度: %u\n", response->CAN_DATA_RE_LENGTH);
    printf("计数器: %d\n", response->CAN_DATA_RE_COUNT);
    printf("命令: 0x%X\n", response->CAN_DATA_RE_COMMOND);
    printf("校验和: 0x%X\n", response->CAN_DATA_RE_Checksum);
    printf("设备数量: %d\n", total_count);
    printf("========================\n");

    // 修正发送数据 - 使用正确的缓冲区指针和大小
    ssize_t sent = net_channel_send_locked(&net_response_channel, response, response_size);
    if (sent == -1) {
        perror("Failed to send CAN info response frame");
    } else if (sent != (ssize_t)response_size) {
        fprintf(stderr, "Incomplete send: %zd of %zu bytes sent\n", sent, response_size);
    } else {
        printf("Sent CAN info response with %d devices via port %d\n", total_count, TCP_PORT2);
    }

    // 释放分配的内存，避免内存泄漏
    free(response);
    net_channel_send_end(&net_response_channel);
}

static void app_response_send_status(CAN_Send_Response *response) {
    if (net_channel_send_begin(&net_response_channel) != 0) {
        printf("No data client connected on port %d, cannot send CAN send response\n", TCP_PORT2);
        return;
    }

    uint32_t total_len = sizeof(CAN_Send_Response);

    ssize_t sent = net_channel_send_locked(&net_response_channel, response, total_len);
    if (sent != total_len) {
        perror("Failed to send CAN send response");
    } else {
        printf("Sent CAN send response via port %d: Status=%d, Command=0x%X\n",
               TCP_PORT2, response->CAN_DATA_RE_STATUS, ntohs(response->CAN_DATA_RE_COMMOND));
    }

    net_channel_send_end(&net_response_channel);
}

void app_response_send_can_tx(uint8_t can_id,uint8_t type, uint8_t status,struct axican_frame *frame) {
    if (net_channel_send_begin(&net_response_channel) != 0) {
        printf("No data client connected, cannot send transmit response\n");
        return;
    }

    ARM_PC_STATUS_DATA response;
    memset(&response, 0, sizeof(response));

    response.PC_arm_head = PC_ARM_STATUS_WORD;
    response.PC_arm_length = reverse_4bytes(sizeof(ARM_PC_STATUS_DATA)-20);
    response.PC_arm_conter=0;
    response.PC_arm_commond=0;
    response.pc_arm_check = 0;
    response.pc_arm_chind =reverse_4bytes(can_id);


    response.head = PC_STATUS_HEAD;
    response.direction = 1;
    response.type = type;
    response.length = 0x30;
    response.ch_id = can_id;
    response.total_count = app_counter_peek_next();
    response.ch_count = __atomic_add_fetch(&channel_frame_count[response.ch_id], 1, __ATOMIC_RELAXED);
    response.idr=frame->can_id;
    response.drcr=frame->can_dlc;
    response.dw1r =frame->data[0];
    response.dw2r = frame->data[1];
    response.states = status;
    response.xor_states = status ;
    response.reserved2 = 0;

    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    response.timestamp = (uint64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
    response.xor_checksum=calculate_xor_checksum((uint8_t *)&response, sizeof(ARM_PC_STATUS_DATA) - 4);

    ssize_t sent = net_channel_send_locked(&net_response_channel, &response, sizeof(response));
    if (sent != sizeof(response)) {
        perror("Failed to send transmit response");
    } else {
    }

    net_channel_send_end(&net_response_channel);
}

static void app_buffer_snapshot(uint8_t ch, uint32_t values[6], void *context) {
    (void)context;
    values[0] = ringbuffer_32ch_avail(&g_data_buf_set, ch, 32);
    values[1] = broadcast_buffer_available(ch);
    values[2] = ringbuffer_32ch_avail(&g_simulator_buf_set, ch, 32);
}

static void app_build_buffer_report(MultiChannelBufResponse *report, int periodic) {
    can_buffer_report_build(report, periodic, app_buffer_snapshot, NULL);
}

void app_command_buffer_query(int sock, ReqPacket *req) {
    (void)sock;
    CanBufQueryParam *param = (CanBufQueryParam *)req->data;
    //代表全部查询
    if (param->buf_type != 0xffffffff) {
        const char *err_msg = "Invalid buffer type (must be 1~3)";
        app_event_send(EVENT_LEVEL_ERROR,EVENT_CAN_SENT_FAILE,errno,err_msg );
        return;
    }
    MultiChannelBufResponse multi_response;
    app_build_buffer_report(&multi_response, 0);
    if (net_channel_send_begin(&net_response_channel) != 0) {
        printf("No data client for buffer query response\n");
        return;
    }

    ssize_t sent = net_channel_send_locked(&net_response_channel, &multi_response, sizeof(multi_response));
    //发送数据给上位机应答帧
    if (sent != sizeof(multi_response)) {
        perror("Failed to send buffer query response");
    } else {
         printf("通道 | 正常数据缓冲区 | 秒脉冲数据缓冲区 | 单机模拟器数据缓冲区\n");
        printf("------------------------------------------------------------\n");
        for (uint8_t ch = 0; ch < 6; ch++) {
            printf("%4d | %14u | %16u | %20u\n",
                   multi_response.channels[ch].channel,
                   multi_response.channels[ch].normal_buf_remaining,
                   multi_response.channels[ch].pulse_buf_remaining,
                   multi_response.channels[ch].sim_buf_remaining);
        }
    }
    net_channel_send_end(&net_response_channel);
}

void app_response_send_start_stop(uint8_t status) {
    // 提取公共的响应发送逻辑为单独函数
    CAN_Send_Response response;
    memset(&response, 0, sizeof(response));
    uint32_t req_sync_length = reverse_4bytes(sizeof(response));
    response.CAN_DATA_RE_HEAD = reverse_4bytes(ACK_SYNC_WORD);
    response.CAN_DATA_RE_LENGTH = req_sync_length;
    response.CAN_DATA_RE_COUNT = (uint16_t)(app_counter_next() - 1);
    response.CAN_DATA_RE_COMMOND =htons(0x0103);
    response.CAN_DATA_RE_STATUS = status;

    // 先设置所有字段再计算校验和（原代码顺序有误，会导致校验和不准确）
    response.CAN_DATA_RE_Checksum = calculate_xor_checksum(
        (const uint8_t*)&response,
        sizeof(response) - sizeof(response.CAN_DATA_RE_Checksum)
    );

    app_response_send_status(&response);
}

void app_response_send_broadcast_config(uint8_t status) {
    CAN_Send_Response response;
    memset(&response, 0, sizeof(response));

    response.CAN_DATA_RE_HEAD = reverse_4bytes(ACK_SYNC_WORD);
    response.CAN_DATA_RE_LENGTH = reverse_4bytes(sizeof(response));
    response.CAN_DATA_RE_COUNT = (uint16_t)app_counter_next();
    response.CAN_DATA_RE_COMMOND = htons(CMD_CAN_BROADCAST_CONFIG);
    response.CAN_DATA_RE_STATUS = status;
    response.CAN_DATA_RE_Checksum = calculate_xor_checksum(
        (const uint8_t *)&response,
        sizeof(response) - sizeof(response.CAN_DATA_RE_Checksum)
    );

    app_response_send_status(&response);
}

void app_response_send_version(uint16_t req_counter, uint32_t version) {
    if (net_channel_send_begin(&net_response_channel) != 0) {
        printf("No data client connected on port %d, cannot send version query response\n", TCP_PORT2);
        return;
    }

    VersionQueryResponse response;
    memset(&response, 0, sizeof(response));

    response.CAN_DATA_RE_HEAD = reverse_4bytes(ACK_SYNC_WORD);
    response.CAN_DATA_RE_LENGTH = reverse_4bytes(sizeof(response.version));
    response.CAN_DATA_RE_COUNT = req_counter;
    response.CAN_DATA_RE_COMMOND = htons(CMD_VERSION_QUERY);
    response.CAN_DATA_RE_Checksum = calculate_xor_checksum(
        (const uint8_t *)&response,
        sizeof(response.CAN_DATA_RE_HEAD) + sizeof(response.CAN_DATA_RE_LENGTH) +
        sizeof(response.CAN_DATA_RE_COUNT) + sizeof(response.CAN_DATA_RE_COMMOND)
    );
    response.version = reverse_4bytes(version);

    ssize_t sent = net_channel_send_locked(&net_response_channel, &response, sizeof(response));
    if (sent != sizeof(response)) {
        perror("Failed to send version query response");
    } else {
        printf("Sent version query response via port %d: result=0x%08X\n", TCP_PORT2, version);
    }

    net_channel_send_end(&net_response_channel);
}

static void app_response_send_can_rx(int can_id, const struct axican_frame* frame) {
    // 1. 初始化响应结构体（避免脏数据）
    CAN_ARM_PC_DATA can_resp = {0};
    can_resp.PC_ARM_DATE_HEAD = PC_ARM_STATUS_WORD;
    can_resp.PC_ARM_DATE_LENGTH = reverse_4bytes(sizeof(CAN_ARM_PC_DATA)-20);
    can_resp.PC_ARM_DATE_COUNTER =0;
    can_resp.PC_ARM_DATE_COMMAND = 0;
    can_resp.PC_ARM_CHIND =reverse_4bytes( can_id);

    can_resp.head = PC_STATUS_HEAD;
    can_resp.direction = 0x1;
    can_resp.type = 0x81;
    can_resp.length = 0x30;  // 固定长度（需确认是否与上位机协议一致）
    can_resp.ch_id = can_id;
    can_resp.total_count = app_counter_next();

    // 从struct axican_frame中获取CAN ID和数据长度
    can_resp.idr = frame->can_id;
    can_resp.drcr = frame->can_dlc;

    // 2. 更新通道帧计数（处理溢出）
    can_resp.ch_count = __atomic_add_fetch(&channel_frame_count[can_id], 1, __ATOMIC_RELAXED);
    can_resp.idr=frame->can_id;
    can_resp.drcr= frame->can_dlc>>28;

    // 3. 填充数据（从struct axican_frame的data字段获取）
    can_resp.dw1r = frame->data[0];  // 协议：仅取data[0]作为dw1r
    can_resp.dw2r = frame->data[1];

    // 4. 使用传入的时间戳
    can_resp.timestamp = frame->timestamp;

    // 计算校验和
    const size_t checksum_len = sizeof(CAN_ARM_PC_DATA) - sizeof(can_resp.xor_checksum);
    can_resp.xor_checksum = calculate_xor_checksum((uint8_t *)&can_resp, checksum_len);

    // 5. 发送给上位机（加锁保护socket资源）
    if (net_channel_send_begin(&net_response_channel) != 0) {
        printf("[CAN%d(NORMAL)] 警告：无上位机连接（端口%d),跳过发送\n", can_id, TCP_PORT2);
        return;
    }

    // 发送响应（检查send返回值，处理部分发送场景）
    const ssize_t sent_len = net_channel_send_locked(&net_response_channel, &can_resp, sizeof(can_resp));
    if (sent_len < 0) {
        fprintf(stderr, "[CAN%d(NORMAL)] 错误：发送上位机失败: %s\n", can_id, strerror(errno));
    } else if (sent_len != sizeof(can_resp)) {
        printf("[CAN%d(NORMAL)] 错误：发送长度不完整（发送：%zd字节,期望：%zu字节)\n",
               can_id, sent_len, sizeof(can_resp));
    } else {
    }
    net_channel_send_end(&net_response_channel);
}

void* can_tx_report_run(void* parameter) {
    if (!parameter)
    {
        printf("[出队线程] 无效参数，线程退出\n");
        return NULL;
    }

    // 获取CAN通道ID并释放参数内存
    int can_id = *(int*)parameter;
    free(parameter);

    can_use_normal_sched(can_id, "TX REPORT", 0);

    // 批量处理配置
    struct axican_frame dequeue_batch[DEQUEUE_BATCH_SIZE];  // 从缓冲区读取的帧数组
    int actual_count = 0;                                   // 实际读取帧数
    uint32_t get_result;
    uint8_t report_type = 0;


    while (running)
    {

        actual_count = 0;
        // 最多读取DEQUEUE_BATCH_SIZE帧，但不超过缓冲区中实际存在的帧数
        uint32_t queued_frames = ringbuffer_32ch_len(&g_poll_buf_set, can_id, 6);
        uint32_t read_count = (queued_frames < DEQUEUE_BATCH_SIZE) ?
                             queued_frames : DEQUEUE_BATCH_SIZE;

        for (uint32_t i = 0; i < read_count; i++)
        {
            // 从指定通道读取一帧数据
            get_result = ringbuffer_32ch_get(&g_poll_buf_set, can_id,&dequeue_batch[i],6);
            if (get_result == 1)
            {
                actual_count++;  // 读取成功，计数+1
            }
            else
            {
                // 读取失败（通常是缓冲区已空），退出循环
                break;
            }
        }
        uint8_t data_mode = __atomic_load_n(&can_configs[can_id].can_type, __ATOMIC_ACQUIRE);
        if(data_mode == ALONG_MODE)
        {
            //82是CAN在单机模式情况下，收到的数据
            report_type=0x82;
        }
        else if(data_mode == NORMAL_MODE)
        {
            //80是正常情况下，收到的数据
            report_type=0x80;
        }
        /* ---- 3. 处理读取到的帧数据 ---- */
        if (actual_count > 0)
        {
            /* 遍历处理每帧数据 */
            for (int i = 0; i < actual_count; i++)
            {
                struct axican_frame *can_frame = &dequeue_batch[i];
                app_response_send_can_tx(can_id, report_type,1, can_frame);
            }
        }
        else
        {
            /* 缓冲区为空，短暂休眠减少CPU占用 */
            usleep(1000);
        }
    } /* end while(running) */

    printf("[CAN%d] 处理线程退出\n", can_id);
    return NULL;
}

void* can_rx_report_run(void* parameter) {
    if (!parameter)
    {
        printf("[出队线程] 无效参数，线程退出\n");
        return NULL;
    }

    // 获取CAN通道ID并释放参数内存
    int can_id = *(int*)parameter;
    free(parameter);

    can_use_normal_sched(can_id, "RX REPORT", 0);

    // 批量处理配置
    struct axican_frame dequeue_batch[DEQUEUE_BATCH_SIZE];  // 从缓冲区读取的帧数组
    int actual_count = 0;                                   // 实际读取帧数
    while (running)
    {
        /* 模式检查与出队是一个事务，避免切入单机模式后继续抢占RX帧。
         * Check mode and dequeue together so ALONG has sole RX ownership after a switch.
         */
        actual_count = can_rx_take_frames(can_id, NORMAL_MODE,
                                          dequeue_batch, DEQUEUE_BATCH_SIZE);
        /* ---- 3. 处理读取到的帧数据 ---- */
        if (actual_count > 0)
        {
            /* 遍历处理每帧数据 */
            for (int i = 0; i < actual_count; i++)
            {
                struct axican_frame *can_frame = &dequeue_batch[i];

                app_response_send_can_rx(can_id, can_frame);
            }
        }
        else
        {
            /* 缓冲区为空，短暂休眠减少CPU占用 */
            usleep(1000);
        }
    } /* end while(running) */

    printf("[CAN%d] 处理线程退出\n", can_id);
    return NULL;
}

void *net_buffer_report_run(void *arg) {
    (void)arg;
    // Report even unchanged capacity. / 恢复原版每轮上报，包括余量不变时。
    for (unsigned i = 0; i < 50 && running; ++i) usleep(100000);
    while (running) {
        if (net_channel_send_begin(&net_download_channel) != 0) {
            usleep(5000);
            continue;
        }
        net_channel_send_end(&net_download_channel);
        MultiChannelBufResponse report;
        app_build_buffer_report(&report, 1);
        net_channel_send(&net_download_channel, &report, sizeof(report));
        usleep(500);
    }
    return NULL;
}
