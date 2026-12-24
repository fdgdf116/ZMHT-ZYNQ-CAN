/* Host-only IRQ wait bounds; no DMA hardware or device files are accessed. */
#include "dma_utils.h"
#include <assert.h>
#include <errno.h>
#include <signal.h>
#include <sys/select.h>
#include <sys/time.h>
#include <unistd.h>

static void on_alarm(int signal_number) { (void)signal_number; }

int main(void)
{
    struct sgdma_info dma = {0};
    assert(SelectBlock(NULL) == -1 && errno == EINVAL);
    dma.fd = -1;
    assert(SelectBlock(&dma) == -1 && errno == EINVAL);
    dma.fd = FD_SETSIZE;
    assert(SelectBlock(&dma) == -1 && errno == EINVAL);
    int descriptors[2];
    assert(pipe(descriptors) == 0);
    dma.fd = descriptors[0];
    assert(SelectBlock(&dma) == 0);
    struct sigaction action = {0};
    action.sa_handler = on_alarm;
    assert(sigaction(SIGALRM, &action, NULL) == 0);
    struct itimerval alarm = {0};
    alarm.it_value.tv_usec = 10000;
    assert(setitimer(ITIMER_REAL, &alarm, NULL) == 0);
    assert(SelectBlock(&dma) == 0); /* EINTR returns to the worker's stop check. */
    assert(write(descriptors[1], "x", 1) == 1);
    assert(SelectBlock(&dma) == 1);
    close(descriptors[0]);
    assert(SelectBlock(&dma) == -1 && errno == EBADF);
    close(descriptors[1]);
    assert(sgdma_channel_shutdown(NULL, 0) == -1 && errno == EINVAL);
    return 0;
}
