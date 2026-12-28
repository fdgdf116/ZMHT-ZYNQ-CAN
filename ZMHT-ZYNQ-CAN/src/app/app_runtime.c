/*
 * 运行生命周期：原主函数的初始化、线程创建和退出顺序原样迁移。
 * Runtime: preserve the original initialization, worker creation and shutdown order.
 */
#include "app_internal.h"
#include "upgrade/upgrade_network.h"

/*
 * 本模块私有辅助函数。
 * Module-private helper functions.
 */
static void destroy_all_ring_buffers(void);
static void sigint_handler(int sig);

static void destroy_all_ring_buffers(void) {
    // 销毁核心数据环形缓冲区
    ringbuffer_32ch_destroy(&g_data_buf_set, 32);

    // 销毁模拟器数据环形缓冲区
    ringbuffer_32ch_destroy(&g_simulator_buf_set, 32);

    // 销毁秒脉冲数据环形缓冲区
    ringbuffer_32ch_destroy(&g_pulse_buf_set, 32);

    // 销毁CAN接收数据队列缓冲区
    ringbuffer_32ch_destroy(&g_can_buf_set, 6);  // 注意这里是6个通道（与初始化对应）

    // 销毁CAN监控数据队列缓冲区
    ringbuffer_32ch_destroy(&g_poll_buf_set, 6);  // 6个通道（与初始化对应）

    // 销毁每通道广播组缓冲区
    ringbuffer_32ch_destroy(&g_bcast_group_buf_set, 6);

    printf("所有环形缓冲区已销毁\n");
}

static void sigint_handler(int sig) {
    (void)sig;
    running = 0;
}

