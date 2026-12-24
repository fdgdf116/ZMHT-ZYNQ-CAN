/*
 * 容量报文实现：通过快照回调读取余量，保留周期及查询的原始布局。
 * Report implementation: read snapshots and preserve periodic/query wire layouts.
 */
#include "can_buffer_report.h"
#include "net_protocol.h"
#include <string.h>
_Static_assert(sizeof(CanBufRemainingResponse) == 25, "legacy channel size");
_Static_assert(sizeof(MultiChannelBufResponse) == 816, "legacy report size");
void can_buffer_report_build(MultiChannelBufResponse *report, int periodic,
                             can_buffer_snapshot_fn snapshot, void *context)
{
    memset(report, 0, sizeof(*report));
    if (periodic) net_build_header((uint8_t *)report, NET_RESPONSE_SYNC,
                                   sizeof(report->channels), 0, 0x0100);
    for (uint8_t ch = 0; ch < CAN_REPORT_CHANNELS; ++ch) {
        if (!periodic && ch >= CAN_REPORT_ACTIVE_CHANNELS) break;
        CanBufRemainingResponse *channel = &report->channels[ch];
        channel->channel = ch;
        uint32_t values[6] = {UINT32_MAX, UINT32_MAX, UINT32_MAX,
                              UINT32_MAX, UINT32_MAX, UINT32_MAX};
        if (ch < CAN_REPORT_ACTIVE_CHANNELS && snapshot) snapshot(ch, values, context);
        /* Original CAN report fields use native little endian on ZYNQ. */
        memcpy((uint8_t *)channel+1, values, sizeof(values));
    }
}
