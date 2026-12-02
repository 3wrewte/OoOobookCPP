// Live market visualiser with a manually traded user account.
//
// It runs the core matcher in-process and feeds an AgentVenue venue-0 order
// log (converted with tools/agent_orders_to_core.py).  All agent accounts are
// registered with the Checker as unlimited; only the user account has finite
// cash/base limits, so the user's orders go through the real pre-trade checks.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <deque>
#include <fstream>
#include <iostream>
#include <map>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ftxui/component/app.hpp"
#include "ftxui/component/component.hpp"
#include "ftxui/component/component_options.hpp"
#include "ftxui/component/event.hpp"
#include "ftxui/dom/elements.hpp"
#include "ftxui/screen/color.hpp"

#include "bookkeeping/checker.hpp"
#include "engine_top.hpp"
#include "io/csvloader.hpp"
#include "viz/replay.hpp"

namespace {

using namespace ftxui;

constexpr int kDepth = static_cast<int>(SNAPSHOT_LEVELS);
constexpr int kRecentTrades = 4;
constexpr auto kRenderInterval = std::chrono::milliseconds(33);
constexpr auto kGhostDuration = std::chrono::milliseconds(550);
constexpr double kChartRangeScale = 2.0;
constexpr int kChartTimeScale = 4;

struct Ghost {
    viz::QtySum qty = 0;
    std::chrono::steady_clock::time_point born;
};

struct UserOrder {
    ClientOrderId_t id = 0;
    OPKind kind = OPKind::Limit;
    Side_t side = Side_t::Buy;
    Price_t price = 0;
    Qty_t qty = 0;
};

struct LiveState {
    InstructionsFromCSV feed;
    engine_top engine;
    Checker checker;

    AccountId_t user_id = 9'000'000;
    std::uint64_t next_seq = 1;
    ClientOrderId_t next_user_client = 1;
    std::size_t fed = 0;
    std::size_t max_feed = 0;
    std::size_t total_orders = 0;
    Price_t market_cap = 20000;

    int tps = 10;
    bool playing = true;
    bool flow_done = false;
    std::string play_label = "Pause";

    double accumulator = 0.0;
    std::chrono::steady_clock::time_point last_tick =
        std::chrono::steady_clock::now();

    std::vector<viz::Tick> ticks;
    std::deque<TradeEvent> recent_trades;
    std::array<std::map<viz::Price, Ghost>, 2> ghosts;

    std::map<ClientOrderId_t, UserOrder> user_orders;
    std::map<ClientOrderId_t, UserOrder> pending_user;
    std::string user_msg = "submit an order to start trading";
    std::string last_fill;

    int side_index = 0;   // 0 = buy, 1 = sell
    int type_index = 0;   // 0 = limit, 1 = market
    std::string price_buf = "10000";
    std::string qty_buf = "1";
    std::string cancel_buf;

