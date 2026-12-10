// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "wpa2.h"
#include <errno.h>

namespace wifi
{
inline constexpr unsigned TX_RX_SLOTS = 32;

template <size_t Bytes, unsigned Slots = TX_RX_SLOTS>
struct FrameQueue
{
    static_assert(Slots > 0);
    struct Frame
    {
        size_t bytes;
        uint8_t data[Bytes];
    } frames[Slots];
    unsigned read = 0, count = 0, peak_count = 0;
    uint64_t pushed = 0, dropped = 0;

    bool push(const void *data, size_t bytes)
    {
        if (!bytes || bytes > Bytes || count == Slots)
        {
            ++dropped;
            return false;
        }
        auto &frame = frames[(read + count) % Slots];
        __builtin_memcpy(frame.data, data, bytes);
        frame.bytes = bytes;
        ++count;
        ++pushed;
        if (count > peak_count) peak_count = count;
        return true;
    }

    int pop(void *data, size_t capacity)
    {
        if (!count) return 0;
        const auto &frame = frames[read];
        read = (read + 1) % Slots;
        --count;
        if (frame.bytes > capacity)
        {
            ++dropped;
            return -EMSGSIZE;
        }
        __builtin_memcpy(data, frame.data, frame.bytes);
        return int(frame.bytes);
    }
};

// Incoming TCP bursts can generate more than 32 acknowledgements before the
// station drains its single firmware TX slot. Give the heap-backed TX queue
// room for a receive window's worth of frames without enlarging the RX queues.
inline constexpr unsigned STATION_ETHERNET_TX_SLOTS = 256;
using StationEthernetTxQueue = FrameQueue<ETHERNET_MAX, STATION_ETHERNET_TX_SLOTS>;

enum class RxFrame { Empty, Invalid, Ready };

class StationRxQueue
{
public:
    static constexpr unsigned SERVICE_BATCH = 8;
    FrameQueue<MAX_WIFI_DATA> mpdus;

    bool needs_service() const { return !key_pending_ && mpdus.count >= SERVICE_BATCH; }

    template <typename Decode>
    RxFrame next(Decode decode, EthernetFrame &ethernet)
    {
        if (!key_pending_) return pop(decode, ethernet);
        ethernet = key_;
        key_pending_ = false;
        return RxFrame::Ready;
    }

    template <typename Decode, typename Forward>
    bool service_data(Decode decode, Forward forward)
    {
        if (!needs_service()) return false;
        bool notify = false;
        for (unsigned i = 0; i < SERVICE_BATCH; ++i)
        {
            const auto result = pop(decode, key_);
            if (result == RxFrame::Empty) break;
            if (result == RxFrame::Invalid) continue;
            // A rekey changes the receive keys and requires a synchronous
            // reply. Leave it and all later frames for the main station loop.
            if (get_be16(key_.data + 12) == EAPOL_ETHERTYPE)
            {
                key_pending_ = true;
                break;
            }
            notify |= forward(key_);
        }
        return notify;
    }

private:
    template <typename Decode>
    RxFrame pop(Decode decode, EthernetFrame &ethernet)
    {
        uint8_t frame[MAX_WIFI_DATA];
        const int bytes = mpdus.pop(frame, sizeof(frame));
        if (!bytes) return RxFrame::Empty;
        return bytes > 0 && decode(frame, size_t(bytes), ethernet) ? RxFrame::Ready : RxFrame::Invalid;
    }

    EthernetFrame key_ = {};
    bool key_pending_ = false;
};
}
