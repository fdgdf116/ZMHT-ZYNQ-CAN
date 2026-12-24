#include <cassert>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "../src/hardware/fifo_engine.cpp"

static std::vector<unsigned char> hardware_data[FIFO_NUM];
static size_t hardware_offset[FIFO_NUM];
static unsigned int read_limit[FIFO_NUM];

static unsigned int channel_of(stream_fifo_reg_t *reg)
{
    return static_cast<unsigned int>(reg - g_axififo_info->fifo_reg);
}

extern "C" unsigned int stream_fifo_read_data_len(stream_fifo_reg_t *reg)
{
    unsigned int ch = channel_of(reg);
    assert(ch < FIFO_NUM);
    return hardware_data[ch].size() - hardware_offset[ch];
}

extern "C" unsigned int stream_fifo_read_data(stream_fifo_reg_t *reg,
                                                unsigned char *data, int size)
{
    unsigned int ch = channel_of(reg);
    assert(ch < FIFO_NUM && size > 0 && size <= AXIFIFO_CHUNK_MAX);
    if(read_limit[ch] && static_cast<unsigned int>(size) > read_limit[ch])
        size = read_limit[ch];
    assert(hardware_offset[ch] + size <= hardware_data[ch].size());
    memcpy(data, hardware_data[ch].data() + hardware_offset[ch], size);
    hardware_offset[ch] += size;
    return size;
}

static void init_fifo(unsigned int ch, unsigned int slots)
{
    fifo_data_info_t &fifo = g_axififo_info->fifo_data_info[ch];
    fifo.map_size = (slots + 1) * AXI_FIFO_BUF_UNIT_SIZE;
    fifo.data = static_cast<unsigned char *>(calloc(1, fifo.map_size));
    fifo.fifo_data_rb = ringbuffer_create(slots * sizeof(UploadFrame),
                                          sizeof(UploadFrame));
    assert(fifo.data && fifo.fifo_data_rb);
}

static void drain(unsigned int ch, std::vector<unsigned char> &result)
{
    unsigned char *data;
    UploadFrame packet;
    int size;
    while((size = rx_fifo_upload_get(ch, &packet, &data)) > 0)
        result.insert(result.end(), data, data + size);
}

int main()
{
    g_axififo_info = static_cast<axififo_info_t *>(calloc(1, sizeof(axififo_info_t)));
    assert(g_axififo_info);
    for(unsigned int ch = 0; ch < FIFO_NUM; ++ch)
        init_fifo(ch, ch == 0 ? 2 : 8);

    hardware_data[0].resize(1600);
    hardware_data[1].resize(2500);
    for(unsigned int ch = 0; ch < 2; ++ch)
        for(size_t i = 0; i < hardware_data[ch].size(); ++i)
            hardware_data[ch][i] = (i * 17 + ch) & 255;

    assert(axififo_receive_round() == 1016 + 1024);

    assert(hardware_offset[0] == 1016 && hardware_offset[1] == 1024);
    // Channel 0 is full; channel 1 still makes progress.
    assert(axififo_receive_round() == 1024);
    assert(hardware_offset[0] == 1016 && hardware_offset[1] == 2048);
    assert(g_axififo_info->full_polls[0] == 1);
    assert(g_axififo_info->peak_pending[1] == 2500);
    assert(g_axififo_info->peak_usage[0] == 100);
    assert(g_axififo_info->received_bytes[0] == 1016);
    assert(g_axififo_info->received_bytes[1] == 2048);
    assert(g_axififo_info->first_rx == 2);

    std::vector<unsigned char> received[2];
    drain(0, received[0]);
    assert(axififo_receive_round() == 584 + 452);
    drain(0, received[0]);
    drain(1, received[1]);
    assert(received[0] == hardware_data[0]);
    assert(received[1] == hardware_data[1]);
    assert(axififo_receive_round() == 0);

    // If a hardware read returns short, queue only the bytes actually read.
    hardware_data[1].insert(hardware_data[1].end(), 200, 0xa5);
    read_limit[1] = 73;
    for (int length : {73, 73, 54}) {
        assert(axififo_receive_round() == length);
    }
    for (unsigned n : {1u, 507u, 508u, 545u}) {
        hardware_data[2].insert(hardware_data[2].end(), n, 0x5a);
        assert(axififo_receive_round() == n);
        unsigned char* data;
        UploadFrame packet{};
        assert(rx_fifo_upload_get(2, &packet, &data) == int(n > 508 ? 508 : n));
        if (n == 545) assert(rx_fifo_upload_get(2, &packet, &data) == 37);
        assert(rx_fifo_upload_get(2, &packet, &data) == 0);
    }
    drain(1, received[1]);
    assert(received[1] == hardware_data[1]);
    // One request, two hardware bursts. Do not publish a partial packet.
    auto& rx = g_axififo_info->rx[3];
    record_length_locked(3, 545, fifo_now_ms());
    hardware_data[3].insert(hardware_data[3].end(), 508, 0x36);
    assert(axififo_receive_round() == 508);
    UploadFrame packet{};
    unsigned char* data;
    rx.last_ms -= 100;
    assert(axififo_receive_round() == 0);
    assert(rx_fifo_upload_get(3, &packet, &data) == 0);
    hardware_data[3].insert(hardware_data[3].end(), 37, 0x91);
    assert(axififo_receive_round() == 37);
    assert(rx_fifo_upload_get(3, &packet, &data) == 545);
    assert(ntohl(packet.headers[0].length) == 549);
    assert(memcmp(data, hardware_data[3].data(), 545) == 0);
    assert(rx_fifo_upload_get(3, &packet, &data) == 0);

    // Missing/short echo: preserve actual bytes. Unsolicited data stays immediate.
    record_length_locked(3, 545, fifo_now_ms());
    hardware_data[3].insert(hardware_data[3].end(), 64, 0xa5);
    assert(axififo_receive_round() == 64 && rx_fifo_upload_get(3, &packet, &data) == 0);
    rx.last_ms -= ECHO_IDLE_MS + 1;
    assert(axififo_receive_round() == 0 && rx_fifo_upload_get(3, &packet, &data) == 64);
    assert(data[63] == 0xa5);
    record_length_locked(3, 545, fifo_now_ms() - ECHO_IDLE_MS - 1);
    hardware_data[3].push_back(0x42);
    assert(axififo_receive_round() == 1 && rx_fifo_upload_get(3, &packet, &data) == 1);
    assert(*data == 0x42);

    // Two 548-byte aligned ranges fit in a 1536-byte map. Wrap must wait for
    // both a free descriptor and space not borrowed by the network thread.
    for (unsigned n = 1; n <= 3; ++n) {
        record_length_locked(0, 545, fifo_now_ms());
        hardware_data[0].insert(hardware_data[0].end(), 545, n);
        if (n < 3) assert(axififo_receive_round() == 545);
    }
    assert(rx_fifo_upload_get(0, &packet, &data) == 545);
    assert(axififo_receive_round() == 0 && data[0] == 1 && data[544] == 1);
    assert(rx_fifo_upload_get(0, &packet, &data) == 545 && data[544] == 2);
    assert(rx_fifo_upload_get(0, &packet, &data) == 0);
    assert(axififo_receive_round() == 545);
    assert(rx_fifo_upload_get(0, &packet, &data) == 545 && data[544] == 3);
    return 0;
}