    explicit LiveState(std::string orders_path)
        : feed(std::move(orders_path)) {}
};

std::string pad_left(std::string text, std::size_t width) {
    if (text.size() < width) {
        text.insert(text.begin(), width - text.size(), ' ');
    }
    return text;
}

std::string format_price(viz::Price price) {
    return price == 0 ? std::string("0") : std::to_string(price);
}

viz::Price level_price(const viz::Tick* tick, bool bid, int level) {
    if (tick == nullptr || level < 1 || level > kDepth) return 0;
    return bid ? tick->bid_price[static_cast<std::size_t>(level - 1)]
               : tick->ask_price[static_cast<std::size_t>(level - 1)];
}

viz::QtySum level_qty(const viz::Tick* tick, bool bid, int level) {
    if (tick == nullptr || level < 1 || level > kDepth) return 0;
    return bid ? tick->bid_qty[static_cast<std::size_t>(level - 1)]
               : tick->ask_qty[static_cast<std::size_t>(level - 1)];
}

std::size_t side_slot(bool bid) {
    return bid ? 0 : 1;
}

const viz::Tick* current_tick(const LiveState& state) {
    return state.ticks.empty() ? nullptr : &state.ticks.back();
}

viz::Tick from_tick_event(const TickEvent& event) {
    viz::Tick tick;
    tick.seq = event.seq;
    tick.last_price = event.last_price;
    tick.last_qty = event.last_qty;
    tick.trade_count = event.trade_count;
    tick.total_volume = event.total_volume;
    for (std::size_t i = 0; i < SNAPSHOT_LEVELS; ++i) {
        tick.bid_price[i] = event.bid_price[i];
        tick.bid_qty[i] = event.bid_qty[i];
        tick.ask_price[i] = event.ask_price[i];
        tick.ask_qty[i] = event.ask_qty[i];
    }
    return tick;
}

void add_ghosts(LiveState& state, const viz::Tick* before,
                const viz::Tick* after) {
    if (before == nullptr || after == nullptr) return;

    const auto now = std::chrono::steady_clock::now();
    for (int side = 0; side < 2; ++side) {
        const bool bid = side == 0;
        std::map<viz::Price, viz::QtySum> old_levels;
        std::map<viz::Price, viz::QtySum> new_levels;
        for (int level = 1; level <= kDepth; ++level) {
            const viz::Price old_price = level_price(before, bid, level);
            const viz::Price new_price = level_price(after, bid, level);
            if (old_price != 0) {
                old_levels[old_price] = level_qty(before, bid, level);
            }
            if (new_price != 0) {
                new_levels[new_price] = level_qty(after, bid, level);
            }
        }
        for (const auto& [price, old_qty] : old_levels) {
            const auto it = new_levels.find(price);
            const viz::QtySum new_qty =
                it == new_levels.end() ? 0 : it->second;
            if (new_qty < old_qty) {
                state.ghosts[side][price] = Ghost{old_qty - new_qty, now};
            } else {
                state.ghosts[side].erase(price);
            }
        }
    }
}

void prune_ghosts(LiveState& state,
                  std::chrono::steady_clock::time_point now) {
    for (auto& side : state.ghosts) {
        for (auto it = side.begin(); it != side.end();) {
            if (now - it->second.born >= kGhostDuration) {
                it = side.erase(it);
            } else {
                ++it;
            }
        }
    }
}

double ghost_fraction(const LiveState& state, bool bid, viz::Price price) {
    const auto it = state.ghosts[side_slot(bid)].find(price);
    if (it == state.ghosts[side_slot(bid)].end()) return 0.0;
    const auto now = std::chrono::steady_clock::now();
    const auto elapsed = now - it->second.born;
    if (elapsed >= kGhostDuration) return 0.0;
    return 1.0 - std::chrono::duration<double>(elapsed).count() /
                     std::chrono::duration<double>(kGhostDuration).count();
}

viz::QtySum ghost_qty(const LiveState& state, bool bid, viz::Price price) {
    const auto it = state.ghosts[side_slot(bid)].find(price);
    return it == state.ghosts[side_slot(bid)].end() ? 0 : it->second.qty;
}

void set_playing(LiveState& state, bool playing) {
    state.playing = playing;
    state.play_label = playing ? "Pause" : "Play";
    state.last_tick = std::chrono::steady_clock::now();
    state.accumulator = 0.0;
}

std::string reject_name(OPIssue issue) {
    switch (issue) {
        case OPIssue::Default: return "ok";
        case OPIssue::InvalidPrice: return "invalid price";
        case OPIssue::InvalidQty: return "invalid qty";
        case OPIssue::InvalidContract: return "invalid contract";
        case OPIssue::UnknownCancelTarget: return "unknown cancel target";
        case OPIssue::InsufficientFunds: return "insufficient funds";
        case OPIssue::PositionLimit: return "position limit";
        case OPIssue::RiskLimit: return "risk limit";
        case OPIssue::InvalidAccount: return "invalid account";
        case OPIssue::InsufficientBase: return "insufficient base";
        case OPIssue::RepeatedID: return "repeated id";
        case OPIssue::UnknownError: return "unknown error";
    }
    return "unknown";
}

void update_user_from_events(LiveState& state,
                             const std::vector<TradeEvent>& trades,
                             const std::vector<InputReplyEvent>& replies) {
    for (const InputReplyEvent& reply : replies) {
        if (reply.account_id != state.user_id) continue;
        const ClientOrderId_t id = reply.client_order_id;

        if (reply.reject_reason != OPIssue::Default) {
            state.user_msg = "rejected: " + reject_name(reply.reject_reason);
            state.pending_user.erase(id);
            continue;
        }

        if (reply.kind == OPKind::Limit) {
            const auto it = state.pending_user.find(id);
            if (reply.rested_qty > 0 && it != state.pending_user.end()) {
                UserOrder order = it->second;
                order.qty = reply.rested_qty;
                state.user_orders[id] = order;
            } else {
                state.user_orders.erase(id);
            }
            state.pending_user.erase(id);
            state.user_msg = "order " + std::to_string(id) + " filled " +
                             std::to_string(reply.filled_qty) + ", rested " +
                             std::to_string(reply.rested_qty);
        } else if (reply.kind == OPKind::Market) {
            state.pending_user.erase(id);
            state.user_msg = "market order filled " +
                             std::to_string(reply.filled_qty) +
                             ", discarded " +
                             std::to_string(reply.discarded_qty);
        } else if (reply.kind == OPKind::Cancel) {
            if (reply.cancel_found) {
                state.user_orders.erase(id);
                state.user_msg = "cancelled order " + std::to_string(id);
            } else {
                state.user_msg = "cancel failed: unknown order " +
                                 std::to_string(id);
            }
        }
    }

    for (const TradeEvent& trade : trades) {
        if (trade.maker_account_id == state.user_id) {
            auto it = state.user_orders.find(trade.maker_client_order_id);
            if (it != state.user_orders.end()) {
                if (trade.maker_cleared || it->second.qty <= trade.qty) {
                    state.user_orders.erase(it);
                } else {
                    it->second.qty -= trade.qty;
                }
            }
        }
        if (trade.taker_account_id == state.user_id ||
            trade.maker_account_id == state.user_id) {
            state.last_fill = std::string(trade.taker_account_id == state.user_id
                                              ? "T "
                                              : "M ") +
                              (trade.taker_side == Side_t::Buy ? "B " : "S ") +
                              std::to_string(trade.price) + " x " +
                              std::to_string(trade.qty);
        }
    }
}

void process_events(LiveState& state,
                    const std::vector<TradeEvent>& trades,
                    const std::vector<TickEvent>& ticks,
                    const std::vector<InputReplyEvent>& replies) {
    for (const TickEvent& event : ticks) {
        state.ticks.push_back(from_tick_event(event));
        if (state.ticks.size() >= 2) {
            add_ghosts(state, &state.ticks[state.ticks.size() - 2],
                       &state.ticks.back());
        }
    }
    for (const TradeEvent& trade : trades) {
        state.recent_trades.push_back(trade);
        if (state.recent_trades.size() > 64) state.recent_trades.pop_front();
    }

    state.checker.update(trades, replies);
    update_user_from_events(state, trades, replies);
}

bool engine_idle(const LiveState& state) {
    return state.engine.op_queue.used() == 0 &&
           state.engine.mop_queue.mop_queue.empty() &&
           state.engine.uop_queue.uop_queue.empty();
}

void run_comb(LiveState& state, std::vector<OPcontext> contexts) {
    global_phase = Phase::Prepare;
    state.feed.prepare();
    state.engine.prepare();

    global_phase = Phase::Comb;
    for (OPcontext& ctx : contexts) {
        ctx = state.checker.check(ctx);
    }
    auto [trades, ticks, replies] =
        state.engine.comb(contexts.size(), contexts);

    global_phase = Phase::Commit;
    state.feed.commit();
    state.engine.commit();

    process_events(state, trades, ticks, replies);
}

// engine_top is a one-OP-per-tick pipeline.  The first comb allocates the
// newly submitted OP; a following empty comb issues/commits it.  Drain until
// the OP/mOP/uOP queues are empty so user actions have an immediate effect.
void run_engine(LiveState& state, std::vector<OPcontext> contexts) {
    run_comb(state, std::move(contexts));
    while (!engine_idle(state)) {
        run_comb(state, {});
    }
}

void submit_one(LiveState& state, OPcontext context) {
    run_engine(state, {std::move(context)});
}

bool submit_next_agent_order(LiveState& state) {
    if (state.max_feed != 0 && state.fed >= state.max_feed) {
        state.flow_done = true;
        return false;
    }
    if (state.feed.get_valid_num() == 0) {
        state.flow_done = true;
        return false;
    }

    global_phase = Phase::Prepare;
    state.feed.prepare();
    global_phase = Phase::Comb;
    std::vector<OPcontext> contexts = state.feed.issue(1);
    global_phase = Phase::Commit;
    state.feed.commit();
    if (contexts.empty()) {
        return false;
    }
    for (OPcontext& ctx : contexts) {
        ctx.Seq = state.next_seq++;
    }

    run_engine(state, std::move(contexts));
    ++state.fed;
    return true;
}

void advance_live(LiveState& state, std::size_t count) {
    for (std::size_t i = 0; i < count; ++i) {
        if (!submit_next_agent_order(state)) {
            set_playing(state, false);
            break;
        }
    }
}

bool parse_u64(const std::string& text, std::uint64_t& value) {
    if (text.empty()) return false;
    std::size_t consumed = 0;
    try {
        value = std::stoull(text, &consumed, 10);
    } catch (const std::exception&) {
        return false;
    }
    return consumed == text.size();
}

void submit_user_order(LiveState& state) {
    std::uint64_t price = 0;
    std::uint64_t qty = 0;
    if (!parse_u64(state.qty_buf, qty) || qty == 0 || qty > Qty_max) {
        state.user_msg = "invalid qty";
        return;
    }

    const Side_t side = state.side_index == 0 ? Side_t::Buy : Side_t::Sell;
    const OPKind kind =
        state.type_index == 0 ? OPKind::Limit : OPKind::Market;
    if (kind == OPKind::Limit) {
        if (!parse_u64(state.price_buf, price) || price == 0 ||
            price > Price_max) {
            state.user_msg = "invalid price";
            return;
        }
    } else {
        // The Checker reserves cash using Price.  Using Price_max for a market
        // buy would reject the user's finite-cash account, so use a realistic
        // sweep cap instead.
        price = side == Side_t::Buy ? state.market_cap : Price_min;
    }

    const ClientOrderId_t id = state.next_user_client++;
    OPcontext context{};
    context.kind = kind;
    context.Seq = state.next_seq++;
    context.ContractId = 1;
    context.AccountId = state.user_id;
    context.ClientOrderId = id;
    context.Side = side;
    context.Price = static_cast<Price_t>(price);
    context.qty = static_cast<Qty_t>(qty);
    context.reject_reason = OPIssue::Default;
    context.reject_detail = 0;

    state.pending_user[id] = UserOrder{
        id, kind, side, context.Price, context.qty};
    state.user_msg = "submitted " + std::string(kind == OPKind::Limit
                                                   ? "limit "
                                                   : "market ") +
                     std::to_string(id);
    submit_one(state, context);
}

void submit_user_cancel(LiveState& state) {
    std::uint64_t id = 0;
    if (!parse_u64(state.cancel_buf, id) || id == 0) {
        state.user_msg = "invalid cancel id";
        return;
    }

    OPcontext context{};
    context.kind = OPKind::Cancel;
    context.Seq = state.next_seq++;
    context.ContractId = 1;
    context.AccountId = state.user_id;
    context.ClientOrderId = static_cast<ClientOrderId_t>(id);
    context.Side = Side_t::Buy;
    context.Price = 0;
    context.qty = 0;
    context.reject_reason = OPIssue::Default;
    context.reject_detail = 0;

    state.user_msg = "cancel request " + std::to_string(id);
    submit_one(state, context);
}

std::string account_number(std::uint64_t v) {
    return std::to_string(v);
}

const AccountState* user_account(const LiveState& state) {
    const auto it = state.checker.states.find(state.user_id);
    return it == state.checker.states.end() ? nullptr : &it->second;
}

Element header_bar(const LiveState& state) {
    const viz::Tick* tick = current_tick(state);
    const std::string seq =
        tick == nullptr ? "-" : std::to_string(tick->seq);
    return hbox({
               text(" OoOobookCPP ") | bold | color(Color::CyanLight),
               text("LIVE") | bold,
               separator(),
               text("orders " + std::to_string(state.fed) + "/" +
                    std::to_string(state.total_orders)) |
                   dim,
               filler(),
               text("seq " + seq),
               text("  user " + account_number(state.user_id)) | dim,
               text("  " + std::string(state.playing ? "PLAY" : "PAUSE")) |
                   color(state.playing ? Color::GreenLight
                                       : Color::YellowLight),
               text("  TPS " + std::to_string(state.tps)),
           }) |
           bold;
}

Element chart_panel(const LiveState& state) {
    auto graph_fn = [&state](int width, int height) {
        std::vector<int> output(static_cast<std::size_t>(std::max(0, width)),
                                0);
        if (width <= 0 || height <= 0 || state.ticks.empty()) return output;

        std::vector<double> values;
        values.reserve(state.ticks.size());
        double last_valid = 0.0;
        for (const viz::Tick& tick : state.ticks) {
            double mid = 0.0;
            if (tick.bid_price[0] != 0 && tick.ask_price[0] != 0) {
                mid = 0.5 * (static_cast<double>(tick.bid_price[0]) +
                             static_cast<double>(tick.ask_price[0]));
            } else if (tick.last_price != 0) {
                mid = static_cast<double>(tick.last_price);
            }
            if (mid > 0.0) last_valid = mid;
            if (last_valid > 0.0) values.push_back(last_valid);
        }
        if (values.empty()) return output;

        const std::size_t visible =
            std::min<std::size_t>(values.size(),
                                  static_cast<std::size_t>(width) *
                                      static_cast<std::size_t>(kChartTimeScale));
        const std::size_t begin = values.size() - visible;
        const double min_value =
            *std::min_element(values.begin() + static_cast<std::ptrdiff_t>(begin),
                              values.end());
        const double max_value =
            *std::max_element(values.begin() + static_cast<std::ptrdiff_t>(begin),
                              values.end());
        const double span = std::max(1e-9, max_value - min_value);
        const double mid = 0.5 * (min_value + max_value);
        const double half_span = 0.5 * span * kChartRangeScale;
        const double chart_min = mid - half_span;
        const double chart_span = std::max(1e-9, 2.0 * half_span);

        for (int x = 0; x < width; ++x) {
            const double t = width == 1
                                 ? 1.0
                                 : static_cast<double>(x) /
                                       static_cast<double>(width - 1);
            const std::size_t index =
                begin + static_cast<std::size_t>(
                            std::llround(t * static_cast<double>(visible - 1)));
            const double normalized = (values[index] - chart_min) / chart_span;
            const int y = 1 + static_cast<int>(
                                  normalized * static_cast<double>(
                                                   std::max(1, height - 3)));
            output[static_cast<std::size_t>(x)] =
                std::clamp(y, 0, height - 1);
        }
        return output;
    };

    Elements trade_line;
    const std::size_t shown = state.recent_trades.size();
    const std::size_t begin = shown > kRecentTrades ? shown - kRecentTrades : 0;
    for (std::size_t i = begin; i < shown; ++i) {
        const TradeEvent& trade = state.recent_trades[i];
        const bool buy = trade.taker_side == Side_t::Buy;
        trade_line.push_back(text(buy ? " B " : " S ") |
                             color(buy ? Color::GreenLight
                                       : Color::RedLight));
        trade_line.push_back(text(std::to_string(trade.price) + "x" +
                                  std::to_string(trade.qty) + "  ") |
                             dim);
    }
    if (trade_line.empty()) {
        trade_line.push_back(text("waiting for the first trade") | dim);
    }

    const viz::Tick* tick = current_tick(state);
    const std::string last =
        tick == nullptr ? std::string("-")
                        : std::to_string(tick->last_price) + " x " +
                              std::to_string(tick->last_qty);
    viz::Price mid_price = 0;
    if (tick != nullptr && tick->bid_price[0] != 0 &&
        tick->ask_price[0] != 0) {
        mid_price = static_cast<viz::Price>(std::llround(
            0.5 * (static_cast<double>(tick->bid_price[0]) +
                   static_cast<double>(tick->ask_price[0]))));
    }

    return window(
        text("MARKET  mid / last"),
        vbox({
            hbox({
                text("mid " + format_price(mid_price)) |
                    color(Color::CyanLight),
                filler(),
                text("last " + last) | dim,
            }),
            separator(),
            graph(graph_fn) | flex | color(Color::CyanLight),
            separator(),
            hbox({text("trades:") | dim, hbox(trade_line) | flex}),
        }));
}

constexpr int kBookSideWidth = 24;
constexpr int kBookPriceWidth = 7;
constexpr int kBookQtyWidth = 8;

int qty_cells(viz::QtySum qty, viz::QtySum max_qty) {
    if (qty == 0 || max_qty == 0) return 0;
    const double ratio = static_cast<double>(qty) /
                         static_cast<double>(max_qty);
    const int cells = static_cast<int>(std::ceil(ratio * kBookSideWidth));
    return std::clamp(cells, 1, kBookSideWidth);
}

std::string block_cells(int count) {
    std::string text;
    text.reserve(static_cast<std::size_t>(count) * 3);
    for (int i = 0; i < count; ++i) text += "█";
    return text;
}

std::string blank_cells(int count) {
    return std::string(static_cast<std::size_t>(std::max(0, count)), ' ');
}

std::string book_label(viz::Price price, viz::QtySum qty) {
    return pad_left(format_price(price), kBookPriceWidth) + " " +
           pad_left(std::to_string(qty), kBookQtyWidth);
}

Element book_row(const LiveState& state, const viz::Tick* tick, bool bid,
                 int level, viz::QtySum max_qty) {
    const viz::Price price = level_price(tick, bid, level);
    const viz::QtySum qty = level_qty(tick, bid, level);
    const std::string label = book_label(price, qty);

    const int current_cells = qty_cells(qty, max_qty);
    int ghost_cells = qty_cells(ghost_qty(state, bid, price), max_qty);
    ghost_cells = static_cast<int>(
        std::ceil(static_cast<double>(ghost_cells) *
                  ghost_fraction(state, bid, price)));
    ghost_cells = std::clamp(ghost_cells, 0, kBookSideWidth - current_cells);
    const int blanks = kBookSideWidth - current_cells - ghost_cells;

    Elements segments;
    const Color side_color = bid ? Color::GreenLight : Color::RedLight;
    const auto add_blocks = [&](int count, Color cell_color) {
        if (count > 0) {
            segments.push_back(text(block_cells(count)) | color(cell_color));
        }
    };
    const auto add_blanks = [&](int count) {
        if (count > 0) segments.push_back(text(blank_cells(count)));
    };

    if (bid) {
        add_blocks(current_cells, side_color);
        add_blocks(ghost_cells, Color::YellowLight);
        add_blanks(blanks);
    } else {
        add_blanks(blanks);
        add_blocks(ghost_cells, Color::YellowLight);
        add_blocks(current_cells, side_color);
    }

    Element label_element = text(label);
    if (qty > 0) {
        label_element = label_element | color(side_color);
    } else {
        label_element = label_element | dim;
    }

    const Element bar_element =
        hbox(std::move(segments)) | size(WIDTH, EQUAL, kBookSideWidth);
    const Element axis = text(bid ? "├" : "┤") | color(Color::GrayDark);

    if (bid) {
        return hbox({label_element | size(WIDTH, EQUAL, kBookSideWidth) |
                         align_right,
                     axis, bar_element});
    }
    return hbox({bar_element, axis,
                 label_element | size(WIDTH, EQUAL, kBookSideWidth)});
}

Element book_panel(const LiveState& state) {
    const viz::Tick* tick = current_tick(state);
    const viz::Price bid = tick == nullptr ? 0 : tick->bid_price[0];
    const viz::Price ask = tick == nullptr ? 0 : tick->ask_price[0];
    const std::string spread =
        (bid != 0 && ask != 0)
            ? std::to_string(static_cast<std::int64_t>(ask) -
                             static_cast<std::int64_t>(bid))
            : std::string("-");
    const std::string mid =
        (bid != 0 && ask != 0)
            ? std::to_string((static_cast<std::uint64_t>(bid) + ask) / 2)
            : std::string("-");

    viz::QtySum max_qty = 1;
    if (tick != nullptr) {
        for (int level = 1; level <= kDepth; ++level) {
            max_qty = std::max(max_qty, level_qty(tick, true, level));
            max_qty = std::max(max_qty, level_qty(tick, false, level));
        }
    }

    Elements rows;
    for (int level = kDepth; level >= 1; --level) {
        rows.push_back(book_row(state, tick, false, level, max_qty));
    }
    rows.push_back(text("─────  spread " + spread + "  mid " + mid +
                        "  ─────") |
                   center | color(Color::GrayDark));
    for (int level = 1; level <= kDepth; ++level) {
        rows.push_back(book_row(state, tick, true, level, max_qty));
    }

    return window(text("DEPTH  SELL ↑ / BUY ↓"),
                  vbox(std::move(rows))) |
           size(WIDTH, EQUAL, 52);
}

std::string user_orders_text(const LiveState& state) {
    if (state.user_orders.empty()) return "none";
    std::string out;
    std::size_t count = 0;
    for (const auto& [id, order] : state.user_orders) {
        if (count++ == 5) break;
        out += std::to_string(id);
        out += order.side == Side_t::Buy ? " B " : " S ";
        out += std::to_string(order.price);
        out += " x ";
        out += std::to_string(order.qty);
        out += "  ";
    }
    return out;
}

Element user_panel(const LiveState& state, const Component& side,
                   const Component& type, const Component& price,
                   const Component& qty, const Component& submit,
                   const Component& cancel_id, const Component& cancel) {
    const AccountState* account = user_account(state);
    const std::uint64_t cash =
        account == nullptr ? 0 : account->cash.value_or(0);
    const std::uint64_t cash_locked =
        account == nullptr ? 0 : account->cash_locked;
    const std::uint64_t base =
        account == nullptr ? 0 : account->base.value_or(0);
    const std::uint64_t base_locked =
        account == nullptr ? 0 : account->base_locked;
    const std::uint64_t limit =
        account == nullptr ? 0 : account->position_limit.value_or(0);

    return window(
        text("USER  id " + std::to_string(state.user_id)),
        vbox({
            hbox({
                text("cash " + std::to_string(cash)) | color(Color::GreenLight),
                filler(),
                text("locked " + std::to_string(cash_locked)) | dim,
            }),
            hbox({
                text("base " + std::to_string(base)) | color(Color::CyanLight),
                filler(),
                text("locked " + std::to_string(base_locked)) | dim,
            }),
            hbox({
                text("position limit " + (limit == 0 ? std::string("inf")
                                                     : std::to_string(limit))) |
                    dim,
                filler(),
                text("open " + user_orders_text(state)) | dim,
            }),
            hbox({
                text(state.last_fill.empty() ? std::string("no fill")
                                             : state.last_fill) |
                    dim,
                filler(),
                text(state.user_msg) | dim,
            }),
            separator(),
            hbox({
                text("side ") | dim,
                side->Render(),
                text("   type ") | dim,
                type->Render(),
            }),
            hbox({
                text("px ") | dim,
                price->Render() | flex,
                text("  qty ") | dim,
                qty->Render() | flex,
            }),
            hbox({
                submit->Render(),
                filler(),
                text("cancel ") | dim,
                cancel_id->Render() | flex,
                cancel->Render(),
            }),
        }));
}

Element controls_panel(const LiveState& state, const Component& controls) {
    const float progress =
        state.total_orders == 0
            ? 0.0F
            : static_cast<float>(state.fed) /
                  static_cast<float>(state.total_orders);
    return window(
        text("CONTROLS"),
        vbox({
            controls->Render(),
            separator(),
            gauge(progress) | color(Color::CyanLight),
            hbox({
                text(state.flow_done ? "FLOW END"
                                     : (state.playing ? "PLAYING" : "PAUSED")) |
                    color(state.flow_done
                              ? Color::YellowLight
                              : (state.playing ? Color::GreenLight
                                               : Color::YellowLight)),
                filler(),
                text("TPS " + std::to_string(state.tps)) | dim,
            }),
            hbox({text("SPACE play  s step  q quit") | dim}),
        }));
}

void print_usage(const char* program) {
    std::cout << "usage: " << program
              << " --orders orders_v0.csv [--tps N] [--max-orders N]\n"
                 "       [--user-id ID] [--cash N] [--base N] [--limit N] [--market-cap N]\n";
}

}  // namespace