int app_run(void) {
    int ret, id;
    pthread_t recv_tid[AXICAN_MAX];
    pthread_t send_tid[AXICAN_MAX];
    pthread_t report_tid;
    pthread_t send_data_tid[AXICAN_MAX];
    pthread_t along_data_tid[AXICAN_MAX];
    pthread_t bcast_send_tid[AXICAN_MAX];
    pthread_t pps_tid;
    pthread_t report_workers[2 * AXICAN_MAX];
    unsigned worker_count = 0;
    int report_error = 0;
    unsigned int baud, mode;
    int pps_thread_started = 0;
    int report_thread_started = 0;

    // 先重置创建者的调度，TCP 监听/连接、上报及 PPS 线程继承普通调度。
    can_use_normal_sched(-1, "CAN MAIN", 0);

    /* Keep a peer disconnect from terminating the whole CAN/TCP process. */
    signal(SIGPIPE, SIG_IGN);

    signal(SIGINT, sigint_handler);
    signal(SIGTERM, sigint_handler);


    for (int i = 0; i < AXICAN_MAX; i++) {
        pthread_mutex_init(&can_write_mutex[i], NULL);
        pthread_mutex_init(&g_bcast_wake[i].mutex, NULL);
        pthread_cond_init(&g_bcast_wake[i].cond, NULL);
        g_bcast_wake[i].pending = 0;
    }

    ret = ringbuffer_32ch_init(&g_data_buf_set, sizeof(PC_ARM_DATA_DATA), 65536*2,32);
    if (ret != 0) {
        perror("初始化核心数据环形缓冲区失败");
        destroy_all_ring_buffers();
        return -1;
    }
    // 2. 初始化模拟器数据缓冲区（PC_ARM_SIMULATOR_DATA类型，每个通道容量32帧）
    ret = ringbuffer_32ch_init(&g_simulator_buf_set, sizeof(PC_ARM_SIMULATOR_DATA), 32,32);
    if (ret != 0) {
        perror("初始化模拟器数据环形缓冲区失败");
        destroy_all_ring_buffers();
        return -1;
    }
    // 3. 初始化秒脉冲数据缓冲区（SecondPulseData类型，每个通道容量2048帧）
    ret = ringbuffer_32ch_init(&g_pulse_buf_set, sizeof(SecondPulseData), 2048,32);
    if (ret != 0) {
        perror("初始化秒脉冲数据环形缓冲区失败");
        destroy_all_ring_buffers();
        return -1;
    }
    //创建CAN接收数据正常数据的队列6个队列
    ret = ringbuffer_32ch_init(&g_can_buf_set,sizeof(struct axican_frame),32768,6);
    if (ret != 0) {
        perror("初始化CAN队列缓冲区失败");
        destroy_all_ring_buffers();
        return -1;
    }
    //创建CAN监控数据正常数据的队列6个队列
    ret = ringbuffer_32ch_init(&g_poll_buf_set,sizeof(struct axican_frame),32768,6);
    if (ret != 0) {
        perror("初始化CAN队列缓冲区失败");
        destroy_all_ring_buffers();
        return -1;
    }

    ret = ringbuffer_32ch_init(&g_bcast_group_buf_set, sizeof(BroadcastFrameGroup), BCAST_GROUP_QUEUE_DEPTH, AXICAN_MAX);
    if (ret != 0) {
        perror("初始化广播组缓冲区失败");
        destroy_all_ring_buffers();
        return -1;
    }

    printf("所有环形缓冲区初始化完成(核心数据:131072帧/通道,模拟器:32帧/通道,秒脉冲:2048帧/通道）\n");

    // 初始化CAN设备
    for (id = 0; id < AXICAN_MAX; id++) {
        memset(&axican_test[id], 0x0, sizeof(axican_test[id]));

        axican_test[id].id = id;
        axican_test[id].f_rd.fd = open(axican_drv_name[id], O_RDONLY | O_CLOEXEC);
        axican_test[id].f_wr.fd = open(axican_drv_name[id], O_WRONLY | O_CLOEXEC);

        if (axican_test[id].f_rd.fd < 0) {
            char err_msg[64];
            snprintf(err_msg, sizeof(err_msg), "CAN%d read open failed: %s", id, strerror(errno));
            app_event_send(EVENT_LEVEL_ERROR,EVENT_CAN_INIT_FAILED, errno, err_msg);

            printf("axican%d Open read failed with error: %s\n", id, strerror(errno));
            return -1;
        }
        if (axican_test[id].f_wr.fd < 0) {
            char err_msg[64];
            snprintf(err_msg, sizeof(err_msg), "CAN%d write open failed: %s", id, strerror(errno));
            app_event_send(EVENT_LEVEL_ERROR,EVENT_CAN_SENT_FAILE,errno,err_msg );
            printf("%s\n", err_msg);
            return -1;
        }

        axican_test[id].f_wr.flags = AXICAN_WRITE_FLAG;
        axican_test[id].f_rd.flags = AXICAN_READ_FLAG;

        baud = 500000;
        mode = ZMUAV_XCAN_MODE_LOOPBACK;
        can_configs[id].can_id = id;
        can_configs[id].baud_rate = baud;
        can_configs[id].mode = mode;
        can_configs[id].valid = 1;
        can_configs[id].state = CAN_STATE_CLOSED;
        can_configs[id].can_type = INIT_MODE;
        ret = axican_set_baud(axican_test[id].f_rd.fd, baud);
        if (ret) {
            char err_msg[64];
            snprintf(err_msg, sizeof(err_msg), "CAN%d set baud failed: %s", id, strerror(errno));
            app_event_send(EVENT_LEVEL_ERROR,EVENT_CAN_SENT_FAILE,errno,err_msg );

            printf("%s\n", err_msg);
            return -1;
        }

        ret = axican_set_mode(axican_test[id].f_rd.fd, mode);
        if (ret) {
            char err_msg[64];
            snprintf(err_msg, sizeof(err_msg), "CAN%d set mode failed: %s", id, strerror(errno));
            app_event_send(EVENT_LEVEL_ERROR,EVENT_CAN_SENT_FAILE,errno,err_msg );
            printf("%s\n", err_msg);
            return -1;
        }

        ret = pthread_create(&recv_tid[id], NULL, can_rx_run, &axican_test[id]);
        if(ret != 0){
            char err_msg[64];
            snprintf(err_msg, sizeof(err_msg), "CAN%d create recv thread failed", id);
            app_event_send(EVENT_LEVEL_ERROR,EVENT_CAN_SENT_FAILE,errno,err_msg );
            printf("%s\n", err_msg);
            return -1;
        }

        ret = pthread_create(&send_tid[id], NULL, can_tx_run, &axican_test[id]);
        if(ret != 0){
            printf("can send pthread_create error \n");
            return -1;
        }
        ret = pthread_create(&send_data_tid[id], NULL, can_tx_monitor_run, &axican_test[id]);
        if(ret != 0){
            printf("can send pthread_create error \n");
            return -1;
        }
        //创建各路单机模拟线程
        ret = pthread_create(&along_data_tid[id], NULL, can_simulator_run, &axican_test[id]);
        if(ret != 0){
            printf("can send pthread_create error \n");
            return -1;
        }

        ret = pthread_create(&bcast_send_tid[id], NULL, can_broadcast_tx_run, &axican_test[id]);
        if(ret != 0){
            printf("broadcast send pthread_create error \n");
            return -1;
        }
    }

    ret = can_upload_start();
    if (ret != 0) {
        fprintf(stderr, "CAN 9010 upload thread: %s\n", strerror(ret));
        return -1;
    }
    if (app_network_start() != 0) {
        can_upload_stop();
        perror("start application network");
        return -1;
    }
    if (pthread_create(&report_tid, NULL, net_buffer_report_run, NULL) == 0)
    {
        report_thread_started = 1;
    }

    if (pthread_create(&pps_tid, NULL, can_pps_run, NULL) != 0)
    {
        perror("Failed to create PPS irq thread");
    } else {
        pps_thread_started = 1;
    }
    /* Never run silently with an unserviced RX or feedback queue. */
    for (unsigned i = 0; i < 2 * AXICAN_MAX; ++i) {
        int *arg = malloc(sizeof(*arg));
        if (arg) {
            *arg = i % AXICAN_MAX;
            report_error = pthread_create(&report_workers[i], NULL,
                i < AXICAN_MAX ? can_tx_report_run : can_rx_report_run, arg);
        } else {
            report_error = ENOMEM;
        }
        if (report_error) {
            free(arg);
            fprintf(stderr, "CAN 9010 report worker %u: %s\n", i, strerror(report_error));
            running = 0;
            break;
        }
        ++worker_count;
    }

    while (running) {
        sleep(1);
        can_upload_log_pressure();
    }

    upgrade_network_stop();
    net_tcp_stop();
    can_upload_stop();
    net_discovery_stop();
    upgrade_manager_stop();
    if (report_thread_started) pthread_join(report_tid, NULL);
    for (int id = 0; id < AXICAN_MAX; id++) {
        pthread_mutex_lock(&g_bcast_wake[id].mutex);
        pthread_cond_signal(&g_bcast_wake[id].cond);
        pthread_mutex_unlock(&g_bcast_wake[id].mutex);
    }

    // 清理资源
    for (int id = 0; id < AXICAN_MAX; id++) {
            if (pthread_join(recv_tid[id], NULL) != 0) {
                perror("pthread_join recv_tid failed");
            }
            if (pthread_join(send_tid[id], NULL) != 0) {
                perror("pthread_join send_tid failed");
            }
            if (pthread_join(along_data_tid[id], NULL) != 0) {
                perror("pthread_join along_data_tid failed");
            }
            if (pthread_join(send_data_tid[id], NULL) != 0) {
                perror("pthread_join send_data_tid failed");
            }
            if (pthread_join(bcast_send_tid[id], NULL) != 0) {
                perror("pthread_join bcast_send_tid failed");
            }

            // 关闭CAN设备文件描述符（线程已退出，不会再访问）
            close(axican_test[id].f_rd.fd);
            close(axican_test[id].f_wr.fd);
            printf("CAN%d device closed\n", id);

        }
    printf("All CAN threads exited and devices closed\n");
    /* 2. 等待两组出队线程 */
    for (unsigned i = 0; i < worker_count; ++i)
        pthread_join(report_workers[i], NULL);


    if (pps_thread_started) {
        pthread_join(pps_tid, NULL);
    }

    //销毁缓冲区
    destroy_all_ring_buffers();

	    pthread_mutex_destroy(&data_counter_mutex);
    pthread_mutex_destroy(&bcast_state_mutex);
    pthread_mutex_destroy(&bcast_cfg_mutex);
    pthread_mutex_destroy(&bcast_group_id_mutex);
    pthread_mutex_destroy(&bcast_rx_gate_mutex);
    for (int i = 0; i < AXICAN_MAX; i++) {
        pthread_mutex_destroy(&can_write_mutex[i]);
        pthread_mutex_destroy(&g_bcast_wake[i].mutex);
        pthread_cond_destroy(&g_bcast_wake[i].cond);
    }

    printf("All resources released\n");
    return report_error ? -1 : 0;
}
