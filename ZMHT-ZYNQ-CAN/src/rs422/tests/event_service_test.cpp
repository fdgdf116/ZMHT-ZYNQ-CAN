#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>
#include <poll.h>
#define private public
#include "n_event.h"
#undef private

static std::atomic<bool> short_writes(false);
static std::atomic<unsigned> short_write_count(0);
extern "C" ssize_t __real_sendmsg(int, const struct msghdr*, int);
extern "C" ssize_t __wrap_sendmsg(int fd, const struct msghdr* message, int flags) {
    if (!short_writes.load()) return __real_sendmsg(fd, message, flags);
    struct msghdr partial = *message;
    struct iovec buffers[2];
    assert(message->msg_iovlen <= 2);
    size_t remaining = 7;
    size_t count = 0;
    for (size_t i = 0; i < message->msg_iovlen && remaining; ++i) {
        buffers[count] = message->msg_iov[i];
        if (buffers[count].iov_len > remaining) buffers[count].iov_len = remaining;
        remaining -= buffers[count].iov_len;
        ++count;
    }
    partial.msg_iov = buffers;
    partial.msg_iovlen = count;
    ++short_write_count;
    return __real_sendmsg(fd, &partial, flags);
}

namespace {
using Clock = std::chrono::steady_clock;

unsigned port_of(int fd) {
    sockaddr_in address = {};
    socklen_t size = sizeof(address);
    assert(getsockname(fd, reinterpret_cast<sockaddr*>(&address), &size) == 0);
    return ntohs(address.sin_port);
}

bool readable(int fd, int milliseconds) {
    pollfd watch = {fd, POLLIN, 0};
    int result;
    do { result = poll(&watch, 1, milliseconds); } while (result < 0 && errno == EINTR);
    assert(result >= 0);
    return result > 0;
}

int accept_event(network::TcpSocket& listener) {
    assert(readable(listener.GetSocketId(), 2000));
    int peer = accept(listener.GetSocketId(), nullptr, nullptr);
    assert(peer >= 0);
    timeval timeout = {2, 0};
    assert(setsockopt(peer, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
    return peer;
}

void receive_exact(int peer, void* bytes, size_t size) {
    char* cursor = static_cast<char*>(bytes);
    while (size) {
        ssize_t received = recv(peer, cursor, size, 0);
        if (received < 0 && errno == EINTR) continue;
        assert(received > 0);
        cursor += received;
        size -= received;
    }
}

void expect_event(int peer, uint16_t type, uint16_t id, const std::vector<char>& expected) {
    unsigned char header[16];
    receive_exact(peer, header, sizeof(header));
    uint32_t code, size;
    uint16_t received_type, received_id;
    memcpy(&code, header, 4);
    memcpy(&size, header + 4, 4);
    memcpy(&received_type, header + 8, 2);
    memcpy(&received_id, header + 10, 2);
    assert(ntohl(code) == 0x06CCF0FFU && ntohl(size) == expected.size());
    assert(ntohs(received_type) == type && ntohs(received_id) == id);
    assert(header[12] == 0 && header[13] == 0 && header[14] == 0 && header[15] == 0);
    std::vector<char> payload(expected.size());
    receive_exact(peer, payload.data(), payload.size());
    assert(payload == expected);
}

void wait_until_empty(network::Exception* events) {
    auto deadline = Clock::now() + std::chrono::seconds(2);
    while (Clock::now() < deadline) {
        {
            std::lock_guard<std::mutex> lock(events->mutex_);
            if (events->messages_.empty()) return;
        }
        usleep(1000);
    }
    assert(false && "Event queue did not drain");
}

void disconnect_promptly(network::Exception* events) {
    auto start = Clock::now();
    events->Disconnect();
    assert(Clock::now() - start < std::chrono::milliseconds(1500));
    assert(!events->IsConnected() && !events->exceptionthread_.IsAlive());
    std::lock_guard<std::mutex> lock(events->mutex_);
    assert(events->messages_.empty() && events->pending_bytes_ == 0);
}
} // namespace

int main() {
    network::TcpSocket first_listener, second_listener;
    assert(first_listener.CreateServer(0, "127.0.0.1") == 0);
    assert(second_listener.CreateServer(0, "127.0.0.1") == 0);
    auto* events = network::Exception::GetInstance();
    assert(events->Init(nullptr, 9015) == -1);
    assert(events->Init("bad address", 9015) == -1);
    assert(events->Init("127.0.0.1", 65536) == -1);
    assert(events->Init("127.0.0.1", port_of(first_listener.GetSocketId())) == 1);
    assert(!events->exceptionthread_.IsAlive() && !events->worker_started_);
    assert(!readable(first_listener.GetSocketId(), 100));

    std::vector<char> payload(512);
    for (size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<char>(i * 17);
    short_writes.store(true);
    events->Send(2, 0x0403, payload.data(), payload.size());
    int first_peer = accept_event(first_listener);
    expect_event(first_peer, 2, 0x0403, payload);
    assert(short_write_count.load() > (payload.size() + 16) / 7);
    short_writes.store(false);
    wait_until_empty(events);
    assert(events->IsConnected());

    // Reconfiguration closes the previous destination and preserves the wire layout.
    assert(events->Init("127.0.0.1", port_of(second_listener.GetSocketId())) == 1);
    events->Send(1, 0x0502, nullptr, 0);
    int second_peer = accept_event(second_listener);
    expect_event(second_peer, 1, 0x0502, {});
    assert(readable(first_peer, 1000));
    char unexpected;
    assert(recv(first_peer, &unexpected, 1, 0) == 0);
    close(first_peer);
    linger reset = {1, 0};
    assert(setsockopt(second_peer, SOL_SOCKET, SO_LINGER, &reset, sizeof(reset)) == 0);
    close(second_peer);
    usleep(20000);
    events->Send(2, 0x0501, payload.data(), payload.size());
    second_peer = accept_event(second_listener);
    expect_event(second_peer, 2, 0x0501, payload);
    disconnect_promptly(events);
    assert(readable(second_peer, 1000));
    assert(recv(second_peer, &unexpected, 1, 0) == 0);
    close(second_peer);

    // A reserved bound-but-not-listening port reliably refuses a connection.
    int offline = socket(AF_INET, SOCK_STREAM, 0);
    assert(offline >= 0);
    sockaddr_in address = {};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(offline, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
    assert(events->Init("127.0.0.1", port_of(offline)) == 1);
    for (unsigned i = 0; i < network::Exception::MAX_PENDING_EVENTS + 10; ++i)
        events->Send(0, i, "x", 1);
    {
        std::lock_guard<std::mutex> lock(events->mutex_);
        assert(events->messages_.size() == network::Exception::MAX_PENDING_EVENTS);
        assert(events->pending_bytes_ == network::Exception::MAX_PENDING_EVENTS);
        assert(events->dropped_events_ >= 10);
    }
    disconnect_promptly(events);

    assert(events->Init("127.0.0.1", port_of(offline)) == 1);
    std::vector<char> large(network::Exception::MAX_EVENT_BYTES, 'q');
    const unsigned max_large = network::Exception::MAX_PENDING_BYTES / large.size();
    for (unsigned i = 0; i < max_large + 1; ++i)
        events->Send(3, i, large.data(), large.size());
    events->Send(3, 77, nullptr, 1);
    events->Send(3, 77, large.data(), -1);
    events->Send(3, 77, large.data(), network::Exception::MAX_EVENT_BYTES + 1);
    {
        std::lock_guard<std::mutex> lock(events->mutex_);
        assert(events->messages_.size() == max_large);
        assert(events->pending_bytes_ == network::Exception::MAX_PENDING_BYTES);
    }

    // Pending events are sent in order after changing an unavailable destination.
    assert(events->Init("127.0.0.1", port_of(first_listener.GetSocketId())) == 1);
    first_peer = accept_event(first_listener);
    for (unsigned i = 0; i < max_large; ++i) expect_event(first_peer, 3, i, large);
    wait_until_empty(events);

    // Force a blocked send and verify that Disconnect wakes and joins the worker.
    int small_buffer = 4096;
    {
        std::lock_guard<std::mutex> lock(events->mutex_);
        assert(events->active_fd_ >= 0);
        assert(setsockopt(events->active_fd_, SOL_SOCKET, SO_SNDBUF,
                          &small_buffer, sizeof(small_buffer)) == 0);
    }
    assert(setsockopt(first_peer, SOL_SOCKET, SO_RCVBUF,
                      &small_buffer, sizeof(small_buffer)) == 0);
    for (unsigned i = 0; i < max_large; ++i)
        events->Send(1, i, large.data(), large.size());
    usleep(50000);
    disconnect_promptly(events);
    close(first_peer);
    close(offline);

    assert(events->Init("127.0.0.1", port_of(second_listener.GetSocketId())) == 1);
    assert(!events->exceptionthread_.IsAlive());
    events->Send(0, 9, "x", 1);
    second_peer = accept_event(second_listener);
    expect_event(second_peer, 0, 9, {'x'});
    disconnect_promptly(events);
    close(second_peer);
    network::Exception::ReleaseInstance();
    // An event produced before the first control connection remains bounded
    // and waits for Init to provide its destination.
    events = network::Exception::GetInstance();
    events->Send(1, 10, "x", 1);
    assert(events->exceptionthread_.IsAlive());
    assert(!readable(first_listener.GetSocketId(), 100));
    assert(events->Init("127.0.0.1", port_of(first_listener.GetSocketId())) == 1);
    first_peer = accept_event(first_listener);
    expect_event(first_peer, 1, 10, {'x'});
    disconnect_promptly(events);
    close(first_peer);
    network::Exception::ReleaseInstance();
    puts("PASS lazy event service: framing, short writes, endpoint switch, bounded queue, shutdown, restart");
    return 0;
}
