/*
 * 控制命令：保留CAN配置、查询、启停及版本查询处理规则。
 * Commands: retain CAN configuration/query/start-stop and version handling.
 */
#include "app_internal.h"

void app_command_can_config(int sock, ReqPacket *req) {
    (void)sock;
    uint32_t status = 0;
    const char *err_msg = NULL;
    int baud_success = 0;
    int mode_success = 0;

    CanConfigParam *param = (CanConfigParam *)req->data;
    if (param->ch_id >= AXICAN_MAX) {
        const char *err_msg = "Invalid CAN ID";
        app_event_send(EVENT_LEVEL_ERROR,EVENT_CAN_SENT_FAILE,errno,err_msg );
        return;
    }
    if(param->head != PC_STATUS_HEAD)
    {
        const char *err_msg = "DATA HEAND ERR";
        app_event_send(EVENT_LEVEL_ERROR,EVENT_CAN_SENT_FAILE,errno,err_msg );
        return ;
    }
    uint32_t expect_xor_checksum = calculate_xor_checksum((uint8_t *)param,sizeof(CanConfigParam)-4);
    if(param->xor_checksum != expect_xor_checksum)
    {
        const char *err_msg = "xor_checksum ERR";
        app_event_send(EVENT_LEVEL_ERROR,EVENT_CAN_SENT_FAILE,errno,err_msg );
        return ;
    }

    if ((param->CAN_DATA_MODE != ALONG_MODE && param->CAN_DATA_MODE != NORMAL_MODE) ||
        param->type != 0x00) {
        err_msg = "Unsupported CAN data mode";
        app_event_send(EVENT_LEVEL_ERROR, EVENT_CAN_SENT_FAILE, errno, err_msg);
        return;
    }

    if (param->baud_rate > 0 && param->baud_rate <= 1000000) {
        if (axican_set_baud(axican_test[param->ch_id].f_rd.fd, param->baud_rate) != 0) {
            app_event_send(EVENT_LEVEL_ERROR, EVENT_CAN_SENT_FAILE, errno,
                           "CAN set baud rate failed");
        } else {
            can_configs[param->ch_id].baud_rate = param->baud_rate;
            baud_success = 1;
        }
    } else {
        app_event_send(EVENT_LEVEL_ERROR, EVENT_CAN_SENT_FAILE, errno,
                       "Invalid baud rate (0~1000000)");
    }

    switch (param->mode) {
        case ZMUAV_XCAN_MODE_NORMAL:
        case ZMUAV_XCAN_MODE_LOOPBACK:
            if (axican_set_mode(axican_test[param->ch_id].f_rd.fd, param->mode) != 0) {
                app_event_send(EVENT_LEVEL_ERROR, EVENT_CAN_SENT_FAILE, errno,
                               "CAN set mode failed");
            } else {
                can_configs[param->ch_id].mode = param->mode;
                mode_success = 1;
            }
            break;
        default:
            app_event_send(EVENT_LEVEL_ERROR, EVENT_CAN_SENT_FAILE, errno,
                           "RECEIVE DATA MODE OTHER");
            break;
    }

    status = (mode_success && baud_success) ? 0 : 1;
    if (status == 0) {
        /* 仅成功配置后切换RX消费者，出队批次与模式发布保持互斥。
         * Publish the RX consumer mode only after successful hardware configuration.
         */
        pthread_mutex_lock(&can_rx_mode_mutex);
        can_configs[param->ch_id].can_id = param->ch_id;
        can_configs[param->ch_id].valid = 1;
        __atomic_store_n(&can_configs[param->ch_id].can_type,
                         param->CAN_DATA_MODE, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&can_rx_mode_mutex);
    }
    app_response_send_can_config(param->ch_id, status);
}

