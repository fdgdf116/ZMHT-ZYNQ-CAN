#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>
#include <sched.h>
#include <sys/socket.h>

#define private public
#define protected public
#include "sync_send.h"
#include "fifo_engine.h"
#undef protected
#undef private

// Exercise production software queues and sender, without touching board hardware.
// Use small mapped-memory substitutes to force the real queue lifetimes to wrap.
#include "../src/system/system.cpp"
#undef min
#undef max
#include "../src/hardware/fifo_engine.cpp"
#include "fifo_fixture.h"
#include "../src/network/sync_send.cpp"

namespace {
constexpr unsigned kFifoSlots = 8;
constexpr unsigned kDmaSlots = 2;
constexpr unsigned kFifoBytes = 508;
constexpr unsigned kDmaBytes = RECV_DMA_DATA_SIZE;
constexpr unsigned kWordsPerDma = kDmaBytes / sizeof(uint32_t);
constexpr uint32_t kDmaSeed = 0x5a71c309U;
using Clock = std::chrono::steady_clock;

struct Progress {
    std::array<std::atomic<uint64_t>, FIFO_NUM> fifo;
    std::atomic<uint64_t> dma;
    std::atomic<uint64_t> fifo_backpressure;
    std::atomic<uint64_t> dma_backpressure;
    std::atomic<bool> fifo_done;
    std::atomic<bool> dma_done;

    Progress() : dma(0), fifo_backpressure(0), dma_backpressure(0),
                 fifo_done(false), dma_done(false) {
        for (auto& count : fifo) count.store(0);
    }
};

int pin_to_one_cpu() {
    cpu_set_t available;
    CPU_ZERO(&available);
    assert(sched_getaffinity(0, sizeof(available), &available) == 0);
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        if (!CPU_ISSET(cpu, &available)) continue;
        cpu_set_t selected;
        CPU_ZERO(&selected);
        CPU_SET(cpu, &selected);
        assert(sched_setaffinity(0, sizeof(selected), &selected) == 0);
        return cpu;
    }
    assert(false && "No usable CPU");
    return -1;
}

unsigned listening_port(network::TcpSocket* socket) {
    sockaddr_in address = {};
    socklen_t length = sizeof(address);
    assert(getsockname(socket->GetSocketId(),
                       reinterpret_cast<sockaddr*>(&address), &length) == 0);
    return ntohs(address.sin_port);
}

