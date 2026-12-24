/*
 * 单机模拟：保留匹配规则、等待帧数和模拟响应发送顺序。
 * Simulator: retain matching, frame waits and response transmission order.
 */
#include "app_internal.h"

/*
 * 本模块私有辅助函数。
 * Module-private helper functions.
 */
static int determine_response_frames(PC_ARM_SIMULATOR_DATA *frame);
static int can_simulator_send_response(int can_id, int fd, int flags,PC_ARM_SIMULATOR_DATA *match_frame);

static int determine_response_frames(PC_ARM_SIMULATOR_DATA *frame) {
    if (!frame) return 0;
    int re_conunt=0;
    re_conunt = (frame->rcv_len/8)-1;
    return re_conunt;
}

static int can_simulator_send_response(int can_id, int fd, int flags,PC_ARM_SIMULATOR_DATA *match_frame) {
    (void)flags;

    // 入参有效性检查
    if (!match_frame || fd < 0) {
        printf("[CAN%d] 错误：无效参数(match_frame=%p, fd=%d)\n", can_id, match_frame, fd);
        return -1;
    }
     int rc;

    //总共可以回包会多少帧
    int total_frames = match_frame->send_len/ CAN_FRAME_DATA_LEN;
    printf("[CAN%d] 开始回包：总数据长度=%d字节,按%d字节/帧拆分，共需发送%d帧\n",
           can_id, match_frame->send_len, CAN_FRAME_DATA_LEN, total_frames);

    // 1. 准备回包数据
    struct axican_frame response_frame;

    for (int frame_idx = 0; frame_idx < total_frames; frame_idx++)
    {
        memset(&response_frame, 0, sizeof(struct axican_frame));
        //计算出首地址偏移
        memcpy(&response_frame,match_frame->send_data+frame_idx*16,16);
        struct timespec ts;
        if (clock_gettime(CLOCK_REALTIME, &ts) == 0) {
            response_frame.timestamp = (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
        } else {
            response_frame.timestamp = 0;
        }
        pthread_mutex_lock(&can_write_mutex[can_id]);
        if (__atomic_load_n(&app_upgrade_gate, __ATOMIC_ACQUIRE)) {
            pthread_mutex_unlock(&can_write_mutex[can_id]);
            return -EBUSY;
        }
        rc = write(fd, &response_frame, sizeof(response_frame));
        pthread_mutex_unlock(&can_write_mutex[can_id]);
        if (rc != sizeof(response_frame)) {
            printf("[CAN%d发送线程] 错误：发送失败 - 写入 %d/%zu 字节\n",
                can_id, rc, sizeof(response_frame));
            app_event_send(EVENT_LEVEL_ERROR, EVENT_CAN_SENT_FAILE, errno, "CAN along data send failed");
        } else {
         //app_response_send_can_tx(can_id,0x82, 1, &response_frame);
        }
        printf("can_simulator_send_response write\n");
    }

    return 0;
}

void *can_simulator_run(void* parameter) {
    int i, j, match_index = -1;
    struct axican *axican_info = (struct axican *)parameter;
    PC_ARM_SIMULATOR_DATA *matched_sim_frame = NULL;

    // 1. 参数有效性检查
    if (!axican_info) {
        printf("[CAN%d] 无效的axican_info参数,线程退出\n", -1);
        return NULL;
    }

    int can_id = axican_info->id;
    int fd = axican_info->f_wr.fd;
    int flags = axican_info->f_wr.flags;

    can_use_normal_sched(can_id, "SIMULATOR", 0);

    // 2. 数据存储区定义
    // 2.1 单机模拟缓冲区数据（预加载，固定32帧上限）
    PC_ARM_SIMULATOR_DATA buffer_frames[32];
    int buffer_frame_count = 0;               // 实际加载的缓冲区帧数

    // 2.2 队列数据存储（支持多帧命令缓存，需覆盖最大等待帧数）
    struct axican_frame dequeue_batch[DEQUEUE_BATCH_SIZE];  // 单次取帧缓存
    int queue_frame_count = 0;                              // 单次实际取帧数量

    // 2.3 多帧命令等待机制核心变量
    const int MAX_WAIT_FRAMES = 6;
    struct axican_frame wait_cmd_frames[MAX_WAIT_FRAMES];   // 缓存等待中的命令帧
    int wait_frame_count = 0;                               // 当前已缓存的等待帧数
    int target_wait_frames = 0;                             // 匹配后需接收的总命令帧数
    int is_waiting = 0;                                     // 是否处于“等待后续命令帧”状态（0=否，1=是）


    // 3. 预加载：从单机模拟缓冲区读取数据（仅初始化时执行1次）
    while (running) {
        int is_single = (__atomic_load_n(&can_configs[can_id].can_type,
                                        __ATOMIC_ACQUIRE) == ALONG_MODE);
        int sim_ready = (ringbuffer_32ch_len(&g_simulator_buf_set, can_id, 32) >= 7);
        if (is_single && sim_ready) break;
        usleep(100000);  // 1ms休眠，降低等待时CPU占用
    }

    // 读取缓冲区数据到本地缓存
    int counter = ringbuffer_32ch_len(&g_simulator_buf_set, can_id, 32);
    printf("#############CAN%d 单机缓冲区已有 %d 帧\n", can_id, counter);
    for (i = 0; i < counter && i < 32; i++) {  // 限制最大32帧，避免数组越界
        if (ringbuffer_32ch_get(&g_simulator_buf_set, can_id, &buffer_frames[i], 32) == 1) {
            //打印帧序号和基本信息
            printf("\n[CAN%d] 从单机缓冲区取数据：第%d帧 ---------------------\n", can_id, i+1);
            printf("头部标识: 0x%08X\n", buffer_frames[i].head);
            printf("方向: %hhu (0=PC→ARM, 1=ARM→PC)\n", buffer_frames[i].direction);
            printf("类型: 0x%02X\n", buffer_frames[i].type);
            printf("数据长度: %hu 字节\n", buffer_frames[i].length);
            printf("通道ID: %hhu\n", buffer_frames[i].channel_id);
            printf("总计数: %u\n", buffer_frames[i].total_count);
            printf("通道计数: %u\n", buffer_frames[i].channel_count);
            printf("包类型: 0x%04X\n", buffer_frames[i].packet_type);
            printf("CAN ID: 0x%08X\n", buffer_frames[i].can_id);
            printf("数据类型: 0x%08X\n", buffer_frames[i].data_type);
            printf("接收长度: %hu 字节\n", buffer_frames[i].rcv_len);
            printf("发送长度: %hu 字节\n", buffer_frames[i].send_len);
            printf("保留字段: 0x%02X\n", buffer_frames[i].reserved);

            //打印send_data字段（最多显示前16字节，避免输出过长）
            int print_len = (buffer_frames[i].send_len > 16) ? 16 : buffer_frames[i].send_len;
            printf("发送数据 (前%d字节): ", print_len);
            for (int k = 0; k < print_len; k++) {
                printf("%02X ", buffer_frames[i].send_data[k]);
            }
            if (buffer_frames[i].send_len > 16) {
                printf("... (还有%d字节未显示)", buffer_frames[i].send_len - 16);
            }
            printf("\n---------------------------------------------------\n");

            buffer_frame_count++;
        } else {
            printf("[CAN%d] 单机缓冲区取数中断，已取%d帧\n", can_id, buffer_frame_count);
            break;
        }
    }


    // 4. 主循环：处理队列命令帧（核心逻辑）
    while (running) {
        /* NORMAL模式由常规回包线程消费，停用模拟器时清除未完成匹配。
         * NORMAL owns its RX reports; discard pending simulator matches while inactive.
         */
        if (__atomic_load_n(&can_configs[can_id].can_type,
                            __ATOMIC_ACQUIRE) != ALONG_MODE) {
            is_waiting = 0;
            wait_frame_count = 0;
            target_wait_frames = 0;
            matched_sim_frame = NULL;
            usleep(1000);
            continue;
        }

        // 4.2 按当前模式领取数据（单次最多读DEQUEUE_BATCH_SIZE帧）
        memset(dequeue_batch, 0, sizeof(dequeue_batch));  // 清空缓存，避免脏数据
        queue_frame_count = can_rx_take_frames(can_id, ALONG_MODE,
                                               dequeue_batch, DEQUEUE_BATCH_SIZE);

        // 4.3 处理队列取数结果（错误/无数据/有数据）
        if (queue_frame_count < 0) {
            // 取数错误：休眠10ms后重试
            printf("[CAN%d] 队列取出数据出错,休眠10ms\n", can_id);
            usleep(10000);
            continue;
        } else if (queue_frame_count == 0) {
            // 无数据：若处于等待状态，需等待后续帧；否则短休眠
            if (is_waiting) {
                usleep(5000);  // 等待时休眠稍长，避免频繁轮询
            } else {
                usleep(1000);  // 非等待状态，1ms短休眠
            }
            continue;
        } else {
            // 有数据：打印取数信息
        }


        // 4.4 核心逻辑：处理取出的队列帧（分“等待状态”和“非等待状态”）
        for (i = 0; i < queue_frame_count; i++) {
            struct axican_frame *current_frame = &dequeue_batch[i];

            // --------------------------
            // 情况1：已处于“等待后续命令帧”状态（需接收第2帧）
            // --------------------------
            if (is_waiting) {
                // 缓存当前帧
                wait_cmd_frames[wait_frame_count++] = *current_frame;

                // 检查是否已缓存足够帧数：满足则执行处理，否则继续等待
                if (wait_frame_count >= target_wait_frames) {
                    printf("[CAN%d] 已接收全部命令帧（共%d帧),开始处理\n",
                           can_id, target_wait_frames);
                    //  执行多帧命令处理（传入所有缓存的命令帧）
                    if (matched_sim_frame != NULL)
                    {
                        can_simulator_send_response(can_id, fd, flags, matched_sim_frame);
                    }
                    else
                    {
                        printf("[CAN%d] 警告：未找到匹配的单机缓冲区数据\n", can_id);
                    }


                    //如果是多帧的话，将第一帧匹配上的数据给缓冲区，然后将从队列里面取到的所有帧返回给上位机
                    for(int i=0;i<wait_frame_count;i++)
                    {
                        app_response_send_can_tx(can_id, 0x83,1, &wait_cmd_frames[i]);
                    }

                    // 重置等待状态（处理完成，回到初始状态）
                    is_waiting = 0;
                    wait_frame_count = 0;
                    target_wait_frames = 0;
                    matched_sim_frame = NULL;  // 清除匹配帧引用
                    memset(wait_cmd_frames, 0, sizeof(wait_cmd_frames));  // 清空缓存

                }
                /* 本帧已加入等待序列，继续处理同批剩余帧，不能丢弃出队尾部。
                 * This frame belongs to the wait sequence; retain the dequeued batch tail.
                 */
                continue;
            }


            // --------------------------
            // 情况2：未处于等待状态（需对当前帧进行匹配）
            // --------------------------
            match_index = -1;
            target_wait_frames = 0;  // 重置目标等待帧数
            matched_sim_frame = NULL;  // 重置匹配帧

            // 与单机缓冲区数据匹配（CAN ID + data[0]数据类型）
            for (j = 0; j < buffer_frame_count; j++) {
                uint32_t current_can_id_high11 = (current_frame->can_id >> 21) & 0x7FF;
                if ((current_can_id_high11 == buffer_frames[j].can_id )&& (current_frame->data[0] == buffer_frames[j].data_type)) {
                    match_index = j;
                    // 确定需接收的总命令帧数
                    matched_sim_frame = &buffer_frames[j];  // 保存匹配帧引用
                    target_wait_frames = determine_response_frames(&buffer_frames[j]);
                    break;  // 找到匹配后退出循环，避免重复匹配
                }
            }

            // 处理匹配结果（匹配成功/失败）
            if (match_index == -1) {
                // 未匹配：丢弃当前帧
                printf("[CAN%d] 未找到匹配帧，丢弃队列帧（第%d帧)\n", can_id, i+1);
                continue;
            }

            // 匹配成功：根据需接收的命令帧数处理
            if (target_wait_frames == 0) {
                // 需1帧命令：直接处理当前帧
                //直接将数据以四字节发送给
                //通过9010端口，将数据帧发送给上位机
                app_response_send_can_tx(can_id, 0x83,1, current_frame);
                //组包发送给上位机
                can_simulator_send_response(can_id,fd, flags , &buffer_frames[j]);

                continue;

            } else if (target_wait_frames >0 && target_wait_frames <= MAX_WAIT_FRAMES) {
                // 需2帧命令：缓存当前帧，进入等待状态
                printf("[CAN%d] 需%d帧命令,缓存当前帧,要等待第%d帧\n", can_id,target_wait_frames,wait_frame_count+1);
                is_waiting = 1;  // 标记为等待状态
                wait_cmd_frames[wait_frame_count] = *current_frame;  //缓存当前帧
                wait_frame_count += 1;  // 已缓存1帧
            } else {
                // 异常情况：帧数非法，丢弃当前帧
                printf("[CAN%d] 非法的目标命令帧数：%d,丢弃当前帧\n", can_id, target_wait_frames);
                continue;
            }
        }

        // 主循环休眠：避免CPU占用过高（1ms平衡实时性和资源占用）
        usleep(1000);
    }

    printf("[CAN%d] 线程退出(running标志置为false)\n", can_id);
    return NULL;
}
