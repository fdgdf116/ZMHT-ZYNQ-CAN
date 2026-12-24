#include "tcp_socket.h"

#include <cassert>
#include <cerrno>
#include <cstring>
#include <chrono>
#include <dirent.h>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

static int calls;
static bool interrupt_once;
static bool fail_send;
static bool again_once;
static bool limit_writes = true;

extern "C" ssize_t __real_sendmsg(int, const struct msghdr *, int);

// Force writes to stop inside both the header and the body, independent of the
// host's socket buffer size. The bytes still pass through a real socket pair.
extern "C" ssize_t __wrap_sendmsg(int fd, const struct msghdr *message, int flags) {
    ++calls;
    if (interrupt_once) {
        interrupt_once = false;
        errno = EINTR;
        return -1;
    }
    if (fail_send) {
        errno = EPIPE;
        return -1;
    }
    if (again_once) {
        again_once = false;
        errno = EAGAIN;
        return -1;
    }
    if (!limit_writes) return __real_sendmsg(fd, message, flags);
    struct iovec limited[2] = {};
    size_t used = 0;
    size_t left = 7;
    for (size_t i = 0; i < message->msg_iovlen && used < 2 && left; ++i) {
        size_t length = message->msg_iov[i].iov_len;
        if (length > left) length = left;
        if (length) {
            limited[used] = message->msg_iov[i];
            limited[used++].iov_len = length;
            left -= length;
        }
    }
    struct msghdr truncated = *message;
    truncated.msg_iov = limited;
    truncated.msg_iovlen = used;
    return __real_sendmsg(fd, &truncated, flags);
}

static std::vector<unsigned char> receive_bytes(int fd, size_t size) {
    std::vector<unsigned char> received(size);
    size_t pos = 0;
    while (pos < size) {
        ssize_t count = recv(fd, received.data() + pos, size - pos, 0);
        assert(count > 0);
        pos += static_cast<size_t>(count);
    }
    return received;
}

static unsigned fd_count() {
    DIR* directory = opendir("/proc/self/fd");
    assert(directory);
    unsigned count = 0;
    while (dirent* entry = readdir(directory))
        if (entry->d_name[0] != '.') ++count;
    closedir(directory);
    return count;
}

int main() {
    int fd[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fd) == 0);
    network::TcpSocket sender(fd[0]);
    unsigned char header[20];
    unsigned char payload[257];
    for (size_t i = 0; i < sizeof(header); ++i) header[i] = i;
    for (size_t i = 0; i < sizeof(payload); ++i) payload[i] = i ^ 0xa5;
    struct iovec parts[] = {{header, sizeof(header)}, {payload, sizeof(payload)}};
    assert(sender.SendVectorFully(nullptr, 0));
    assert(!sender.SendVectorFully(nullptr, 1));
    interrupt_once = true;
    assert(sender.SendVectorFully(parts, 2));
    assert(calls > 2);
    auto received = receive_bytes(fd[1], sizeof(header) + sizeof(payload));
    assert(memcmp(received.data(), header, sizeof(header)) == 0);
    assert(memcmp(received.data() + sizeof(header), payload, sizeof(payload)) == 0);
    again_once = true;
    assert(sender.SendVectorFully(parts, 2));
    received = receive_bytes(fd[1], sizeof(header) + sizeof(payload));
    assert(memcmp(received.data(), header, sizeof(header)) == 0);
    assert(memcmp(received.data() + sizeof(header), payload, sizeof(payload)) == 0);
    interrupt_once = true;
    again_once = true;
    assert(sender.SendFully(payload, sizeof(payload)));
    received = receive_bytes(fd[1], sizeof(payload));
    assert(memcmp(received.data(), payload, sizeof(payload)) == 0);
    assert(!sender.SendFully(nullptr, 1));
    assert(!sender.SendFully(payload, -1));
    fail_send = true;
    assert(!sender.SendVectorFully(parts, 2));
    fail_send = false;
    limit_writes = false;
    sender.SetSendBUfSize(4096);
    sender.SetSendTimeout(100);
    std::vector<unsigned char> large(8 * 1024 * 1024, 0x73);
    auto started = std::chrono::steady_clock::now();
    assert(!sender.SendFully(large.data(), large.size()));
    auto elapsed = std::chrono::steady_clock::now() - started;
    assert(errno == ETIMEDOUT);
    assert(elapsed >= std::chrono::milliseconds(50));
    assert(elapsed < std::chrono::milliseconds(1000));
    close(fd[1]);

    network::TcpSocket invalid;
    assert(!invalid.IsAlive());
    network::TcpSocket listener;
    assert(listener.CreateServer(0, "127.0.0.1") == 0);
    sockaddr_in address = {};
    socklen_t size = sizeof(address);
    assert(getsockname(listener.GetSocketId(), reinterpret_cast<sockaddr*>(&address), &size) == 0);
    int port = ntohs(address.sin_port);
    unsigned before = fd_count();
    network::TcpSocket collision;
    assert(collision.CreateServer(port, "127.0.0.1") == -1);
    assert(collision.GetSocketId() == -1 && fd_count() == before);
    assert(collision.CreateServer(port) == -1);
    assert(collision.GetSocketId() == -1 && fd_count() == before);
    puts("PASS TCP send: short writes, EINTR/EAGAIN, deadline, invalid state, bind cleanup");
    return 0;
}