int connect_reader(unsigned port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    int receive_buffer = 64 * 1024;
    assert(setsockopt(fd, SOL_SOCKET, SO_RCVBUF,
                      &receive_buffer, sizeof(receive_buffer)) == 0);
    timeval timeout = {5, 0};
    assert(setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
    sockaddr_in address = {};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
    return fd;
}

void receive_exact(int fd, void* buffer, size_t bytes) {
    auto* cursor = static_cast<unsigned char*>(buffer);
    while (bytes) {
        ssize_t received = recv(fd, cursor, bytes, 0);
        if (received < 0 && errno == EINTR) continue;
        assert(received > 0 && "Upload connection stalled or closed");
        cursor += received;
        bytes -= static_cast<size_t>(received);
    }
}

unsigned char fifo_byte(unsigned channel, uint64_t sequence, unsigned offset) {
    return static_cast<unsigned char>(channel * 19 + sequence * 7 + offset * 13);
}

void initialize_queues() {
    static_assert(FIFO_NUM == 16, "This stress test requires all sixteen FIFOs");
    static_assert(RECV_DMA_DATA_SIZE == kDmaBytes, "Test full-sized DMA blocks");
    g_axififo_info = static_cast<axififo_info_t*>(calloc(1, sizeof(axififo_info_t)));
    assert(g_axififo_info);
    for (int channel = 0; channel < FIFO_NUM; ++channel) {
        auto& fifo = g_axififo_info->fifo_data_info[channel];
        fifo.map_size = (kFifoSlots + 1) * AXI_FIFO_BUF_UNIT_SIZE;
        fifo.data = static_cast<unsigned char*>(calloc(1, fifo.map_size));
        fifo.fifo_data_rb = ringbuffer_create(kFifoSlots * sizeof(UploadFrame),
                                             sizeof(UploadFrame));
        assert(fifo.data && fifo.fifo_data_rb);
    }
    auto& dma = rx_data_info[0];
    dma.sgdma_tx.map_size = (kDmaSlots + 1) * kDmaBytes;
    dma.sgdma_tx.mem_vir_base = static_cast<unsigned char*>(
        malloc(dma.sgdma_tx.map_size));
    dma.data_stream.dma_data_rb = ringbuffer_create(kDmaSlots * sizeof(UploadFrame),
                                                   sizeof(UploadFrame));
    assert(dma.sgdma_tx.mem_vir_base && dma.data_stream.dma_data_rb);
}

void produce_fifo(Progress& progress, Clock::time_point deadline) {
    std::array<uint64_t, FIFO_NUM> sequences = {};
    unsigned char payload[kFifoBytes];
    while (Clock::now() < deadline) {
        for (unsigned channel = 0; channel < FIFO_NUM; ++channel) {
            // Skip a full channel, as the hardware polling loop does. A busy
            // channel must not block the other fifteen input channels.
            if (fifo_memcpy_rb_avail(channel) == 0) {
                ++progress.fifo_backpressure;
                continue;
            }
            uint64_t sequence = sequences[channel];
            uint32_t wire_sequence = htonl(static_cast<uint32_t>(sequence));
            uint32_t wire_channel = htonl(channel);
            memcpy(payload, &wire_sequence, sizeof(wire_sequence));
            memcpy(payload + 4, &wire_channel, sizeof(wire_channel));
            for (unsigned i = 8; i < sizeof(payload); ++i)
                payload[i] = fifo_byte(channel, sequence, i);
            if (!inject_fifo_packet(channel, payload, sizeof(payload))) {
                ++progress.fifo_backpressure;
                continue;
            }
            progress.fifo[channel].store(++sequences[channel]);
        }
        std::this_thread::yield();
    }
    progress.fifo_done.store(true);
}

void produce_dma(Progress& progress, Clock::time_point deadline) {
    auto& dma = rx_data_info[0];
    auto* queue = dma.data_stream.dma_data_rb;
    uint64_t sequence = 0;
    unsigned offset = 0;
    while (Clock::now() < deadline) {
        if (ringbuffer_is_full(queue)) {
            ++progress.dma_backpressure;
            usleep(10);
            continue;
        }
        auto* words = reinterpret_cast<uint32_t*>(dma.sgdma_tx.mem_vir_base + offset);
        for (unsigned word = 0; word < kWordsPerDma; ++word)
            words[word] = htonl(kDmaSeed + static_cast<uint32_t>(
                sequence * kWordsPerDma + word));
        UploadFrame packet = {};
        assert(upload_frame_prepare(&packet, 3, 0, offset, kDmaBytes) == 0);
        assert(ringbuffer_put(queue, &packet, sizeof(packet)) == 1);
        progress.dma.store(++sequence);
        offset += kDmaBytes;
        if (offset == dma.sgdma_tx.map_size) offset = 0;
    }
    progress.dma_done.store(true);
}

bool all_received(const Progress& progress,
                  const std::array<uint64_t, FIFO_NUM>& fifo_received,
                  uint64_t dma_words) {
    if (!progress.fifo_done.load() || !progress.dma_done.load()) return false;
    if (dma_words != progress.dma.load() * kWordsPerDma) return false;
    for (unsigned channel = 0; channel < FIFO_NUM; ++channel)
        if (fifo_received[channel] != progress.fifo[channel].load()) return false;
    return true;
}

void release_queues() {
    for (int channel = 0; channel < FIFO_NUM; ++channel) {
        auto& fifo = g_axififo_info->fifo_data_info[channel];
        ringbuffer_deinit(fifo.fifo_data_rb);
        free(fifo.data);
    }
    free(g_axififo_info);
    g_axififo_info = nullptr;
    ringbuffer_deinit(rx_data_info[0].data_stream.dma_data_rb);
    free(rx_data_info[0].sgdma_tx.mem_vir_base);
    rx_data_info[0] = {};
}
} // namespace

