/*
 * 应用类型：既有协议字段、打包顺序和内部队列类型，不改变布局。
 * Application types: preserve legacy fields, packing order and internal queue types.
 */
#ifndef ZMHT_APP_TYPES_H
#define ZMHT_APP_TYPES_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <pthread.h>
#include <time.h>
#include "axican/axican.h"
#include "app_config.h"

// 事件ID枚举
typedef enum {
    EVENT_CAN_INIT_FAILED = 0x0001, //模块初始化失败
    EVENT_CAN_SENT_FAILE  = 0X0002, //发送失败
} EventID;
typedef enum {
    EVENT_LEVEL_INFO  = 0x0000, //风险
    EVENT_LEVEL_RISK  = 0x0001, //提示
    EVENT_LEVEL_ERROR = 0x0002, //错误
    EVENT_LEVEL_FATAL = 0x0003, //系统挂起
} EventLevel;

// 事件包结构
#pragma pack(push, 1)
typedef struct {
    uint32_t sync_word;
    uint32_t data_len;
    EventLevel event_level;
    EventID event_id;
    uint16_t timestamp;
    uint16_t checksum;
    char description[64];
} EventPacket;
#pragma pack(pop)

//CAN设备定义
typedef enum {
    AXICAN0 = 0,
    AXICAN1,
    AXICAN2,
    AXICAN3,
    AXICAN4,
    AXICAN5,
    AXICAN_MAX
} axican_drv_t;
#define MAX_CHANNELS 32          // 通道数（CAN/DMA/1553B 共用）
#define MAX_TYPES    DATA_TYPE_MAX

// CAN状态枚举
typedef enum {
    CAN_STATE_CLOSED = 0,
    CAN_STATE_OPENED = 1
} CanState;

// CAN属性配置指令结构体
#pragma pack(push, 1)
typedef struct {
    uint32_t head;
    uint8_t direction;
    uint8_t type;
    uint8_t length;
    uint8_t ch_id;
    uint32_t total_count;
    uint32_t ch_count;
    uint32_t baud_rate;
    uint8_t mode;
    uint8_t auto_send;
    uint16_t ier;
    uint32_t Packet_Interval;
    //uint8_t reserved[8];
    uint16_t CAN_DATA_MODE;//新加一个
    uint8_t reserved[6];
    uint64_t timestamp;
    uint32_t xor_checksum;
} CanConfigParam;
#pragma pack(pop)

// 广播调度配置命令结构体（9009端口，命令0x0104）
#pragma pack(push, 1)
typedef struct {
    uint32_t head;
    uint8_t direction;
    uint8_t type;
    uint8_t length;
    uint8_t reserved;
    uint32_t config_count;
    uint8_t enable;
    uint8_t b_mode;
    uint8_t start_group;
    uint8_t start_channel;
    uint32_t active_mask;
    uint32_t group_a_mask;
    uint32_t group_b_mask;
    uint64_t timestamp;
    uint32_t xor_checksum;
} BroadcastConfigParam;
#pragma pack(pop)

typedef struct {
    uint8_t enable;
    uint8_t mode;
    uint8_t start_group;
    uint8_t current_group;
    uint8_t start_channel;
    uint8_t poll_next_channel;
    uint32_t active_mask;
    uint32_t group_a_mask;
    uint32_t group_b_mask;
    uint32_t config_count;
} BroadcastSchedulerConfig;

typedef struct {
    uint32_t group_id;
    uint16_t frame_count;
    struct axican_frame frames[BCAST_MAX_FRAMES_PER_GROUP];
} BroadcastFrameGroup;

typedef struct {
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    uint32_t pending;
} BroadcastChannelWake;

// 记录CAN配置的结构体
typedef struct {
    uint8_t can_id;       //can id
    uint32_t baud_rate;   //波特率
    uint8_t mode;         //模式正常还是回环
    uint8_t can_type;     //正常数据流还是单机模拟
    _Atomic uint8_t valid;        //是否配置有效
    _Atomic CanState state;       //设备是否开启
} CanDeviceConfig;

// CAN信息查询应答包
#pragma pack(push, 1)
typedef struct {
    uint32_t CAN_DATA_RE_HEAD;
    uint32_t CAN_DATA_RE_LENGTH;
    uint16_t CAN_DATA_RE_COUNT;
    uint16_t CAN_DATA_RE_COMMOND;
    uint32_t CAN_DATA_RE_Checksum;
    //CanConfigParam CAN_RE_DATA;
    uint8_t CAN_RE_DATA[];
} CAN_Send_Response_r;
#pragma pack(pop)

// CAN启动和关闭功能应答帧
typedef struct {
    uint32_t CAN_DATA_RE_HEAD;
    uint32_t CAN_DATA_RE_LENGTH;
    uint16_t CAN_DATA_RE_COUNT;
    uint16_t CAN_DATA_RE_COMMOND;
    uint32_t CAN_DATA_RE_Checksum;
    uint32_t CAN_DATA_RE_STATUS;
} CAN_Send_Response;

typedef struct {
    uint32_t CAN_DATA_RE_HEAD;
    uint32_t CAN_DATA_RE_LENGTH;
    uint16_t CAN_DATA_RE_COUNT;
    uint16_t CAN_DATA_RE_COMMOND;
    uint32_t CAN_DATA_RE_Checksum;
    uint32_t version;
} VersionQueryResponse;

