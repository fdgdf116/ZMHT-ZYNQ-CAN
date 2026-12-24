#include <assert.h>
#include <stdlib.h>
#include <stdint.h>
#include "dma_buffer_mem.h"

static unsigned char *memory;
static int mock_map(enum dma_buffer_region region, unsigned int size,
                    unsigned char **address, unsigned int *physical)
{
    assert(region == DMA_BUFFER_1553B);
    memory = calloc(1, size);
    if (!memory) return -1;
    *address = memory;
    *physical = 0x10000000;
    return 0;
}
static int mock_unmap(unsigned char *address)
{
    assert(address == memory);
    free(memory);
    memory = NULL;
    return 0;
}
#define dma_buffer_map mock_map
#define dma_buffer_unmap mock_unmap
#include "../src/system/1553B_engine.c"

int main(void)
{
    uint8_t in[2] = {0x12, 0x34}, out[2] = {0, 0};
    assert(init_1553B() == 0);
    assert(write_1553B(MEM_SIZE_1553B - 2, in, 2) == 0);
    assert(read_1553B(MEM_SIZE_1553B - 2, out, 2) == 0);
    assert(out[0] == in[0] && out[1] == in[1]);
    assert(write_1553B(MEM_SIZE_1553B - 1, in, 2) == -1);
    assert(read_1553B(UINT32_MAX, out, 2) == -1);
    assert(close_1553B() == 0);
    return 0;
}
