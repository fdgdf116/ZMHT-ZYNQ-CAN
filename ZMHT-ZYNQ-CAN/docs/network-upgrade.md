# ZYNQ 网络整理与在线升级实现

当前融合程序通过独立维护端口更新 FPGA BIT。CAN、422 正常业务保留原有协议。以下直接写入流程仅适用于文件类型 1。

## 独立升级端口联调

按上位机 V0.1 草案第 2 节及联调约定，发现和连接都用 9005–9008。草案第 3、7 节沿用的 9009、9010 是 CAN 端口。旧版上位机如果写死了 CAN 端口，需要同步更新维护页面，不能通过重连 9010 切换到升级。设备 ID 和 IP 配对不提供身份认证，只在受控维护网使用。

| 端口 | 用途 |
|---|---|
| UDP 39009 | 搜索及单播回复。116 字节回复偏移 84、86、88、90 依次是大端 9005、9006、9007、9008。偏移 96 的 bit0 表示升级服务可用。 |
| TCP 9006 | 上位机首先建立应答连接，保持接收能力、分包确认、任务状态。 |
| TCP 9005 | 同一来源 IP 再连接控制端口，全部 0x0200–0x0207 及 BIT 数据从此下发。 |
| TCP 9007 | 可选事件连接，当前草案未定义独立事件帧，不发送自定义报文。以 9005 发 0x0205、9006 回包为准。 |
| TCP 9008 | 预留，不监听，不连接。 |
| TCP 9009–9012 | 仅 CAN。9009 不受理升级命令，9010 不返回升级应答。 |
| TCP 9013–9016、9017 | 原 422 和 1553B 业务保持原样，同号命令各自解析。 |

升级监听失败时释放已绑定的升级端口，清除发现回复的升级能力位，保留 CAN 服务。传输中断后用同一 IP 按 9006、9005 的顺序重连，先查询 0x0205。更换应答连接会撤下旧控制连接并清除半包，不清除已确认的分包。核对 session_id 后从 next_offset 续传。

### 融合模式下更新 BIT

1. 部署新 tcp_server_can 后，在板端用 `netstat -ant` 查看 9005、9006、9007 是否监听。若只有 9009–9012，检查程序版本及维护端口占用。
2. 上位机选择网卡，搜索并连接设备。用 0x0200 核对 device_id 和 boot_id，选择原始 ZYNQ_CTRL_BOX_TOP.bit，文件类型为 1。
3. 点击“传输文件”，发完 0x0203 后查询状态，等待 state=3 且 error_code=0。此时尚未写入 Flash。
4. 保持连接，在板端用 `wc -c /tmp/zmht-upgrade/input.*` 和 `sha256sum /tmp/zmht-upgrade/input.*` 核对本次文件。Windows 用 `Get-FileHash -Algorithm SHA256 .\ZYNQ_CTRL_BOX_TOP.bit` 比对。仅验证传输时点击“取消任务”，确认 state=14，结束维护。
5. 需要实际升级时，留在当前会话，结束上位机正在发送的业务任务，点击“写入 Flash”。无需启动第二个进程或切换到 `--can-only`。不要在擦写、回读或恢复期间断电。断线后重新连接并查询同一任务。
6. 等到状态 10 且错误码 0，点击“重启验证”。设备在应答发出后执行软件重启。重连后核对设备 ID、任务编号和新的 boot_id，查询到状态 11 且错误码 0 再进行 CAN 和 422 回环测试。传输进度 100% 仅代表已收完文件。
7. 板端附加核验可用 `dd if=/dev/mtd2 bs=532861 count=25 | sha256sum`，仅适用于恰好 13,321,525 字节的 BIT。确认 dd 显示 25+0 个完整块，再和 Windows 上的新文件 SHA-256 比较。

## 调用关系

