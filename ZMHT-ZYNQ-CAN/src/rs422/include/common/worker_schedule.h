#ifndef RS422_WORKER_SCHEDULE_H
#define RS422_WORKER_SCHEDULE_H

#include <pthread.h>
#include <sched.h>

/* Keep socket workers and hardware collectors fairly scheduled on one CPU.
 * 网络与硬件线程显式使用普通调度，避免单核实时发送压制采集线程。 */
static inline int rs422_worker_attributes_init(pthread_attr_t *attributes)
{
    int result = pthread_attr_init(attributes);
    if (result != 0) return result;
    struct sched_param parameters = {0};
    result = pthread_attr_setinheritsched(attributes, PTHREAD_EXPLICIT_SCHED);
    if (result == 0) result = pthread_attr_setschedpolicy(attributes, SCHED_OTHER);
    if (result == 0) result = pthread_attr_setschedparam(attributes, &parameters);
    if (result != 0) pthread_attr_destroy(attributes);
    return result;
}

#endif
