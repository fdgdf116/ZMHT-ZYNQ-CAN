/* 验证空闲、就绪和故障。 Exercise idle, ready and failed polls. */
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <unistd.h>
#include "axican.h"

int main(void)
{
    int fd[2];
    assert(pipe(fd) == 0);
    errno = 0;
    assert(axican_poll2(fd[0], AXICAN_READ_FLAG, 10) == 1);
    assert(axican_poll2(fd[1], AXICAN_WRITE_FLAG, 10) == 0);
    assert(write(fd[1], "x", 1) == 1);
    assert(axican_poll2(fd[0], AXICAN_READ_FLAG, 10) == 0);
    assert(axican_poll2(fd[0], AXICAN_ERROR_FLAG, 0) == -1 && errno == EINVAL);
    close(fd[0]);
    assert(axican_poll2(fd[0], AXICAN_READ_FLAG, 0) == -1 && errno == EBADF);
    assert(axican_poll2(fd[1], AXICAN_WRITE_FLAG, 0) == -1 && errno == EIO);
    close(fd[1]);
    return 0;
}