void app_command_can_info(int sock, ReqPacket *req) {
    if (req->data != NULL) {
        // 2. 将 data 指针转为 uint32_t*，访问前 4 字节数据（注意大小端可能需要调整）
        uint32_t data_value = *(uint32_t *)req->data;
        // 3. 比较数据内容是否为 0xffffffff
        if (data_value != 0xffffffff) {
            const char *err_msg = "RECEIVE DATA NOT 0XFFFFFFFF";
            app_event_send(EVENT_LEVEL_ERROR,EVENT_CAN_SENT_FAILE,errno,err_msg );
            return;
        }
    }
    printf("######CAN 信息查询######\n");
    CanConfigParam can_responses[AXICAN_MAX];
    memset(can_responses, 0, sizeof(can_responses));

    for (uint8_t i = 0; i < AXICAN_MAX; i++) {
        CanConfigParam *can_mage_return_t = &can_responses[i];
        CanDeviceConfig *curr_cfg = &can_configs[i];
        can_mage_return_t->head = 0x499602D2;
        can_mage_return_t->direction = 0x1;
        can_mage_return_t->type = curr_cfg->can_type;
        can_mage_return_t->length = 0x30;
        can_mage_return_t->ch_id = curr_cfg->can_id;
        can_mage_return_t->total_count = app_counter_peek_next();
        can_mage_return_t->ch_count = __atomic_add_fetch(&channel_frame_count[curr_cfg->can_id], 1, __ATOMIC_RELAXED);
        can_mage_return_t->baud_rate = curr_cfg->baud_rate;
        can_mage_return_t->mode = curr_cfg->mode;
        can_mage_return_t->auto_send = 0x1;
        can_mage_return_t->ier = 0x0000;
        can_mage_return_t->Packet_Interval = 0x00000000;
        can_mage_return_t->CAN_DATA_MODE =can_configs[curr_cfg->can_id].can_type;
        memset(can_mage_return_t->reserved, 0, sizeof(can_mage_return_t->reserved));
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        can_mage_return_t->timestamp = (uint64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
        can_mage_return_t->xor_checksum = calculate_xor_checksum((const uint8_t *)can_mage_return_t, sizeof(*can_mage_return_t) - sizeof(can_mage_return_t->xor_checksum));
    }

    app_response_send_can_info(can_responses, AXICAN_MAX);

    const char *ack_msg = "CAN info query processed, result sent via port 9010";
    net_tcp_send_all(sock, ack_msg, strlen(ack_msg));
}

void app_command_version_query(int sock, ReqPacket *req) {
    (void)sock;

    if (!req || reverse_4bytes(req->data_len) != sizeof(uint32_t)) {
        app_response_send_version(req ? req->counter : 0, VERSION_QUERY_FAILED);
        return;
    }

    uint32_t query_type = reverse_4bytes(*(uint32_t *)req->data);
    uint32_t result = VERSION_QUERY_FAILED;

    if (query_type == VERSION_QUERY_ARM) {
        result = ARM_APP_VERSION;
    } else if (query_type == VERSION_QUERY_FPGA) {
        result = VERSION_QUERY_FAILED;
    } else if (query_type == VERSION_QUERY_ARM_PROGRAM) {
        result = ARM_PROGRAM_TYPE;
    }

    app_response_send_version(req->counter, result);
}

void app_command_can_start_stop(int sock, ReqPacket *req) {
    (void)sock;
    CanStartStopParam *param = (CanStartStopParam *)req->data;

    // 校验CAN ID有效性
    printf("##############CAN  ID 0x%08x\n\r",param->can_id);
    if (param->can_id >= AXICAN_MAX) {
        const char *err_msg = "Invalid CAN ID for start/stop";
        app_event_send(EVENT_LEVEL_ERROR, EVENT_CAN_SENT_FAILE, errno, err_msg);
        // 无效ID时也应返回错误响应
        app_response_send_start_stop(1);  // 1表示错误状态
        return;
    }

    uint8_t status = 1;  // 默认错误状态
    printf("CAN RECEIVE STATE CAN ID:%d status: 0x%8X ",param->can_id,param->state);
    uint32_t host_data = ntohl(param->state);
    if(host_data == OPEN_CAN_DEVICE) {
        status = 0;  // 成功状态
        can_configs[param->can_id].state = CAN_STATE_OPENED;
        printf("CAN STATUS OPEN\n\r");
        app_response_send_start_stop(status);
    }
    else if(host_data == CLOSE_CAN_DEVICE) {
        status = 0;  // 成功状态
        can_configs[param->can_id].state = CAN_STATE_CLOSED;
        printf("CAN STATUS CLOSE\n\r");
        app_response_send_start_stop(status);
    }
    else {
        // 错误信息修正：原信息与当前操作不匹配
        const char *err_msg = "Invalid CAN state (expected open/close)";
        app_event_send(EVENT_LEVEL_ERROR, EVENT_CAN_SENT_FAILE, errno, err_msg);
        app_response_send_start_stop(status);  // 发送错误状态
    }
}

size_t command_min_payload_size(uint16_t command) {
    switch (command) {
        case CMD_CAN_CONFIG: return sizeof(CanConfigParam);
        case CMD_CAN_INFO_QUERY: return sizeof(uint32_t);
        case CMD_CAN_BUF_QUERY: return sizeof(CanBufQueryParam);
        case CMD_CAN_START_STOP: return sizeof(CanStartStopParam);
        case CMD_CAN_BROADCAST_CONFIG: return sizeof(BroadcastConfigParam);
        default: return 0;
    }
}