```mermaid
flowchart TD
    PC[上位机] --> UDP[UDP 39009 发现设备]
    UDP --> ID[返回当前 IP 稳定设备 ID 端口 状态]
    ID --> TCP[net_tcp_start 四路 TCP 监听]
    TCP --> CMD[9009 net_command_receive 流式组包]
    CMD --> ROUTE[app_network_dispatch]
    ROUTE --> CAN[app_command_can_* 原命令处理]
    ID --> MAINT[upgrade_network_start 独立监听 9005–9007]
    MAINT --> UPG[upgrade_manager_handle_command 升级会话]
    UPG --> WORKER[独立升级工作线程]
    WORKER --> BACKEND[upgrade_backend_apply 内置 C 升级接口]
    BACKEND --> RETRY[upgrade_retry_write 擦除 写入 回读 最多三次]
    RETRY --> RESTORE[失败后写回旧备份并验证]
    CAN --> RESP[app_response_send_* 原报文封装]
    UPG --> RESP2[新增升级应答封装]
    RESP --> CHANNEL[net_channel 完整发送及失效处理]
    RESP2 --> ACK[9006 维护应答]
    CHANNEL --> UPLOAD[9010 上行回包]
    TCP --> DATA[9012 app_download_parse 原数据解析]
    DATA --> QUEUE[原 CAN 模拟及广播队列]
    QUEUE --> CANWORK[原 CAN 工作线程]
    CANWORK --> RINGS[各通道 RX 和 TX 反馈环形队列]
    RINGS --> PENDING[各通道 9010 待发送队列]
    PENDING --> SENDER[can_9010_tx 轮询批量发送]
    SENDER --> CHANNEL
    SNAPSHOT[app_buffer_snapshot 读取各类余量] --> REPORT[can_buffer_report_build]
    REPORT --> PERIODIC[9012 周期容量上报]
    REPORT --> QUERY[9010 容量查询应答]
```

## 模块职责与接口

|文件|职责|主要入口|
|---|---|---|
|src/network/net_tcp.c|统一监听、连接替换、连接代次、线程及描述符回收|net_tcp_start / net_tcp_stop / net_tcp_send_all|
|src/network/net_channel.c|应答、事件及下载连接的发布与撤下|net_channel_attach / net_channel_detach / net_channel_send|
|src/network/net_protocol.c|显式字节序、包头校验、9009粘包半包、升级CRC|net_frame_peek / net_command_receive / net_build_header|
|src/network/can_buffer_report.c|原有FIFO容量报文构造|can_buffer_report_build|
|src/network/net_discovery.c|广播查询、组播查询、单播回复、可选公告|net_discovery_start / net_discovery_stop|
|src/upgrade/upgrade_network.c|独立维护连接、同源配对、流式组包、应答|upgrade_network_start / upgrade_network_stop|
|src/upgrade/upgrade_manager.c|会话、分包、校验、异步工作、状态及重启请求|upgrade_manager_handle_command / upgrade_manager_start|
|src/upgrade/upgrade_store.c|版本化任务与健康记录、CRC、原子落盘、目录同步|upgrade_store_read_latest / upgrade_store_save_task|
|src/upgrade/upgrade_confirm.c|核对设备与本次启动，限时执行本机健康检查，保留或清理备份|zynq-upgrade-confirm|
|src/upgrade/upgrade_backend.c|固定分区检查、备份、回读、回滚、应用原子替换|upgrade_backend_apply|
|src/upgrade/upgrade_retry.c|可独立测试的三次擦除/写入/回读编排|upgrade_retry_write|
|src/upgrade/upgrade_io.c|完整文件读写、比较、目录同步、SHA及安全调用系统工具|upgrade_copy_fd / upgrade_hash_fd / upgrade_run_tool|
|scripts/confirm_upgrade.sh|健康确认工具的兼容调用入口|传入本机健康检查可执行文件及参数|
|src/main18.c|仅保留main入口并调用应用生命周期|main -> app_run|

### 主程序拆分 / Application Modules

2026-12-08将原3427行main18.c拆分为独立编译的应用模块，入口保留10行。没有通过include其他.c文件隐藏代码，也没有把函数实现放进头文件。每个模块提供对应.h声明；原main函数体迁为app_run，其他函数保持原名称，模块内辅助函数保留或收为static。

The former main18.c is now a 10-line entry point. Application modules compile independently and expose declarations through headers; no implementation is hidden through .c inclusion. Function bodies, initialization order, mutex scopes, queue rules and timing values are preserved.

