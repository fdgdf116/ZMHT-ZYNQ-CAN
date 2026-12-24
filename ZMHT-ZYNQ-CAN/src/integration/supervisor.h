/*
 * 进程监督：在独立进程中运行 CAN 与 422，保留各自的信号和全局状态。
 * Process supervision: run CAN and 422 separately, preserving their process state.
 */
#ifndef ZMHT_INTEGRATION_SUPERVISOR_H
#define ZMHT_INTEGRATION_SUPERVISOR_H

typedef int (*integration_entry_fn)(void *context);

/* Nonzero only in the CAN child of the combined service. */
int integration_422_active(void);
/* BIT upgrades only. A pause succeeds after waitpid confirms clean DMA shutdown. */
int integration_pause_io(void);
void integration_resume_io(void);
int integration_io_ready(void);
void integration_mark_io_ready(void);
/* Acquire before opening hardware; caller owns the returned lock descriptor. */
int integration_instance_lock(const char *path);

/* Run until stopped or either child exits. The caller must be single-threaded. */
int integration_supervise(integration_entry_fn can_entry, void *can_context,
                          integration_entry_fn io_entry, void *io_context);

#endif
