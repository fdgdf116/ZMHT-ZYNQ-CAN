/*
 * 应答反馈：事件、控制应答及容量反馈。CAN 数据上报见 can_upload.c。
 * Responses: events, control replies and buffer capacity. See can_upload.c for data.
 */
#include "app_internal.h"

/*
 * 本模块私有辅助函数。
 * Module-private helper functions.
 */
static void app_response_send_status(CAN_Send_Response *response);
static void app_buffer_snapshot(uint8_t ch, uint32_t values[6], void *context);
static void app_build_buffer_report(MultiChannelBufResponse *report, int periodic);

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
