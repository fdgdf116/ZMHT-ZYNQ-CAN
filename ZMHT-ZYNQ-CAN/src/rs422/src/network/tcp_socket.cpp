#include "net_common.h"
#include "tcp_socket.h"
#include <vector>
#include <poll.h>

namespace network {

TcpSocket::TcpSocket(){
    socket_ = -1;
}
TcpSocket::TcpSocket(int fd){
    socket_ = fd;
}
TcpSocket::~TcpSocket() {
    if(socket_ != -1 ) {
        shutdown(socket_,SHUT_RDWR);close(socket_);socket_=-1;
    }
}
int TcpSocket::CreateServer(int port){
    Close();
    struct sockaddr_in server_addr = {0};
    server_addr.sin_family = AF_INET;
    server_addr.sin_port = htons(port);
    server_addr.sin_addr.s_addr=INADDR_ANY;
    socket_ = socket(AF_INET,SOCK_STREAM,0);
    if( socket_ == -1 ) {
        printf("8.create socket errno=%d:%s!!!!!!",errno,strerror(errno));return -1;
    }
    int reuse = 1;
    setsockopt(socket_,SOL_SOCKET,SO_REUSEADDR,&reuse,sizeof(reuse));

    if( bind(socket_,(struct sockaddr *)&server_addr,sizeof(server_addr)) == -1 ){
        printf("8.bind errno=%d:%s!!!!!!",errno,strerror(errno));Close();return -1;
    }
    if( listen(socket_,5) == -1 ) {
        printf("8.listen errno=%d:%s!!!!!!",errno,strerror(errno));Close();return -1;
    }
    return 0;
}
int TcpSocket::CreateServer(int port,const char * ip){
    Close();
    struct sockaddr_in server_addr = {0};
    server_addr.sin_family = AF_INET;
    server_addr.sin_port = htons(port);
    server_addr.sin_addr.s_addr=inet_addr(ip);
    socket_ = socket(AF_INET,SOCK_STREAM,0);
    if( socket_ == -1 ) {
        printf("8.create socket errno=%d:%s!!!!!!",errno,strerror(errno));return -1;
    }
    int reuse = 1;
    setsockopt(socket_,SOL_SOCKET,SO_REUSEADDR,&reuse,sizeof(reuse));

    if( bind(socket_,(struct sockaddr *)&server_addr,sizeof(server_addr)) == -1 ){
        printf("8.bind errno=%d:%s!!!!!!",errno,strerror(errno));Close();return -1;
    }
    if( listen(socket_,5) == -1 ) {
        printf("8.listen errno=%d:%s!!!!!!",errno,strerror(errno));Close();return -1;
    }
    return 0;
}
bool TcpSocket::Connect(const char * address,int port,int timeout){
    Close();
    if(!address || timeout < 0) return false;
    struct sockaddr_in server = {0} ;
    server.sin_family = AF_INET;
    server.sin_port = htons(port);
    server.sin_addr.s_addr = inet_addr(address);
    // ret = inet_aton(address,&server.sin_addr); ret=0 error.
    socket_ = socket(AF_INET,SOCK_STREAM,IPPROTO_TCP);
    if(socket_==-1) {
        printf("8.create socket errno=%d:%s!!!!!!",errno,strerror(errno));return false;
    }
    
    unsigned long ul = 1;
	ioctl(socket_, FIONBIO, &ul);
    
    if( connect(socket_,(const sockaddr *)&server,sizeof(server)) != 0 ) {
        int error=-1,len=sizeof(int);
        struct pollfd waiting = {socket_, POLLOUT, 0};
        int ret = poll(&waiting, 1, timeout);
        if(ret>0) {
            getsockopt(socket_,SOL_SOCKET,SO_ERROR,&error,(socklen_t *)&len);
        }
        if( error != 0 ) {
            Close();return false;
        }
    }
    
    ul = 0;
	ioctl(socket_, FIONBIO, &ul);
    return true;
}
TcpSocket * TcpSocket::Accept(int timeout){
    if(socket_ < 0 || timeout < 0 || timeout > INT_MAX / 1000) return nullptr;
    struct pollfd waiting = {socket_, POLLIN, 0};
	int ret = poll(&waiting, 1, timeout * 1000);
    if(ret>0 && (waiting.revents & POLLIN)) {
            struct sockaddr_in client_address = {};
            socklen_t address_len = sizeof(client_address);
            int fd = accept(socket_,(struct sockaddr *)&client_address,&address_len);
            if(fd < 0) return nullptr;
            char address[INET_ADDRSTRLEN] = {};
            inet_ntop(AF_INET, &client_address.sin_addr, address, sizeof(address));
            printf("[422] accept fd=%d peer=%s:%d\n", fd, address, ntohs(client_address.sin_port));
            return new TcpSocket(fd);
    }
    return nullptr;
}
uint32_t TcpSocket::PeerIPv4() const {
    sockaddr_in peer = {};
    socklen_t length = sizeof(peer);
    if (getpeername(socket_, reinterpret_cast<sockaddr*>(&peer), &length) != 0) return 0;
    return peer.sin_addr.s_addr;
}

// Only the active host may replace a live session. Socket owner closes the old fd.
// 同一上位机允许重连，旧连接由所属线程关闭。
TcpSocket* TcpSocket::AcceptReplacement(TcpSocket* active, int port) {
    TcpSocket* next = Accept(0);
    if (!next) return nullptr;
    const uint32_t peer = next->PeerIPv4();
    if (!peer || !next->IsAlive() ||
        (active && active->IsAlive() && peer != active->PeerIPv4())) {
        fprintf(stderr, "[422:%d] rejected replacement fd=%d\n", port, next->GetSocketId());
        delete next;
        return nullptr;
    }
    fprintf(stderr, "[422:%d] replacing fd=%d with fd=%d\n", port,
            active ? active->GetSocketId() : -1, next->GetSocketId());
    return next;
}

int TcpSocket::Send(const void *buffer,int size){
	return send(socket_, buffer, size, MSG_NOSIGNAL);
}
int TcpSocket::Recv(void * buffer,int size){
	return recv(socket_, buffer, size, 0);
}
bool TcpSocket::RecvFully(void * buffer,int size){
    int recv = 0;
    while( recv < size ) {
        int ret = Recv((char *)buffer+recv,size-recv);
		if(ret < 0 && errno == EINTR) continue;
        if(ret<=0) {
            return false;
        }
        recv += ret;
    }
    return true;
}
bool TcpSocket::SendFully(const void *buffer,int size){
    if(size < 0 || (!buffer && size)) return false;
    struct iovec part = {const_cast<void*>(buffer), static_cast<size_t>(size)};
    return SendVectorFully(&part, 1);
}
bool TcpSocket::SendVectorFully(const struct iovec *buffers, int count){
    if(count < 0 || (count > 0 && buffers == nullptr)) return false;
    if(count == 0) return true;
    struct iovec small[32];
    std::vector<struct iovec> large;
    struct iovec *remaining;
    if (count <= 32) {
        memcpy(small, buffers, count * sizeof(*buffers));
        remaining = small;
    } else {
        large.assign(buffers, buffers + count);
        remaining = large.data();
    }
    size_t first = 0;
    struct timeval timeout = {};
    socklen_t timeout_size = sizeof(timeout);
    getsockopt(socket_, SOL_SOCKET, SO_SNDTIMEO, &timeout, &timeout_size);
    int64_t milliseconds = timeout.tv_sec * INT64_C(1000) + timeout.tv_usec / 1000;
    if(milliseconds <= 0) milliseconds = 3000;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
    while(first < static_cast<size_t>(count)) {
        while(first < static_cast<size_t>(count) && remaining[first].iov_len == 0) ++first;
        if(first == static_cast<size_t>(count)) return true;
        struct msghdr message = {};
        message.msg_iov = remaining + first;
        message.msg_iovlen = count - first;
        auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now()).count();
        if(left <= 0) { errno = ETIMEDOUT; return false; }
        ssize_t sent = sendmsg(socket_, &message, MSG_NOSIGNAL | MSG_DONTWAIT);
        if(sent < 0 && errno == EINTR) continue;
        if(sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd waiting = {socket_, POLLOUT, 0};
            int ready = poll(&waiting, 1, left > INT_MAX ? INT_MAX : static_cast<int>(left));
            if(ready > 0 || (ready < 0 && errno == EINTR)) continue;
            if(ready == 0) errno = ETIMEDOUT;
            return false;
        }
        // A send timeout or disconnect aborts this frame, as with SendFully.
        if(sent <= 0) return false;
        size_t consumed = static_cast<size_t>(sent);
        while(first < static_cast<size_t>(count) && consumed >= remaining[first].iov_len) {
            consumed -= remaining[first].iov_len;
            ++first;
        }
        if(first < static_cast<size_t>(count) && consumed != 0) {
            remaining[first].iov_base =
                static_cast<char*>(remaining[first].iov_base) + consumed;
            remaining[first].iov_len -= consumed;
        }
    }
    return true;
}

