#include <cassert>
#include <thread>
#include <vector>
#include <map>
#include <iostream>
#include <atomic>
#include <string>
#include <sys/mman.h>
#include <fcntl.h>
#define private public
#define protected public
#include "network_main.h"
#include "sync_send.h"
#include "fifo_engine.h"
#undef protected
#undef private
static_assert(FIFO_NUM == 16, "integration must expose all sixteen FIFO channels");
static_assert(ENABLE_1553B == 1, "integration must enable 1553B");
// Only hardware VFIFO registers are simulated. DMA/FIFO software queues,
// protocol parsing, capacity serialization and both network loops are real.
#define sgdma_vfifo_query_capacity hardware_vfifo_query_capacity
#include "../src/system/system.cpp"
#undef sgdma_vfifo_query_capacity
#undef min
#undef max
extern "C" int sgdma_vfifo_query_capacity(Cache_report_inf_t* capacity) {
    for(int i=0; i<FREE_SPACE_NUM_MAX; ++i) capacity[i].vfifo_space=0x4000000-i*4;
    return 0;
}
static int read_1553_result = 0, write_1553_result = 0;
static int read_1553_calls = 0, write_1553_calls = 0;
static std::atomic<bool> bus_access{false};
static void simulate_bus_access() {
    assert(!bus_access.exchange(true));
    usleep(1000);
    bus_access.store(false);
}
extern "C" int read_1553B(uint32_t, uint8_t*, uint32_t) { simulate_bus_access(); ++read_1553_calls; return read_1553_result; }
extern "C" int write_1553B(uint32_t, uint8_t*, uint32_t) { simulate_bus_access(); ++write_1553_calls; return write_1553_result; }
extern "C" unsigned long long get_1553B_phy() { return 0; }
#include "../src/hardware/fifo_engine.cpp"
#include "fifo_fixture.h"
// Never touch /dev/mem in host tests. 主机测试用匿名页记录每次寄存器写入。
static std::vector<std::pair<uint32_t, uint32_t>> writes;
static uint32_t mock_page;
static int mock_open(const char* path, int) {
    assert(strcmp(path,"/dev/mem")==0);
    return open("/dev/null", O_RDWR);
}
static void *mock_map(void*, size_t length, int, int, int, off64_t base) {
    assert(base > 0 && length == 4096);
    mock_page = base;
    return calloc(1, length);
}
static int mock_release(void* page, size_t length) {
    auto* data = static_cast<uint32_t*>(page);
    for (size_t i=0; i<length/4; ++i)
        if (data[i]) writes.emplace_back(mock_page + i*4, data[i]);
    free(page);
    return 0;
}
#define open mock_open
#define mmap64 mock_map
#define munmap mock_release
#include "../src/network/network_main.cpp"
#undef munmap
#undef mmap64
#undef open
#include "../src/network/sync_send.cpp"

static std::vector<unsigned char> hardware_rx[FIFO_NUM];
static unsigned hardware_offset[FIFO_NUM];
extern "C" unsigned int stream_fifo_read_data_len(stream_fifo_reg_t* reg) {
    const unsigned ch = reg - g_axififo_info->fifo_reg;
    return hardware_rx[ch].size() - hardware_offset[ch];
}
extern "C" unsigned int stream_fifo_read_data(stream_fifo_reg_t* reg, unsigned char* data, int size) {
    const unsigned ch = reg - g_axififo_info->fifo_reg;
    assert(size > 0 && size <= 508 && hardware_offset[ch] + size <= hardware_rx[ch].size());
    memcpy(data, hardware_rx[ch].data() + hardware_offset[ch], size);
    hardware_offset[ch] += size;
    return size;
}
extern "C" int stream_fifo_write_data(stream_fifo_reg_t* reg, unsigned char* data, int size) {
    auto& queue = hardware_rx[reg - g_axififo_info->fifo_reg];
    assert(size > 0 && size <= 508);
    // Simulate a peer changing the bytes on channel 15 to catch a software echo.
    const unsigned mask = reg == &g_axififo_info->fifo_reg[15] ? 0xff : 0;
    for (int i = 0; i < size; ++i) queue.push_back(data[i] ^ mask);
    return size;
}

