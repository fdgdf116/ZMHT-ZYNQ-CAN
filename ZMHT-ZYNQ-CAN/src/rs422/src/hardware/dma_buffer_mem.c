#ifndef _LARGEFILE64_SOURCE
#define _LARGEFILE64_SOURCE
#endif
#include "dma_buffer_mem.h"
#include "common.h"
#include "zmuav_wrmem.h"
#include <errno.h>
#include <stdio.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>
#include <pthread.h>

/* 驱动按设备保存唯一分配，三块区域共享生命周期。
 * The driver tracks one allocation per device. Release after the last view. */
#define MIB (1024u * 1024u)
#define POOL_SIZE (100u * MIB)
static const unsigned int starts[DMA_BUFFER_COUNT] = {
    [DMA_BUFFER_TX] = 66u * MIB, [DMA_BUFFER_RX] = 32u * MIB, [DMA_BUFFER_1553B] = 0
};
static struct { int fd; unsigned int length; } views[DMA_BUFFER_COUNT];
static struct wrmem_buf pool;
static unsigned int users;
static pthread_mutex_t pool_lock = PTHREAD_MUTEX_INITIALIZER;

static int dma_buf_open(struct wrmem_buf *b, unsigned int size)
{
	if (!b || !size) {
		errno = EINVAL;
		return -1;
	}
	memset(b, 0, sizeof(*b));
	b->fd = -1;
	b->va = MAP_FAILED;

	b->fd = open(ZMUAV_WRMEM_DEVICE_NAME, O_RDWR);
	if (b->fd < 0) {
		printf("open %s failed: %s\n", ZMUAV_WRMEM_DEVICE_NAME,
		       strerror(errno));
		return -1;
	}

	if (ioctl(b->fd, AXIS_FIFO_SET_MALLOC_SIZE, &size)) {
		printf("[FAIL] alloc/query ioctl: %s\n", strerror(errno));
		close(b->fd);
		b->fd = -1;
		return -1;
	}
	if (ioctl(b->fd, AXIS_FIFO_GET_MALLOC_SIZE, &b->size) ||
	    ioctl(b->fd, AXIS_FIFO_GET_MALLOC_PHY, &b->phy)) {
		printf("[FAIL] alloc/query ioctl: %s\n", strerror(errno));
		ioctl(b->fd, AXIS_FIFO_FREE_MALLOC_PHY);
		close(b->fd);
		b->fd = -1;
		return -1;
	}
	if (b->size != size || !b->phy || (b->phy & 4095UL) || b->phy > UINT32_MAX - (size - 1u)) {
		fprintf(stderr, "[FAIL] invalid wrmem allocation: size=%u requested=%u phy=0x%lx\n",
		        b->size, size, b->phy);
		ioctl(b->fd, AXIS_FIFO_FREE_MALLOC_PHY);
		close(b->fd);
		b->fd = -1;
		return -1;
	}

	b->va = mmap64(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED,
		     b->fd, b->phy);
	if (b->va == MAP_FAILED) {
		printf("[FAIL] mmap phy 0x%lx: %s\n", b->phy, strerror(errno));
		ioctl(b->fd, AXIS_FIFO_FREE_MALLOC_PHY);
		close(b->fd);
		b->fd = -1;
		return -1;
	}
	return 0;
}

static int dma_buf_close(struct wrmem_buf *b)
{
	if (!b) {
		errno = EINVAL;
		return -1;
	}
	int ret = 0;
	int unmapped = 1;
	if (b->va != NULL && b->va != MAP_FAILED && b->size &&
	    munmap(b->va, b->size) != 0) {
		perror("wrmem munmap");
		ret = -1;
		unmapped = 0;
	}
	if (b->fd >= 0) {
		if (unmapped && b->size && ioctl(b->fd, AXIS_FIFO_FREE_MALLOC_PHY) != 0) {
			perror("wrmem free allocation");
			ret = -1;
		}
		if (close(b->fd) != 0)
			ret = -1;
	}
	b->fd = -1;
	b->size = 0;
	b->phy = 0;
	b->va = MAP_FAILED;
	return ret;
}


int dma_buffer_map(enum dma_buffer_region region, unsigned int bytes,
                   unsigned char** address, unsigned int* physical)
{
    if (!address || !physical || (unsigned)region >= DMA_BUFFER_COUNT || !bytes ||
        bytes > (region == DMA_BUFFER_1553B ? 32u : 34u) * MIB) return -1;
    *address = NULL;
    *physical = 0;
    int result = -1;
    pthread_mutex_lock(&pool_lock);
    if (views[region].length) goto done;
    if (!users && dma_buf_open(&pool, POOL_SIZE)) goto done;
    int fd = fcntl(pool.fd, F_DUPFD_CLOEXEC, 0);
    if (fd < 0) {
        if (!users) dma_buf_close(&pool);
        goto done;
    }
    views[region].fd = fd;
    views[region].length = bytes;
    ++users;
    *address = pool.va + starts[region];
    *physical = pool.phy + starts[region];
    result = 0;
done:
    pthread_mutex_unlock(&pool_lock);
    return result;
}

/* Monotonic time in microseconds, matching the supplied cache test. */
static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + ts.tv_nsec / 1000u;
}

/* Keep the original function name and parameters from the cache test. */
int do_sync(int fd, unsigned long cmd, uint32_t off, uint32_t size,
                   uint64_t *cost_us)
{
    // 调用线程先退出，随后解除映射。 Workers join before unmapping.
    pthread_mutex_lock(&pool_lock);
    unsigned int i = 0;
    while (i < DMA_BUFFER_COUNT && (!views[i].length || views[i].fd != fd)) ++i;
    if (i == DMA_BUFFER_COUNT || !size || off >= views[i].length ||
        size > views[i].length - off ||
        (cmd != AXIS_FIFO_SYNC_FOR_CPU && cmd != AXIS_FIFO_SYNC_FOR_DEVICE)) {
        pthread_mutex_unlock(&pool_lock);
        errno = EINVAL;
        return -1;
    }
    struct cache_sync s = { .offset = starts[i] + off, .size = size };
    pthread_mutex_unlock(&pool_lock);
    uint64_t t0 = now_us();
    int ret = ioctl(fd, cmd, &s);
    int saved_errno = errno;

    if(cost_us)
        *cost_us = now_us() - t0;
    errno = saved_errno;
    return ret;
}

int dma_buffer_owner_fd(unsigned char* address)
{
    int fd = -1;
    pthread_mutex_lock(&pool_lock);
    for (unsigned i = 0; i < DMA_BUFFER_COUNT; ++i)
        if (views[i].length && address == pool.va + starts[i]) fd = views[i].fd;
    pthread_mutex_unlock(&pool_lock);
    return fd;
}

int dma_buffer_unmap(unsigned char* address)
{
    if (!address) return 0;
    int ret = -1;
    pthread_mutex_lock(&pool_lock);
    for (unsigned i = 0; i < DMA_BUFFER_COUNT; ++i) {
        if (!views[i].length || address != pool.va + starts[i]) continue;
        ret = close(views[i].fd);
        views[i].length = 0;
        if (--users == 0 && dma_buf_close(&pool)) ret = -1;
        break;
    }
    pthread_mutex_unlock(&pool_lock);
    return ret;
}
