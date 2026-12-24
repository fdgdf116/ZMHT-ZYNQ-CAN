#ifndef _LARGEFILE64_SOURCE
#define _LARGEFILE64_SOURCE
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <errno.h>
#include <pthread.h>
#include <semaphore.h>
#include <time.h>
#include <sys/time.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <termios.h>
#include "common.h"
#include "dma_utils.h"
#include "dma_buffer_mem.h"

int sgdma_init(int chn_id, const char* devicename, struct dma_addr_info* addr_info,
               unsigned int dma_data_size, struct sgdma_info* dma_info)
{
    enum dma_buffer_region region;
    if(chn_id != 0 || !dma_info || !addr_info || !devicename) return -1;
    if(strcmp(devicename, "/dev/zmuav_pl2ps_irq_1") == 0) region = DMA_BUFFER_TX;
    else if(strcmp(devicename, "/dev/zmuav_pl2ps_irq_0") == 0) region = DMA_BUFFER_RX;
    else return -1;
    memset(dma_info, 0, sizeof(*dma_info));
    dma_info->fd = dma_info->mem_fd = -1;
    dma_info->addr_info = *addr_info;
    int fd = open(MEM_DEV_NAME, O_RDWR | O_SYNC);
    if(fd < 0) { perror("open DMA registers /dev/mem"); return -1; }
    void* registers = mmap64(NULL, addr_info->size, PROT_READ | PROT_WRITE,
                             MAP_SHARED, fd, (off64_t)addr_info->phy_addr);
    close(fd);
    if(registers == MAP_FAILED) { perror("mmap DMA registers"); return -1; }
    dma_info->dma_base_addr = registers;
    dma_info->fd = open(devicename, O_RDONLY);
    if(dma_info->fd < 0) { perror(devicename); goto fail; }



    unsigned int physical = 0;
    if(dma_buffer_map(region, dma_data_size, &dma_info->mem_vir_base,
                        &physical)) goto fail;
    // Borrow the wrmem allocator fd for cache ioctl; unmap owns its close.
    dma_info->mem_fd = dma_buffer_owner_fd(dma_info->mem_vir_base);
    if(dma_info->mem_fd < 0) goto fail;
	dma_info->mem_phy_addr = physical;
    dma_info->map_size = dma_data_size;

    return 0;
fail:
    sgdma_exit(dma_info);
    return -1;
}

void sgdma_exit(struct sgdma_info* dma_info)
{
    if(!dma_info) return;

	if(dma_info->mem_vir_base && dma_info->mem_vir_base != MAP_FAILED)
		dma_buffer_unmap(dma_info->mem_vir_base);


    if(dma_info->dma_base_addr && dma_info->dma_base_addr != MAP_FAILED)
        munmap(dma_info->dma_base_addr, dma_info->addr_info.size);
    if(dma_info->fd >= 0 && dma_info->dma_base_addr) close(dma_info->fd);
    dma_info->mem_vir_base = NULL;
    dma_info->dma_base_addr = NULL;
    dma_info->map_size = 0;
	dma_info->mem_phy_addr = 0;
    dma_info->fd = dma_info->mem_fd = -1;
    // Data owner fd is released by dma_buffer_unmap after removing the mapping.
}

void push_mm2s_dma(struct sgdma_info *dma_info, unsigned int offset, int size)
{ /* 添加一个dma帧到发送fifo中 */
	unsigned long long addr;
	addr = (unsigned long long )dma_info->mem_phy_addr + offset;
    *(dma_info->dma_base_addr+0x1c/4) = (int)(addr >> 32);
	*(dma_info->dma_base_addr+0x18/4) = (int)(addr&0xffffffff);
	*(dma_info->dma_base_addr+0x28/4) = size;
}
void get_s2mm_dma(struct sgdma_info *dma_info, unsigned int offset, int size)
{ /* 添加一个dma帧到发送fifo中 */
	unsigned long long addr;
	addr = (unsigned long long)dma_info->mem_phy_addr + offset;
    *(dma_info->dma_base_addr+0x4c/4) = (int)(addr >> 32);
	*(dma_info->dma_base_addr+0x48/4) = (int)(addr&0xffffffff);
	*(dma_info->dma_base_addr+0x58/4) = size;
}

unsigned int getdatacount(struct sgdma_info *dma_info) {
    unsigned int count_rec=*(dma_info->dma_base_addr+0x58/4);
    return count_rec;
}

void mm2s_dma_enable(struct sgdma_info *dma_info)
{
	*dma_info->dma_base_addr = 0x17003;
}
void mm2s_dma_disable(struct sgdma_info *dma_info)
{
	*(dma_info->dma_base_addr + 4/4) = 0x7000;
}
void s2mm_dma_enable(struct sgdma_info *dma_info)
{
	// *(dma_info->dma_base_addr+0x30/4) = 0x17003;
	*(dma_info->dma_base_addr+0x30/4) = 0x15003;
}
void s2mm_dma_disable(struct sgdma_info *dma_info)
{
    *(dma_info->dma_base_addr+0x34/4) = 0x7000;
}
void close_dma(struct sgdma_info *dma_info)
{
    *dma_info->dma_base_addr = 4;
}

// unsigned int get_mm2s_irq_count(struct sgdma_info *dma_info)
// {/* data to ps */
//     unsigned int count = 0;
//     ioctl(dma_info->fd, XCMEM_IOC_GET_IRQ_COUNT, &count);
// 	if(count < 0){
//     	printf("dma ioctl fail \n");
// 	}
// 	return count;
// }

