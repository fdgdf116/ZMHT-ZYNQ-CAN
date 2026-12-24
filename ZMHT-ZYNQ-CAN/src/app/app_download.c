/*
 * 下载解析：每条连接独享半包缓存，保留原校验与入队顺序。
 * Downloads: retain per-connection framing, validation and enqueue order.
 */
#include "app_internal.h"

/*
 * 本模块私有辅助函数。
 * Module-private helper functions.
 */
static int validate_48byte_can_payload(const PC_ARM_DATA_DATA *frame);
static int enqueue_normal_can_payload(const PC_ARM_DATA_DATA *frame);
static int app_download_enqueue_can(const uint8_t *payload, size_t payload_len, uint32_t packet_channel);

static int validate_48byte_can_payload(const PC_ARM_DATA_DATA *frame) {
    if (!frame) {
        return -EINVAL;
    }
    if (frame->head != PC_STATUS_HEAD || frame->length != sizeof(PC_ARM_DATA_DATA)) {
        return -EINVAL;
    }

    uint32_t expect_xor = calculate_xor_checksum(
        (uint8_t *)frame,
        sizeof(PC_ARM_DATA_DATA) - sizeof(frame->xor_checksum)
    );
    if (frame->xor_checksum != expect_xor) {
        return -EINVAL;
    }

    return 0;
}

static int enqueue_normal_can_payload(const PC_ARM_DATA_DATA *frame) {
    uint8_t can_id = frame->ch_id;

    if (can_id >= AXICAN_MAX || !can_configs[can_id].valid) {
        printf("[9012] normal CAN channel invalid: ch=%u\n", can_id);
        return -EINVAL;
    }

    if (ringbuffer_32ch_avail(&g_data_buf_set, can_id, 32) == 0) {
        app_event_send(EVENT_LEVEL_ERROR, EVENT_CAN_SENT_FAILE, -ENOMEM, "normal CAN buffer full");
        return -ENOMEM;
    }

    return (ringbuffer_32ch_put(&g_data_buf_set, can_id, frame, 32) == 1) ? 0 : -ENOMEM;
}

static int app_download_enqueue_can(const uint8_t *payload, size_t payload_len, uint32_t packet_channel) {
    const size_t frame_size = sizeof(PC_ARM_DATA_DATA);
    if (!payload || payload_len == 0 || (payload_len % frame_size) != 0) {
        return -EINVAL;
    }

    size_t frame_count = payload_len / frame_size;
    if (frame_count == 0 || frame_count > BCAST_MAX_FRAMES_PER_GROUP) {
        return -EINVAL;
    }

    PC_ARM_DATA_DATA *frames = (PC_ARM_DATA_DATA *)payload;

    for (size_t i = 0; i < frame_count; i++) {
        if (validate_48byte_can_payload(&frames[i]) != 0) {
            printf("[9012] 48-byte payload invalid at index %zu\n", i);
            return -EINVAL;
        }
    }

    if (frame_count == 1) {
        PC_ARM_DATA_DATA *frame = &frames[0];
        if (frame->type == 0x01) {
            return enqueue_normal_can_payload(frame);
        }
        if (frame->type == 0x02) {
            if (packet_channel >= AXICAN_MAX) {
                return -EINVAL;
            }
            return enqueue_broadcast_group((uint8_t)packet_channel, frame, 1);
        }

        return -EINVAL;
    }

    for (size_t i = 0; i < frame_count; i++) {
        if (frames[i].type != 0x02) {
            printf("[9012] multi 48-byte payload contains non-broadcast type 0x%02X at index %zu\n",
                   frames[i].type, i);
            return -EINVAL;
        }
    }

    if (packet_channel >= AXICAN_MAX) {
        return -EINVAL;
    }
    return enqueue_broadcast_group((uint8_t)packet_channel, frames, frame_count);
}