// 缓冲区查询请求参数
typedef struct {
    uint32_t buf_type;
} CanBufQueryParam;
#pragma pack(push, 1)
// 上位机下发数据协议格式
typedef struct {
    uint32_t head;
    uint8_t direction;
    uint8_t type;
    uint8_t length;
    uint8_t ch_id;
    uint32_t total_count;
    uint32_t ch_count;
    uint32_t idr;
    uint32_t drcr;
    uint32_t dw1r;
    uint32_t dw2r;
    uint16_t packets_sum;
    uint16_t packets_no;
    uint64_t timestamp;
    uint32_t xor_checksum;
} PC_ARM_DATA_DATA;
#pragma pack(pop)
#pragma pack(push, 1)
// arm返回状态结构体
typedef struct {
    uint32_t PC_arm_head;
    uint32_t PC_arm_length;
    uint16_t PC_arm_conter;
    uint16_t PC_arm_commond;
    uint32_t pc_arm_check;
    uint32_t pc_arm_chind;
    uint32_t head;
    uint8_t direction;
    uint8_t type;
    uint8_t length;
    uint8_t ch_id;
    uint32_t total_count;
    uint32_t ch_count;
    uint32_t idr;
    uint32_t drcr;
    uint32_t dw1r;
    uint32_t dw2r;
    uint8_t states;
    uint8_t xor_states;
    uint16_t reserved2;
    uint64_t timestamp;
    uint32_t xor_checksum;
} ARM_PC_STATUS_DATA;
#pragma pack(pop)
// 单机模拟结构体
#pragma pack(push, 1)
typedef struct {
    uint32_t head;
    uint8_t direction;
    uint8_t type;
    uint16_t length;
    uint8_t channel_id;
    uint32_t total_count;
    uint32_t channel_count;
    uint16_t packet_type;
    uint32_t can_id;
    uint32_t data_type;
    uint16_t rcv_len;
    uint16_t send_len;
    uint8_t reserved;
    uint8_t send_data[256];
} PC_ARM_SIMULATOR_DATA;
#pragma pack(pop)

//1553B协议格式
#pragma pack(push, 1)

#pragma pack(pop)

//DMA协议格式
#pragma pack(push, 1)
typedef struct
{
    uint8_t DMA_CHINNEL;
    uint8_t DMA_REMAIN ;
}PC_DMA_DATA;
#pragma pack(pop)

//秒脉冲数据结构体
#pragma pack(push, 1)
typedef struct {
    uint64_t timestamp;  // 精确时间戳
    uint8_t pulse_flag;  // 脉冲标志
} SecondPulseData;
#pragma pack(pop)

// 上位机下发协议
#pragma pack(push, 1)
// 主协议结构体，包含不同模式的数据

#pragma pack(pop)

typedef enum {
    DATA_TYPE_CAN = 0,       // CAN帧数据
    DATA_TYPE_SECOND_PULSE,  // 秒脉冲数据
    DATA_TYPE_SIMULATOR ,     // 单机模拟数据
    DATA_TYPE_DMA,            //DMA数据
    DATA_TYPE_1553B,          //1553B数据
    DATA_TYPE_MAX               // 总类型数
} DataType;

#pragma pack(push, 1)
//ARM接收CAN数据组帧返回给上位机
typedef struct {
    uint32_t PC_ARM_DATE_HEAD;      // 协议头部
    uint32_t PC_ARM_DATE_LENGTH;    // 数据长度
    uint16_t PC_ARM_DATE_COUNTER;   // 数据包计数器
    uint16_t PC_ARM_DATE_COMMAND;   // 命令类型，用于区分协议格式
    uint32_t PC_ARM_DATE_CHECKSUM;  // 主校验和
    uint32_t PC_ARM_CHIND;

    uint32_t head;
    uint8_t direction;
    uint8_t type;
    uint8_t length;
    uint8_t ch_id;
    uint32_t total_count;
    uint32_t ch_count;
    uint32_t idr;
    uint32_t drcr;
    uint32_t dw1r;
    uint32_t dw2r;
    uint8_t status;
    uint8_t reserved1;
    uint16_t reserved2;
    uint64_t timestamp;
    uint32_t xor_checksum;
}CAN_ARM_PC_DATA;
#pragma pack(pop)

//启动和关闭设备
typedef struct {
    uint32_t can_id;
    uint32_t state;
} CanStartStopParam;

// 命令类型枚举
typedef enum {
    CMD_CAN_BUF_QUERY = 0x0100,
    CMD_CAN_CONFIG = 0x0101,
    CMD_CAN_INFO_QUERY = 0x0102,
    CMD_CAN_START_STOP = 0x0103,
    CMD_CAN_BROADCAST_CONFIG = 0x0104,
    CMD_VERSION_QUERY = 0xFF05
} CmdType;

// 命令请求包结构
#pragma pack(push, 1)
typedef struct {
    uint32_t sync_word;
    uint32_t data_len;
    uint16_t counter;
    uint16_t cmd_type;
    uint32_t checksum;
    uint32_t channel;
    uint8_t data[];
} DATA_ReqPacket;
#pragma pack(pop)
#pragma pack(push, 1)
typedef struct {
    uint32_t sync_word;
    uint32_t data_len;
    uint16_t counter;
    uint16_t cmd_type;
    uint32_t checksum;
    uint8_t data[];
} ReqPacket;
#pragma pack(pop)
//用于分包校验是否连续，如果不连续则丢弃，连续则发送
typedef struct {
    PC_ARM_DATA_DATA frames[DEQUEUE_BATCH_SIZE_1];  // 存储多包数据
    uint8_t total_packets;                      // 总包数
    uint8_t received_packets;                   // 已接收包数
    bool is_active;                             // 缓冲区是否激活（等待多包数据）
    time_t last_receive_time;                   // 最后一包接收时间（超时判断）
} PacketBuffer;

/* 每条下载连接独占半包缓存；保持原来的最大缓存容量。 */
typedef struct {
    size_t used;
    uint8_t bytes[BUFFER_SIZE_1 * 2];
} DownloadStream;
#endif /* ZMHT_APP_TYPES_H */
