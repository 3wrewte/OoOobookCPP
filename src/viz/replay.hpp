#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "core/instructions.hpp"

namespace viz {

using Seq = std::uint64_t;
using Price = std::uint32_t;
using Qty = std::uint32_t;
using QtySum = std::uint64_t;

struct Tick {
    Seq seq = 0;
    std::array<Price, SNAPSHOT_LEVELS> bid_price{};
    std::array<QtySum, SNAPSHOT_LEVELS> bid_qty{};
    std::array<Price, SNAPSHOT_LEVELS> ask_price{};
    std::array<QtySum, SNAPSHOT_LEVELS> ask_qty{};
    Price last_price = 0;
    Qty last_qty = 0;
    std::uint64_t trade_count = 0;
    QtySum total_volume = 0;
};

struct Trade {
    Seq seq = 0;
    std::uint64_t trade_idx = 0;
    std::uint64_t taker_order_id = 0;
    std::uint64_t maker_order_id = 0;
    char taker_side = '?';
    Price price = 0;
    Qty qty = 0;
};

// A replay is driven by the trade stream. Frame 0 is the initial tick; frame
// k (1 <= k <= trades.size()) shows the tick at or before trades[k-1].seq.
struct ReplayData {
    std::vector<Tick> ticks;
    std::vector<Trade> trades;

    // tick_index_for_trade_[i] is the last tick with seq <= trades[i].seq.
    std::vector<std::size_t> tick_index_for_trade_;

    void build_index();

    std::size_t frame_count() const;
    std::size_t tick_index_for_frame(std::size_t frame) const;
    const Tick* tick_at_frame(std::size_t frame) const;
    const Trade* trade_at_frame(std::size_t frame) const;
};

ReplayData load_replay(const std::string& ticks_path,
                       const std::string& trades_path);


}  // namespace viz