int SelectBlock(struct sgdma_info *dma_info)
{
    if (!dma_info || dma_info->fd < 0 || dma_info->fd >= FD_SETSIZE) {
        errno = EINVAL;
        return -1;
    }
    fd_set fdset;
    FD_ZERO(&fdset);
    FD_SET(dma_info->fd, &fdset);
    struct timeval timeout = {0, 500000};
    int result = select(dma_info->fd + 1, &fdset, NULL, NULL, &timeout);
    if (result < 0) return errno == EINTR ? 0 : -1;
    return result > 0 && FD_ISSET(dma_info->fd, &fdset) ? 1 : 0;
}

int sgdma_channel_shutdown(struct sgdma_info *dma_info, int receive)
{
    if (!dma_info || !dma_info->dma_base_addr || dma_info->dma_base_addr == MAP_FAILED) {
        errno = EINVAL;
        return -1;
    }
    volatile unsigned int *control = (volatile unsigned int *)dma_info->dma_base_addr +
                                     (receive ? 0x30 / 4 : 0);
    /* AXI DMA PG021: Reset clears after pending transfers are flushed/completed.
     * PG021规定Reset完成后自行清零，此时未完成传输已被清理或完成。
     */
    *control = 4U;
    struct timespec start, now;
    if (clock_gettime(CLOCK_MONOTONIC, &start) != 0) return -1;
    while ((*control & 4U) != 0U) {
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return -1;
        if ((now.tv_sec - start.tv_sec) * 1000L +
            (now.tv_nsec - start.tv_nsec) / 1000000L >= 500L) {
            errno = ETIMEDOUT;
            return -1;
        }
        usleep(100);
    }
    return 0;
}

#if 0

int sgdma_init(size_t reserve_mem_size, int direction, struct sgdma_info *dma_info)
{
	int fd;
	char devicename[100];
	if(direction == MM2S){
		snprintf(devicename,sizeof(devicename), "/dev/dma_proxy_tx_%d", dma_info->chn_id);
	} else{
		snprintf(devicename,sizeof(devicename), "/dev/dma_proxy_rx_%d", dma_info->chn_id);
	}

	fd = open(devicename,O_RDWR);
	if(fd<0) {
    	printf("open %s fail.!!!!!!",devicename);
    	return -1;
	}

	dma_info->fd = fd;
	dma_info->mmap_size = reserve_mem_size;

	dma_info->data_addr= (unsigned char*)mmap(NULL,dma_info->mmap_size, PROT_READ|PROT_WRITE,MAP_SHARED,fd, 0);
	if(dma_info->data_addr == NULL) {
    	printf("3.mmap fail.!!!!!!\n");
    	return -2;
	}

	//printf("3.data_addr_ = 0x%p, size = 0x%lx mmap ok......", data_addr_, reserve_mem_size);

	ioctl(fd, STOP, NULL);
	ioctl(fd, PORT_RESET, NULL);

	return 0;
}

int SetDmaMode(struct sgdma_info *dma_info)
{
	dma_mode_info_t dma_mode;
	dma_mode.type = DMA_MODE_PS | DMA_MODE_ONE;
	int ret = ioctl(dma_info->fd, SET_DMA_MODE, &dma_mode);
	if(ret < 0) {
		printf("dma ioctl fail.!!!!!! \n");
		return 1;
	}

	return 0;
}

void StopDma(struct sgdma_info *dma_info)
{
	ioctl(dma_info->fd, STOP, NULL);
}

void ResetDma(struct sgdma_info *dma_info)
{
	ioctl(dma_info->fd, STOP, NULL);
	ioctl(dma_info->fd, PORT_RESET, NULL);
}


unsigned int GetDmaCount(struct sgdma_info *dma_info)
{
	unsigned long dma_count = 0;
	int ret = ioctl(dma_info->fd, GET_DMA_COUNT, &dma_count);
	if(ret < 0) {
		printf("dma ioctl fail.!!!!!! \n");
	}

	return dma_count;
}

void SetBDOffset(struct sgdma_info *dma_info, unsigned int bd_offset)
{
	unsigned long offset = bd_offset;
	unsigned int ret = ioctl(dma_info->fd, SET_DMA_BD_OFFSET, &offset);
	if(ret < 0)
		printf("dma ioctl fail.!!!!!! \n");
	return ;
}

int SelectBlock(struct sgdma_info *dma_info)
{
	fd_set fdset;
	int fd_max = 0;
	struct timeval timeout;
	while(1) {
		FD_ZERO(&fdset);
		FD_SET(dma_info->fd, &fdset);
		fd_max = dma_info->fd +1;

	    timeout.tv_sec= 0;
	    timeout.tv_usec = 100;
		int ret = select(fd_max,&fdset,NULL,NULL,&timeout);
		if(ret <= 0) {
			return 0;
		} else if(ret > 0) {
			return 1;
		}
		usleep(1);
	}
	return 0;
}

int SendDmaInfo(dma_info_packet* info, struct sgdma_info *dma_info)
{
	if(dma_info->fd < 0){
		printf("sgdma[%d] not init.!!!!!! \n", dma_info->chn_id);
		return -1;
	}

	int ret = write(dma_info->fd, (void*)info, sizeof(dma_info_packet));
	if(ret) {
		printf("dma SendDmaInfo fail send 0x%x!!!!!! \n",ret);
		return -1;
	}

	return 0;
}

#endif

