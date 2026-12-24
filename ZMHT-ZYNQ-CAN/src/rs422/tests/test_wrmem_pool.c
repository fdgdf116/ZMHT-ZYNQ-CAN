/* 模拟单分配驱动，验证区域隔离。 Model a single-allocation wrmem device. */
#define _GNU_SOURCE
#include <assert.h>
#include <stddef.h>
#include <fcntl.h>
#include <stdarg.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include "dma_buffer_mem.h"
#include "zmuav_wrmem.h"

#define MB (1024u * 1024u)
static unsigned allocations, releases, offset;

int __wrap_open(const char *path, int flags, ...)
{
    return openat(AT_FDCWD, "/dev/null", O_RDWR);
}

void *__wrap_mmap64(void *addr, size_t len, int prot, int flags, int fd, off64_t pos)
{
    assert(pos == 0x10000000 && len == 100 * MB);
    return mmap(NULL, len, prot, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
}

int __wrap_ioctl(int fd, unsigned long cmd, ...)
{
    va_list ap;
    va_start(ap, cmd);
    switch (cmd) {
    case AXIS_FIFO_SET_MALLOC_SIZE:
        assert(*va_arg(ap, unsigned *) == 100 * MB);
        ++allocations;
        break;
    case AXIS_FIFO_GET_MALLOC_SIZE:
        *va_arg(ap, unsigned *) = 100 * MB;
        break;
    case AXIS_FIFO_GET_MALLOC_PHY:
        *va_arg(ap, unsigned long *) = 0x10000000;
        break;
    case AXIS_FIFO_FREE_MALLOC_PHY:
        ++releases;
        break;
    case AXIS_FIFO_SYNC_FOR_CPU:
    case AXIS_FIFO_SYNC_FOR_DEVICE:
        offset = va_arg(ap, struct cache_sync *)->offset;
        break;
    default: assert(0);
    }
    va_end(ap);
    return 0;
}

int main(void)
{
    unsigned char *bus, *rx, *tx, *other;
    unsigned a, b, c, d;
    assert(dma_buffer_map(DMA_BUFFER_RX, 34 * MB + 1, &other, &d) < 0);
    assert(!dma_buffer_map(DMA_BUFFER_1553B, 32 * MB, &bus, &a));
    assert(!dma_buffer_map(DMA_BUFFER_RX, 34 * MB, &rx, &b));
    assert(!dma_buffer_map(DMA_BUFFER_TX, 34 * MB, &tx, &c));
    assert(allocations == 1 && b == a + 32 * MB && c == b + 34 * MB);
    assert(rx == bus + 32 * MB && tx == rx + 34 * MB);
    assert(dma_buffer_map(DMA_BUFFER_TX, 1, &other, &d) < 0);
    int r = dma_buffer_owner_fd(rx), t = dma_buffer_owner_fd(tx);
    assert(!do_sync(t, AXIS_FIFO_SYNC_FOR_DEVICE, 32 * MB, 2 * MB, NULL));
    assert(offset == 98 * MB);
    assert(do_sync(r, AXIS_FIFO_SYNC_FOR_CPU, 34 * MB - 1, 2, NULL) < 0);
    assert(do_sync(r, AXIS_FIFO_SYNC_FOR_CPU, UINT32_MAX, 2, NULL) < 0);
    assert(!dma_buffer_unmap(tx) && !dma_buffer_unmap(bus) && !releases);
    assert(!do_sync(r, AXIS_FIFO_SYNC_FOR_CPU, 0, 2 * MB, NULL));
    assert(offset == 32 * MB);
    assert(!dma_buffer_unmap(rx) && releases == 1);
    assert(dma_buffer_unmap(rx) < 0 && releases == 1);
    return 0;
}