|文件|职责|主要接口|
|---|---|---|
|src/app/app.h|应用唯一外层入口|app_run|
|src/app/app_runtime.c|原初始化、线程启动、等待退出及资源回收顺序|app_run|
|src/app/app_config.h / app_types.h|原常量、版本、端口、报文打包及内部类型|原常量和类型，布局不变|
|src/app/app_state.c / app_state.h|原共享变量单点定义及内部声明，保留初始值|仅应用内部使用|
|src/app/app_common.c / app_common.h|计数、字节序、原异或校验和调度设置|app_counter_* / reverse_* / calculate_xor_checksum|
|src/app/app_commands.c / app_commands.h|CAN配置、查询、启停及版本命令|app_command_can_* / app_command_version_query|
|src/app/app_download.c / app_download.h|9012连接、半包缓存、验证及原入队流程|net_client_handle_download / app_download_parse|
|src/app/app_response.c / app_response.h|控制回包、事件和容量反馈|app_response_send_* / app_event_send|
|src/app/can_upload.c|CAN 数据上报出队、分通道缓存、9010 批量发送和压力统计|can_rx_report_run / can_tx_report_run / can_upload_start / can_upload_stop|
|src/app/app_network.c / app_network.h|连接现有网络和升级服务，路由原命令|app_network_start / net_client_handle_command|
|src/app/can_io.c / can_io.h|CAN读取、普通发送、发送反馈监控|can_rx_run / can_tx_run / can_tx_monitor_run|
|src/app/can_simulator.c / can_simulator.h|原模拟匹配、等待及响应发送|can_simulator_run|
|src/app/can_broadcast.c / can_broadcast.h|PPS窗口、组队列和三种广播调度|process_broadcast_pps / can_pps_run / can_broadcast_tx_run|

app_internal.h只供应用实现和回归测试汇总内部依赖，不是对外SDK。共享变量仅在app_state.c定义一次，头文件只有extern声明；已有网络、升级、驱动及ringbuffer模块本次未改动。保留原共享状态与锁顺序，不借拆分引入新状态机、错误处理策略或锁策略。

app_internal.h is an internal implementation/test umbrella, not a public SDK. Shared variables have one definition in app_state.c and extern declarations in its header. Existing network, upgrade, driver and ring-buffer implementations are unchanged; this extraction introduces no new state machine, error policy or locking scheme.

拆分验证：逐个比对72个原函数体的非注释C词法单元，全部一致；核对25个共享定义及初始值，保持一致；在主机和ARM编译器下比对28个类型的大小、对齐及选定字段偏移，并新增布局回归。实板通信、实时性及故障场景仍需目标板验收，拆分本身不构成安全认证。

Verification compares all 72 migrated function bodies, 25 shared definitions/initializers, and host/ARM sizes, alignment and selected offsets for 28 types. Hardware communication, realtime behavior and failure handling still require target-board acceptance; extraction is not a safety certification.

函数前缀：net_* 为网络公共接口；app_command_* 为原控制命令；app_response_send_* 为原回包；can_*_run 为CAN线程入口；upgrade_* 为升级接口。

### 接口命名与注释 / Naming and Documentation

公共函数采用小写下划线和“模块前缀 + 动作 + 对象”；宏保留大写下划线。各源文件及头文件包含中英文模块说明，公共接口说明职责、返回值、缓冲区生命周期及必要的锁/资源所有权约定。

Public functions use lower_snake_case with module/action/object naming. Source/header module comments and public API contracts are bilingual. Existing wire fields, ioctl names, structure layouts and numeric constants are not renamed or changed.

|原接口名|规范后的接口名|调整范围|
|---|---|---|
|upgrade_handle_command|upgrade_manager_handle_command|仅名称及全部调用点|
|net_device_identity|net_discovery_read_identity|仅名称及全部调用点|
|upgrade_write_with_retry|upgrade_retry_write|仅名称及全部调用点|
|ringbuffer_destory|ringbuffer_destroy|仅拼写及全部调用点|
|ringbuffer_32ch_destory|ringbuffer_32ch_destroy|仅拼写及全部调用点|

### 通道调用约定 / Channel API Contract

net_channel为不透明类型，业务代码及测试不再直接读取或修改内部fd、mutex；不再使用旧socket宏别名。以下接口只是迁移既有操作，不增加连接认证、不改变超时或原锁定范围。

net_channel is opaque: callers use APIs instead of internal fd/mutex fields. These wrappers preserve the existing checks, lock scopes, timeouts and descriptor ownership; they do not add authentication.

