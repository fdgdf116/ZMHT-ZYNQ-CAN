#include <stdint.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <string.h>
#include <poll.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <linux/fb.h>
#include <memory.h>
#include <pthread.h>
#include <unistd.h>
#include <semaphore.h>
#include <arpa/inet.h>
#include <inttypes.h>

#include "stream_fifo.h"

static uint32_t stream_fifo_rd32(void* addr)
{
    uint32_t regVal = *(volatile uint32_t *) addr;
    return (regVal);
}

static void stream_fifo_wr32(void* addr, uint32_t value)
{
    *(volatile uint32_t *) addr = value;
    return;
}

/*
	函数:void stream_fifo_reset(stream_fifo_reg_t *stream_fifo_reg)
	作用: stream fifo 复位
	参数:
		stream_fifo_reg: fifo 寄存器结构体
	返回值:
		无
*/
void stream_fifo_reset(stream_fifo_reg_t *stream_fifo_reg)
{
	/*
	fifo复位
	./reg_rw /dev/xdma0_control 0x40008 32 0xa5
	./reg_rw /dev/xdma0_control 0x40018 32 0xa5
	./reg_rw /dev/xdma0_control 0x40028 32 0xa5
	*/
	stream_fifo_reg->cfg->TDFR = 0xa5;
	stream_fifo_reg->cfg->RDFR = 0xa5;
	stream_fifo_reg->cfg->SRR = 0xa5;
}


/*
	函数: void stream_fifo_read_data_len(stream_fifo_reg_t *stream_fifo_reg)
	作用: 读取数据长度
	参数:
		stream_fifo_reg: fifo 寄存器结构体
	返回值:
		实际读取到的长度
*/
unsigned int stream_fifo_read_data_len(stream_fifo_reg_t *stream_fifo_reg)
{

    // One FIFO word carries one application byte. 每个硬件字承载一个数据字节。
    return stream_fifo_reg->cfg->RDFO;
}


/*
	函数: stream_fifo_read_data(stream_fifo_reg_t *stream_fifo_reg, unsigned char *buffer, int length)
	作用: 读取数据
	参数:
		stream_fifo_reg: fifo 寄存器结构体
		buffer:存放buffer的地址
		length:读取buffer的长度
	返回值:
		实际读取到的数据长度
*/
unsigned int stream_fifo_read_data(stream_fifo_reg_t *stream_fifo_reg, unsigned char *buffer, int length)
{
	int i = 0;
	unsigned int data;
	for(i = 0; i < length; i++) { //0x100
		data = stream_fifo_rd32(stream_fifo_reg->recv_data);
		buffer[i]= (data & 0xff);
	}
    return i;
}

/*
	函数: stream_fifo_write_data(stream_fifo_reg_t *stream_fifo_reg, unsigned char *buffer, int length)
	作用: 写入数据
	参数:
		stream_fifo_reg: fifo 寄存器结构体
		buffer:存放buffer的地址
		length:写入buffer的长度
	返回值:
		实际写入的数据长度
*/
int stream_fifo_write_data(stream_fifo_reg_t *stream_fifo_reg, unsigned char *buffer, int length)
{
	int i = 0;
	unsigned int tmp = 0;
	unsigned int free_size = stream_fifo_reg->cfg->TDFV;
	if(free_size >= 4){
		free_size -= 4;
	}
	else{
	    free_size = 0;
	}
    if (length <= 0 || !free_size) return 0;
    unsigned int send_size = (unsigned)length < free_size ? (unsigned)length : free_size;
    for (i = 0; (unsigned)i < send_size; ++i) {
        tmp = buffer[i];
        stream_fifo_wr32(stream_fifo_reg->send_data, tmp);
    }
    stream_fifo_reg->cfg->TLR = send_size * 4;
    return i;
}
