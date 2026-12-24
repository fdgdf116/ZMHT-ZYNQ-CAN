/*
 * 公共辅助：计数、字节序、校验及原线程调度设置。
 * Shared helpers: counters, byte order, checksum and existing scheduling.
 */
#include "app_internal.h"

uint32_t app_counter_next(void) {
    pthread_mutex_lock(&data_counter_mutex);
    uint32_t value = (uint32_t)data_counter + 1;
    data_counter = (uint16_t)value;
    pthread_mutex_unlock(&data_counter_mutex);
    return value;
}

uint32_t app_counter_peek_next(void) {
    pthread_mutex_lock(&data_counter_mutex);
    uint32_t value = (uint32_t)data_counter + 1;
    pthread_mutex_unlock(&data_counter_mutex);
    return value;
}

void can_use_normal_sched(int can_id, const char *name, int nice_value) {
    struct sched_param param = {0};
    char label[64];
    pid_t tid = (pid_t)syscall(SYS_gettid);

    if (can_id >= 0) {
        snprintf(label, sizeof(label), "CAN%d %s", can_id, name);
    } else {
        snprintf(label, sizeof(label), "%s", name);
    }

    int ret = pthread_setschedparam(pthread_self(), SCHED_OTHER, &param);
    if (ret != 0) {
        fprintf(stderr, "[%s] TID=%ld set SCHED_OTHER failed: %s\n",
                label, (long)tid, strerror(ret));
        return;
    }

    /* Linux 的 nice 按线程生效，使用内核 TID，不能使用 pthread_self()。 */
    if (setpriority(PRIO_PROCESS, (id_t)tid, nice_value) != 0) {
        fprintf(stderr, "[%s] TID=%ld SCHED_OTHER active, set nice=%d failed: %s\n",
                label, (long)tid, nice_value, strerror(errno));
        return;
    }

    printf("[%s] TID=%ld SCHED_OTHER nice=%d\n", label, (long)tid, nice_value);
}

uint16_t reverse_2bytes(uint16_t value) {
    return ((value & 0x00FF) << 8) |  // 低8位移到高8位
           ((value & 0xFF00) >> 8);   // 高8位移到低8位
}

uint32_t reverse_4bytes(uint32_t value) {
    return ((value & 0x000000FF) << 24) |
           ((value & 0x0000FF00) << 8)  |
           ((value & 0x00FF0000) >> 8)  |
           ((value & 0xFF000000) >> 24);
}

uint32_t calculate_xor_checksum(const uint8_t *data, uint32_t len) {
    uint32_t xor_sum = 0;

    if (data == NULL || len == 0) {
        return xor_sum;
    }
    uint32_t res = 0;
    for (uint32_t i = 0; i < len; i += 4)
    {

        uint32_t word = 0;
        size_t remaining = len - i;
        memcpy(&word, data + i, remaining < sizeof(word) ? remaining : sizeof(word));
        res ^= word;
    }
    // for (uint32_t i = 0; i < len; i++) {
    //     xor_sum ^= data[i];
    // }

    return res;
   // return  xor_sum;
}