|接口|中文约定|English Contract|
|---|---|---|
|net_channel_attach / net_channel_detach|发布/撤下匹配连接，调用方负责最终关闭|Publish/unpublish matching connections; caller owns final close|
|net_channel_is_current|在原互斥范围内核对当前下载连接|Check current download ownership under the existing lock|
|net_channel_wait_for_disconnect|复用9010/9011原有发布、忽略输入、等待断开及撤下流程|Reuse output-channel publication, input drain, disconnect and detach|
|net_channel_send|自行加锁并完整发送既有报文|Lock internally and send an existing complete message|
|net_channel_send_begin / net_channel_send_begin_for_peer|成功返回0并持锁，失败不持锁；后者额外核对对端IP|0 holds the lock; failure holds none; the peer variant also matches IPv4|
|net_channel_send_locked / net_channel_send_end|仅在成功开始的发送事务内发送，所有退出路径必须配对结束|Send only inside a successful scope; end it on every exit path|

持有发送事务时不得调用同通道的其他加锁接口。CAN 的组包、计数和发送仍在原有互斥范围内执行。维护线程独占 9005、9006 连接和收包缓存，只有进入擦写前才与 CAN 配置互斥。

Do not call another locking API on the same channel within a send scope. Construction, counters, peer checks and sends retain their original atomic scope. Ring-buffer synchronization remains the caller's responsibility; this cleanup does not introduce a new locking policy.

原zynq-flash-update和upgrade_common.sh已迁移为C代码并删除，不再安装或读取这两个脚本。manager默认直接调用内置Linux后端，通过函数回调保存状态，不再启动shell脚本及解析STATE文本。所有固定目标、分区边界和三次重试保留。内置升级在已有独立工作线程执行，断开上位机不会取消正在进行的擦写；正常退出等待升级工作结束，禁止擦写期间kill -9或断电。/run/zmht-upgrade.lock改用flock文件锁，进程退出由内核释放，无需删除锁文件。

内置化减少部署组件，但升级线程与业务进程共享生命周期；进程崩溃会中断C升级流程，不能代替独立恢复引导或A/B分区。遇到崩溃、掉电或系统不能启动时，仍按后述未知结果及人工恢复边界处理，不承诺自动恢复。

清理了未调用的链表队列、旧网络空模块、旧升级示例头、未使用的flashcp实现及主文件中的旧缓冲管理和模拟路径。保留src/zmuav_pl2ps_irq.c，这是板端内核模块源码，不能因未编入用户态程序而删除。普通 CAN 有数据时连续发送，未加固定帧间延时。

## 原协议兼容边界

9009、9010、9011、9012端口保持原用途。9012下载数据仍使用原20字节外层头和原内层协议。普通发送、多包收齐发送、模拟匹配、广播组队列及PPS调度沿用原业务路径。

9010 一次可连续发送多条独立的 68 字节 CAN 上报。上位机须按协议头和长度解析 TCP 字节流。队列容量、断线行为和板端验证见 [CAN 与 422 并发审查](can-422-concurrency.md)。

FIFO容量报文仍为816字节，单通道记录25字节、共32路。周期报文仍从9012发送，启动延迟约5秒、间隔500微秒；六路有效CAN通道读取原缓冲容量，26路未支持通道填原0xFFFFFFFF标记。原0x0100主动查询仍从9010回复，并保留其原来的零外层头及其余通道零填充。周期与查询历史格式不同，当前没有擅自统一线上的格式。

回包计数器仍保留原16位计数与各消息递增语义，互斥访问消除并发读改写丢失；逐通道32位计数使用原子递增。旧包长度、内外层字节序和校验覆盖范围保留，新增升级报文统一大端，不能将旧消息全部套用新增升级规则。

## 上位机重启与连接可靠性

每个端口只发布一个当前连接。新连接accept后立即shutdown同端口旧连接，唤醒旧线程的recv及阻塞发送；无需等待旧连接的TCP keepalive超时。旧连接的当前批次可能完成，但其后不能继续分发命令或入队。不同端口之间不相互断开。

连接处理线程独占最终close；发送失败和连接替换仅shutdown并撤下连接。服务管理器持独立CLOEXEC描述符用于唤醒旧连接，连接代次防止旧线程清除新连接。统一发送处理短写、EINTR及EAGAIN，每个完整报文有3秒单调时钟总期限；发送失败关闭该数据流，不能在同一TCP流中留下半帧后继续发送下一帧。

