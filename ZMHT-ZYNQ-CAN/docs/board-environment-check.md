# 板端升级工具核对

日期：2026-12-02。本次仅离线读取用户附件，并新增只读诊断脚本，没有执行擦写、环境更新、挂载或重启，没有改动升级主程序。

## 附件检查结果

image.ub的FIT容器包含kernel@1、fdt@system-top.dtb、ramdisk@1。使用libfdt检查容器结构并读取ramdisk载荷，再用gzip和cpio列出根文件系统，不执行其中任何程序。结构检查不等于FIT哈希、签名或实板启动验证。

|工具|本次镜像ramdisk中的文件|
|---|---|
|sha256sum|usr/bin/sha256sum，指向/bin/busybox.nosuid|
|flash_erase|usr/sbin/flash_erase|
|fw_printenv|sbin/fw_printenv|
|fw_setenv|sbin/fw_setenv|
|flashcp|usr/sbin/flashcp及flashcp.mtd-utils|
|dumpimage|未发现同名程序|

这只是所附镜像的静态内容，不代表板上正在运行同一镜像，也不保证程序的解释器、动态库、PATH及硬件访问正常。若缺少工具，需要匹配该板的32位ARM版本或通过PetaLinux工程重新打包，不能使用开发主机上的x86工具。

image.ub SHA256：13756643e7bd1a2c75cd8b8f7994b5f7d4497a3f5ea6a4a41839a5371b3edfcf。

BOOT.BIN SHA256：226144abbcff2b64ff502e4fd967e52ce8125f074577a40f5f68e6ea9fa69e8f。

## 必须核对的兼容性

1. ramdisk中/etc/fw_env.config仍为示例：两条有效配置分别指向/dev/mtd1和/dev/mtd2，环境及扇区大小均为0x4000。它与当前升级后端假定的单份1 MiB环境、4 KiB 或 128 KiB 擦除粒度不一致；配置文件存在不等于配置正确。当前后端使用自己生成的-c配置，不使用该默认文件，但其假设仍需对照实际U-Boot构建配置和MTD信息确认。不能直接使用默认配置执行fw_setenv。
2. 从BOOT.BIN提取到的内置默认bootcmd字符串采用固定0x1000000长度读取PL及内核，PL的fpga loadb长度使用${pl_size}；当前C后端则要求sf read分别使用${pl_size}和${fit_size}。Flash中已保存的环境可能覆盖内置默认值，因此这里只能认定存在兼容性待核对，不能认定运行时必然相同。若实际bootcmd与该默认值相同，当前固件后端会拒绝执行，不能跳过白名单检查强行擦写。
3. 原附件zynq-flash-update依赖flashcp，不要求flash_erase或dumpimage；仅凭旧脚本存在或曾运行，不能推断新版全部依赖已具备。旧脚本check会创建锁、暂存输入及备份原分区，并非纯工具查询；update_app.sh的bit/system分支直接进入apply，会实际修改Flash。

## 板上只读检查

使用scripts/check_upgrade_tools.sh。在板上位于/tmp时执行：

```sh
sh /tmp/check_upgrade_tools.sh
```

脚本输出工具所在位置、是否不在PATH、SHA256的abc自检、BusyBox对应applet、MTD分区、挂载、空间及默认环境配置。FOUND只代表命令解析到入口；SHA自检另验证可执行。NOT_IN_PATH表示标准目录中找到可执行文件但当前PATH不可用。MISSING表示未在当前PATH和列出的常见目录找到，不代表已经遍历整个文件系统。

脚本不会执行flash_erase、flashcp、fw_printenv或fw_setenv，不读取MTD内容、不创建锁、不创建文件、不修改Flash。输出不包含实际U-Boot环境值；应先据此确认几何布局和环境配置，再安排使用经确认的配置进行只读环境查询。
