/*
 * 环形缓冲区接口：管理元素队列和多通道容量，不承担网络或CAN协议。
 * Ring-buffer API: manage element queues/capacity, not network or CAN protocols.
 * 调用方负责生产者、消费者及重置之间的并发协调。
 * Callers coordinate concurrent producers, consumers and resets.
 */
#ifndef _RINGBUFFER_H_
#define _RINGBUFFER_H_

#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

// -------------------------- 环形缓冲区基础结构 --------------------------
/* Concurrent put/get support one producer and one consumer, or external locks.
 * 并发读写支持单生产者/单消费者；多生产者或多消费者仍须由调用方串行化。
 * Use the API for running indices; reset/destroy require access exclusion.
 * 运行期间经接口访问索引；重置和销毁必须排除并发访问。 */
typedef struct {
    uint8_t *data;              // 实际数据存储缓冲区
    uint32_t in;                // 写入指针（元素计数）
    uint32_t out;               // 读取指针（元素计数）
    uint32_t mask;              // 索引掩码（容量-1，用于快速取模）
    uint32_t esize;             // 单个元素大小（字节）
} ring_buffer_t;

// -------------------------- 32通道缓冲区管理结构 --------------------------
/**
 * @brief 32通道缓冲区集合（每种数据类型一个集合）
 */
typedef struct {
    ring_buffer_t **channels;// 32个通道的缓冲区
    uint8_t max_channel;
    uint32_t elem_size;         // 该集合中单个元素的大小（字节）
    uint32_t buf_capacity;      // 每个通道的缓冲区容量（元素个数）
} RingBuffer32ChSet;
extern RingBuffer32ChSet g_simulator_buf_set;   // 模拟器数据32通道集合
extern RingBuffer32ChSet g_data_buf_set;        // 核心数据32通道集合
extern RingBuffer32ChSet g_pulse_buf_set;       // 秒脉冲数据32通道集合
extern RingBuffer32ChSet g_can_buf_set;         // CAN数据多通道集合（示例：6通道）
extern RingBuffer32ChSet g_poll_buf_set;


// -------------------------- 基础缓冲区接口 --------------------------
#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 创建单个环形缓冲区
 * Create a single ring buffer; the caller owns the returned allocation.
 * @param size 缓冲区总大小（字节）
 * @param esize 单个元素大小（字节）
 * @return 成功返回缓冲区指针，失败返回NULL
 */
ring_buffer_t *ringbuffer_create(uint32_t size, uint32_t esize);

/**
 * @brief 销毁单个环形缓冲区
 * Destroy a ring buffer and release its owned allocation.
 * @param rb 待销毁的缓冲区指针
 */
void ringbuffer_destroy(ring_buffer_t *rb);

/**
 * @brief 判断缓冲区是否已满
 * Return true when the buffer is full.
 * @param rb 缓冲区指针
 * @return true=已满，false=未满
 */
bool ringbuffer_is_full(ring_buffer_t *rb);

/**
 * @brief 判断缓冲区是否为空
 * Return true when the buffer is empty.
 * @param rb 缓冲区指针
 * @return true=为空，false=非空
 */
bool ringbuffer_is_empty(ring_buffer_t *rb);

/**
 * @brief 向缓冲区写入数据（单个元素）
 * Copy one element; return 1 on success or 0 on failure.
 * @param rb 缓冲区指针
 * @param buf 待写入数据的指针
 * @param len 元素数量，既有实现每次仅处理一个，调用方传1。
 * Element count: pass 1; the existing implementation transfers one element.
 * @return 成功写入的元素个数（1=成功，0=失败）
 */
uint32_t ringbuffer_put(ring_buffer_t *rb, const void *buf, uint32_t len);

/**
 * @brief 从缓冲区读取数据（单个元素）
 * Read one element; return 1 on success or 0 on failure.
 * @param rb 缓冲区指针
 * @param buf 存储读取数据的指针
 * @param len 元素数量，既有实现每次仅处理一个，调用方传1。
 * Element count: pass 1; the existing implementation transfers one element.
 * @return 成功读取的元素个数（1=成功，0=失败）
 */
uint32_t ringbuffer_get(ring_buffer_t *rb, void *buf, uint32_t len);