监听使用SO_REUSEADDR，启动时同步检查bind/listen结果，失败回收已建立的监听；仅成功创建线程后detach，连接数量有上限。net_tcp_stop关闭监听和所有连接，并等待处理线程结束。发送不产生SIGPIPE。SIGINT/SIGTERM请求正常停止，容量上报线程加入回收后再销毁缓冲区；TX监控poll采用100毫秒有限等待。

建议上位机启动时连接9010后再连接9009，并为9012建立独立的持续接收容量报文循环；不能只发送9012数据而不接收其返回容量。若上位机退出时未关闭socket，板端仍可通过新连接替换恢复。主机回归不能代替板端驱动、网线及交换机环境验证，不作任何场景下绝不失败的保证。

## 设备发现

默认UDP端口39009，查询子网广播地址，回复查询来源IP及源端口。也支持向239.255.39.9:39009发送组播查询，仍单播回复。查询12字节：magic u32=0x5A4D4854、version u16=1、type u16=1、query_id u32，各字段大端。

回复116字节：同12字节头，type=2且回显query_id；后续依次为device_id[16]、model[32]、software_version[16]、IPv4[4]、netmask[4]、四个TCP端口各u16、device_state u32、capabilities u32、boot_id[16]。device_state：0空闲、1业务中、2升级中、3待重启、4故障。capabilities bit0为升级服务可用、bit1为周期组播公告启用。字符串UTF-8并零填充。

device_id优先读取/etc/zmht-device-id中的32位十六进制或UUID格式；不存在时由eth0 MAC派生，MAC必须在重启后稳定。boot_id来自内核每次启动标识。IP和掩码从收到查询的实际网卡取得，上位机优先用回复来源IP连接，再按device_id核对设备。广播不提供跨网段路由或IP冲突修复。

默认不发周期公告；以环境变量ZMHT_DISCOVERY_ANNOUNCE=1启动可每5秒组播公告，type=3且query_id=0。有 9005 或 9009 控制连接时暂停主动公告，断开后恢复，始终响应发现查询。UDP发现或升级目录初始化失败会记录错误，原TCP/CAN服务仍可运行。

## 升级线协议

9005 升级请求与 9006 升级应答均使用16字节头：sync u32、payload_length u32、counter u16、command u16、checksum[4]。请求sync=0x03CCF0FF，应答sync=0x05CCF0FF；长度仅负载；应答counter回显请求。对i=0..3，checksum[i]=header[i] XOR header[i+4] XOR header[i+8]。升级整数大端、无结构体填充；SHA-256为原始32字节。

|命令|负载|
|---|---|
|0x0200 查询能力|无|
|0x0201 创建会话|type u32、size u32、chunk_size u32=2048、sha256[32]|
|0x0202 分包|session u32、offset u32、valid_length u32、crc32 u32、data[N]|
|0x0203 结束传输|session u32|
|0x0204 执行升级|session u32|
|0x0205 状态查询|session u32；0查询最近任务|
|0x0206 取消|session u32；擦写前接受|
|0x0207 重启|session u32；待重启状态且应答发送成功后执行|

类型1=system.bit、2=image.ub、3=tcp_server_can、4=start_app.sh、5=devmem.sh。BOOT.BIN、任意文件名、任意地址均不接受。文件小于16 MiB且受实际容量约束，顺序分包2048字节、末包可不足；CRC-32/ISO-HDLC仅覆盖本包数据，测试向量123456789=0xCBF43926。重复分包内容必须一致，乱序及不同内容拒绝；响应next_offset决定下一包偏移。接收阶段120秒无活动释放临时输入。

公共应答36字节，依次9个u32：session、result、state、received_bytes、next_offset、stage_progress、attempt、error_code、file_size。result=0已处理、1异步已受理、2拒绝；progress=0..10000，attempt=0..3。受理不代表升级成功。

能力应答再追加 52 字节，依次为 protocol_version u32、device_id[16]、boot_id[16]、type_mask u32、max_chunk u32、max_file_size u32、features u32。type_mask 低 5 位对应类型 1 至 5，实际执行受运行模式限制。features bit0 表示部署者确认备份持久化，bit1 表示可跨重启查询，bit2 自动回滚始终为 0。融合模式下 JFFS2 可用时，BIT 任务可单独声明 bit1，完整备份仍可能只在内存中。其他任务沿用 ZMHT_BACKUP_PERSISTENT=1 和持久目录检查。记录存储故障会撤销能力并拒绝新建、执行和重启。