void app_download_parse(DownloadStream *stream) {
    if (!stream || stream->used > sizeof(stream->bytes)) return;
    uint8_t *buffer = stream->bytes;
    const size_t temp_buf_max = sizeof(stream->bytes);

    // 步骤2：结构化解析数据包（减少重复计算）
    size_t offset = 0;
    size_t valid_count = 0, error_count = 0;
    const size_t req_header_size = sizeof(DATA_ReqPacket);
    const uint32_t expected_sync = PC_ARM_DATA_WORD;


    while (offset + req_header_size <= stream->used) {


        // 解析头部（避免重复指针转换）
        DATA_ReqPacket *req = (DATA_ReqPacket*)(buffer + offset);
        uint32_t payload_size = reverse_4bytes(req->data_len);
        if (reverse_4bytes(req->sync_word) != expected_sync) {
            offset++;
            error_count++;
            continue;
        }
        const uint32_t checksum_len = sizeof(req->sync_word) + sizeof(req->data_len) +
                                      sizeof(req->counter) + sizeof(req->cmd_type);
        if (req->checksum != calculate_xor_checksum(buffer + offset, checksum_len) ||
            payload_size > temp_buf_max - req_header_size) {
            /* 包头不可信，不能使用它的长度跳过数据或等待半包。 */
            offset++;
            error_count++;
            continue;
        }
        const size_t pkg_total_len = req_header_size + (size_t)payload_size;
        if (pkg_total_len > stream->used - offset) break;

        // 按命令类型处理（减少嵌套层级）
        uint16_t req_sync_datecmd=reverse_2bytes(req->cmd_type);
        const size_t payload_len = reverse_4bytes(req->data_len);
        uint32_t packet_channel = reverse_4bytes(req->channel);
        if ((req_sync_datecmd == 0x0001 || req_sync_datecmd == 0x0002) &&
            payload_len >= sizeof(PC_ARM_DATA_DATA) &&
            (payload_len % sizeof(PC_ARM_DATA_DATA)) == 0) {
            if (app_download_enqueue_can(req->data, payload_len, packet_channel) == 0) {
                valid_count++;
            } else {
                error_count++;
            }
            offset += pkg_total_len;
            continue;
        }

        uint8_t can_id = 0;
        DataType data_type = DATA_TYPE_MAX;
        const void *data_ptr = req->data;
        bool valid = true;

        switch (req_sync_datecmd) {
            case 0x0001: { // 正常CAN数据
                if (payload_len < sizeof(PC_ARM_DATA_DATA)) {
                    valid = false;
                    break;
                }
                PC_ARM_DATA_DATA *hdr = (PC_ARM_DATA_DATA*)data_ptr;
                if (hdr->length < sizeof(*hdr) || hdr->length > payload_len ||
                    hdr->length % sizeof(uint32_t) != 0) {
                    valid = false;
                    break;
                }

                if (hdr->head != PC_STATUS_HEAD) {
                    printf("[9012] CAN inner sync invalid (offset=%zu, val=0x%08X)\n", offset, hdr->head);
                    valid = false;
                    break;
                }

                const uint32_t crc_range = hdr->length - sizeof(hdr->xor_checksum);
                if (hdr->xor_checksum != calculate_xor_checksum((uint8_t*)hdr, crc_range)) {
                    printf("[9012] CAN inner checksum mismatch (offset=%zu, got=0x%08X)\n",
                           offset, hdr->xor_checksum);
                    valid = false;
                    break;
                }

                can_id = hdr->ch_id;
                data_type = DATA_TYPE_CAN;
                // 通道有效性校验
                if (can_id >= AXICAN_MAX || !can_configs[can_id].valid) {
                    printf("[9012] Invalid CAN channel %d (max=%d, valid=%d)\n",
                           can_id, AXICAN_MAX,
                           can_id < AXICAN_MAX ? can_configs[can_id].valid : 0);
                    valid = false;
                }
                break;
            }

            case 0x0003: { // 模拟数据
                printf("[9012 parser] Processing simulator data packet (offset=%zu)\n", offset);
                if (payload_len < sizeof(PC_ARM_SIMULATOR_DATA)) {
                    valid = false;
                    break;
                }
                PC_ARM_SIMULATOR_DATA *sim = (PC_ARM_SIMULATOR_DATA*)data_ptr;
                if (sim->channel_id >= g_simulator_buf_set.max_channel ||
                    sim->send_len > sizeof(sim->send_data)) {
                    valid = false;
                    break;
                }

                if (sim->head != PC_STATUS_HEAD) {
                    printf("sim->head:0x%08x along_data PC_STATUS_HEAD:0x%08x\n",sim->head,PC_STATUS_HEAD);
                    valid = false;
                    break;
                }

                can_id = sim->channel_id;
                data_type = DATA_TYPE_SIMULATOR;
                break;
            }

            case 0x0002: { // 秒脉冲数据
                if (payload_len < sizeof(SecondPulseData)) {
                    valid = false;
                    break;
                }
                printf("[9012 parser] Processing second pulse data (offset=%zu)\n", offset);
                can_id = 0; // 固定通道
                data_type = DATA_TYPE_SECOND_PULSE;
                break;
            }

            case 0x0005: { // DMA数据
                printf("[9012 parser] Processing DMA data (offset=%zu)\n", offset);
                if (payload_len < sizeof(PC_DMA_DATA)) {
                    valid = false;
                    break;
                }
                PC_DMA_DATA *dma = (PC_DMA_DATA*)data_ptr;
                can_id = dma->DMA_CHINNEL;
                data_type = DATA_TYPE_DMA;
                printf("[9012 parser] DMA data validated - channel=%d\n", can_id);
                break;
            }

            default:
                printf("[9012] Unknown cmd_type 0x%04X (offset=%zu)\n", req_sync_datecmd, offset);
                valid = false;
                break;
        }

        // 入队处理（根据数据类型选择缓冲区）
        if (valid && data_type != DATA_TYPE_MAX) {
            // 按类型选择目标缓冲区
            RingBuffer32ChSet *target_buf = NULL;
            switch (data_type) {
                case DATA_TYPE_CAN:
                    target_buf = &g_data_buf_set;
                    break;
                case DATA_TYPE_SIMULATOR:
                    target_buf = &g_simulator_buf_set;
                    break;
                case DATA_TYPE_SECOND_PULSE:
                    target_buf = &g_pulse_buf_set;
                    printf("[9012 queue] Target buffer: Pulse data set\n");
                    break;
                // DMA数据可根据需求添加对应缓冲区
                default:
                    valid = false;
                    printf("[9012 queue] No target buffer for data type %d\n", data_type);
                    break;
            }

            // 缓冲区入队（带容量检查）
            if (valid && target_buf) {
                // 提前检查缓冲区剩余空间
                size_t available = ringbuffer_32ch_avail(target_buf, can_id, 32);
                if (available == 0) {
                    printf("[9012 queue] Buffer full (ch=%d, type=%d) - no available space\n",
                           can_id, data_type);
                    app_event_send(EVENT_LEVEL_ERROR, EVENT_CAN_SENT_FAILE, -ENOMEM, "buffer full");
                    error_count++;
                } else if (ringbuffer_32ch_put(target_buf, can_id, data_ptr, 32) > 0) {
                    valid_count++;
                } else {
                    printf("[9012 queue] Failed to enqueue (ch=%d, type=%d)\n", can_id, data_type);
                    error_count++;
                }
            } else {
                printf("[9012 queue] Invalid target buffer (ch=%d, type=%d)\n", can_id, data_type);
                error_count++;
            }
        } else {
            error_count++;
        }

        offset += pkg_total_len;
    }

    // 高效处理剩余数据（减少内存移动）
    if (offset > 0) {
        if (offset < stream->used) {
            const size_t remaining = stream->used - offset;
            memmove(buffer, buffer + offset, remaining);
            stream->used = remaining;
        } else {
            stream->used = 0;
        }
    }
}

