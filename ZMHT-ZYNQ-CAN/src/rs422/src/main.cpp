#include "network_main.h"
#include "fifo_engine.h"
#include "system.h"
#include "1553B_engine.h"
#include "common.h"
#include "sync_send.h"
#include "n_event.h"
using namespace network;

#ifdef ZMHT_COMBINED_RUNTIME
extern "C" void integration_mark_io_ready(void);
#endif
void prog_exit(int sig_no);
static volatile sig_atomic_t stop_requested;

int main(int argc, char* argv[]){
    (void)argc;
    (void)argv;
    int ret = 0;
    bool rx_attempted = false, tx_attempted = false, fifo_attempted = false;
    NetServer cmd_server, data_server;
#if ENABLE_1553B
    NetServer data_1553b_server;
    bool initialized_1553 = false;
#endif

    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, prog_exit);
    signal(SIGTERM, prog_exit);


#if DATA_PORT_BENCHMARK_MODE
	printf("9014 benchmark mode: synthetic data uses the DMA ring buffer\n");
#endif
#if ENABLE_1553B
	ret = init_1553B();
	if(ret != 0)
	{
		fprintf(stderr, "1553B initialization failed\n");
			return ret;
	}
		initialized_1553 = true;

#endif
		rx_attempted = true;
		ret = recv_dma_init();
	if(ret != 0)
	{
		printf("recv_dma_init error \n");
			goto cleanup;
	}

		tx_attempted = true;
		ret = system_init();
	if(ret != 0)
	{
		printf("system init error \n");
			goto cleanup;
	}

		fifo_attempted = true;
		ret = axififo_data_init();
	if(ret != 0)
	{
		printf("axififo_data_init error \n");
			goto cleanup;
	}

	/* Construct the shared event service before either control thread starts. */
	Exception::GetInstance();
	if (SyncSend::GetInstance()->Init() != 1) {
        fprintf(stderr, "422 data listener 9014 failed\n");
        ret = 1;
        goto cleanup;
    }
	if (cmd_server.Init(CMD_PORT) != 0) {
        fprintf(stderr, "422 command listener 9013 failed\n");
        ret = 1;
        goto cleanup;
    }
#if ENABLE_1553B
	if (data_1553b_server.Init(DATA_1553B_PORT) != 0) {
        fprintf(stderr, "1553B listener 9017 failed\n");
        ret = 1;
        goto cleanup;
    }
#endif
	if (data_server.Init(DATA_DOWN_PORT) != 0) {
        fprintf(stderr, "422 download listener 9016 failed\n");
        ret = 1;
        goto cleanup;
    }
#ifdef ZMHT_COMBINED_RUNTIME
    integration_mark_io_ready();
#endif
    while (!stop_requested) {
        if (dma_workers_failed()) {
            fprintf(stderr, "[422] DMA worker failed; stopping services for hardware cleanup\n");
            ret = 1;
            break;
        }
        sleep(1);
    }
cleanup:
    // Stop external users, join workers, then release hardware mappings.
    // 先停外部调用并等待工作线程退出，再释放硬件映射。
    dma_workers_request_stop();
    cmd_server.Stop();
#if ENABLE_1553B
    data_1553b_server.Stop();
#endif
    data_server.Stop();
    SyncSend::GetInstance()->DeInit();
    Exception::GetInstance()->Disconnect();
    if(tx_attempted && system_exit() != 0) ret = 1;
    if(rx_attempted && recv_dma_exit() != 0) ret = 1;
    if(fifo_attempted) axififo_data_destory();
#if ENABLE_1553B
    if(initialized_1553) close_1553B();
#endif
    return ret;
}
void prog_exit(int sig_no){
    (void)sig_no;
    stop_requested = 1;
}