内部状态：0空闲、1接收、2文件校验、3待执行、4备份、5擦除、6写入、7回读、8启动参数、9恢复、10待重启验证、11成功、12失败已恢复、13失败未恢复、14取消、15失败且目标未变、16健康检查或确认记录异常。原0至15编号不变。

内部错误：0无、1忙、2会话/所有者不符、3状态不允许、4类型不支持、5长度/偏移、6CRC、7SHA、8格式/目标不兼容、9空间不足、10备份、11擦除、12写入、13回读、14启动参数、15恢复失败或擦写中断结果未确认、16业务未停止、17健康检查失败或超时、18接收超时或接收/校验阶段重启中断、19取消、20内部错误、21任务/设备身份/健康记录异常、22记录持久化失败。

V0.1 线上只发送状态 0–15 及错误 0–20。内部健康失败 16 在线上报告为 13（未确认恢复），健康检查失败保留错误 17。记录及存储错误 21、22 在线上统一报告为 20，详细值保存在本机。

升级应答要求 9005 与 9006来自同一上位机IP。创建任务记录控制者IP；更改任务必须会话及控制者匹配，查询可读最近结果。单任务控制，不提供基于设备ID的身份认证；沿用受控局域网部署前提。

## 执行与恢复

```mermaid
flowchart TD
    A[临时缓冲区接收] --> B[CRC 分包验证及整文件 SHA 验证]
    B --> C[READY 等待执行命令]
    C --> D{执行时 CAN 写入已暂停且 DMA 已停止}
    D -->|否| E[错误16 不擦除]
    D -->|是| F[目标分区 布局 空间 格式检查]
    F --> G[备份旧分区及启动环境 校验并同步]
    G --> H[擦除 写入 回读验证]
    H --> I{成功}
    I -->|否且不足三次| H
    I -->|三次失败| J[恢复旧备份 回读校验]
    J --> K[报告失败已恢复或失败未恢复]
    I -->|是| L[更新并校验启动参数]
    L -->|失败| J
    L -->|成功| M[待重启验证 保留旧备份]
    M --> N[重启后本机健康检查]
    N -->|通过| O[状态11 确认成功]
    N -->|失败或超时| P[状态16 错误17]
```

融合模式 BIT 在 0x0204 受理后才进入维护。工作线程关闭 CAN 业务写入口，等待六路已有写调用退出。监督进程通知 422 子进程退出，等待收发线程结束、DMA 复位和正常退出确认。收到停机请求后，422、FIFO 和 1553B 的连接会断开，9012 继续投递数据时也会断开。维护连接仍可查询进度。CAN 驱动没有提供总线发送完毕的独立确认，升级前请先结束上位机业务发送，未完成任务需要重发。

未确认停机时返回状态 15、错误 16，不擦除。写前失败或旧版恢复成功时解除 CAN 限制，已正常退出的 422 子进程重新启动，需重新连接并下发配置。DMA 停机超时或异常退出时不强行重启 422，排查后再重启设备。未确认恢复或待验证时保持写入限制。融合模式下其他文件类型仍拒绝执行。

输入放/tmp/zmht-upgrade；旧备份及状态通常放 /upgrade/backup/job.*。融合程序检测到根文件系统报告零容量且 /run 是 tmpfs 时，改用 /run/zmht-upgrade-backup/job.*。两种方式都不依赖 SD 卡。C后端严格匹配附件约定64 MiB NOR布局：boot=0x00000000/16 MiB、bootenv=0x01000000/1 MiB、pl=0x01100000/16 MiB、kernel=0x02100000/16 MiB、app=0x03100000/15 MiB。以/proc/mtd及sysfs核对标签、容量、偏移、NOR类型；原始设备另用MEMGETINFO核对实际类型、大小、擦除粒度及可写标志；bootenv 支持 4 KiB 和 128 KiB 擦除粒度。按实际粒度生成单份 mtd1 专用配置，4 KiB 时为 /dev/mtd1 0x0 0x100000 0x1000 0x100，扇区数按十六进制。若目标长度变量已相同则跳过 fw_setenv，仍执行回读核验。已挂载的固件目标拒绝原始擦写。

