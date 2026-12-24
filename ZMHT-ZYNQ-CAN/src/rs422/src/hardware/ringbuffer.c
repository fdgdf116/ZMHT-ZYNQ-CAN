
/*
 * Important:
 *
 * This file using "UTF-8 65001 with BOM" coding.
 * Choose editor coding if you could not see words below.
 *
 * “防控烦人的乱码，编辑器使用上述编码才看得到这句话！”
 * “这句就是故意给编辑器看的，它一般会识别头部，勿删。”
 */

/*
 * File      : ringbuffer.c
 * This file is customized ringbuffer for multi thread interface implementaion file 
 * COPYRIGHT (C) 2019 zmvision
 *
 * Change Logs:
 * Date           Author       Notes
 * 2019-03-24     fengyong    first version
 * 2024-03-18     fengyong    重构代码，优化元素结构体2的幂限制  
 * 2024-03-20     fengyong    新增fifo空间、容量的辅助接口;增加注释
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <assert.h>

#include "ringbuffer.h"

static inline int is_power_of_2(uint32_t n)
{
	return (n != 0 && ((n & (n - 1)) == 0));
}

static inline uint32_t rounddown_pow_of_two(uint32_t n) 
{
	uint32_t result = 1;
	while (n >>= 1)
		result <<= 1;
	return result;
}

ring_buffer_t* ringbuffer_create(uint32_t size,uint32_t esize)
{
	ring_buffer_t *rb = NULL;
    uint8_t *buf = NULL;
	uint32_t buf_size = 0;

	if (esize == 0 || size / esize < 2)
		return NULL;
	
	rb = (ring_buffer_t *)malloc(sizeof(*rb));
    if (rb == NULL) {
        goto exit;
    }	

	memset(rb, 0, sizeof(*rb));

	size /= esize;
	if (!is_power_of_2(size)) {
		size = rounddown_pow_of_two(size);
	}

	buf_size = esize * size;	
	buf = (uint8_t *)malloc(buf_size);
	if (NULL == buf) {
		free(rb);
		rb = NULL;
		goto exit;
	}

    memset(buf,0,buf_size);

	rb->in = 0;
	rb->out = 0;
	rb->esize = esize;
	rb->data = buf;

	if (size < 2) {
		rb->mask = 0;
		free(rb);
		free(buf);
		rb = NULL;
		buf = NULL;
		return NULL;
	}

	rb->mask = size - 1;

exit:
	return rb;
}

uint32_t ringbuffer_put(ring_buffer_t *rb, const void *buf, uint32_t len)
{
	uint32_t in;
	uint32_t out;
	if (!rb || !buf || len < rb->esize)
		return 0;

	in = __atomic_load_n(&rb->in, __ATOMIC_RELAXED);
	out = __atomic_load_n(&rb->out, __ATOMIC_ACQUIRE);
	if (in - out >= rb->mask + 1)
		return 0;

	memcpy(rb->data + (in & rb->mask) * rb->esize, buf, rb->esize);
	/* Publish the complete element before the consumer can observe it.
	 * 完整写入元素后再发布索引，避免消费者看到尚未写完的数据。 */
	__atomic_store_n(&rb->in, in + 1, __ATOMIC_RELEASE);
	return 1;
}

uint32_t ringbuffer_get(ring_buffer_t *rb,void *buf, uint32_t len)
{
	uint32_t in;
	uint32_t out;
	if (!rb || !buf || len < rb->esize)
		return 0;

	out = __atomic_load_n(&rb->out, __ATOMIC_RELAXED);
	in = __atomic_load_n(&rb->in, __ATOMIC_ACQUIRE);
	if (in == out)
		return 0;

	memcpy(buf, rb->data + (out & rb->mask) * rb->esize, rb->esize);
	/* Release the slot only after copying its complete contents.
	 * 完整读出元素后再释放槽位，避免生产者提前覆盖。 */
	__atomic_store_n(&rb->out, out + 1, __ATOMIC_RELEASE);
	return 1;
}

uint32_t ringbuffer_len(ring_buffer_t *rb) 
{
	uint32_t out;
	uint32_t in;
	uint32_t used;
	if (!rb)
		return 0;

	/* A reporting thread owns neither index: retry a changing snapshot.
	 * 容量反馈线程不拥有任何索引，需要重试被消费者更新打断的快照。 */
	do {
		out = __atomic_load_n(&rb->out, __ATOMIC_ACQUIRE);
		in = __atomic_load_n(&rb->in, __ATOMIC_ACQUIRE);
	} while (out != __atomic_load_n(&rb->out, __ATOMIC_ACQUIRE));
	used = in - out;
	return used > rb->mask + 1 ? rb->mask + 1 : used;
};

uint32_t ringbuffer_cap(ring_buffer_t *rb) 
{
    return rb ? rb->mask + 1 : 0;
};

uint32_t ringbuffer_avail(ring_buffer_t *rb) 
{
    return ringbuffer_cap(rb) - ringbuffer_len(rb);
};

bool ringbuffer_is_full(ring_buffer_t *rb) 
{
    return rb && ringbuffer_len(rb) == ringbuffer_cap(rb);
};

bool ringbuffer_is_empty(ring_buffer_t *rb) 
{
    return ringbuffer_len(rb) == 0;
};

void ringbuffer_reset(ring_buffer_t *rb)
{
	if (!rb)
		return;
	__atomic_store_n(&rb->in, 0, __ATOMIC_RELAXED);
	__atomic_store_n(&rb->out, 0, __ATOMIC_RELAXED);
}

void ringbuffer_deinit(ring_buffer_t* rb)
{
    if (!rb)
        return;
    if(rb->data){
        free(rb->data);
		rb->data = NULL;
    }

    if(rb){
        free(rb);
		rb = NULL;
    }

    return ;
}