void *net_client_handle_download(void *client_socket) {
    int sock = *(int *)client_socket;
    free(client_socket);
    DownloadStream *stream = calloc(1, sizeof(*stream));
    if (!stream) {
        perror("allocate 9012 stream");
        close(sock);
        return NULL;
    }
    ssize_t bytes_read;

    net_tcp_configure_client(sock);

    char peer[INET_ADDRSTRLEN] = "?";
    struct sockaddr_in remote = {0};
    socklen_t remote_len = sizeof(remote);
    if (getpeername(sock, (struct sockaddr *)&remote, &remote_len) == 0 &&
        remote.sin_family == AF_INET)
        inet_ntop(AF_INET, &remote.sin_addr, peer, sizeof(peer));
    printf("[CAN:9012] connected fd=%d peer=%s:%u\n", sock, peer, ntohs(remote.sin_port));
    const char *reason = "shutdown";

    pthread_mutex_lock(&download_process_mutex);
    int attached = net_channel_attach(&net_download_channel, sock, NET_DOWNLOAD_PORT);
    pthread_mutex_unlock(&download_process_mutex);
    if (attached != 0) { free(stream); close(sock); return NULL; }

    while (running) {
        // 读取TCP数据（可能包含多个DATA_ReqPacket）
        size_t space = sizeof(stream->bytes) - stream->used;
        if (space == 0) { reason = "receive buffer full"; break; }
        size_t receive_size = space < BUFFER_SIZE_1 ? space : BUFFER_SIZE_1;
        bytes_read = recv(sock, stream->bytes + stream->used, receive_size, 0);
        if (bytes_read < 0 && errno == EINTR) continue;
        if (bytes_read <= 0) {
            reason = bytes_read < 0 ? strerror(errno) : "EOF or local shutdown";
            break;
        }
        stream->used += (size_t)bytes_read;
        pthread_mutex_lock(&download_process_mutex);
        int is_current = net_channel_is_current(&net_download_channel, sock, NET_DOWNLOAD_PORT);
        if (is_current && __atomic_load_n(&app_upgrade_gate, __ATOMIC_ACQUIRE)) {
            /* Do not replay data buffered during a failed upgrade on resume. */
            pthread_mutex_unlock(&download_process_mutex);
            reason = "maintenance";
            break;
        }
        if (is_current) app_download_parse(stream);
        pthread_mutex_unlock(&download_process_mutex);
        if (!is_current) { reason = "connection replaced"; break; }

    }

    net_channel_detach(&net_download_channel, sock);
    printf("[CAN:9012] disconnected fd=%d peer=%s:%u reason=%s buffered=%zu\n",
           sock, peer, ntohs(remote.sin_port), reason, (size_t)stream->used);
    free(stream);
    close(sock);
    return NULL;
}
