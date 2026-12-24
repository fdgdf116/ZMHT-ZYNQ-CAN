#include "n_event.h"
#include <chrono>
#include <new>
#include <stdarg.h>

void SendEvent(int type, int id, const char *format, ...) {
    if (!format) {
        network::Exception::GetInstance()->Send(type, id, nullptr, 0);
        return;
    }
    char buffer[512] = {};
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(buffer, sizeof(buffer), format, arguments);
    va_end(arguments);
    network::Exception::GetInstance()->Send(type, id, buffer,
                                           strnlen(buffer, sizeof(buffer)) + 1);
}

namespace network {
namespace {
const uint32_t kEventCode = 0x06CCF0FFU;
}

Exception::Exception()
    : connected_(false), configured_(false), stopping_(false),
      disconnecting_(false), worker_started_(false), active_fd_(-1),
      configuration_(0), pending_bytes_(0), dropped_events_(0), port_(0) {
    memset(address_, 0, sizeof(address_));
    static_assert(sizeof(EventHeader) == 16, "Event protocol header size");
}

Exception::~Exception() {
    Disconnect();
}

int Exception::Init(const char *address, int port) {
    in_addr parsed = {};
    if (!address || port <= 0 || port > 65535 ||
        inet_pton(AF_INET, address, &parsed) != 1)
        return -1;

    std::lock_guard<std::mutex> lock(mutex_);
    if (disconnecting_) return -1;
    if (!configured_ || strcmp(address_, address) != 0 || port_ != port) {
        snprintf(address_, sizeof(address_), "%s", address);
        port_ = port;
        ++configuration_;
        connected_ = false;
        // The worker owns close(); shutdown interrupts an old in-flight send.
        // 工作线程负责关闭套接字；切换配置时只中断旧连接的收发。
        if (active_fd_ >= 0) shutdown(active_fd_, SHUT_RDWR);
    }
    configured_ = true;
    stopping_ = false;
    condition_.notify_one();
    // Configuration alone must not create a connection or an idle worker.
    // 只配置地址，不创建空闲工作线程或持续重连。
    return 1;
}

void Exception::Disconnect() {
    std::lock_guard<std::mutex> disconnect_lock(disconnect_mutex_);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        disconnecting_ = true;
        stopping_ = true;
        configured_ = false;
        connected_ = false;
        if (active_fd_ >= 0) shutdown(active_fd_, SHUT_RDWR);
        condition_.notify_one();
    }
    exceptionthread_.Join();
    std::lock_guard<std::mutex> lock(mutex_);
    messages_.clear();
    pending_bytes_ = 0;
    worker_started_ = false;
    disconnecting_ = false;
}

void Exception::Send(unsigned short type, unsigned short id,
                     const char *buffer, int size) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_ || disconnecting_ || size < 0 ||
        size > MAX_EVENT_BYTES || (size > 0 && !buffer) ||
        messages_.size() >= MAX_PENDING_EVENTS ||
        static_cast<size_t>(size) > MAX_PENDING_BYTES - pending_bytes_) {
        ++dropped_events_;
        return;
    }
    try {
        auto message = std::make_shared<EventMessage>();
        memset(&message->header, 0, sizeof(message->header));
        message->header.code = htonl(kEventCode);
        message->header.size = htonl(static_cast<uint32_t>(size));
        message->header.type = htons(type);
        message->header.id = htons(id);
        if (size) message->payload.assign(buffer, buffer + size);
        messages_.push_back(message);
    } catch (const std::bad_alloc&) {
        ++dropped_events_;
        return;
    }
    pending_bytes_ += size;

    if (!worker_started_) {
        if (!exceptionthread_.Run(&Exception::SendException, this)) {
            messages_.pop_back();
            pending_bytes_ -= size;
            ++dropped_events_;
            return;
        }
        worker_started_ = true;
    }
    condition_.notify_one();
}

bool Exception::IsConnected() {
    std::lock_guard<std::mutex> lock(mutex_);
    return connected_;
}

void Exception::CloseConnection(TcpSocket& client) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        active_fd_ = -1;
        connected_ = false;
    }
    client.Close();
}

void Exception::SendException(Thread *thread) {
    (void)thread;
    TcpSocket client;
    uint64_t connection_configuration = 0;
    while (true) {
        std::shared_ptr<EventMessage> message;
        uint64_t configuration;
        char address[sizeof(address_)];
        int port;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            condition_.wait(lock, [this] {
                return stopping_ || (configured_ && !messages_.empty());
            });
            if (stopping_) break;
            message = messages_.front();
            configuration = configuration_;
            memcpy(address, address_, sizeof(address));
            port = port_;
        }

        if (!client.IsConnected() || connection_configuration != configuration) {
            CloseConnection(client);
            if (!client.Connect(address, port, 800) || client.GetSocketId() < 0) {
                CloseConnection(client);
                std::unique_lock<std::mutex> lock(mutex_);
                condition_.wait_for(lock, std::chrono::milliseconds(250),
                    [this, configuration] {
                        return stopping_ || configuration_ != configuration;
                    });
                continue;
            }
            client.SetSendTimeout(1000);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (stopping_ || configuration_ != configuration)
                    continue;
                active_fd_ = client.GetSocketId();
                connected_ = true;
                connection_configuration = configuration;
            }
        }

        struct iovec buffers[] = {
            {&message->header, sizeof(message->header)},
            {message->payload.data(), message->payload.size()}
        };
        if (client.SendVectorFully(buffers, 2)) {
            std::lock_guard<std::mutex> lock(mutex_);
            pending_bytes_ -= message->payload.size();
            messages_.pop_front();
        } else {
            CloseConnection(client);
            std::unique_lock<std::mutex> lock(mutex_);
            condition_.wait_for(lock, std::chrono::milliseconds(250),
                [this, configuration] {
                    return stopping_ || configuration_ != configuration;
                });
        }
    }
    CloseConnection(client);
}

IMPLEMENT_SINGLETON(Exception);
} // namespace network