int main(int argc, char** argv) {
    std::string orders_path = "build/orders_v0.csv";
    std::size_t max_orders = 0;
    std::uint64_t user_id = 9'000'000;
    std::uint64_t user_cash = 1'000'000;
    std::uint64_t user_base = 100;
    std::uint64_t user_limit = 200;
    std::uint64_t market_cap = 20000;
    int tps = 10;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto next = [&](const char* name) -> std::string {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "missing value for %s\n", name);
                std::exit(2);
            }
            return argv[++i];
        };
        if (arg == "--orders") {
            orders_path = next("--orders");
        } else if (arg == "--max-orders") {
            max_orders = static_cast<std::size_t>(
                std::stoull(next("--max-orders")));
        } else if (arg == "--tps") {
            tps = std::max(1, std::min(200, std::atoi(next("--tps").c_str())));
        } else if (arg == "--user-id") {
            user_id = std::stoull(next("--user-id"));
        } else if (arg == "--cash") {
            user_cash = std::stoull(next("--cash"));
        } else if (arg == "--base") {
            user_base = std::stoull(next("--base"));
        } else if (arg == "--limit") {
            user_limit = std::stoull(next("--limit"));
        } else if (arg == "--market-cap") {
            market_cap = std::stoull(next("--market-cap"));
        } else if (arg == "--help" || arg == "-h") {
            print_usage(argv[0]);
            return 0;
        } else {
            std::cerr << "unknown argument: " << arg << "\n";
            print_usage(argv[0]);
            return 2;
        }
    }

    LiveState state(orders_path);
    state.user_id = user_id;
    state.max_feed = max_orders;
    state.tps = tps;
    state.market_cap = static_cast<Price_t>(
        std::min<std::uint64_t>(market_cap, Price_max));

    try {
        state.feed.reset();
    } catch (const std::exception& error) {
        std::cerr << "live: " << error.what() << "\n";
        return 1;
    }
    state.total_orders = state.feed.instructions.size();
    if (state.max_feed != 0) {
        state.total_orders = std::min(state.total_orders, state.max_feed);
    }

    std::unordered_map<AccountId_t, AccountState> initial;
    for (const OPcontext& ctx : state.feed.instructions) {
        initial.emplace(ctx.AccountId, AccountState{});
    }
    AccountState user_state;
    user_state.cash = user_cash;
    user_state.base = user_base;
    user_state.position_limit = user_limit;
    initial[state.user_id] = user_state;

    state.engine.reset();
    state.checker.reset(initial, 0.0);

    auto screen = App::Fullscreen();
    screen.ForceHandleCtrlC(true);

    std::vector<std::string> side_names = {"BUY", "SELL"};
    std::vector<std::string> type_names = {"LIMIT", "MARKET"};
    auto side = Toggle(side_names, &state.side_index);
    auto type = Toggle(type_names, &state.type_index);
    auto price = Input(&state.price_buf, "price");
    auto qty = Input(&state.qty_buf, "qty");
    auto submit = Button("SUBMIT", [&] { submit_user_order(state); },
                         ButtonOption::Ascii());
    auto cancel_id = Input(&state.cancel_buf, "id");
    auto cancel = Button("CANCEL", [&] { submit_user_cancel(state); },
                         ButtonOption::Ascii());

    int user_focus = 2;  // start on SUBMIT; mouse or Tab reaches the fields
    auto user_form = Container::Vertical({
        Container::Horizontal({side, type}),
        Container::Horizontal({price, qty}),
        submit,
        Container::Horizontal({cancel_id, cancel}),
    }, &user_focus);

    auto back = Button("STEP", [&] {
        if (!state.flow_done) {
            set_playing(state, false);
            advance_live(state, 1);
        }
    }, ButtonOption::Ascii());
    auto play = Button(&state.play_label, [&] {
        if (state.flow_done) {
            state.flow_done = false;
        }
        set_playing(state, !state.playing);
    }, ButtonOption::Ascii());
    auto speed = Slider("TPS", &state.tps, 1, 200, 1);
    auto control_row = Container::Horizontal({back, play});
    auto controls = Container::Vertical({control_row, speed});
    auto all = Container::Vertical({user_form, controls});

    auto root = Renderer(all, [&] {
        return vbox({
                   header_bar(state),
                   separator(),
                   hbox({chart_panel(state) | flex, text("  "),
                         book_panel(state)}) |
                       flex,
                   separator(),
                   hbox({user_panel(state, side, type, price, qty, submit, cancel_id, cancel) | flex, text("  "),
                         controls_panel(state, controls) |
                             size(WIDTH, EQUAL, 52)}) |
                       size(HEIGHT, EQUAL, 14),
               }) |
               flex;
    });

    auto root_with_events = CatchEvent(root, [&](Event event) {
        if (event == Event::Custom) {
            const auto now = std::chrono::steady_clock::now();
            const double delta =
                std::chrono::duration<double>(now - state.last_tick).count();
            state.last_tick = now;
            if (state.playing && !state.flow_done) {
                const double bounded_delta = std::min(delta, 0.25);
                state.accumulator +=
                    bounded_delta * static_cast<double>(state.tps);
                const std::size_t steps =
                    static_cast<std::size_t>(state.accumulator);
                if (steps > 0) {
                    state.accumulator -= static_cast<double>(steps);
                    advance_live(state, steps);
                }
            }
            prune_ghosts(state, now);
            return true;
        }
        if (event == Event::Escape) {
            screen.Exit();
            return true;
        }
        return false;
    });

    std::atomic<bool> stop_timer{false};
    std::thread timer([&] {
        while (!stop_timer.load(std::memory_order_relaxed)) {
            std::this_thread::sleep_for(kRenderInterval);
            screen.PostEvent(Event::Custom);
        }
    });

    screen.Loop(root_with_events);

    stop_timer.store(true, std::memory_order_relaxed);
    timer.join();
    return 0;
}
