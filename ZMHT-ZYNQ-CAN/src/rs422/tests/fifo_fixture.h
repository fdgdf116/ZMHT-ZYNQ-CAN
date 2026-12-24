// Inject a complete RX packet without emulating MMIO in network-only tests.
static bool inject_fifo_packet(unsigned ch, const unsigned char* data, unsigned size)
{
    if (!rx_reserve(ch, size)) return false;
    auto& fifo = g_axififo_info->fifo_data_info[ch];
    memcpy(fifo.data + fifo.ringbuf_offset, data, size);
    return rx_publish(ch, size);
}