bit/image备份完整16 MiB分区及1 MiB环境，另读一次逐字节对比备份，检查至少36 MiB工作余量。擦除按实际粒度上取整，写入精确文件长度；从Flash读回等长数据计算SHA。共三次，新文件三次失败后另进行一次旧版恢复并验证，启动参数更新失败也恢复。保留失败备份和状态。

应用/业务脚本使用JFFS2临时文件、SHA、权限、备份、原子重命名和目录fsync；不擦整个app分区。Linux允许替换正在运行程序的文件，旧进程继续提供应答，重启后加载新程序。应用替换前三次失败且从未重命名目标时报告15，目标已变时恢复旧文件并再次校验，避免对未变目标做多余修改。

备份路径位于根目录不代表持久。内存根文件系统重启后记录和备份消失，不能声明自动回滚；15 MiB app分区也无法容纳完整16 MiB固件备份。只有实际持久目录、充足容量及启动恢复配合，才具备跨重启恢复基础。单分区掉电或系统完全起不来时不会凭本程序自动恢复，状态不得伪报成功。

## 部署与验证

注意：新附件的离线核对发现缺少dumpimage，默认fw_env.config为示例，BOOT.BIN内置默认bootcmd与本后端的变量式sf read白名单不同。必须先核对板上实际环境，不能仅因编译通过就直接升级。详情及只读检查入口见board-environment-check.md。

交叉编译：cmake -S . -B /tmp/zmht-can-upgrade-build，然后cmake --build /tmp/zmht-can-upgrade-build -j2。原build目录中的既有产物不覆盖。

擦写后端已编入tcp_server_can，只需更新该ARM程序，不再部署zynq-flash-update或upgrade_common.sh；旧版本遗留的同名脚本不会被读取。融合模式 BIT 由启动后的升级线程自动核验。其他模式如需外部健康确认，仍将confirm_upgrade.sh及zynq-upgrade-confirm安装至/usr/sbin，并挂接真实板端健康检查程序。后端保留成熟系统工具依赖：sha256sum、flash_erase、fw_printenv、fw_setenv；image.ub另需dumpimage，业务脚本语法检查需/bin/sh。不再使用dd、cmp、awk或df来处理Flash数据；文件复制、回读、比较和空间检查由C接口完成。系统工具使用固定argv通过posix_spawnp执行，不将上位机数据拼成shell命令。擦写工具子进程屏蔽HUP/INT/TERM，正常程序停止等待工作线程完成。可执行cmake --install /tmp/zmht-can-upgrade-build --prefix /usr，将DESTDIR指向镜像暂存目录，不直接在开发主机安装或操作Flash。

### 其他维护模式的外部健康确认

重启后由本机启动服务调用以下命令。融合模式 BIT 跳过此步骤。

```sh
sh /usr/sbin/confirm_upgrade.sh --timeout 60 /绝对路径/板端健康检查程序
```

检查程序必须真实验证启动版本、驱动、PL、CAN/DMA及板卡要求，不得仅检查进程存在。超时范围1至300秒，默认60秒；可追加检查程序参数，直接执行而不经过shell解析。仓库未提供能替代实板验收的通用检查程序，也未擅自添加启动服务。部署者应在相关驱动及应用就绪后挂接调用，并保证检查及主程序采用同一稳定device_id。不要用/bin/true作为生产健康检查。

工具核对设备身份、本任务随机标识及内核boot_id确已变化，以任务锁排除重复健康确认。返回0表示健康结果已同步落盘且备份清理完成；1表示检查失败或超时，保留备份；2表示没有符合条件的任务、同一启动或身份不符；3表示锁/存储/清理错误。返回3不得被上位机当成自动升级失败或成功，应再次查询任务；若健康记录已落盘但清理失败，查询仍可显示健康通过，清理可重试。缺少检查保持状态10，不删除备份。失败后经排障可以重新执行检查，只有实际通过才转成功。

## 重启后查询

融合模式 BIT 从执行开始把 152 字节任务记录同步到 `/mnt/app/.bit-upgrade/task.record`。仅重启应用不会确认成功。新系统启动时核对设备身份和启动 ID，检查 CAN 初始化、422 就绪、mtd1 环境 CRC、Flash 启动命令、pl_size 和 mtd2 等长 SHA-256。如果系统提供 FPGA Manager，状态还须为 operating。缺少 FPGA Manager 时以分区内容、启动配置和应用初始化为依据。检查不能独立证明正在运行的 PL 构建版本，仍需实板功能测试。状态 16、错误 17 表示核验未通过。内存中的完整备份在重启后消失，擦写时断电可能需要 Vivado 恢复。

