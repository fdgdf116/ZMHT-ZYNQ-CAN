#ifndef __NETWORK_MAIN_H_
#define __NETWORK_MAIN_H_
#include <iostream>
#include "thread.h"
#include "cmd_packet.h"
#include "tcp_socket.h"
#include "net_common.h"
namespace network {
using namespace std;
#define CMD_PORT 9013
#define ENVENT_PORT 9015
#define DATA_DOWN_PORT 9016
#define DATA_1553B_PORT 9017

class NetServer {
public:
	NetServer();
    int Init(int port);
    void Stop();
    void StopDataService();
private:
	typedef int (NetServer::*Callback)(Request *);
	typedef struct{
		unsigned short index;
		Callback func;
	}AnswerMapEntry;
	static AnswerMapEntry mapEntry_[];

    Thread thread_;
    Thread daemod_thread_;
	TcpSocket *server_;
	TcpSocket *client_;
	TcpSocket *client_data_;
    Mutex mutex_;
    // Guards the 9016 connection lifetime while the report thread sends.
    Mutex data_client_mutex_;
	int port_;
	char pc_ip[INET_ADDRSTRLEN] = {0};
	void DataServiceLoop(Thread *thread);
    void ServiceLoop(Thread *thread);
	void DaemodLoop(Thread *thread);
	void ProcMessage(char * msg);
	int SendResponse(Response *response);
	int SendResponse(ClassResponse *response);
    int SendResult(Request*, void*, int);
    int SendStatus(Request*, int);
    int SendCommandError(Request *request);
	void ReportUnknownRequest(Request* request);

    int AccessRegisters(Request*, bool write);
	int WriteFpgaRegister(Request *request);
	int ReadFpgaRegister(Request *request);
	int DDR_Phy_Get(Request *request);
	int Send1553BData(Request *request);
	int Read1553BData(Request *request);
	int NetDmaMM2SControl(Request *request);
};


} //namespace network

#endif // __NETWORK_MAIN_H_
