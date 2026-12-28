#指定cmake 最低版本
cmake_minimum_required(VERSION 3.10)

# 指定交叉编译器（32 位 ARM hard-float）
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR arm)
set(CMAKE_C_COMPILER /home/wang/ZMHT-Tool/gcc-arm-linux-gnueabi/bin/arm-linux-gnueabihf-gcc)
set(CMAKE_CXX_COMPILER /home/wang/ZMHT-Tool/gcc-arm-linux-gnueabi/bin/arm-linux-gnueabihf-g++)

# 查找路径模式配置（确保交叉编译时正确查找目标系统的库和头文件）

set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)    # 不优先在目标系统查找程序
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)     # 只在目标系统查找库
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)     # 只在目标系统查找头文件
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)     # 只在目标系统查找包

# 项目名称为 zynq_can_test（ZYNQ 平台的 CAN 测试
project(zynq_can_test) 

# 定义可执行文件名称为 axican_app
set(TARGETS "tcp_server_can") 

# 设置 C++ 标准为 C++14
set(CMAKE_CXX_STANDARD 14)  
set(CMAKE_CXX_FLAGS "-O2 -std=c++11 -Wno-error")


# 定义宏：
# -D_GNU_SOURCE：启用 GNU 扩展功能
# -DLINUX：标识 Linux 环境
add_definitions(-D_GNU_SOURCE -DLINUX)

#在那个目录下找头文件
include_directories(
    ${CMAKE_CURRENT_LIST_DIR}/src/          # 主源码目录
    ${CMAKE_CURRENT_LIST_DIR}/src/axican/   # CAN 相关源码的头文件目录
)

#那个目录下找链接文件
link_directories(	
    ${CMAKE_CURRENT_LIST_DIR}/lib/          # 自定义库文件目录
)

# 用户态程序源码。不要用 aux_source_directory 自动收集整个 src，
# 因为 src/zmuav_pl2ps_irq.c 是 Linux 内核模块源码，不能编进用户态程序。
set(DIR_SRCS
    src/main18.c
    src/app/app_runtime.c
    src/app/app_state.c
    src/app/app_common.c
    src/app/app_commands.c
    src/app/app_download.c
    src/app/app_response.c
    src/app/can_upload.c
    src/app/app_network.c
    src/app/can_io.c
    src/app/can_simulator.c
    src/app/can_broadcast.c
    src/ringbuffer_channels.c
    src/network/can_buffer_report.c
    src/network/net_protocol.c
    src/network/net_tcp.c
    src/network/net_channel.c
    src/network/net_discovery.c
    src/upgrade/upgrade_network.c
    src/upgrade/upgrade_manager.c
    src/upgrade/upgrade_store.c
    src/upgrade/upgrade_backend.c
    src/upgrade/upgrade_retry.c
    src/upgrade/upgrade_io.c
)

set(DIR_AXICAN
    src/axican/axican.c
)
#生成可执行编译文件
# Compile a snapshot of the 422 workspace into this executable. Its entry and
# ring-buffer symbols are private to this target; the source project is untouched.
set(RS422_ROOT ${CMAKE_CURRENT_LIST_DIR}/src/rs422)
set(RS422_SOURCES
    ${RS422_ROOT}/src/main.cpp
    ${RS422_ROOT}/src/hardware/dma_buffer_mem.c
    ${RS422_ROOT}/src/hardware/dma_utils.c
    ${RS422_ROOT}/src/hardware/fifo_engine.cpp
    ${RS422_ROOT}/src/hardware/pcie_reg_rw.c
    ${RS422_ROOT}/src/hardware/queue.c
    ${RS422_ROOT}/src/hardware/ringbuffer.c
    ${RS422_ROOT}/src/hardware/stream_fifo.c
    ${RS422_ROOT}/src/hardware/xutils.c
    ${RS422_ROOT}/src/network/n_event.cpp
    ${RS422_ROOT}/src/network/network_main.cpp
    ${RS422_ROOT}/src/network/sync_send.cpp
    ${RS422_ROOT}/src/network/tcp_socket.cpp
    ${RS422_ROOT}/src/network/thread.cpp
    ${RS422_ROOT}/src/system/1553B_engine.c
    ${RS422_ROOT}/src/system/system.cpp
)
add_library(rs422_objects OBJECT ${RS422_SOURCES})
target_include_directories(rs422_objects PRIVATE
    ${RS422_ROOT}/include ${RS422_ROOT}/include/common
    ${RS422_ROOT}/src/hardware ${RS422_ROOT}/src/network ${RS422_ROOT}/src/system)
target_compile_definitions(rs422_objects PRIVATE
    main=rs422_main ENABLE_1553B=1 ZMHT_COMBINED_RUNTIME=1
    ringbuffer_create=rs422_ringbuffer_create
    ringbuffer_destroy=rs422_ringbuffer_destroy
    ringbuffer_is_full=rs422_ringbuffer_is_full
    ringbuffer_is_empty=rs422_ringbuffer_is_empty
    ringbuffer_put=rs422_ringbuffer_put
    ringbuffer_get=rs422_ringbuffer_get
    ringbuffer_len=rs422_ringbuffer_len
    ringbuffer_cap=rs422_ringbuffer_cap
    ringbuffer_avail=rs422_ringbuffer_avail
    ringbuffer_reset=rs422_ringbuffer_reset)

add_executable(${TARGETS} ${DIR_SRCS} ${DIR_AXICAN}
    src/integration/supervisor.c src/integration/rs422_entry.cpp
    $<TARGET_OBJECTS:rs422_objects>)
target_compile_definitions(${TARGETS} PRIVATE ZMHT_COMBINED_RUNTIME=1)

# 链接需要的系统库：
# - pthread：线程库
# - m：数学库
# - rt：实时库（用于 POSIX 实时扩展）
# - dl：动态链接库（用于动态加载函数）
target_link_libraries(${TARGETS}           
    pthread
    m
    rt
    dl		
)

add_executable(zynq-upgrade-confirm src/upgrade/upgrade_confirm.c
    src/upgrade/upgrade_store.c src/network/net_protocol.c src/network/net_discovery.c)
target_link_libraries(zynq-upgrade-confirm pthread)

install(TARGETS ${TARGETS} zynq-upgrade-confirm RUNTIME DESTINATION sbin)
install(PROGRAMS scripts/confirm_upgrade.sh DESTINATION sbin)
