/*
 * 升级I/O接口：路径、工具调用、校验和完整文件操作，不决定升级状态。
 * Upgrade I/O: paths, tools, hashes and complete file operations, not task policy.
 */
#ifndef ZMHT_UPGRADE_IO_H
#define ZMHT_UPGRADE_IO_H

#include <stddef.h>
#include <stdint.h>

/* 除tool_available外，下列接口返回0成功、-1失败；描述符所有权不转移。
 * Except tool_available, return 0/-1; descriptor ownership is never transferred.
 */
/* 拼接受信任路径，容量包含末尾零字符。
 * Join trusted path components; capacity includes the terminator.
 */
int upgrade_path(char *out, size_t capacity, const char *directory, const char *name);
/* 同步执行固定argv，不经shell；负描述符表示无对应输入或输出。
 * Execute argv synchronously without a shell; negative descriptors omit streams.
 */
int upgrade_run_tool(char *const args[], int output, int error, int input);
/* 返回非0表示PATH中存在可执行工具，不证明板端运行正确。
 * Nonzero means an executable exists on PATH, not that hardware access works.
 */
int upgrade_tool_available(const char *name);
/* 通过既有系统工具计算32字节SHA-256；compute SHA-256 via the existing tool. */
int upgrade_hash_fd(int fd, uint8_t digest[32]);
/* 从偏移0复制精确字节数；copy the exact byte count from offset zero. */
int upgrade_copy_fd(int input, int output, uint64_t size);
/* 从偏移0逐字节比较，0表示一致；compare from offset zero, with 0 meaning equal. */
int upgrade_equal_fd(int a, int b, uint64_t size);
/* 同步目录元数据；synchronize directory metadata. */
int upgrade_sync_directory(const char *directory);
/* 检查可用空间是否至少为bytes；require at least bytes of available space. */
int upgrade_space_available(const char *directory, uint64_t bytes);

#endif
