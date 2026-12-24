#include "sync_send.h"
#include "fifo_engine.h"
#include "system.h"

namespace network {

SyncSend* SyncSend::instance_ = nullptr;

SyncSend* SyncSend::GetInstance() {
    if (instance_ == nullptr) {
        instance_ = new SyncSend(nullptr, DATA_PORT);
    }
    return instance_;
}

SyncSend::SyncSend(const char* ip, int port):EthSend(ip, port){
	server_ = nullptr;
	exc_client_ = nullptr;
	client_mutex_.Init();
}

SyncSend::~SyncSend() {
	DeInit();
}

int SyncSend::Init(){
	bool ret = false;
	if(server_)return 0;
	server_ = new TcpSocket();

	is_interrupt_ = false;
	ret = server_->CreateServer(port_);
	if( ret ) {
		printf("create data server socket fail ret = %d!!!!!!\n", ret);
		return FAIL;
	}
	printf("create data server success......\n");
	return daemond_thread_.Run(&SyncSend::DaemodLoop,this,Thread::PRIORITY_HIGH);
}
void SyncSend::DeInit() {
	is_interrupt_ = true;
	daemond_thread_.Interrupt();
	if(server_) shutdown(server_->GetSocketId(), SHUT_RDWR);
	{
		MutexScopedLocker locker(client_mutex_);
		if(exc_client_) shutdown(exc_client_->GetSocketId(), SHUT_RDWR);
	}
	daemond_thread_.Join();
	CloseClient();
	delete server_;
	server_ = nullptr;
}

void SyncSend::CloseClient() {
	MutexScopedLocker locker(client_mutex_);
	delete exc_client_;
	exc_client_ = nullptr;
	connected_ = false;
}

bool SyncSend::SendPacket(const struct iovec* buffers, int count) {
	MutexScopedLocker locker(client_mutex_);
	if (!exc_client_) return false;
	if (exc_client_->SendVectorFully(buffers, count)) return true;
	fprintf(stderr, "[NET 9014] send fd=%d failed: %s\n", exc_client_->GetSocketId(), strerror(errno));
    delete exc_client_;
    exc_client_ = nullptr;
    connected_ = false;
    return false;
}

int SyncSend::SendResponse(Response *response){
        int size = sizeof(Response) + ntohl(response->length);
        int ret = Send((char*)response, size);
		return ret;
}
int SyncSend::SendResponse(ClassResponse *response){
    Response *res = response->GetResponse();
    return SendResponse(res);
}

void SyncSend::DaemodLoop(Thread * thread){
	(void)thread;
	pthread_setname_np(pthread_self(), "422_upload");
	UploadFrame dma_packet = {};
	unsigned char* dma_data = nullptr;
	size_t dma_offset = 0;
	size_t dma_size = 0;
	int next_dma_id = 0;
	std::chrono::steady_clock::time_point last_alive_check =
		std::chrono::steady_clock::now();
	printf("[NET 9014] sender ready, DMA payload limit: %u bytes\n",
		   (unsigned int)UPLOAD_DMA_PAYLOAD_MAX);

	int next_fifo_id = 0;
    // A failed packet retains its reserved slot until the same peer reconnects.
    // 单个在途槽保留到同一上位机重连，完整重发失败的报文。
    UploadFrame fifo_packet[FIFO_NUM] = {};
    struct iovec batch[2 * FIFO_NUM] = {};
    int parts = 0;
    int fifo_size = 0;
    uint32_t peer = 0;
    unsigned failed = 0, retries = 0, reconnects = 0;

    auto check = last_alive_check;
	while(!is_interrupt_){
        TcpSocket* accepted = nullptr;
        if (!connected_) {
            accepted = server_->Accept(1);
            if (!accepted) continue;
        } else if (std::chrono::steady_clock::now() >= check) {
            check = std::chrono::steady_clock::now() + std::chrono::milliseconds(20);
            MutexScopedLocker locker(client_mutex_);
            accepted = server_->AcceptReplacement(exc_client_, port_);
        }
        if (accepted) {
            MutexScopedLocker locker(client_mutex_);
            if (is_interrupt_) { delete accepted; break; }
            const auto next_peer = accepted->PeerIPv4();
            if (!next_peer) { delete accepted; continue; }
            if (peer) ++reconnects;
            if (peer && next_peer != peer) {
                if (fifo_size > 0 || dma_size)
                    fprintf(stderr, "[NET 9014] peer changed, discard pending FIFO=%d DMA=%zu\n",
                            fifo_size, dma_size - dma_offset);
                dma_size = dma_offset = 0;
                fifo_size = parts = 0;
            }
            if (peer == next_peer && (fifo_size > 0 || dma_size)) {
                // Retry from the header, never from a partial TCP write.
                // 新连接从完整报文头重发，已成功提交的 DMA 分片不回退。
                ++retries;
            }
            if (peer)
                fprintf(stderr, "[NET 9014] reconnects=%u send_failures=%u pending_resumes=%u\n",
                        reconnects, failed, retries);
            peer = next_peer;
            delete exc_client_;
            exc_client_ = accepted;
            connected_ = true;
            exc_client_->SetSendBUfSize(4*1024*1024);
            exc_client_->SetSendTimeout(3000);
            exc_client_->set_keepalive(3, 3, 3);
            last_alive_check = std::chrono::steady_clock::now();
            printf("[NET 9014] connected fd=%d pending_fifo=%d pending_dma=%zu\n",
                   accepted->GetSocketId(), fifo_size, dma_size - dma_offset);
        }

		std::chrono::steady_clock::time_point now =
			std::chrono::steady_clock::now();
		if(std::chrono::duration<double>(now - last_alive_check).count() >= 1.0) {
			last_alive_check = now;
			bool alive;
			{
				MutexScopedLocker locker(client_mutex_);
				alive = exc_client_ && exc_client_->IsAlive();
			}
			if(!alive) {
				printf("[NET 9014] data client disconnected\n");
				CloseClient();
				continue;
			}
		}

		bool send_failed = false, sent = false;
        // 101_app: one DMA packet first, then one packet per FIFO channel.
        // 每轮先发送一个同步报文，再轮询十六路异步，各路最多一个报文。
		if (dma_size == 0) {
			for (int checked = 0; checked < SGDMA_NUM; ++checked) {
				int dma_id = next_dma_id;
				next_dma_id = (next_dma_id + 1) % SGDMA_NUM;
				int size = rx_sgdma_upload_get(dma_id, &dma_packet, &dma_data);
				if (size > 0) {
					dma_size = static_cast<size_t>(size);
					dma_offset = 0;
					break;
				}
			}
		}
		if (dma_size != 0) {
			size_t part = dma_size - dma_offset;
			if (part > UPLOAD_DMA_PAYLOAD_MAX) part = UPLOAD_DMA_PAYLOAD_MAX;
			struct iovec packet[] = {
				{&dma_packet.headers[dma_offset / UPLOAD_DMA_PAYLOAD_MAX], sizeof(UploadHeader)},
				{dma_data + dma_offset, part}
			};
			// Only one DMA slot may be in flight until every fragment is sent.
			// 一个 DMA 槽的所有分片发送完成之前，不再取下一个槽。
			if (!SendPacket(packet, 2)) {
				printf("[NET 9014] DMA send failed, data client disconnected\n");
				++failed;
                send_failed = true;
            } else {
                sent = true;
                dma_offset += part;
				if (dma_offset == dma_size) dma_size = dma_offset = 0;
			}
		}
        if (send_failed) continue;
        // One slot per channel, one sendmsg, unchanged wire boundaries.
        // 每路只借用一个槽，合并系统调用，保留各报文头和边界。
        if (!parts) {
            for (int i = 0; i < FIFO_NUM; ++i) {
                unsigned char* data = nullptr;
                int n = rx_fifo_upload_get(next_fifo_id, &fifo_packet[i], &data);
                next_fifo_id = (next_fifo_id + 1) % FIFO_NUM;
                if (n <= 0) continue;
                batch[parts++] = {&fifo_packet[i].headers[0], sizeof(UploadHeader)};
                batch[parts++] = {data, static_cast<size_t>(n)};
                fifo_size += n;
            }
        }
        if (parts) {
            if (!SendPacket(batch, parts)) {
                ++failed;
                continue;
            }
            sent = true;
            fifo_size = parts = 0;
        }
        if (!sent) std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	CloseClient();

}

bool SyncSend::IsActive(){
	return connected_;
}

int SyncSend::Send(const char * buf, int size){
	if (!buf || size <= 0) return FAIL;
	struct iovec packet = {const_cast<char*>(buf), static_cast<size_t>(size)};
	return SendPacket(&packet, 1) ? OK : FAIL;
}

} /* namespace network */
