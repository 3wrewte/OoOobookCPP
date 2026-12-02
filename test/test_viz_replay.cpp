#include <doctest/doctest.h>

#include <cstdio>
#include <fstream>
#include <string>

#include "viz/replay.hpp"

namespace {

void write_file(const std::string& path, const std::string& contents) {
    std::ofstream out(path);
    REQUIRE(out.is_open());
    out << contents;
}

}  // namespace

TEST_CASE("replay maps each trade frame to the last tick at or before its seq") {
    viz::ReplayData data;
    data.ticks.push_back(viz::Tick{.seq = 1});
    data.ticks.push_back(viz::Tick{.seq = 5});
    data.ticks.push_back(viz::Tick{.seq = 9});
    data.trades.push_back(viz::Trade{.seq = 2});
    data.trades.push_back(viz::Trade{.seq = 5});
    data.trades.push_back(viz::Trade{.seq = 8});
    data.build_index();

    REQUIRE(data.frame_count() == 4);
    CHECK(data.tick_index_for_frame(0) == 0);
    CHECK(data.tick_index_for_frame(1) == 0);  // seq 2 -> tick 1
    CHECK(data.tick_index_for_frame(2) == 1);  // seq 5 -> tick 5
    CHECK(data.tick_index_for_frame(3) == 1);  // seq 8 -> tick 5
    REQUIRE(data.tick_at_frame(2) != nullptr);
    CHECK(data.tick_at_frame(2)->seq == 5);
    CHECK(data.trade_at_frame(3)->seq == 8);
}

TEST_CASE("replay with no trades shows the final tick") {
    viz::ReplayData data;
    data.ticks.push_back(viz::Tick{.seq = 1});
    data.ticks.push_back(viz::Tick{.seq = 7});
    data.build_index();

    CHECK(data.frame_count() == 1);
    REQUIRE(data.tick_at_frame(0) != nullptr);
    CHECK(data.tick_at_frame(0)->seq == 7);
    CHECK(data.trade_at_frame(0) == nullptr);
}

TEST_CASE("replay loader parses multi-level tick and trade CSV streams") {
    const std::string ticks_path = "build/viz_replay_ticks.csv";
    const std::string trades_path = "build/viz_replay_trades.csv";
    write_file(ticks_path,
               "seq,bid5,bid_qty5,bid4,bid_qty4,bid3,bid_qty3,bid2,bid_qty2,"
               "bid1,bid_qty1,ask1,ask_qty1,ask2,ask_qty2,ask3,ask_qty3,"
               "ask4,ask_qty4,ask5,ask_qty5,last_price,last_qty,trade_count,"
               "volume\n"
               "1,0,0,0,0,99,3,100,4,101,5,102,7,103,8,0,0,0,0,0,0,0,0,0,0\n"
               "2,0,0,0,0,99,3,100,4,101,5,102,2,103,8,0,0,0,0,0,0,101,5,1,5\n");
    write_file(trades_path,
               "seq,trade_idx,taker_order_id,maker_order_id,taker_side,price,"
               "qty\n"
               "2,1,2,1,B,102,5\n");

    const viz::ReplayData data = viz::load_replay(ticks_path, trades_path);
    REQUIRE(data.ticks.size() == 2);
    REQUIRE(data.trades.size() == 1);
    CHECK(data.ticks[1].bid_price[0] == 101);
    CHECK(data.ticks[1].bid_qty[0] == 5);
    CHECK(data.ticks[1].bid_price[1] == 100);
    CHECK(data.ticks[1].bid_qty[1] == 4);
    CHECK(data.ticks[1].bid_price[2] == 99);
    CHECK(data.ticks[1].ask_price[0] == 102);
    CHECK(data.ticks[1].ask_qty[0] == 2);
    CHECK(data.ticks[1].ask_price[1] == 103);
    CHECK(data.ticks[1].ask_qty[1] == 8);
    CHECK(data.ticks[1].ask_qty[2] == 0);
    CHECK(data.trades[0].taker_side == 'B');
    CHECK(data.frame_count() == 2);
    CHECK(data.tick_index_for_frame(1) == 1);

    std::remove(ticks_path.c_str());
    std::remove(trades_path.c_str());
}

TEST_CASE("replay loader still accepts the old BBO-only tick format") {
    const std::string ticks_path = "build/viz_replay_old_ticks.csv";
    const std::string trades_path = "build/viz_replay_old_trades.csv";
    write_file(ticks_path,
               "seq,bid_price,bid_qty,ask_price,ask_qty,last_price,last_qty,"
               "trade_count,volume\n"
               "3,100,5,101,7,0,0,0,0\n");
    write_file(trades_path,
               "seq,trade_idx,taker_order_id,maker_order_id,taker_side,price,"
               "qty\n");

    const viz::ReplayData data = viz::load_replay(ticks_path, trades_path);
    REQUIRE(data.ticks.size() == 1);
    CHECK(data.ticks[0].bid_price[0] == 100);
    CHECK(data.ticks[0].bid_qty[0] == 5);
    CHECK(data.ticks[0].ask_price[0] == 101);
    CHECK(data.ticks[0].ask_qty[0] == 7);
    CHECK(data.ticks[0].bid_price[1] == 0);
    CHECK(data.ticks[0].ask_qty[1] == 0);

    std::remove(ticks_path.c_str());
    std::remove(trades_path.c_str());
}
