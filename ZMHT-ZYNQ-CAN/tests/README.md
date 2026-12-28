# 主机回归测试

在 ZMHT-ZYNQ-CAN 目录执行：

```sh
sh tests/run_host_tests.sh
```

脚本使用系统 gcc 构建本地主机程序，启用 AddressSanitizer、UndefinedBehaviorSanitizer 和 -fno-common；日志及测试程序保存至独立 /tmp/zmht-host-tests.* 目录，不覆盖 ARM 构建产物。常规单项运行限时30秒，C擦写及重试测试限时90秒；LeakSanitizer因当前环境不支持而关闭。

|测试|覆盖|
|---|---|
|test_app_layout.c|固定原协议尺寸与关键字段偏移，检查共享状态初值及单点定义|
|test_command_stream.c|9009真实生产组包与分发：逐位置拆包、粘包、超接收缓冲区连续流、错同步、超限长度、错误校验、短载荷、断连半包及版本查询|
|test_download_stream.c|9012全部拆包位置、最大包、同步恢复、内层检查、模拟通道和长度、秒脉冲、广播组及连接替换半包隔离|
|test_broadcast_concurrency.c|广播满队列、每次唤醒一组、重置、轮询、AB交替和六线程并发入队/出队/PPS/容量查询|
|test_can_info_query.c|六路不同波特率和模式、逐路校验、通道计数及配置更新后的再次查询|
|test_ringbuffer_safety.c|容量溢出、访问边界、分配故障注入及销毁回滚|
|test_report_concurrency.c|六通道并发回包：不同模式类型隔离、逐通道计数及校验|
|test_can_upload_mixed.c|使用生产代码 src/app/can_upload.c，六路同时接收和发送反馈，验证网络锁占用时仍可出队、慢读恢复、满队列、批次上限、顺序、校验和旧连接待发数据隔离|
|test_network_channel.c|不透明通道接口：发送事务、对端检查失败释放锁、旧连接撤下不影响新连接、描述符所有权及9010/9011共用生命周期|
|test_network_reconnect.c|200次TCP连接替换、对端不读时新连接恢复、立即重绑定原端口、描述符计数、发现字段及两种FIFO容量格式|
|test_upgrade_ports.c / .py|回环端口映射、UDP 发现、升级端口冲突降级、CAN 隔离、真实 TCP 分包和重连、BIT 校验、自动暂停、停机失败拒绝写入、重复执行保护、模拟重启应答。可设置 ZMHT_TEST_BIT 为本机 7z045 BIT 路径，默认使用合成文件。配套设置 ZMHT_TEST_ENV 指向 bootenv.bin，可同时验证重启核验代码对该烧录包的兼容性。|
|test_upgrade_manager.c|分包CRC、整文件SHA、重复包、冲突包、控制者、异步执行、取消、失败恢复、跨进程生命周期查询及健康确认|
|test_upgrade_restart.c|同启动不确认、错任务健康凭据、检查失败与重试、后续启动查询、凭据丢失、各阶段中断、设备身份、损坏记录及tmpfs能力降级|
|test_upgrade_confirm.c|实际健康工具调用、同启动拒绝、检查失败与超时保留备份、设备身份、互斥检查、通过后清理及幂等清理|
|test_upgrade_retry.c|生产C擦写编排：擦除/写入/回读失败各三次、第三次成功、首次成功及进度持久化失败|
|test_upgrade_backend.c|内置C后端完整流程：临时文件模拟MTD、三次失败恢复、启动环境恢复、应用替换与恢复、坏备份拒绝恢复、落盘失败、锁、DMA及布局/挂载检查|

新增网络及升级模块以 -Wall -Wextra -Werror 编译。升级测试只使用临时文件及显式注入的C模拟板端适配器，不访问真实MTD、不运行真实flash_erase/fw_setenv工具，不执行重启。网络测试使用 loopback 或 socketpair，不打开 CAN 设备。

2026-12-08接口整理后，测试通过net_channel公共接口发布/撤下连接，不直接读写内部socket或mutex。新增接口测试检查既有锁定与关闭责任不变；回归仍检查原协议字段、校验、容量布局和PPS队列规则。

After the API cleanup, tests use public channel APIs rather than private socket/lock state. Contract tests retain existing lock scopes and close ownership; protocol/report/PPS regressions remain unchanged in intent.

主程序拆分后，原业务测试通过app/app_internal.h获取内部测试接口，并链接独立应用.c模块，不再include main18.c。只调整入口封装、声明边界和链接方式，原测试场景及断言保持；新增test_app_layout.c固定旧协议尺寸、偏移与初值。应用源文件显式列入CMake及主机测试列表，避免遗漏或重复定义。

After the main split, business tests include app/app_internal.h and link independent application objects instead of including main18.c. Existing scenarios/assertions remain, with a new layout/initial-state regression. Explicit CMake/test source lists prevent missing or duplicate definitions.

test_upgrade_manager.c另注入任务目录变为普通文件的存储故障，确认擦写前无法持久化时拒绝执行并撤销持久能力。跨启动测试使用合成boot_id，不在开发主机执行重启。健康工具测试只在临时目录中调用/bin/true、/bin/false与限时sleep；它们不是生产板端健康检查方案。

生产协议及模块调用关系见 ../docs/network-upgrade.md。ThreadSanitizer及板上驱动、PPS时序、真实Flash、断网和断电恢复不属于本地主机测试结论。

## 融合版稳定性回归

从工程根目录执行 `sh tests/run_host_tests.sh`（包含 CAN 模式切换、配置失败和模拟批量处理）以及 `sh tests/run_ringbuffer_concurrency_test.sh`。依次执行 `src/rs422/tests/run_*_test.sh`，每个脚本用 sh 启动，避免并行争用测试端口。DMA 停机测试包含模拟单分配驱动的偏移、越界拒绝和释放顺序。混合上传测试使用本机 TCP，硬件采集与 CMA 分配仍需实板验证。
