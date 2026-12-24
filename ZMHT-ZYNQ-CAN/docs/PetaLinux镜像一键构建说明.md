# PetaLinux 镜像构建说明

## 本次调整

- 将 ARM 板端 `dumpimage` 安装到根文件系统的 `/usr/bin/dumpimage`，随 `image.ub` 发布，设备无需另外安装。
- 使用现有 Docker、PetaLinux 2019.1 和 `zynq_flash` 工程进行增量构建，不重建 SDK 工具链。
- 保留原软件包、驱动、网络、启动配置和业务程序逻辑；不操作设备 Flash，不自动重启设备。
- 新增配方位于 `deployment/petalinux`，构建入口自动同步到工程中对应的 `meta-user` 子目录，不覆盖原有配方文件。
- 本入口只构建系统镜像，不代替 `tcp_server_can` 的 CMake 编译及应用部署。

## 日常操作

在本项目目录执行：

```bash
bash scripts/build_flash_image.sh
```

脚本完成配方同步、Docker 内增量构建、镜像检查和发布归档。成功输出位于：

```text
/home/wang/ZMHT-CTHT-SDK/xilinx-linux-ctht-sdk/zynq_flash/zmht-upgrade-build/releases/<时间戳>/
```

包含 `image.ub`、`rootfs.manifest`、`SHA256SUMS`、构建日志和检查结果。检查失败不会生成标为验证通过的发布副本，具体原因保留在日志中。该命令不重新打包或发布 `BOOT.BIN`，避免误用旧启动文件。

仅检查环境，或仅同步配方：

```bash
bash scripts/build_flash_image.sh --check
bash scripts/build_flash_image.sh --prepare-only
```

`--check` 检查本机路径和 Docker 镜像是否存在，不等同于完整构建测试。

## 保守精简

默认不删除根文件系统中的任何软件包。需要减少重复输出文件时执行：

```bash
bash scripts/build_flash_image.sh --compact-artifacts
```

该选项仅保留 `cpio`、`cpio.gz`、`cpio.gz.u-boot`、`tar.gz` 格式，停止生成额外的 ext3、ext4、jffs2 等文件系统产物；不精简设备运行时内容，也不删除磁盘上已有的旧产物。若其他部署流程依赖被省略的格式，不应启用。再次不带该选项构建即可恢复原输出配置。

## 验证与边界

发布前自动检查原软件包未被删除、归档中的工具为 ARM32 可执行文件、FIT 内根文件系统与构建归档一致，以及 `image.ub` 未超过现有 16 MiB 分区容量。上述检查不能替代板端启动和工具运行测试。

首次部署后应在板端执行 `dumpimage -V` 及 `dumpimage -l <待升级的image.ub路径>`。建议通过现有升级流程安装，保证相应 `fit_size` 环境变量与新文件大小一致；不要只覆盖 Flash 内容而沿用旧长度。

此次只解决镜像工具集成和构建便利性。跨重启恢复仍需正确挂载的持久 SD 备份目录；`/tmp` 只能用于临时传输缓存。升级成功确认仍需真实健康检查，不能由工具存在或构建通过代替。

## 本次验证结果

2026-12-15 已在现有 Docker 中完成普通模式和精简输出模式构建。原有 139 个软件包全部保留，新增工具及其依赖后共 147 个软件包；30 项驱动及关键配置文件与调整前一致。新增的 8 项包含许可证包和 OpenSSL 运行库，并非删除原软件后获得的体积压缩。

最终 `image.ub` 为 10,682,816 字节，约 10.2 MiB，SHA-256：

```text
ae1fc0391bdc57b7c47069c5639e1e15b2fea0badaac327a2aab7ecef13ee56d
```

发布目录：

```text
/home/wang/ZMHT-CTHT-SDK/xilinx-linux-ctht-sdk/zynq_flash/zmht-upgrade-build/releases/20261215-162706-50270/
```

8 项构建脚本与发布检查测试通过。使用该根文件系统中的 ARM 工具及动态库，在 QEMU 用户态模拟环境执行 `dumpimage -V` 和 `dumpimage -l image.ub` 均成功。以上不是整机启动测试，尚未烧写设备。

构建日志中的 `/tftpboot` 复制提示表示未配置 TFTP 发布目录，不影响本地发布目录中的构建产物；此次未使用 TFTP 烧写。
