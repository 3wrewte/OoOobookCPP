#include "viz/replay.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <initializer_list>
#include <sstream>
#include <stdexcept>
#include <unordered_map>

namespace viz {
namespace {

std::string trim(std::string s) {
    std::size_t begin = 0;
    std::size_t end = s.size();
    while (begin < end &&
           std::isspace(static_cast<unsigned char>(s[begin])) != 0) {
        ++begin;
    }
    while (end > begin &&
           std::isspace(static_cast<unsigned char>(s[end - 1])) != 0) {
        --end;
    }
    return s.substr(begin, end - begin);
}

std::string lower_ascii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::vector<std::string> split_csv(const std::string& line) {
    std::vector<std::string> fields;
    std::string field;
    bool quoted = false;
    for (std::size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (quoted) {
            if (c == '"') {
                if (i + 1 < line.size() && line[i + 1] == '"') {
                    field.push_back('"');
                    ++i;
                } else {
                    quoted = false;
                }
            } else {
                field.push_back(c);
            }
        } else if (c == '"') {
            quoted = true;
        } else if (c == ',') {
            fields.push_back(trim(field));
            field.clear();
        } else if (c != '\r') {
            field.push_back(c);
        }
    }
    fields.push_back(trim(field));
    return fields;
}

std::uint64_t parse_u64(const std::string& text, const char* what,
                        const std::string& path, std::size_t line_no) {
    if (text.empty()) {
        throw std::runtime_error(path + ": line " + std::to_string(line_no) +
                                 ": missing " + what);
    }
    std::size_t consumed = 0;
    unsigned long long value = 0;
    try {
        value = std::stoull(text, &consumed, 10);
    } catch (const std::exception&) {
        throw std::runtime_error(path + ": line " + std::to_string(line_no) +
                                 ": invalid " + what + " '" + text + "'");
    }
    if (consumed != text.size()) {
        throw std::runtime_error(path + ": line " + std::to_string(line_no) +
                                 ": invalid " + what + " '" + text + "'");
    }
    return static_cast<std::uint64_t>(value);
}

using Columns = std::unordered_map<std::string, std::size_t>;

Columns parse_header(const std::vector<std::string>& fields) {
    Columns columns;
    for (std::size_t i = 0; i < fields.size(); ++i) {
        columns[lower_ascii(trim(fields[i]))] = i;
    }
    return columns;
}

std::size_t find_column(const Columns& columns,
                        std::initializer_list<const char*> names,
                        const std::string& path) {
    for (const char* name : names) {
        const auto it = columns.find(name);
        if (it != columns.end()) {
            return it->second;
        }
    }
    std::string wanted;
    for (const char* name : names) {
        if (!wanted.empty()) {
            wanted += "/";
        }
        wanted += name;
    }
    throw std::runtime_error(path + ": missing required column '" + wanted + "'");
}

std::optional<std::size_t> find_column_optional(
    const Columns& columns, const std::vector<std::string>& names) {
    for (const std::string& name : names) {
        const auto it = columns.find(lower_ascii(name));
        if (it != columns.end()) {
            return it->second;
        }
    }
    return std::nullopt;
}

std::string field_at(const std::vector<std::string>& fields, std::size_t index) {
    return index < fields.size() ? fields[index] : std::string();
}

std::vector<Tick> load_ticks(const std::string& path) {
    std::ifstream in(path);
    if (!in.is_open()) {
        throw std::runtime_error("cannot open ticks file '" + path + "'");
    }

    std::string line;
    if (!std::getline(in, line)) {
        return {};
    }

    const Columns columns = parse_header(split_csv(line));
    const std::size_t seq_col = find_column(columns, {"seq"}, path);
    const std::size_t last_price_col =
        find_column(columns, {"last_price", "last_px"}, path);
    const std::size_t last_qty_col =
        find_column(columns, {"last_qty", "last_size"}, path);
    const std::size_t trade_count_col =
        find_column(columns, {"trade_count", "trades"}, path);
    const std::size_t volume_col =
        find_column(columns, {"volume", "total_volume"}, path);

    // Support both the new per-level column names (bid5, bid_qty5, ...,
    // ask1, ask_qty1, ...) and the old BBO-only names (bid_price, bid_qty,
    // ...), so old recordings remain replayable.
    std::array<std::optional<std::size_t>, SNAPSHOT_LEVELS> bid_price_cols;
    std::array<std::optional<std::size_t>, SNAPSHOT_LEVELS> bid_qty_cols;
    std::array<std::optional<std::size_t>, SNAPSHOT_LEVELS> ask_price_cols;
    std::array<std::optional<std::size_t>, SNAPSHOT_LEVELS> ask_qty_cols;
    for (std::size_t level = 1; level <= SNAPSHOT_LEVELS; ++level) {
        const std::string suffix = std::to_string(level);
        std::vector<std::string> bid_names = {
            "bid" + suffix, "bid_price" + suffix, "bid_px" + suffix};
        std::vector<std::string> bid_qty_names = {
            "bid_qty" + suffix, "bid_size" + suffix, "bid_volume" + suffix};
        std::vector<std::string> ask_names = {
            "ask" + suffix, "ask_price" + suffix, "ask_px" + suffix};
        std::vector<std::string> ask_qty_names = {
            "ask_qty" + suffix, "ask_size" + suffix, "ask_volume" + suffix};
        if (level == 1) {
            bid_names.insert(bid_names.end(), {"bid_price", "bid_px", "bid"});
            bid_qty_names.insert(bid_qty_names.end(),
                                 {"bid_qty", "bid_size"});
            ask_names.insert(ask_names.end(), {"ask_price", "ask_px", "ask"});
            ask_qty_names.insert(ask_qty_names.end(),
                                 {"ask_qty", "ask_size"});
        }
        bid_price_cols[level - 1] = find_column_optional(columns, bid_names);
        bid_qty_cols[level - 1] = find_column_optional(columns, bid_qty_names);
        ask_price_cols[level - 1] = find_column_optional(columns, ask_names);
        ask_qty_cols[level - 1] = find_column_optional(columns, ask_qty_names);
    }
    if (!bid_price_cols[0].has_value() || !ask_price_cols[0].has_value()) {
        throw std::runtime_error(
            path + ": missing required bid1/ask1 price columns");
    }

    std::vector<Tick> ticks;
    std::size_t line_no = 1;
    while (std::getline(in, line)) {
        ++line_no;
        if (trim(line).empty()) {
            continue;
        }
        const auto fields = split_csv(line);
        Tick tick;
        tick.seq = parse_u64(field_at(fields, seq_col), "seq", path, line_no);

        for (std::size_t level = 0; level < SNAPSHOT_LEVELS; ++level) {
            if (bid_price_cols[level].has_value()) {
                tick.bid_price[level] = static_cast<Price>(parse_u64(
                    field_at(fields, *bid_price_cols[level]),
                    "bid_price", path, line_no));
            }
            if (bid_qty_cols[level].has_value()) {
                tick.bid_qty[level] = parse_u64(
                    field_at(fields, *bid_qty_cols[level]), "bid_qty", path,
                    line_no);
            }
            if (ask_price_cols[level].has_value()) {
                tick.ask_price[level] = static_cast<Price>(parse_u64(
                    field_at(fields, *ask_price_cols[level]),
                    "ask_price", path, line_no));
            }
            if (ask_qty_cols[level].has_value()) {
                tick.ask_qty[level] = parse_u64(
                    field_at(fields, *ask_qty_cols[level]), "ask_qty", path,
                    line_no);
            }
        }

        tick.last_price = static_cast<Price>(
            parse_u64(field_at(fields, last_price_col), "last_price", path,
                      line_no));
        tick.last_qty = static_cast<Qty>(
            parse_u64(field_at(fields, last_qty_col), "last_qty", path,
                      line_no));
        tick.trade_count = parse_u64(field_at(fields, trade_count_col),
                                     "trade_count", path, line_no);
        tick.total_volume = parse_u64(field_at(fields, volume_col), "volume",
                                      path, line_no);
        ticks.push_back(tick);
    }
    return ticks;
}

std::vector<Trade> load_trades(const std::string& path) {
    std::ifstream in(path);
    if (!in.is_open()) {
        throw std::runtime_error("cannot open trades file '" + path + "'");
    }

    std::string line;
    if (!std::getline(in, line)) {
        return {};
    }

    const Columns columns = parse_header(split_csv(line));
    const std::size_t seq_col = find_column(columns, {"seq"}, path);
    const std::size_t trade_idx_col =
        find_column(columns, {"trade_idx", "trade_index"}, path);
    const std::size_t taker_col =
        find_column(columns, {"taker_order_id", "taker_id"}, path);
    const std::size_t maker_col =
        find_column(columns, {"maker_order_id", "maker_id"}, path);
    const std::size_t side_col =
        find_column(columns, {"taker_side", "side"}, path);
    const std::size_t price_col =
        find_column(columns, {"price", "px"}, path);
    const std::size_t qty_col = find_column(columns, {"qty", "quantity"}, path);

    std::vector<Trade> trades;
    std::size_t line_no = 1;
    while (std::getline(in, line)) {
        ++line_no;
        if (trim(line).empty()) {
            continue;
        }
        const auto fields = split_csv(line);
        Trade trade;
        trade.seq = parse_u64(field_at(fields, seq_col), "seq", path, line_no);
        trade.trade_idx = parse_u64(field_at(fields, trade_idx_col),
                                    "trade_idx", path, line_no);
        trade.taker_order_id = parse_u64(field_at(fields, taker_col),
                                         "taker_order_id", path, line_no);
        trade.maker_order_id = parse_u64(field_at(fields, maker_col),
                                         "maker_order_id", path, line_no);
        const std::string side = trim(field_at(fields, side_col));
        if (side.empty()) {
            throw std::runtime_error(path + ": line " + std::to_string(line_no) +
                                     ": missing taker_side");
        }
        trade.taker_side = static_cast<char>(
            std::toupper(static_cast<unsigned char>(side.front())));
        trade.price = static_cast<Price>(
            parse_u64(field_at(fields, price_col), "price", path, line_no));
        trade.qty = static_cast<Qty>(
            parse_u64(field_at(fields, qty_col), "qty", path, line_no));
        trades.push_back(trade);
    }
    return trades;
}

}  // namespace

void ReplayData::build_index() {
    tick_index_for_trade_.assign(trades.size(), 0);
    std::size_t tick_index = 0;
    for (std::size_t i = 0; i < trades.size(); ++i) {
        while (tick_index + 1 < ticks.size() &&
               ticks[tick_index + 1].seq <= trades[i].seq) {
            ++tick_index;
        }
        tick_index_for_trade_[i] = tick_index;
    }
}

std::size_t ReplayData::frame_count() const {
    return trades.empty() ? 1 : trades.size() + 1;
}

std::size_t ReplayData::tick_index_for_frame(std::size_t frame) const {
    if (ticks.empty()) {
        return 0;
    }
    if (trades.empty()) {
        return ticks.size() - 1;
    }
    if (frame == 0) {
        return 0;
    }
    const std::size_t trade_index = std::min(frame, trades.size()) - 1;
    return tick_index_for_trade_[trade_index];
}

const Tick* ReplayData::tick_at_frame(std::size_t frame) const {
    if (ticks.empty()) {
        return nullptr;
    }
    return &ticks[tick_index_for_frame(frame)];
}

const Trade* ReplayData::trade_at_frame(std::size_t frame) const {
    if (frame == 0 || trades.empty()) {
        return nullptr;
    }
    const std::size_t trade_index = std::min(frame, trades.size()) - 1;
    return &trades[trade_index];
}

ReplayData load_replay(const std::string& ticks_path,
                       const std::string& trades_path) {
    ReplayData data;
    data.ticks = load_ticks(ticks_path);
    data.trades = load_trades(trades_path);
    data.build_index();
    return data;
}

}  // namespace viz