static void init_fifo(fifo_data_info_t& fifo, unsigned slots, bool upload) {
    fifo.map_size=(slots+1)*512;
    fifo.data=(unsigned char*)calloc(1,fifo.map_size);
    const size_t descriptor_size = upload ? sizeof(UploadFrame) : sizeof(fifo_tx_chunk_t);
    fifo.fifo_data_rb=ringbuffer_create(slots*descriptor_size,descriptor_size);
    assert(fifo.data && fifo.fifo_data_rb);
}
static unsigned port_of(network::TcpSocket* socket) {
    sockaddr_in address={}; socklen_t size=sizeof(address);
    assert(getsockname(socket->GetSocketId(),(sockaddr*)&address,&size)==0);
    return ntohs(address.sin_port);
}
static void record(FILE* file, const void* data, unsigned size) {
    assert(fwrite(&size,4,1,file)==1);
    assert(fwrite(data,1,size,file)==size);
    fflush(file);
}
int main(int argc, char** argv) {
    assert(argc==2);
    {
        UploadFrame frame = {};
        assert(upload_frame_prepare(&frame, 3, 7, 123, 0) == -1);
        assert(upload_frame_prepare(&frame, 3, 7, 123, 2*1024*1024+1) == -1);
        assert(upload_frame_prepare(&frame, 4, 7, 123, 1) == -1);
        assert(upload_frame_prepare(&frame, 3, 7, 123, 1024*1024+1) == 0);
        assert(frame.frame.frame_offset == 123 && frame.frame.frame_size == 1024*1024+1);
        assert(ntohl(frame.headers[0].length) == 4+1024*1024);
        assert(ntohl(frame.headers[1].length) == 5);
        assert(ntohl(frame.headers[0].channel) == 7 && ntohs(frame.headers[1].type) == 3);
    }
    {
        int sockets[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets)==0);
        network::NetServer cmd;
        cmd.client_ = new network::TcpSocket(sockets[0]);
        struct { Request header; unsigned char payload[16]; } message = {};
        assert(network::register_allowed(0x8409007c, true));
        assert(network::register_allowed(0xa0a0fa0c, true));
        assert(network::register_allowed(0xa10000ec, false));
        assert(!network::register_allowed(0xa10000ec, true));
        assert(!network::register_allowed(0xa0a10a00, true));
        assert(!network::register_allowed(0x8409007d, false));
        assert(!network::register_allowed(0, true));
        for (unsigned ch=0; ch<16; ++ch) {
            for (unsigned base : {0xa0100180u,0xa0200280u,0xa0200208u,0xa0a00a10u,0xa0a00a14u}) {
                assert(network::register_allowed(base + ch*4096,true));
                assert(!network::register_allowed(base + ch*4096,false));
            }
            assert(network::register_allowed(0xa0100104u+ch*4096,true));
            assert(!network::register_allowed(0xa0200220u+ch*4096,true));
        }
        assert(network::register_allowed(0xa020f224u,true));
        assert(!network::register_allowed(0xa020e224u,true));
        assert(!network::register_allowed(0xa0518500u,true));
        assert(!network::register_allowed(0xa0701700u,true));
        assert(!network::register_allowed(0xa0700740u,false));
        for (unsigned address : {0xa0101184u,0xa020027cu,0xa0a00a18u,0xa0110180u,0xa0210280u})
            assert(!network::register_allowed(address,true));
        struct { Request header; uint32_t words[9]; } batch = {};
        batch.header.index = 0xff00;
        batch.header.length = sizeof(batch.words);
        batch.words[4] = htonl(0xa0a00a14);
        batch.words[5] = htonl(0x364);
        batch.words[7] = htonl(0xa020f280);
        batch.words[8] = htonl(1);
        auto submit = [&](uint32_t expected) {
            uint32_t packet[5];
            assert(cmd.WriteFpgaRegister(&batch.header)==0);
            assert(recv(sockets[1],packet,sizeof(packet),MSG_WAITALL)==sizeof(packet));
            assert(ntohl(packet[4])==expected);
        };
        submit(0);
        assert(writes.size()==2 && writes[0].first==0xa0a00a14 && writes[0].second==0x364);
        assert(writes[1].first==0xa020f280 && writes[1].second==1);
        batch.words[7]=batch.words[8]=0;
        submit(UINT32_MAX);
        batch.header.length=12;
        submit(UINT32_MAX);
        batch.header.length=24;
        batch.words[2]=htonl(1);
        submit(UINT32_MAX);
        assert(writes.size()==2);
        auto expect_error = [&] {
            uint32_t packet[5];
            assert(recv(sockets[1],packet,sizeof(packet),MSG_WAITALL)==sizeof(packet));
            assert(packet[4]==UINT32_MAX);
        };
        message.header.index = 0x0300;
        message.header.length = 5;
        assert(cmd.Send1553BData(&message.header) == 0 && write_1553_calls == 0);
        expect_error();
        message.header.length = 7;
        message.payload[5] = 2;
        assert(cmd.Send1553BData(&message.header) == 0 && write_1553_calls == 0);
        expect_error();
        message.payload[5] = 1;
        write_1553_result = -1;
        assert(cmd.Send1553BData(&message.header) == 0 && write_1553_calls == 1);
        unsigned char response[20];
        assert(recv(sockets[1], response, sizeof(response), MSG_WAITALL) == sizeof(response));
        assert(response[16] == 0xff && response[17] == 0xff && response[18] == 0xff && response[19] == 0xff);
        message.header.length = 3;
        assert(cmd.Read1553BData(&message.header) == 0 && read_1553_calls == 0);
        expect_error();
        message.header.length = 4;
        read_1553_result = -1;
        assert(cmd.Read1553BData(&message.header) == 0 && read_1553_calls == 1);
        expect_error();
        assert(recv(sockets[1], response, sizeof(response), MSG_DONTWAIT) == -1 && errno == EAGAIN);
        delete cmd.client_;
        cmd.client_ = nullptr;
        close(sockets[1]);
    }
    read_1553_result = write_1553_result = 0;
    std::string path=argv[1];
    pthread_mutex_init(&data_mutex[0],nullptr);
    data_info[0].sgdma_tx.mem_vir_base=(unsigned char*)calloc(1,NETWORK_RX_RING_SIZE);
    data_info[0].sgdma_tx.map_size=NETWORK_RX_RING_SIZE;
    g_axififo_info=(axififo_info_t*)calloc(1,sizeof(axififo_info_t));
    for(int ch=0; ch<FIFO_NUM; ++ch) {
        static config_reg_t regs[FIFO_NUM] = {};
        regs[ch].TDFV = 1024;
        g_axififo_info->fifo_reg[ch].cfg = &regs[ch];
        init_fifo(g_axififo_info->fifo_tx_data_info[ch],4,false);
        init_fifo(g_axififo_info->fifo_data_info[ch],128,true);
        // More than one burst, so DMA must run even with FIFO data pending.
        for(unsigned i=0; i<70; ++i) {
            unsigned char payload[17];
            memset(payload,(ch*100+i)&255,sizeof(payload));
            assert(inject_fifo_packet(ch,payload,sizeof(payload)));
        }
    }
    assert(rx_fifo_usage(0)==54 && rx_fifo_usage(FIFO_NUM)==0);
    auto& rx=rx_data_info[0];
    rx.sgdma_tx.mem_vir_base=(unsigned char*)calloc(17,RECV_DMA_DATA_SIZE);
    rx.sgdma_tx.map_size=17*RECV_DMA_DATA_SIZE;
    rx.data_stream.dma_data_rb=ringbuffer_create(16*sizeof(UploadFrame),sizeof(UploadFrame));
    {
        UploadFrame invalid = {};
        unsigned char* rejected = reinterpret_cast<unsigned char*>(1);
        assert(upload_frame_prepare(&invalid,3,0,rx.sgdma_tx.map_size,1) == 0);
        assert(ringbuffer_put(rx.data_stream.dma_data_rb,&invalid,sizeof(invalid)) == 1);
        assert(rx_sgdma_upload_get(0,&invalid,&rejected) == 0 && rejected == nullptr);
        assert(upload_frame_prepare(&invalid,3,0,0,1) == 0);
        invalid.headers[0].length = htonl(123);
        assert(ringbuffer_put(rx.data_stream.dma_data_rb,&invalid,sizeof(invalid)) == 1);
        assert(rx_sgdma_upload_get(0,&invalid,&rejected) == 0 && rejected == nullptr);
    }
    const unsigned sizes[] = {RECV_DMA_DATA_SIZE, 1024, 1, RECV_DMA_DATA_SIZE-1, 960};
    for(unsigned i=0; i<sizeof(sizes)/sizeof(sizes[0]); ++i) {
        const unsigned offset = i*RECV_DMA_DATA_SIZE;
        unsigned char* data = rx.sgdma_tx.mem_vir_base+offset;
        memset(data,0xd0+i,sizes[i]);
        UploadFrame frame={};
        assert(upload_frame_prepare(&frame,3,0,offset,sizes[i]) == 0);
        assert(ringbuffer_put(rx.data_stream.dma_data_rb,&frame,sizeof(frame)) == 1);
    }
    FILE* dma_log=fopen((path+".dma").c_str(),"wb");
    FILE* fifo_log[FIFO_NUM];
    for(int ch=0; ch<FIFO_NUM; ++ch) fifo_log[ch]=fopen((path+".fifo"+std::to_string(ch)).c_str(),"wb");
    std::thread([&] {
        while(access((path+".upload_again").c_str(),F_OK)!=0) usleep(1000);
        unsigned char message[]="after-upload-reconnect";
        assert(inject_fifo_packet(7,message,sizeof(message)-1));
    }).detach();
    std::thread([&] {
        while(true) network_dma_sync_publish(network_dma_sync_dequeue());
    }).detach();
    std::thread([&] {
        bool loopback = false;
        while(true) {
            NetworkDescriptor descriptor;
            if(network_dma_dequeue(&descriptor)) {
                record(dma_log,data_info[0].sgdma_tx.mem_vir_base+descriptor.offset,descriptor.length);
                network_dma_release(descriptor);
            }
            if (!loopback && access((path+".loopback").c_str(),F_OK)==0) {
                loopback = true;
                fclose(fopen((path+".loopback_ready").c_str(),"w"));
            }
            if (loopback) {
                axififo_transmit_round();
                axififo_receive_round();
            } else if(access((path+".pause_fifo").c_str(),F_OK)!=0) {
                for(int ch=0; ch<FIFO_NUM; ++ch) {
                    auto& fifo=g_axififo_info->fifo_tx_data_info[ch];
                    if(!ringbuffer_is_empty(fifo.fifo_data_rb)) {
                        fifo_tx_chunk_t chunk={};
                        assert(ringbuffer_get(fifo.fifo_data_rb,&chunk,sizeof(chunk)) == 1);
                        const auto& frame=chunk.frame;
                        record(fifo_log[ch],fifo.data+frame.frame_offset,frame.frame_size);
                    }
                }
            }
            usleep(1000);
        }
    }).detach();
    network::NetServer server;
    assert(server.Init(DATA_DOWN_PORT)==0);
    network::Exception::GetInstance();
    network::NetServer cmd_server, bus_server;
    assert(cmd_server.Init(CMD_PORT)==0);
    assert(bus_server.Init(DATA_1553B_PORT)==0);
    auto* upload=network::SyncSend::GetInstance();
    upload->server_=new network::TcpSocket;
    assert(upload->server_->CreateServer(0,"127.0.0.1")==0);
    std::thread([&] { upload->DaemodLoop(nullptr); }).detach();
    printf("READY %u %u %u %u\n",port_of(server.server_),port_of(upload->server_),
           port_of(cmd_server.server_),port_of(bus_server.server_));
    fflush(stdout);
    assert(getchar() != EOF);
    server.StopDataService();
    puts("STOPPED");
    fflush(stdout);
    _exit(0);
}
