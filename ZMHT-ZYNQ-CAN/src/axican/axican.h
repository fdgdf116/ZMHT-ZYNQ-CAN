/*
 * CAN用户态接口：保留驱动的配置、轮询和读取约定，调用方拥有描述符。
 * CAN userspace API: retain driver configuration/poll/read contracts; caller owns fd.
 */
#ifndef AXICAN_H_
#define AXICAN_H_

#ifdef __cplusplus
extern "C" {
#endif

#include "zmuav_axican.h"

typedef enum {
    AXICAN_WRITE_FLAG = 0,
    AXICAN_READ_FLAG,
    AXICAN_ERROR_FLAG
} axican_flag_e;


struct axican_fd {
    int fd;
    int flags;
};

struct axican {
    int id;
    struct axican_fd f_rd;
    struct axican_fd f_wr;
    struct axican_frame rx_frame;
    struct axican_frame tx_frame;
    /* Application counters only. The 24-byte driver frame ABI is unchanged. */
    unsigned long long count;
    unsigned long long w_count;
    unsigned int rx_report_drops;
    unsigned int tx_report_drops;
};

/* 按flags无限等待读或写就绪；返回0就绪，-1失败。
 * Wait indefinitely for read/write readiness; return 0 ready or -1 failure.
 */
int axican_poll(int fd, int flags);
/* 设置波特率或模式，返回原ioctl结果；return the existing ioctl result. */
int axican_set_baud(int fd, unsigned int baud);
int axican_set_mode(int fd, unsigned int mode);
/* 获取驱动帧数；原实现错误时也返回0，不将0单独解释为健康状态。
 * Get driver frame count; legacy errors also return 0, not a health verdict.
 */
int axican_get_frame_count(int fd);
/* flags非0使用read，否则读取发送反馈ioctl；返回原系统调用结果。
 * Use read for nonzero flags, else TX-feedback ioctl; return syscall result.
 */
int axican_read(int fd, int flags, unsigned char *buffer, unsigned int length);
/* 按原poll超时约定等待；返回0就绪、-1超时或失败，不关闭fd。
 * Use the existing poll timeout; return 0 ready or -1 timeout/error; retain fd.
 */
/* 0 就绪，1 超时，-1 错误。 Ready, timeout, or failure with errno. */
int axican_poll2(int fd, int flags, int poll_timeout_ms);

#ifdef __cplusplus
}
#endif

#endif
