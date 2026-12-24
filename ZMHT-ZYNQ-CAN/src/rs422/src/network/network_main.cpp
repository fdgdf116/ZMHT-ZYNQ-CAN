#include <thread>
#include <memory>
#include <mutex>
#include <errno.h>
#include <time.h>
#include <poll.h>
#include "network_main.h"
#include "n_event.h"
#include "fifo_engine.h"
#include "system.h"
#include "dma_buffer_mem.h"
#include "common.h"
#include "1553B_engine.h"

#ifndef htonll
#include <stdint.h>
static inline uint64_t htonll(uint64_t host64) {
    // Split 64-bit value into high/low 32-bit parts
    uint32_t high = (host64 >> 32) & 0xFFFFFFFF;
    uint32_t low = host64 & 0xFFFFFFFF;
    // Convert each part to network byte order and recombine
    return ((uint64_t)htonl(low) << 32) | htonl(high);
}
#endif

#define NETWORK_RECV_CHUNK_SIZE (256u * 1024u)
#define COMMAND_BODY_MAX (1024u * 1024u)

namespace network {
// 9013 和 9017 共用硬件，仅串行化访问，不持锁发送。
// Serialize shared hardware access across both services, never socket sends.
static std::mutex bus_mutex, dma_control_mutex, register_mutex;

// Only 9016 receives data. Mark unread bytes at START, retaining FIFO framing.
// 启动时标记内核缓冲区中的旧数据，仅丢弃旧 DMA 请求，仍逐条解析 FIFO。
static std::mutex download_mutex;
static int download_fd = -1;
static int old_prefix = 0;

static int start_dma(int channel) {
    std::lock_guard<std::mutex> lock(download_mutex);
    unsigned before = network_dma_epoch();
    int queued = 0;
    if (download_fd >= 0 && ioctl(download_fd, FIONREAD, &queued) < 0) return -1;
    int result = sgdma_mm2s_start(channel);
    if (network_dma_epoch() != before) old_prefix = queued;
    return result;
}

NetServer::AnswerMapEntry NetServer::mapEntry_[] = {
        { (unsigned short)0x0201, &NetServer::NetDmaMM2SControl },
#if ENABLE_1553B
        { (unsigned short)0x0300, &NetServer::Send1553BData },
        { (unsigned short)0x0301, &NetServer::Read1553BData },
        { (unsigned short)0x0302, &NetServer::DDR_Phy_Get },
#endif
		{ (unsigned short)0xff00, &NetServer::WriteFpgaRegister},
		{ (unsigned short)0xff01, &NetServer::ReadFpgaRegister},

	    { (unsigned short)0, NULL },
};

NetServer::NetServer(){
    server_=nullptr;client_=nullptr;client_data_=nullptr;mutex_.Init();
    port_=0;
    data_client_mutex_.Init();
}

int NetServer::Init(int port){
#if !ENABLE_1553B
    if(port == DATA_1553B_PORT) return -1;
#endif

    MutexScopedLocker locker(mutex_);
    if(server_) return 0;
    port_ = port;
    server_ = new TcpSocket;
    int ret = server_->CreateServer(port);
    if ( ret ) {
        printf("1.create port:%d server socket fail %d \n", port, ret);
        delete server_;
        server_ = nullptr;
        return -1;
    }
    printf("1.create port:%d server ok...... \n",port);
    if((port == CMD_PORT) || (port == DATA_1553B_PORT)) {
        if(thread_.Run(&NetServer::ServiceLoop,this,Thread::PRIORITY_HIGH)) return 0;
    } 
    else if(port == DATA_DOWN_PORT) {
        if(daemod_thread_.Run(&NetServer::DaemodLoop,this,Thread::PRIORITY_NORMAL)) {
            if(thread_.Run(&NetServer::DataServiceLoop,this,Thread::PRIORITY_NORMAL)) return 0;
            daemod_thread_.Interrupt();
            daemod_thread_.Join();
        }
    }
    delete server_;
    server_ = nullptr;
    return -1;
}

void NetServer::StopDataService() {
    if(port_ == DATA_DOWN_PORT) Stop();
}

void NetServer::Stop() {
    if(!server_) return;
    thread_.Interrupt();
    daemod_thread_.Interrupt();
    shutdown(server_->GetSocketId(), SHUT_RDWR);
    {
        MutexScopedLocker locker(data_client_mutex_);
        if(client_data_) shutdown(client_data_->GetSocketId(), SHUT_RDWR);
    }
    {
        MutexScopedLocker locker(mutex_);
        if(client_) shutdown(client_->GetSocketId(), SHUT_RDWR);
    }
    thread_.Join();
    daemod_thread_.Join();
    delete server_;
    server_ = nullptr;
}

void NetServer::DaemodLoop(Thread * thread){
    (void)thread;
    while(!daemod_thread_.IsInterrupted()) {
        {
            // The receive thread owns this socket. It clears the pointer under
            // this same lock before closing/deleting it, including on reconnect.
            MutexScopedLocker locker(data_client_mutex_);
            if(client_data_) {
                Cache_report_inf_t capacity[FREE_SPACE_NUM_MAX] = {};
                sgdma_mm2s_query_capacity(capacity);
                sgdma_vfifo_query_capacity(capacity);
                axififo_query_capacity(capacity);
                for(int chn=0; chn<FREE_SPACE_NUM_MAX; ++chn) {
                    capacity[chn].chn_id = chn;
                    capacity[chn].can_space = htonl(capacity[chn].can_space);
                    capacity[chn].pulse_space = htonl(capacity[chn].pulse_space);
                    capacity[chn].simulation_space = htonl(capacity[chn].simulation_space);
                    capacity[chn].dmaddr_space = htonl(capacity[chn].dmaddr_space);
                    capacity[chn].vfifo_space = htonl(capacity[chn].vfifo_space);
                    capacity[chn].axififo_space = htonl(capacity[chn].axififo_space);
                }
                // Preserve the legacy 16 records (400 bytes), index 0x0001.
                Response header = {};
                header.cmd_code = htonl(RES_CODE);
                header.index = htons(1);
                header.length = htonl(sizeof(capacity));
                struct iovec packet[] = {{&header, sizeof(header)}, {capacity, sizeof(capacity)}};
                if(!client_data_->SendVectorFully(packet, 2)) {
                    fprintf(stderr, "[422:9016] capacity send failed: %s\n", strerror(errno));
                    // Wake recv/poll without deleting an object still in use.
                    shutdown(client_data_->GetSocketId(), SHUT_RDWR);
                    client_data_ = nullptr;
                }
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

// Also check disconnects while a full DMA/FIFO queue prevents another recv.
static bool data_peer_closed(TcpSocket* connection) {
    struct pollfd fd = {connection->GetSocketId(), POLLIN | POLLRDHUP, 0};
    int ready = poll(&fd, 1, 0);
    return ready > 0 && (fd.revents & (POLLERR | POLLHUP | POLLRDHUP | POLLNVAL));
}

void NetServer::DataServiceLoop(Thread *thread){
    unsigned char* buffer = network_rx_dma_buffer();
    if(!buffer) {
        fprintf(stderr, "[NET 9016 RX] 32 MiB DMA mapping unavailable\n");
        return;
    }
    std::unique_ptr<TcpSocket> next;
    unsigned char discard[4096];
    while(!thread_.IsInterrupted()) {
        TcpSocket* connection = next ? next.release() : server_->Accept(1);
        if(!connection) continue;
        connection->SetRecvTimeout(0);
        connection->SetSendTimeout(3000);
        connection->SetRecvBUfSize(16 * 1024 * 1024);
        connection->set_keepalive(3, 3, 3);
        {
            MutexScopedLocker locker(data_client_mutex_);
            client_data_ = connection;
        }
        {
            std::lock_guard<std::mutex> lock(download_mutex);
            download_fd = connection->GetSocketId();
            old_prefix = 0;
        }
        bool old_request = false;
        unsigned int epoch = network_dma_epoch();
        Request header = {};
        static_assert(sizeof(Request) == 16, "9016 request header must be 16 bytes");
        unsigned int header_received = 0;
        uint32_t body_remaining = 0;
        unsigned char channel[4] = {};
        unsigned int channel_received = sizeof(channel);
        bool fifo_request = false;
        uint32_t fifo_channel = 0;
        std::unique_ptr<unsigned char, decltype(&free)> fifo_payload(nullptr, &free);
        unsigned int fifo_enqueued = 0;
        unsigned int fifo_filled = 0;
        // One bounded overflow request per channel. Keep order within a channel.
        // 各路独立暂存一条已收齐的请求，同通道后续数据不得越过它。
        struct Deferred {
            std::unique_ptr<unsigned char, decltype(&free)> data{nullptr, &free};
            unsigned offset = 0, size = 0;
        } deferred[FIFO_NUM];
        unsigned pending_channels = 0;
        bool socket_readable = false;
        bool dma_complete = false;
        // 9016 sync: channel + 64-byte PL header + 960 data bytes. Preserve all
        // embedded channel IDs. Only short TCP reads need a staging copy.
        // 同步记录内含通道号，整条透传。仅 TCP 拆包时暂存，避免污染上一条完整记录。
        unsigned char fragment[ON_DATA_SIZE];
        bool single_record = false;
        auto check = std::chrono::steady_clock::now();
        while(!thread_.IsInterrupted()) {
            auto now = std::chrono::steady_clock::now();
            // Only the receiver publishes tails, never in the middle of a DMA request.
            // 仅接收线程在完整请求结束后提交尾块，异步流量不重置计时。
            if (dma_complete && (!socket_readable || (fifo_request && !header_received))) {
                network_dma_flush_aligned();
                dma_complete = false;
            }
            if (now >= check) {
                check = now + std::chrono::milliseconds(20);
                next.reset(server_->AcceptReplacement(connection, port_));
                if (next) break;
            }
            if (pending_channels) {
                bool failed = false;
                for (unsigned ch = 0; ch < FIFO_NUM; ++ch) {
                    auto& d = deferred[ch];
                    if (!d.data) continue;
                    unsigned n = d.size - d.offset;
                    if (n > AXIFIFO_CHUNK_MAX) n = AXIFIFO_CHUNK_MAX;
                    int rc = fifo_tx_try_chunk(ch, d.data.get() + d.offset, n,
                                               d.offset == 0 ? d.size : 0);
                    if (rc < 0) { failed = true; break; }
                    if (rc == 0 && (d.offset += n) == d.size) {
                        d.data.reset();
                        --pending_channels;
                    }
                }
                if (failed) break;
            }
            // Receive the entire FIFO request before publishing any chunk.
            // Keep the completed request while a full queue applies backpressure.
            if(fifo_request && body_remaining == 0 && fifo_enqueued < fifo_filled) {
                unsigned int chunk = fifo_filled - fifo_enqueued;
                if(chunk > AXIFIFO_CHUNK_MAX) chunk = AXIFIFO_CHUNK_MAX;
                auto& prior = deferred[fifo_channel];
                int queued = prior.data ? 1 : fifo_tx_try_chunk(fifo_channel,
                        fifo_payload.get() + fifo_enqueued, chunk, fifo_enqueued == 0 ? fifo_filled : 0);
                if(queued < 0) break;
                if(queued > 0) {
                    if (!prior.data && fifo_filled <= 64u * 1024u) {
                        prior.data = std::move(fifo_payload);
                        prior.offset = fifo_enqueued;
                        prior.size = fifo_filled;
                        fifo_enqueued = fifo_filled;
                        ++pending_channels;
                        continue;
                    }
                    if(data_peer_closed(connection)) break;
                    usleep(1000);
                    continue;
                }
                fifo_enqueued += chunk;
                if(fifo_enqueued == fifo_filled) fifo_payload.reset();
                continue;
            }
            struct pollfd fd = {connection->GetSocketId(), POLLIN, POLLIN};
            // Drain available TCP data before waiting again. MSG_DONTWAIT below
            // keeps fragmented requests and idle connections interruptible.
            int ready = 1;
            if(!socket_readable) {
                fd.revents = 0;
                ready = poll(&fd, 1, pending_channels ? 1 : 100);
            }
            if(ready < 0) {
                if(errno == EINTR) continue;
                break;
            }
            if(ready > 0) {
                if(fd.revents & POLLIN) {
                    unsigned char* destination = NULL;
                    unsigned int length = 0;
                    const bool reading_header = body_remaining == 0;
                    const bool reading_channel = !reading_header && channel_received < sizeof(channel);
                    int reserved = 0;
                    unsigned char* record_target = nullptr;
                    if(reading_header) {
                        destination = reinterpret_cast<unsigned char*>(&header) + header_received;
                        length = sizeof(header) - header_received;
                    } else if(reading_channel) {
                        destination = channel + channel_received;
                        length = sizeof(channel) - channel_received;
                    } else if(fifo_request) {
                        destination = fifo_payload.get() + fifo_filled;
                        length = body_remaining;
                        if(length > NETWORK_RECV_CHUNK_SIZE) length = NETWORK_RECV_CHUNK_SIZE;
                    } else {
                        reserved = old_request ? 2 : network_dma_reserve(&destination, &length, epoch);
                        if (reserved == 2) {
                            destination = discard;
                            length = sizeof(discard);
                        }
                        if (reserved == 0 && single_record) {
                            if (length < ON_DATA_SIZE) {
                                // Legacy unaligned stream crossing a block boundary.
                                // 兼容旧版非对齐字节流跨块提交。
                                single_record = false;
                            } else {
                                record_target = destination;
                                if (body_remaining < ON_DATA_SIZE)
                                    destination = fragment + (ON_DATA_SIZE - body_remaining);
                            }
                        }
                        if(length > body_remaining) length = body_remaining;
                        // Keep each socket-to-DMA write bounded while allowing
                        // requests to span multiple writes and DMA blocks.
                        if(length > NETWORK_RECV_CHUNK_SIZE) length = NETWORK_RECV_CHUNK_SIZE;
                    }
                    if(reserved < 0) break;
                    if(reserved == 1) {
                        // All blocks busy (or DMA paused): leave data in TCP for backpressure.
                        if(data_peer_closed(connection)) break;
                        usleep(1000);
                    } else {
                        int received;
                        {
                            std::lock_guard<std::mutex> lock(download_mutex);
                            if (reading_header && !header_received) {
                                epoch = network_dma_epoch();
                                old_request = old_prefix > 0;
                            }
                            received = recv(connection->GetSocketId(), destination, length, MSG_DONTWAIT);
                            if (received > 0)
                                old_prefix = old_prefix > received ? old_prefix - received : 0;
                        }
                        if(received <= 0) {
                            if(received < 0 && errno == EINTR) continue;
                            if(received < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                                socket_readable = false;
                                continue;
                            }
                            break;
                        }
                        socket_readable = true;
                        if(reading_header) {
                            header_received += received;
                            if(header_received == sizeof(header)) {
                                body_remaining = ntohl(static_cast<uint32_t>(header.length));
                                header_received = 0;
                                // Request.length is a signed 32-bit protocol field.
                                if(ntohl(static_cast<uint32_t>(header.cmd_code)) != DATA_CODE ||
                                   body_remaining > INT32_MAX) {
                                    fprintf(stderr, "[NET 9016 RX] invalid request length=%u; closing connection\n", body_remaining);
                                    break;
                                }
                                const uint16_t index = ntohs(header.index);
                                fifo_request = index == 0x0006;
                                single_record = index == 0x0204 &&
                                                body_remaining == sizeof(channel) + ON_DATA_SIZE;
                                if(fifo_request && body_remaining > sizeof(channel) + FIFO_REQUEST_MAX) {
                                    fprintf(stderr, "[NET 9016 RX] FIFO request exceeds %u bytes\n", FIFO_REQUEST_MAX);
                                    break;
                                }
                                if(index != 0x0204 && !fifo_request) {
                                    fprintf(stderr, "[NET 9016 RX] unsupported index=0x%04x\n", index);
                                    break;
                                }
                                // Both legacy request types start with a channel.
                                if(body_remaining < sizeof(channel)) {
                                    fprintf(stderr, "[NET 9016 RX] request missing channel; length=%u\n", body_remaining);
                                    break;
                                }
                                channel_received = 0;
                                fifo_filled = 0;
                                fifo_enqueued = 0;
                                fifo_payload.reset();
                            }
                        } else if(reading_channel) {
                            channel_received += received;
                            body_remaining -= received;
                            if(fifo_request && channel_received == sizeof(channel)) {
                                uint32_t wire_channel;
                                memcpy(&wire_channel, channel, sizeof(wire_channel));
                                fifo_channel = ntohl(wire_channel);
                                if(fifo_channel >= FIFO_NUM) {
                                    fprintf(stderr, "[NET 9016 RX] invalid FIFO channel=%u\n", fifo_channel);
                                    break;
                                }
                                if(body_remaining) {
                                    fifo_payload.reset(static_cast<unsigned char*>(malloc(body_remaining)));
                                    if(!fifo_payload) {
                                        fprintf(stderr, "[NET 9016 RX] FIFO request allocation failed: %u bytes\n", body_remaining);
                                        break;
                                    }
                                }
                            }
                        } else if(fifo_request) {
                            fifo_filled += received;
                            body_remaining -= received;
                        } else {
                            body_remaining -= received;
                            if (record_target) {
                                if (body_remaining) {
                                    if (destination == record_target)
                                        memcpy(fragment, destination, received);
                                } else {
                                    if (destination != record_target)
                                        memcpy(record_target, fragment, ON_DATA_SIZE);
                                    network_dma_received(ON_DATA_SIZE);
                                    dma_complete = true;
                                }
                            } else if (destination != discard) {
                                network_dma_received(received);
                                dma_complete = body_remaining == 0;
                            }
                        }
                    }
                } else if(fd.revents & (POLLERR | POLLHUP | POLLNVAL)) break;
            }
        }
        fprintf(stderr, "[422:%d] detach fd=%d partial_header=%u remaining=%u%s\n",
                port_, connection->GetSocketId(), header_received, body_remaining,
                next ? " replacement" : "");
        {
            std::lock_guard<std::mutex> lock(download_mutex);
            download_fd = -1;
            old_prefix = 0;
        }
        if (dma_complete && !thread_.IsInterrupted())
            network_dma_flush_aligned();
        network_dma_abort_partial();
        // Interrupt an outstanding report send before waiting for its lock.
        shutdown(connection->GetSocketId(), SHUT_RDWR);
        {
            MutexScopedLocker locker(data_client_mutex_);
            client_data_ = nullptr;
            connection->Close();
            delete connection;
        }
    }
}
void NetServer::ServiceLoop(Thread *thread){
    (void)thread;
    std::unique_ptr<TcpSocket> next;
    // Poll both descriptors even during a partial command, without another thread.
    // 半包等待期间也检测重连，不额外创建线程。
    auto receive = [&](void* buffer, size_t length) {
        auto* out = static_cast<unsigned char*>(buffer);
        while (length && !thread_.IsInterrupted()) {
            pollfd fds[] = {{client_->GetSocketId(), POLLIN, 0}, {server_->GetSocketId(), POLLIN, 0}};
            int rc = poll(fds, 2, 250);
            if (rc < 0 && errno == EINTR) continue;
            if (rc < 0) return false;
            if (fds[1].revents & POLLIN) {
                next.reset(server_->AcceptReplacement(client_, port_));
                if (next) return false;
            }
            if (!fds[0].revents) continue;
            ssize_t n = recv(fds[0].fd, out, length, MSG_DONTWAIT);
            if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
            if (n <= 0) {
                fprintf(stderr, "[422:%d] fd=%d disconnected: %s\n", port_, fds[0].fd,
                        n == 0 ? "peer closed" : strerror(errno));
                return false;
            }
            out += n;
            length -= n;
        }
        return !length;
    };
    while( thread_.IsInterrupted() == false ) {
        if(client_==nullptr) {
            TcpSocket* accepted = next ? next.release() : server_->Accept(1);
            {
                MutexScopedLocker locker(mutex_);
                if(thread_.IsInterrupted()) { delete accepted; break; }
                client_ = accepted;
            }
            if(client_!=nullptr) {
				/* Command connections may stay idle; keep receive blocking. */
				client_->SetRecvTimeout(0);
                client_->SetSendTimeout(3000);
                client_->set_keepalive(3, 3, 3);

				struct sockaddr_in peerAddr = {};
                socklen_t  peerLen = sizeof(peerAddr);
                int peerfd = client_->GetSocketId();
                getpeername(peerfd, (struct sockaddr *)&peerAddr, &peerLen);
              
                inet_ntop(AF_INET, &peerAddr.sin_addr, pc_ip, sizeof(pc_ip));
                printf("[422:%d] peer=%s fd=%d\n", port_, pc_ip, peerfd);

                /* add event channel */
                Exception::GetInstance()->Init(pc_ip,ENVENT_PORT);

            } else {
            }
        }
        if(client_!=nullptr) {
            Request header = {};
            bool valid = receive(&header, sizeof(header));
            const uint32_t body_size = ntohl(static_cast<uint32_t>(header.length));
            header.cmd_code = ntohl(header.cmd_code);
            if(valid && (header.cmd_code != CMD_CODE || body_size > COMMAND_BODY_MAX)) {
                fprintf(stderr, "invalid command header: code=%#x length=%u\n",
                        header.cmd_code, body_size);
                valid = false;
            }
            if(valid) {
                header.length = static_cast<int>(body_size);
                std::unique_ptr<char, decltype(&free)> msg(
                    static_cast<char*>(malloc(sizeof(header) + body_size)), &free);
                if(!msg) valid = false;
                else {
                    memcpy(msg.get(), &header, sizeof(header));
                    if(body_size && !receive(msg.get() + sizeof(header), body_size))
                        valid = false;
                    if(valid) ProcMessage(msg.get());
                }
            }
            if(!valid && client_) {
                MutexScopedLocker locker(mutex_);
                client_->Close();
                delete client_;
                client_ = nullptr;
            }
        }
    }
    MutexScopedLocker locker(mutex_);
    delete client_;
    client_ = nullptr;
}
void NetServer::ProcMessage(char * msg){
    Request *request = (Request *)msg;
    request->index = ntohs(request->index);
    request->count = ntohs(request->count);
    const AnswerMapEntry *map_entry = mapEntry_;
    while (map_entry->index != 0 ) {
        if (map_entry->index == request->index) {
            (this->*map_entry->func)(request);
            return;
        }
        map_entry++;
    }
    ReportUnknownRequest(request);
}
int NetServer::SendResponse(Response *response){
    MutexScopedLocker locker(mutex_);
    if (client_ != NULL && response) {
        int size = sizeof(Response) + ntohl(response->length);
        if(!client_->SendFully((void*)response, size)) {
            fprintf(stderr, "[422:%d] reply failed: %s\n", port_, strerror(errno));
            client_->Close();
            delete client_;
            client_ = NULL;
            return FAIL;
        }
        return 0;
    } else {
        printf("1.No client connected !!!!!! \n");
        return FAIL;
    }
}
int NetServer::SendResponse(ClassResponse *response){
    Response *res = response->GetResponse();
    return SendResponse(res);
}
int NetServer::SendResult(Request* request, void* bytes, int size) {
    ClassResponse response(size);
    if (!response.GetResponse()) return FAIL;
    response.WriteType(request->index);
    response.WriteCount(request->count);
    response.WritePayload(bytes, 0, size);
    return SendResponse(&response);
}

int NetServer::SendStatus(Request* request, int status) {
    uint32_t wire = htonl(static_cast<uint32_t>(status));
    return SendResult(request, &wire, sizeof(wire));
}

int NetServer::SendCommandError(Request *request) {
    return SendStatus(request, -1);
}

void NetServer::ReportUnknownRequest(Request *request) {
    if (request->index == 0x0203 && request->length == 4) {
        uint32_t argument;
        ClassRequest(request).GetPayload(&argument, 0, 4);
        fprintf(stderr, "[422:%d] unsupported command=0x0203 count=%u length=4 argument=0x%08x\n",
                port_, request->count, ntohl(argument));
        SendCommandError(request);
        return;
    }
    fprintf(stderr, "[422:%d] unsupported command=0x%04x count=%u length=%d\n",
            port_, request->index, request->count, request->length);
    SendCommandError(request);
}

#if ENABLE_1553B
int NetServer::Send1553BData(Request *request) {
    ClassRequest input(request);
    uint32_t offset;
    uint16_t length;
    if (input.GetPayload(&offset, 0, 4) || input.GetPayload(&length, 4, 2))
        return SendCommandError(request);
    length = ntohs(length);
    if (length > request->length - 6) return SendCommandError(request);
    int result;
    {
        std::lock_guard<std::mutex> lock(bus_mutex);
        result = write_1553B(ntohl(offset), static_cast<uint8_t*>(input.GetPayloadAddr()) + 6, length);
    }
    return SendStatus(request, result);
}

int NetServer::DDR_Phy_Get(Request *request) {
    uint64_t address = htonll(get_1553B_phy());
    return SendResult(request, &address, sizeof(address));
}

int NetServer::Read1553BData(Request *request) {
    uint32_t offset;
    if (ClassRequest(request).GetPayload(&offset, 0, 4)) return SendCommandError(request);
    uint8_t data[LEN_1553B] = {};
    int result;
    {
        std::lock_guard<std::mutex> lock(bus_mutex);
        result = read_1553B(ntohl(offset), data, sizeof(data));
    }
    if (result) return SendCommandError(request);
    return SendResult(request, data, sizeof(data));
}
#endif

int NetServer::NetDmaMM2SControl(Request *request){
	int ret = 0 ;
	ClassRequest Request_t(request);
	int size = Request_t.GetPayloadSize();
    if(size != 8) return SendCommandError(request);

    int chn,flag = 0 ;
    Request_t.GetPayload(&chn,0,4);
    chn=ntohl(chn);
    Request_t.GetPayload(&flag,4,4);
    flag=ntohl(flag);
    if(chn < 0 || chn >= SGDMA_NUM || (flag != 0xaa && flag != 0xbb))
        return SendCommandError(request);
    {
        std::lock_guard<std::mutex> lock(dma_control_mutex);
        if (flag == 0xaa) {
            ret = start_dma(chn);
        } else {
            sgdma_mm2s_stop(chn);
            ret = is_sgdma_mm2s_stop(chn);
        }
    }
    fprintf(stderr, "[422:%d] DMA channel=%d %s result=%d\n", port_, chn,
            flag == 0xaa ? "start" : "stop", ret);
    return SendStatus(request, ret);
}

// Board scripts and zynq_rs422_cmd.xml. Keep read/write permissions separate.
// 按板端脚本和上位机 XML 分别校验读写权限。
static bool register_allowed(uint32_t address, bool write) {
    if (address & 3u) return false;
    if (address == 0x8409007cu || address == GENERAL_REG || address == GENERAL_REG + 8)
        return true;
    if (address == GENERAL_REG + 0x80 ||
        (address >= GENERAL_REG + 0xb0 && address <= GENERAL_REG + 0xec))
        return !write;
    const uint32_t bank = address & 0xffff0000u;
    const uint32_t offset = address & 0xfffu;
    if ((address >= 0xa0700700u && address <= 0xa070073cu) ||
        (address >= 0xa0701700u && address <= 0xa070173cu))
        return !write || address == 0xa0700700u;
    if (bank == 0xa0a00000u)
        return offset >= 0xa00 && offset <= (write ? 0xa14u : 0xa0cu);
    if (address >= 0xa0100100u && address <= 0xa0100134u) return true;
    if (!write) return false;
    if (address == 0xa1000018u || address == 0xa100001cu) return true;
    if (bank == 0xa0300000u) return offset >= 0x300 && offset <= 0x30c;
    if (address >= 0xa0500000u && address < 0xa0518000u)
        return offset >= 0x500 && offset <= 0x508;
    // 16 channels, 4 KiB stride, explicit offsets only. 16 路仅放行所列偏移。
    if (bank == 0xa0100000u)
        return offset == 0x180 || offset == 0x140 ||
               (offset >= 0x100 && offset <= 0x108) || (offset >= 0x114 && offset <= 0x128);
    if (bank == 0xa0200000u)
        return offset == 0x280 || offset == 0x200 || offset == 0x208 ||
               (offset >= 0x214 && offset <= 0x21c) || (offset >= 0x22c && offset <= 0x244) ||
               address == 0xa020f224u;
    return false;
}

int NetServer::AccessRegisters(Request* request, bool write) {
    const int stride = write ? 12 : 8;
    if (request->length <= 0 || request->length % stride) return SendCommandError(request);
    ClassRequest input(request);
    const int count = request->length / stride;
    // Legacy batches can begin with one empty tuple. Never map physical address zero.
    // 兼容批量写的单个全零前导项，校验与执行使用同一起点，绝不映射零地址。
    const uint8_t empty[12] = {};
    const int first = write && count > 1 &&
        memcmp(input.GetPayloadAddr(), empty, sizeof(empty)) == 0 ? 1 : 0;
    // Old RX5 XML overlays reset #2 on #1, leaving bytes 28..39 empty.
    // 仅兼容旧版同步接收第 5 路的空第二项，其他零地址仍拒绝。
    const auto* payload = static_cast<const uint8_t*>(input.GetPayloadAddr());
    auto address_is = [&](int item, uint32_t address) {
        uint32_t words[2];
        memcpy(words, payload + item * stride, sizeof(words));
        return words[0] == 0 && ntohl(words[1]) == address;
    };
    const bool rx5_gap = write && count == 14 && address_is(0, 0xa0205280u) &&
        memcmp(payload + stride, empty, sizeof(empty)) == 0 &&
        address_is(2, 0xa0205208u) && address_is(13, 0xa0205200u);
    // Validate the whole batch before touching hardware. 整批校验通过再访问硬件。
    for (int i = first; i < count; ++i) {
        if (rx5_gap && i == 1) continue;
        uint32_t high, low;
        input.GetPayload(&high, i * stride, 4);
        input.GetPayload(&low, i * stride + 4, 4);
        if (high || !register_allowed(ntohl(low), write)) {
            uint32_t value = 0;
            if (write) input.GetPayload(&value, i * stride + 8, 4);
            fprintf(stderr, "[422:%d] denied cmd=0x%04x count=%u item=%d/%d register=%08x:%08x value=%08x\n",
                    port_, request->index, request->count, i + 1, count, ntohl(high), ntohl(low), ntohl(value));
            return SendCommandError(request);
        }
    }
    ClassResponse response(write ? 4 : count * 4);
    if (!response.GetResponse()) return SendCommandError(request);
    response.WriteType(request->index);
    response.WriteCount(request->count);
    bool ok = true;
    {
        std::lock_guard<std::mutex> lock(register_mutex);
        int fd = open("/dev/mem", (write ? O_RDWR : O_RDONLY) | O_SYNC | O_CLOEXEC);
        if (fd < 0) ok = false;
        for (int i = first; ok && i < count; ++i) {
            if (rx5_gap && i == 1) continue;
            uint32_t address, value;
            input.GetPayload(&address, i * stride + 4, 4);
            address = ntohl(address);
            void* page = mmap64(nullptr, 4096, write ? PROT_READ | PROT_WRITE : PROT_READ,
                                MAP_SHARED, fd, static_cast<off64_t>(address & ~4095u));
            if (page == MAP_FAILED) { ok = false; break; }
            volatile uint32_t* reg = static_cast<volatile uint32_t*>(page) + (address & 4095u) / 4;
            if (write) {
                input.GetPayload(&value, i * stride + 8, 4);
                *reg = ntohl(value);
            } else {
                value = htonl(*reg);
                response.WritePayload(&value, i * 4, 4);
            }
            munmap(page, 4096);
        }
        if (fd >= 0) close(fd);
    }
    return ok ? SendResponse(&response) : SendCommandError(request);
}

int NetServer::WriteFpgaRegister(Request* request) { return AccessRegisters(request, true); }
int NetServer::ReadFpgaRegister(Request* request) { return AccessRegisters(request, false); }

} // namespace network