void TcpSocket::Close(){
    if(socket_!=-1){
        shutdown(socket_,SHUT_RDWR);close(socket_);socket_=-1;
    }
}
int TcpSocket::GetSocketId(){
    return socket_;
}
bool TcpSocket::IsAlive(){
    struct tcp_info info = {};
    int len = sizeof(info);
    if(getsockopt(socket_, IPPROTO_TCP, TCP_INFO, &info, (socklen_t *) & len) != 0)
        return false;
    if ((info.tcpi_state == TCP_ESTABLISHED)) {
        // log("8.tcp is alive......\n");    
        return true;
    } else {
        // log("8.tcp is not alive.!!!!!!\n");
        return false;
    }
}
bool TcpSocket::IsConnected() const{
    return socket_ != -1;
}
void TcpSocket::SetRecvTimeout(int milliseconds){
	timeval tm;
	tm.tv_sec = milliseconds / 1000;
	tm.tv_usec = (milliseconds % 1000) * 1000;
    setsockopt(socket_, SOL_SOCKET, SO_RCVTIMEO, &tm, sizeof(tm));
}
void TcpSocket::SetSendTimeout(int milliseconds){
	timeval tm;
	tm.tv_sec = milliseconds / 1000;
	tm.tv_usec = (milliseconds % 1000) * 1000;
    setsockopt(socket_, SOL_SOCKET, SO_SNDTIMEO, &tm, sizeof(tm));
}
void TcpSocket::SetRecvBUfSize(int size){
	setsockopt(socket_, SOL_SOCKET, SO_RCVBUF, &size, sizeof(size));
}
void TcpSocket::SetSendBUfSize(int size){
	setsockopt(socket_, SOL_SOCKET, SO_SNDBUF, &size, sizeof(size));
}
int TcpSocket::set_keepalive(int keepalive_time,int keepalive_intvl,int keepalive_probes){
    int optval;
	socklen_t optlen = sizeof(optval);
	optval = 1;
	if (-1 == setsockopt(socket_, SOL_SOCKET, SO_KEEPALIVE, &optval, optlen)) {
		perror("setsockopt failure.");
		return -1;
	}

	optval = keepalive_probes;
	if (-1 == setsockopt(socket_, SOL_TCP, TCP_KEEPCNT, &optval, optlen)) {
		perror("setsockopt failure.");
		return -1;
	}

	optval = keepalive_intvl;
	if (-1 == setsockopt(socket_, SOL_TCP, TCP_KEEPINTVL, &optval, optlen)) {
		perror("setsockopt failure.");
		return -1;
	}

	optval = keepalive_time;
	if (-1 == setsockopt(socket_, SOL_TCP, TCP_KEEPIDLE, &optval, optlen)) {
		perror("setsockopt failure.");
		return -1;
	}
	return 0;
}

} // namespace network
