#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <dirent.h>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>
#define private public
#define protected public
#include "network_main.h"
#include "sync_send.h"
#include "fifo_engine.h"
#include "n_event.h"
#undef protected
#undef private

// Only physical memory and VFIFO hardware are replaced. Network threads,
// protocol receive loops and all Stop/DeInit implementations are production.
#define sgdma_vfifo_query_capacity physical_vfifo_query_capacity
#include "../src/system/system.cpp"
#undef sgdma_vfifo_query_capacity
#undef min
#undef max
extern "C" int sgdma_vfifo_query_capacity(Cache_report_inf_t* capacity) {
    for (int i = 0; i < FREE_SPACE_NUM_MAX; ++i) capacity[i].vfifo_space = 0x4000000;
    return 0;
}
extern "C" int read_1553B(uint32_t, uint8_t*, uint32_t) { return -1; }
extern "C" int write_1553B(uint32_t, uint8_t*, uint32_t) { return -1; }
extern "C" unsigned long long get_1553B_phy() { return 0; }
#include "../src/hardware/fifo_engine.cpp"
#include "fifo_fixture.h"
#include "../src/network/network_main.cpp"
#include "../src/network/sync_send.cpp"

// Inject a short write followed by EPIPE; the new socket needs a full header.
static std::atomic<int> failure_stage{0};
extern "C" ssize_t __real_sendmsg(int, const msghdr*, int);
extern "C" ssize_t __wrap_sendmsg(int fd, const msghdr* msg, int flags) {
    if (failure_stage == 1) {
        failure_stage = 2;
        return send(fd, msg->msg_iov[0].iov_base, 7, flags);
    }
    if (failure_stage == 2) {
        failure_stage = 0;
        errno = EPIPE;
        return -1;
    }
    return __real_sendmsg(fd,msg,flags);
}
namespace {
using Clock = std::chrono::steady_clock;

template <typename Predicate>
void wait_until(Predicate ready) {
    auto deadline = Clock::now() + std::chrono::seconds(2);
    while (Clock::now() < deadline) {
        if (ready()) return;
        usleep(1000);
    }
    assert(false && "Network worker did not reach its test state");
}

unsigned fd_count() {
    DIR* directory = opendir("/proc/self/fd");
    assert(directory);
    unsigned count = 0;
    while (dirent* entry = readdir(directory))
        if (entry->d_name[0] != '.') ++count;
    closedir(directory);
    return count;
}

unsigned port_of(network::TcpSocket* socket) {
    sockaddr_in address = {};
    socklen_t size = sizeof(address);
    assert(getsockname(socket->GetSocketId(), reinterpret_cast<sockaddr*>(&address), &size) == 0);
    return ntohs(address.sin_port);
}

int connect_client(unsigned port, bool small_receive_buffer = false) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    if (small_receive_buffer) {
        int bytes = 4096;
        assert(setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &bytes, sizeof(bytes)) == 0);
    }
    sockaddr_in address = {};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);
    assert(connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
    return fd;
}

void assert_rebind(unsigned port) {
    network::TcpSocket replacement;
    assert(replacement.CreateServer(port) == 0 && "Stopped service still owns its TCP port");
}

void initialize_queues() {
    assert(pthread_mutex_init(&data_mutex[0], nullptr) == 0);
    data_info[0].sgdma_tx.mem_vir_base = static_cast<unsigned char*>(calloc(1, NETWORK_RX_RING_SIZE));
    data_info[0].sgdma_tx.map_size = NETWORK_RX_RING_SIZE;
    assert(data_info[0].sgdma_tx.mem_vir_base);
    g_axififo_info = static_cast<axififo_info_t*>(calloc(1, sizeof(axififo_info_t)));
    assert(g_axififo_info);
    for (unsigned channel = 0; channel < FIFO_NUM; ++channel) {
        auto& receive = g_axififo_info->fifo_data_info[channel];
        auto& transmit = g_axififo_info->fifo_tx_data_info[channel];
        receive.map_size = transmit.map_size = 3 * 512;
        receive.data = static_cast<unsigned char*>(calloc(1, receive.map_size));
        transmit.data = static_cast<unsigned char*>(calloc(1, transmit.map_size));
        receive.fifo_data_rb = ringbuffer_create(2 * sizeof(UploadFrame), sizeof(UploadFrame));
        transmit.fifo_data_rb = ringbuffer_create(2 * sizeof(fifo_tx_chunk_t), sizeof(fifo_tx_chunk_t));
        assert(receive.data && transmit.data && receive.fifo_data_rb && transmit.fifo_data_rb);
    }
    auto& dma = rx_data_info[0];
    dma.sgdma_tx.map_size = 3 * RECV_DMA_DATA_SIZE;
    dma.sgdma_tx.mem_vir_base = static_cast<unsigned char*>(calloc(1, dma.sgdma_tx.map_size));
    dma.data_stream.dma_data_rb = ringbuffer_create(2 * sizeof(UploadFrame), sizeof(UploadFrame));
    assert(dma.sgdma_tx.mem_vir_base && dma.data_stream.dma_data_rb);
}

void release_queues() {
    for (unsigned channel = 0; channel < FIFO_NUM; ++channel) {
        auto& receive = g_axififo_info->fifo_data_info[channel];
        auto& transmit = g_axififo_info->fifo_tx_data_info[channel];
        ringbuffer_deinit(receive.fifo_data_rb);
        ringbuffer_deinit(transmit.fifo_data_rb);
        free(receive.data);
        free(transmit.data);
    }
    free(g_axififo_info);
    g_axififo_info = nullptr;
    ringbuffer_deinit(rx_data_info[0].data_stream.dma_data_rb);
    free(rx_data_info[0].sgdma_tx.mem_vir_base);
    rx_data_info[0] = {};
    free(data_info[0].sgdma_tx.mem_vir_base);
    data_info[0] = {};
    assert(pthread_mutex_destroy(&data_mutex[0]) == 0);
}