/**
 * @brief 获取缓冲区中已存储的元素个数
 * Return the number of queued elements, not bytes.
 * @param rb 缓冲区指针
 * @return 已存储元素个数
 */
uint32_t ringbuffer_len(ring_buffer_t *rb);

/**
 * @brief 获取缓冲区的总容量（元素个数）
 * Return total capacity in elements, not bytes.
 * @param rb 缓冲区指针
 * @return 总容量（元素个数）
 */
uint32_t ringbuffer_cap(ring_buffer_t *rb);

/**
 * @brief 获取缓冲区的可用容量（可写入元素个数）
 * Return writable element capacity, not bytes.
 * @param rb 缓冲区指针
 * @return 可用容量（元素个数）
 */
uint32_t ringbuffer_avail(ring_buffer_t *rb);

/**
 * @brief 重置缓冲区（清空所有数据，指针归位）
 * Reset indices; the caller must exclude concurrent queue access.
 * @param rb 缓冲区指针
 */
void ringbuffer_reset(ring_buffer_t *rb);

// -------------------------- 32通道缓冲区接口 --------------------------
/**
 * @brief 初始化32通道缓冲区集合
 * Allocate a channel set; return 0 on success or -1 on failure.
 * @param set 缓冲区集合指针
 * @param elem_size 单个元素大小（字节）
 * @param buf_capacity 每通道元素容量，按既有规则向下调整为2的幂。
 * Per-channel elements, rounded down to a power of two by existing rules.
 * @param max_channels 实际分配通道数 / Number of channels to allocate.
 * @return 0=成功，-1=失败
 */
int ringbuffer_32ch_init(RingBuffer32ChSet *set, uint32_t elem_size,
                       uint32_t buf_capacity, uint8_t max_channels);

/**
 * @brief 销毁32通道缓冲区集合
 * Destroy the allocated channel set; cleanup follows the actual allocation.
 * @param set 缓冲区集合指针
 */
void ringbuffer_32ch_destroy(RingBuffer32ChSet *set, uint8_t max_channels);

/**
 * @brief 向32通道集合的指定通道写入数据
 * Copy one element into a channel; return 1 on success or 0 on failure.
 * @param set 缓冲区集合指针
 * @param ch 通道号（0-31）
 * @param data 待写入数据的指针
 * @return 1=成功，0=失败（通道无效或缓冲区满）
 */
uint32_t ringbuffer_32ch_put(RingBuffer32ChSet *set, uint8_t ch,
                           const void *data, uint8_t max_channels);

/**
 * @brief 从32通道集合的指定通道读取数据
 * Read one channel element; return 1 on success or 0 on failure.
 * @param set 缓冲区集合指针
 * @param ch 通道号（0-31）
 * @param data 存储读取数据的指针
 * @return 1=成功，0=失败（通道无效或缓冲区空）
 */
uint32_t ringbuffer_32ch_get(RingBuffer32ChSet *set, uint8_t ch,
                           void *data, uint8_t max_channels);

/**
 * @brief 获取32通道集合指定通道的已存储元素个数
 * Return queued elements for a channel, or 0 for an invalid channel.
 * @param set 缓冲区集合指针
 * @param ch 通道号（0-31）
 * @return 已存储元素个数（通道无效返回0）
 */
uint32_t ringbuffer_32ch_len(RingBuffer32ChSet *set, uint8_t ch, uint8_t max_channels);

/**
 * @brief 重置32通道集合指定通道的缓冲区
 * Reset a channel; the caller must exclude concurrent queue access.
 * @param set 缓冲区集合指针
 * @param ch 通道号（0-31）
 */
void ringbuffer_32ch_reset(RingBuffer32ChSet *set, uint8_t ch, uint8_t max_channels);

/* 返回可写元素余量，无效通道返回0；与既有容量反馈的单位一致。
 * Return writable elements, or 0 for an invalid channel; retain report units.
 */
uint32_t ringbuffer_32ch_avail(RingBuffer32ChSet *set, uint8_t ch, uint8_t max_channels);

#ifdef __cplusplus
}
#endif

#endif /* _RINGBUFFER_H_ */
