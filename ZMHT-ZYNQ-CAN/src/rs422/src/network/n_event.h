#ifndef __EVENT_PORT_H_
#define __EVENT_PORT_H_

/* Optional device-to-host events; the worker starts only after an event exists.
 * 可选的设备主动事件通道，仅在产生真实事件后启动工作线程。 */
#include "tcp_socket.h"
#include "singleton.h"
#include "thread.h"
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <vector>

namespace network {

class Exception{
public:
	virtual ~Exception();
	int Init(const char *address, int port);
	void Send(unsigned short type,unsigned short id, const char *buf,int size);
	bool IsConnected();
	void Disconnect();
private:
	struct EventHeader {
		uint32_t code;
		uint32_t size;
		uint16_t type;
		uint16_t id;
		uint16_t time;
		uint16_t crc;
	};
	struct EventMessage {
		EventHeader header;
		std::vector<char> payload;
	};
	enum {
		MAX_PENDING_EVENTS = 128,
		MAX_EVENT_BYTES = 64 * 1024,
		MAX_PENDING_BYTES = 1024 * 1024
	};
	std::deque<std::shared_ptr<EventMessage>> messages_;
	std::mutex mutex_;
	std::mutex disconnect_mutex_;
	std::condition_variable condition_;
	Thread exceptionthread_;
	bool connected_;
	bool configured_;
	bool stopping_;
	bool disconnecting_;
	bool worker_started_;
	int active_fd_;
	uint64_t configuration_;
	size_t pending_bytes_;
	uint64_t dropped_events_;
	char address_[128];
	int port_;
	void SendException(Thread *thread);
	void CloseConnection(TcpSocket& client);
	DECLARE_SINGLETON(Exception);
};

} //namespace network

#define SEND_EVENT(TYPE, ID,fmt,...) \
	do{SendEvent(TYPE,ID,"[%s:%d:] " fmt "\n", __func__, __LINE__, ##__VA_ARGS__);}while(0)

void SendEvent(int type, int id,const char *format, ...);

namespace event{

enum {
	EVENT_IFNO = 0, // 提示
	EVENT_WARN,     // 注意
	EVENT_ERROR,    // 错误
	EVENT_PANIC,    // 严重错误
};
enum{
	/* system init */
	RESERVED_MEM_ERROR = 0x0102,
	/* file */
	CHANNEL_SEND_BYTE = 0x0402,
	CHANNEL_SEND_STAUS = 0x0403,
	MESSAGE_HEARTBEAT = 0x0501,
	MESSAGE_TEMPERATURE = 0x0502,
};

} // namespace event

#endif /* __EVENT_PORT_H_ */