void command_stop_cases() {
    network::NetServer server;
    for (unsigned scenario = 0; scenario < 4; ++scenario) {
        assert(server.Init(CMD_PORT) == 0);
        int peer = -1;
        if (scenario) {
            peer = connect_client(CMD_PORT);
            wait_until([&] {
                MutexScopedLocker lock(server.mutex_);
                return server.client_ != nullptr;
            });
            Request request = {};
            request.cmd_code = htonl(CMD_CODE);
            request.length = htonl(1024);
            request.index = htons(0xff01);
            if (scenario == 2) assert(send(peer, &request, 8, MSG_NOSIGNAL) == 8);
            if (scenario == 3) {
                assert(send(peer, &request, sizeof(request), MSG_NOSIGNAL) == sizeof(request));
                assert(send(peer, "half-body", 9, MSG_NOSIGNAL) == 9);
            }
            usleep(10000);
        }
        auto start = Clock::now();
        server.Stop();
        assert(Clock::now() - start < std::chrono::milliseconds(1500));
        assert(!server.server_ && !server.client_ && !server.thread_.IsAlive());
        if (peer >= 0) close(peer);
        assert_rebind(CMD_PORT);
    }
}

void data_stop_cases() {
    network::NetServer server;
    for (unsigned scenario = 0; scenario < 3; ++scenario) {
        assert(server.Init(DATA_DOWN_PORT) == 0);
        int peer = -1;
        if (scenario) {
            peer = connect_client(DATA_DOWN_PORT);
            wait_until([&] {
                MutexScopedLocker lock(server.data_client_mutex_);
                return server.client_data_ != nullptr;
            });
            if (scenario == 2) {
                Request request = {};
                request.cmd_code = htonl(CMD_CODE);
                request.length = htonl(2048);
                assert(send(peer, &request, 8, MSG_NOSIGNAL) == 8);
            }
            usleep(10000);
        }
        auto start = Clock::now();
        server.StopDataService();
        assert(Clock::now() - start < std::chrono::milliseconds(1500));
        assert(!server.server_ && !server.client_data_);
        assert(!server.thread_.IsAlive() && !server.daemod_thread_.IsAlive());
        if (peer >= 0) close(peer);
        assert_rebind(DATA_DOWN_PORT);
    }
}

void upload_stop_cases() {
    auto* upload = network::SyncSend::GetInstance();
    upload->port_ = 0;
    unsigned port = 0;
    for (unsigned scenario = 0; scenario < 3; ++scenario) {
        assert(upload->Init() == 1);
        port = port_of(upload->server_);
        int peer = -1;
        if (scenario) {
            peer = connect_client(port, scenario == 2);
            wait_until([&] { return upload->IsActive(); });
            if (scenario == 2) {
                {
                    MutexScopedLocker lock(upload->client_mutex_);
                    upload->exc_client_->SetSendBUfSize(4096);
                }
                UploadFrame packet = {};
                assert(upload_frame_prepare(&packet, 3, 0, 0, RECV_DMA_DATA_SIZE) == 0);
                assert(ringbuffer_put(rx_data_info[0].data_stream.dma_data_rb,
                                      &packet, sizeof(packet)) == 1);
                usleep(50000);
                // The reader deliberately consumes nothing, so the production
                // send remains in progress until shutdown or its three-second deadline.
                assert(!upload->client_mutex_.TryLock());
            }
        }
        auto start = Clock::now();
        upload->DeInit();
        auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
        assert(milliseconds < (scenario == 2 ? 4000 : 1500));
        assert(!upload->server_ && !upload->exc_client_ && !upload->IsActive());
        assert(!upload->daemond_thread_.IsAlive());
        if (peer >= 0) close(peer);
        assert_rebind(port);
        upload->port_ = port;
        printf("Upload stop scenario %u joined and rebound in %lld ms\n", scenario,
               static_cast<long long>(milliseconds));
    }
    for (int type : {3, 6}) {
        assert(upload->Init() == 1);
        int old = connect_client(port);
        wait_until([&] { return upload->IsActive(); });
        failure_stage = 1;
        if (type == 3) {
            UploadFrame packet = {};
            memset(rx_data_info[0].sgdma_tx.mem_vir_base, 42, 32);
            assert(upload_frame_prepare(&packet, 3, 0, 0, 32) == 0);
            assert(ringbuffer_put(rx_data_info[0].data_stream.dma_data_rb, &packet, sizeof(packet)) == 1);
        } else {
            unsigned char data[32];
            memset(data,42,sizeof(data));
            assert(inject_fifo_packet(2,data,sizeof(data)));
        }
        wait_until([&] { return !upload->IsActive() && !failure_stage; });
        close(old);
        int peer = connect_client(port);
        unsigned char packet[52] = {};
        assert(recv(peer,packet,sizeof(packet),MSG_WAITALL)==sizeof(packet));
        UploadHeader header;
        memcpy(&header,packet,sizeof(header));
        assert(ntohs(header.type)==type && ntohl(header.length)==36);
        for (int i=20; i<52; ++i) assert(packet[i]==42);
        close(peer);
        upload->DeInit();
    }
    delete upload;
    network::SyncSend::instance_ = nullptr;
}
} // namespace

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    unsigned before = fd_count();
    initialize_queues();
    network::Exception::GetInstance();
    command_stop_cases();
    data_stop_cases();
    upload_stop_cases();
    network::Exception::ReleaseInstance();
    release_queues();
    assert(fd_count() == before);
    puts("PASS network lifecycle: idle/partial command/data/upload blocked; joined, rebound, no fd leaks");
    return 0;
}
