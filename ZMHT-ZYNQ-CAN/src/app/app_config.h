/*
 * 应用常量：端口、模式、版本、队列和时序参数，保留原值。
 * Application constants: preserve ports, modes, versions, queue and timing values.
 */
#ifndef ZMHT_APP_CONFIG_H
#define ZMHT_APP_CONFIG_H

// 配置监听的四个端口
#define TCP_PORT1 9009   // 命令下发端口
#define TCP_PORT2 9010   // 数据上传端口
#define TCP_PORT3 9011   // 事件/错误上报端口
#define TCP_PORT4 9012   // 上位机下发数据端口
#define DATA_DOWNLOAD_PORT TCP_PORT4

#ifndef PPS_IRQ_DEV_PATH
#define PPS_IRQ_DEV_PATH "/dev/zmuav_pl2ps_irq_2"
#endif

//正常下发数据模式
#define NORMAL_MODE 0X0000
#define ALONG_MODE 0X0001
#define INIT_MODE  0X0002

// 广播调度模式
#define BCAST_MODE_SIMULTANEOUS 1
#define BCAST_MODE_POLLING      2
#define BCAST_MODE_AB_ALTERNATE 3
#define BCAST_ENABLE            1
#define BCAST_CAN_MASK          0x3FU
#define BCAST_MAX_FRAMES_PER_GROUP 128
#define BCAST_GROUP_QUEUE_DEPTH 16
#define BCAST_CAN_WRITE_TIMEOUT_MS 5
#define BCAST_PPS_RX_WINDOW_MS 1000

#define BUFFER_SIZE 4096
#define BUFFER_SIZE_1 1048628
#define SIMULATOR_BUFFER_SIZE 1000  // 单机模拟缓冲区大小
//启动和关闭CAN功能
#define OPEN_CAN_DEVICE 0xAA
#define CLOSE_CAN_DEVICE 0xBB

// 同步字
#define REQ_SYNC_WORD 0x03CCF0FFUL
#define ACK_SYNC_WORD 0x05CCF0FFUL
#define EVNET_SYNC_WORD  0x02CCF0FF
#define PC_ARM_DATA_WORD 0x04CCF0FF
#define PC_STATUS_HEAD 0X499602D2
#define PC_ARM_STATUS_WORD 0xFFF0CC01
#define ARM_APP_VERSION 0x20260701UL
#define VERSION_QUERY_ARM 0xAA
#define VERSION_QUERY_FPGA 0xBB
#define VERSION_QUERY_ARM_PROGRAM 0xAC
#define VERSION_QUERY_FAILED 0xFFFFFFFFUL

/* ARM 程序类型：用于区分普通 CAN 与 CAN FD 版本。 */
#define ARM_PROGRAM_CAN   1U
#define ARM_PROGRAM_CANFD 2U

/* 当前固件固定为普通 CAN 版本。CAN FD 版本只需改为 ARM_PROGRAM_CANFD。 */
#define ARM_PROGRAM_TYPE ARM_PROGRAM_CAN

#if (ARM_PROGRAM_TYPE != ARM_PROGRAM_CAN) && (ARM_PROGRAM_TYPE != ARM_PROGRAM_CANFD)
#error "ARM_PROGRAM_TYPE must be ARM_PROGRAM_CAN (1) or ARM_PROGRAM_CANFD (2)"
#endif

//宏定义
#define CAN_FIFO_TWO_FRAME_SIZE (16)
#define CAN_FIFO_THR_FRAME_SIZE  (4)
#define DEQUEUE_BATCH_SIZE 32
#define DEQUEUE_BATCH_SIZE_1 10
#define POLL_TIMEOUT_MS 100
#define CAN_FRAME_DATA_LEN 16
//用于分包校验是否连续，如果不连续则丢弃，连续则发送
// 定义最大分包数量
#define MAX_PACKETS 32
// 分包超时时间(毫秒)
#define PACKET_TIMEOUT 1000

#endif /* ZMHT_APP_CONFIG_H */