以下外部确认机制适用于其他维护模式。最近记录为/upgrade/backup/latest指向的job.*目录，不放/run/media。目录内task.record为152字节版本1二进制记录，含任务字段、设备ID、原启动ID、SHA、随机128位任务标识、目标可能已变化标志及已检查启动ID；health.record为76字节版本1记录，含会话、任务标识、设备ID、检查启动ID及检查结果。两者使用大端整数、固定长度及CRC32；文件以0600临时文件写入、fsync、原子rename、目录fsync。CRC用于意外损坏检测，不是身份认证或数字签名；本地目录和检查程序必须受信任。

执行后端前先同步保存“将修改目标”记录，落盘失败不启动擦写。重启后接收/校验/READY任务转15、错误18，表示未启动目标修改且不能断点续传；备份至恢复阶段中断转13、错误15，表示实际结果未确认，保留备份及业务门禁。记录损坏、指向非法路径、只有旧版status文本或设备身份不符时转13、错误21，不能静默当作无任务或覆盖旧记录。旧版status/confirmed不会迁移为成功，升级部署前需人工处理遗留任务。

状态10只有匹配任务、设备及不同原启动ID的健康通过记录才能转11。失败/超时转16、错误17；损坏或错任务确认转16、错误21；均保留备份并保持业务门禁。manager每秒及查询时检查健康记录；因此先检查后启动主程序、先启动再检查均可。成功记录在后续启动仍可查询，但成功记录缺失有效健康凭据时不继续报成功。健康确认只清理已知旧镜像备份，不删除latest、task.record、health.record和审计信息。没有自动恢复实现的健康失败，不报告“已恢复”。

上位机流程：

1. 保存目标device_id、本次session及升级前boot_id，升级进入10后仍显示“写入完成，等待重启验证”。
2. 断线后重新UDP发现，以device_id找到当前IP，先连接 9006 再连接 9005，发送 0x0200读取能力及boot_id；不能以IP相同或TCP连通判断成功。
3. 发0x0205，负载为4字节00 00 00 00，查询最近任务；核对返回session等于保存值。查询不要求旧控制者IP相同，也不会重新执行升级。
4. 状态10继续等待健康确认；11才显示升级成功；12显示升级失败、旧版已恢复；13显示结果未确认/未恢复、需要处理；16 配合错误 17 表示健康失败；14或15分别显示取消或目标未变。错误码展示具体原因。状态0、无记录、会话不符均不能视为成功。
5. 能力bit1未置位时，不承诺跨重启保留任务。若重启后记录消失，显示“持久查询不可用，需人工核验”；bit2始终为0，上位机不能宣称设备具备启动失败自动回滚。故障状态不自动创建新任务或重发执行命令覆盖证据。

```mermaid
flowchart TD
    A[设备重新发现并按ID连接] --> B[查询能力及最近任务 session为0]
    B --> C{记录有效且会话匹配}
    C -->|否| D[无可信结论 不报成功]
    C -->|是| E{任务状态}
    E -->|10| F[等待不同内核启动中的健康检查]
    F -->|通过且确认已落盘| G[11 成功 清理旧备份]
    F -->|失败或超时| H[16 健康失败 保留备份]
    E -->|12| I[失败 旧版已恢复]
    E -->|13或16| J[保留备份及门禁 等待处理]
```

主机回归：sh tests/run_host_tests.sh。包括原有业务测试、200次连接替换、阻塞发送恢复、立即重绑定和描述符计数、UDP字段、容量格式、分包及重复包、CRC/SHA、控制者检查、异步状态、重启记录损坏与身份核对、同启动拒绝确认、健康失败/超时、检查锁及持久化失败拒绝执行。新增C重试测试和C后端完整流程测试：使用临时文件模拟16 MiB目标及1 MiB环境，验证三次擦写失败、第三次成功、完整旧分区恢复、启动环境恢复、恢复失败、状态落盘失败、应用原子替换及安全检查。仅使用本地socket、临时文件及模拟板端适配器，不访问真实MTD、不运行真实擦写或环境更新工具、不执行真实重启。模拟适配器仅由测试代码显式传入；生产固定使用Linux适配器，网络协议没有模拟开关或可配置目标地址。