int main(int argc, char** argv) {
    unsigned seconds = argc == 2 ? static_cast<unsigned>(atoi(argv[1])) : 3;
    assert(argc <= 2 && seconds >= 1 && seconds <= 15);
    int cpu = pin_to_one_cpu();
    initialize_queues();

    auto* upload = network::SyncSend::GetInstance();
    upload->port_ = 0;
    assert(upload->Init() == 1 && "Production Thread::Run must not require RT privileges");
    int policy = -1;
    sched_param parameters = {};
    assert(pthread_getschedparam(upload->daemond_thread_.thread_,
                                &policy, &parameters) == 0);
    assert(policy == SCHED_OTHER && parameters.sched_priority == 0);

    int reader = connect_reader(listening_port(upload->server_));
    Clock::time_point deadline = Clock::now() + std::chrono::seconds(seconds);
    Progress progress;
    std::thread fifo_producer(produce_fifo, std::ref(progress), deadline);
    std::thread dma_producer(produce_dma, std::ref(progress), deadline);
    std::array<uint64_t, FIFO_NUM> fifo_received = {};
    std::array<unsigned, FIFO_NUM> fifo_while_dma_active = {};
    uint64_t dma_words = 0;
    uint64_t dma_packets = 0;
    std::vector<uint32_t> payload(UPLOAD_DMA_PAYLOAD_MAX / sizeof(uint32_t));

    // A bounded slow reader fills both small software queues and the TCP send
    // buffer. Continue consuming before the production three-second timeout.
    usleep(100000);
    while (!all_received(progress, fifo_received, dma_words)) {
        UploadHeader header = {};
        receive_exact(reader, &header, sizeof(header));
        assert(ntohl(header.command) == 0x01CCF0FFU);
        assert(header.count == 0 && header.time == 0 && header.crc == 0);
        unsigned channel = ntohl(header.channel);
        unsigned length = ntohl(header.length);
        assert(length >= 4 && length <= UPLOAD_DMA_PAYLOAD_MAX + 4);
        length -= 4;
        receive_exact(reader, payload.data(), length);
        if (ntohs(header.type) == 6) {
            assert(channel < FIFO_NUM && length == kFifoBytes);
            const auto* bytes = reinterpret_cast<const unsigned char*>(payload.data());
            assert(ntohl(payload[0]) == fifo_received[channel]);
            assert(ntohl(payload[1]) == channel);
            for (unsigned i = 8; i < length; ++i)
                assert(bytes[i] == fifo_byte(channel, fifo_received[channel], i));
            ++fifo_received[channel];
            if (!progress.dma_done.load()) ++fifo_while_dma_active[channel];
        } else {
            assert(ntohs(header.type) == 3 && channel == 0);
            assert(length == UPLOAD_DMA_PAYLOAD_MAX);
            for (unsigned word = 0; word < length / sizeof(uint32_t); ++word)
                assert(ntohl(payload[word]) == kDmaSeed +
                       static_cast<uint32_t>(dma_words + word));
            dma_words += length / sizeof(uint32_t);
            if (++dma_packets % 8 == 0) usleep(5000);
        }
    }
    fifo_producer.join();
    dma_producer.join();
    assert(progress.dma.load() >= 4 * (kDmaSlots + 1));
    assert(progress.fifo_backpressure.load() > 0 && progress.dma_backpressure.load() > 0);
    uint64_t fifo_total = 0;
    for (unsigned channel = 0; channel < FIFO_NUM; ++channel) {
        assert(fifo_received[channel] >= 4 * (kFifoSlots + 1));
        assert(fifo_while_dma_active[channel] > 0);
        fifo_total += fifo_received[channel];
    }
    assert(dma_packets * UPLOAD_DMA_PAYLOAD_MAX == progress.dma.load() * kDmaBytes);

    upload->is_interrupt_.store(true);
    upload->daemond_thread_.Join();
    close(reader);
    upload->DeInit();
    release_queues();
    printf("PASS continuous 9014: cpu=%d policy=SCHED_OTHER duration=%us "
           "fifo_channels=%u fifo_frames=%llu dma_blocks=%llu dma_bytes=%llu "
           "fifo_backpressure=%llu dma_backpressure=%llu\n",
           cpu, seconds, FIFO_NUM, static_cast<unsigned long long>(fifo_total),
           static_cast<unsigned long long>(progress.dma.load()),
           static_cast<unsigned long long>(dma_words * sizeof(uint32_t)),
           static_cast<unsigned long long>(progress.fifo_backpressure.load()),
           static_cast<unsigned long long>(progress.dma_backpressure.load()));
    return 0;
}
