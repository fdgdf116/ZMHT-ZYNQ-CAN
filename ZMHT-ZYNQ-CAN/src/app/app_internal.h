/*
 * 应用内部汇总头：组合模块依赖，不作为外部SDK或线协议接口。
 * Internal application umbrella: compose dependencies, not an external SDK/wire API.
 */
#ifndef ZMHT_APP_INTERNAL_H
#define ZMHT_APP_INTERNAL_H

#include <unistd.h>
#include <sys/wait.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <fcntl.h>
#include <string.h>
#include <errno.h>
#include <stdint.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <signal.h>
#include <stdbool.h>

#include "axican.h"
#include "ringbuffer_channels.h"
#include "zmuav_pl2ps_irq.h"
#include "network/net_protocol.h"
#include "network/net_tcp.h"
#include "network/net_channel.h"
#include "network/can_buffer_report.h"
#include "network/net_discovery.h"
#include "upgrade/upgrade_manager.h"
#include <sys/stat.h>

#include "app.h"
#include "app_types.h"
#include "app_state.h"
#include "app_common.h"
#include "app_response.h"
#include "app_commands.h"
#include "app_download.h"
#include "can_io.h"
#include "can_simulator.h"
#include "can_broadcast.h"
#include "app_network.h"

#endif /* ZMHT_APP_INTERNAL_H */
