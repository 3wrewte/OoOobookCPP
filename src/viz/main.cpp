// Replay-only market visualiser for OoOobookCPP.
//
// Usage:
//   build/viz [--ticks FILE] [--trades FILE] [--tps N]
//
// The replay clock is driven by the trade stream (one frame per trade). For
// each trade frame we show the last tick whose seq is <= the trade's seq.
// The current core only emits BBO in ticks, so levels 2..N are rendered as 0
// until the tick snapshot grows an N-level payload.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "ftxui/component/app.hpp"
#include "ftxui/component/component.hpp"
#include "ftxui/component/component_options.hpp"
#include "ftxui/component/event.hpp"
#include "ftxui/dom/elements.hpp"
#include "ftxui/screen/color.hpp"

#include "viz/replay.hpp"

namespace {

using namespace ftxui;

constexpr int kDepth = static_cast<int>(SNAPSHOT_LEVELS);
constexpr int kRecentTrades = 3;
constexpr auto kRenderInterval = std::chrono::milliseconds(33);  // ~30 fps

struct ReplayState {
    viz::ReplayData data;
    std::string ticks_path;
    std::string trades_path;

    std::size_t frame = 0;
    std::size_t tick_index = 0;
    int tps = 10;
    bool playing = true;
    std::string play_label = "Pause";

    double accumulator = 0.0;
    std::chrono::steady_clock::time_point last_tick =
        std::chrono::steady_clock::now();
};

std::string basename(const std::string& path) {
    const std::size_t slash = path.find_last_of("/\\");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

std::string pad_left(std::string text, std::size_t width) {
    if (text.size() < width) {
        text.insert(text.begin(), width - text.size(), ' ');
    }
    return text;
}

std::string format_price(viz::Price price) {
    return price == 0 ? std::string("0") : std::to_string(price);
}

double tick_mid(const viz::Tick& tick) {
    if (tick.bid_price[0] != 0 && tick.ask_price[0] != 0) {
        return 0.5 * (static_cast<double>(tick.bid_price[0]) +
                      static_cast<double>(tick.ask_price[0]));
    }
    if (tick.last_price != 0) {
        return static_cast<double>(tick.last_price);
    }
    return 0.0;
}

double display_mid(const ReplayState& state) {
    const viz::Tick* tick = state.data.tick_at_frame(state.frame);
    return tick == nullptr ? 0.0 : tick_mid(*tick);
}

void update_tick_index(ReplayState& state) {
    state.tick_index = state.data.tick_index_for_frame(state.frame);
}

void set_playing(ReplayState& state, bool playing) {
    state.playing = playing;
    state.play_label = playing ? "Pause" : "Play";
    state.last_tick = std::chrono::steady_clock::now();
    state.accumulator = 0.0;
}

void advance(ReplayState& state, std::size_t count) {
    const std::size_t end = state.data.frame_count() - 1;
    if (state.frame >= end) {
        state.frame = end;
        if (state.playing) {
            set_playing(state, false);
        }
        update_tick_index(state);
        return;
    }
    state.frame = std::min(end, state.frame + count);
    update_tick_index(state);
    if (state.frame == end && state.playing) {
        set_playing(state, false);
    }
}

void rewind(ReplayState& state, std::size_t count) {
    set_playing(state, false);
    state.frame = state.frame > count ? state.frame - count : 0;
    update_tick_index(state);
}

void toggle_play(ReplayState& state) {
    if (!state.playing && state.frame == state.data.frame_count() - 1) {
        state.frame = 0;
        update_tick_index(state);
    }
    set_playing(state, !state.playing);
}

Element header_bar(const ReplayState& state) {
    const viz::Tick* tick = state.data.tick_at_frame(state.frame);
    const viz::Trade* trade = state.data.trade_at_frame(state.frame);
    const std::size_t last_frame = state.data.frame_count() - 1;

    std::string seq = tick == nullptr ? std::string("-")
                                      : std::to_string(tick->seq);
    if (trade != nullptr) {
        seq = std::to_string(trade->seq);
    }

    return hbox({
               text(" OoOobookCPP ") | bold | color(Color::CyanLight),
               text("REPLAY") | bold,
               separator(),
               text(basename(state.ticks_path)) | dim,
               text(" + "),
               text(basename(state.trades_path)) | dim,
               filler(),
               text("frame " + std::to_string(state.frame) + "/" +
                    std::to_string(last_frame)),
               text("  seq " + seq),
               text("  " + std::string(state.playing ? "PLAY" : "PAUSE")) |
                   color(state.playing ? Color::GreenLight : Color::YellowLight),
               text("  TPS " + std::to_string(state.tps)),
           }) |
           bold;
}

Element chart_panel(const ReplayState& state) {
    auto graph_fn = [&state](int width, int height) {
        std::vector<int> output(static_cast<std::size_t>(std::max(0, width)),
                                0);
        if (width <= 0 || height <= 0 || state.data.ticks.empty()) {
            return output;
        }

        std::vector<double> values;
        const std::size_t tick_index = state.tick_index;
        values.reserve(tick_index + 1);
        double last_valid = 0.0;
        for (std::size_t i = 0; i <= tick_index && i < state.data.ticks.size();
             ++i) {
            const double mid = tick_mid(state.data.ticks[i]);
            if (mid > 0.0) {
                last_valid = mid;
            }
            if (last_valid > 0.0) {
                values.push_back(last_valid);
            }
        }
        if (values.empty()) {
            return output;
        }

        const std::size_t visible =
            std::min<std::size_t>(values.size(), static_cast<std::size_t>(width));
        const std::size_t begin = values.size() - visible;
        const double min_value =
            *std::min_element(values.begin() + static_cast<std::ptrdiff_t>(begin),
                              values.end());
        const double max_value =
            *std::max_element(values.begin() + static_cast<std::ptrdiff_t>(begin),
                              values.end());
        const double span = std::max(1e-9, max_value - min_value);

        for (int x = 0; x < width; ++x) {
            const double t = width == 1
                                 ? 1.0
                                 : static_cast<double>(x) /
                                       static_cast<double>(width - 1);
            const std::size_t index =
                begin + static_cast<std::size_t>(
                            std::llround(t * static_cast<double>(visible - 1)));
            const double normalized = (values[index] - min_value) / span;
            const int y = 1 + static_cast<int>(
                                  normalized * static_cast<double>(
                                                   std::max(1, height - 3)));
            output[static_cast<std::size_t>(x)] =
                std::clamp(y, 0, height - 1);
        }
        return output;
    };

    Elements trade_line;
    const std::size_t shown =
        std::min(state.frame, state.data.trades.size());
    const std::size_t begin = shown > kRecentTrades ? shown - kRecentTrades : 0;
    for (std::size_t i = begin; i < shown; ++i) {
        const viz::Trade& trade = state.data.trades[i];
        const bool buy = trade.taker_side == 'B';
        trade_line.push_back(text((buy ? " B " : " S ")) |
                             color(buy ? Color::GreenLight
                                       : Color::RedLight));
        trade_line.push_back(text(std::to_string(trade.price) + "x" +
                                  std::to_string(trade.qty) + "  ") |
                             dim);
    }
    if (trade_line.empty()) {
        trade_line.push_back(text("waiting for the first trade") | dim);
    }

    const viz::Tick* tick = state.data.tick_at_frame(state.frame);
    const std::string last =
        tick == nullptr ? std::string("-")
                        : std::to_string(tick->last_price) + " x " +
                              std::to_string(tick->last_qty);

    return window(
        text("MARKET  mid / last"),
        vbox({
            hbox({
                text("mid " + format_price(static_cast<viz::Price>(
                                   std::llround(display_mid(state))))) |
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

std::string book_bar(viz::QtySum qty, viz::QtySum max_qty, bool fill_from_left) {
    int filled = 0;
    if (qty > 0 && max_qty > 0) {
        const double ratio = static_cast<double>(qty) /
                             static_cast<double>(max_qty);
        filled = static_cast<int>(std::ceil(ratio * kBookSideWidth));
        filled = std::clamp(filled, 1, kBookSideWidth);
    }

    std::string bar;
    bar.reserve(static_cast<std::size_t>(kBookSideWidth) * 3);
    const int blanks = kBookSideWidth - filled;
    if (fill_from_left) {
        for (int i = 0; i < filled; ++i) bar += "█";
        for (int i = 0; i < blanks; ++i) bar += " ";
    } else {
        // Ask bars grow leftwards from the central axis. Keep the right edge
        // of this field flush with the axis.
        for (int i = 0; i < blanks; ++i) bar += " ";
        for (int i = 0; i < filled; ++i) bar += "█";
    }
    return bar;
}

std::string book_label(viz::Price price, viz::QtySum qty) {
    return pad_left(format_price(price), kBookPriceWidth) + " " +
           pad_left(std::to_string(qty), kBookQtyWidth);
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

Element book_row(const viz::Tick* tick, bool bid, int level,
                 viz::QtySum max_qty) {
    const viz::Price price = level_price(tick, bid, level);
    const viz::QtySum qty = level_qty(tick, bid, level);
    const std::string label = book_label(price, qty);
    const std::string bar = book_bar(qty, max_qty, bid);

    Element label_element = text(label);
    Element bar_element = text(bar);
    if (qty > 0) {
        label_element = label_element |
                        color(bid ? Color::GreenLight : Color::RedLight);
        bar_element = bar_element |
                      color(bid ? Color::GreenLight : Color::RedLight);
    } else {
        label_element = label_element | dim;
        bar_element = bar_element | dim;
    }

    const Element axis =
        text(bid ? "├" : "┤") | color(Color::GrayDark);

    if (bid) {
        // BID: numbers on the left of the axis, bar grows to the right.
        return hbox({
            label_element | size(WIDTH, EQUAL, kBookSideWidth) | align_right,
            axis,
            bar_element,
        });
    }

    // ASK: bar grows to the left of the axis, numbers on the right.
    return hbox({
        bar_element,
        axis,
        label_element | size(WIDTH, EQUAL, kBookSideWidth),
    });
}

Element book_panel(const ReplayState& state) {
    const viz::Tick* tick = state.data.tick_at_frame(state.frame);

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
        rows.push_back(book_row(tick, false, level, max_qty));
    }

    rows.push_back(text("─────  spread " + spread + "  mid " + mid +
                        "  ─────") |
                   center | color(Color::GrayDark));

    for (int level = 1; level <= kDepth; ++level) {
        rows.push_back(book_row(tick, true, level, max_qty));
    }

    return window(
               text("DEPTH  SELL ↑ / BUY ↓"),
               vbox(std::move(rows))) |
           size(WIDTH, EQUAL, 52);
}

Element user_panel() {
    return window(
        text("USER ORDER"),
        vbox({
            filler(),
            text("REPLAY MODE") | center | bold,
            text("user order disabled") | center | dim,
            filler(),
        }));
}

Element controls_panel(const ReplayState& state, const Component& controls) {
    const std::size_t last_frame = state.data.frame_count() - 1;
    const float progress =
        last_frame == 0
            ? 1.0F
            : static_cast<float>(state.frame) /
                  static_cast<float>(last_frame);

    return window(
        text("CONTROLS"),
        vbox({
            controls->Render(),
            separator(),
            gauge(progress) | color(Color::CyanLight),
            hbox({
                text(state.playing ? "PLAYING" : "PAUSED") |
                    color(state.playing ? Color::GreenLight
                                        : Color::YellowLight),
                filler(),
                text("TPS " + std::to_string(state.tps)) | dim,
            }),
            hbox({
                text("SPACE play  r -1  R -10  q quit") | dim,
            }),
        }));
}

bool file_exists(const std::string& path) {
    std::ifstream in(path);
    return in.is_open();
}

void print_usage(const char* program) {
    std::cout << "usage: " << program
              << " [--ticks FILE] [--trades FILE] [--tps N]\n"
                 "  Replay-only visualiser. Defaults:\n"
                 "    ticks  build/ticks.csv  (falls back to "
                 "build/cpp_ticks.csv)\n"
                 "    trades build/trades.csv (falls back to "
                 "build/cpp_trades.csv)\n";
}

}  // namespace

int main(int argc, char** argv) {
    std::string ticks_path = "build/ticks.csv";
    std::string trades_path = "build/trades.csv";
    int tps = 10;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--ticks" && i + 1 < argc) {
            ticks_path = argv[++i];
        } else if (arg == "--trades" && i + 1 < argc) {
            trades_path = argv[++i];
        } else if (arg == "--tps" && i + 1 < argc) {
            tps = std::max(1, std::min(200, std::atoi(argv[++i])));
        } else if (arg == "--help" || arg == "-h") {
            print_usage(argv[0]);
            return 0;
        } else {
            std::cerr << "unknown argument: " << arg << "\n";
            print_usage(argv[0]);
            return 2;
        }
    }

    if (!file_exists(ticks_path) && file_exists("build/cpp_ticks.csv")) {
        ticks_path = "build/cpp_ticks.csv";
    }
    if (!file_exists(trades_path) && file_exists("build/cpp_trades.csv")) {
        trades_path = "build/cpp_trades.csv";
    }

    ReplayState state;
    state.ticks_path = ticks_path;
    state.trades_path = trades_path;
    state.tps = tps;
    try {
        state.data = viz::load_replay(ticks_path, trades_path);
    } catch (const std::exception& error) {
        std::cerr << "replay: " << error.what() << "\n";
        return 1;
    }

    if (state.data.ticks.empty() && state.data.trades.empty()) {
        std::cerr << "replay: both ticks and trades are empty\n";
        return 1;
    }
    if (state.data.trades.empty()) {
        set_playing(state, false);
        state.play_label = "Play";
    }
    update_tick_index(state);

    auto screen = App::Fullscreen();
    screen.ForceHandleCtrlC(true);

    auto back10 = Button("<<10", [&] { rewind(state, 10); },
                         ButtonOption::Ascii());
    auto back1 = Button("<<1", [&] { rewind(state, 1); },
                        ButtonOption::Ascii());
    auto play = Button(&state.play_label, [&] { toggle_play(state); },
                       ButtonOption::Ascii());
    auto speed = Slider("TPS", &state.tps, 1, 200, 1);

    auto button_row = Container::Horizontal({back10, back1, play});
    auto controls = Container::Vertical({button_row, speed});

    auto root = Renderer(controls, [&] {
        return vbox({
                   header_bar(state),
                   separator(),
                   hbox({
                       chart_panel(state) | flex,
                       text("  "),
                       book_panel(state),
                   }) | flex,
                   separator(),
                   hbox({
                       user_panel() | flex,
                       text("  "),
                       controls_panel(state, controls) | size(WIDTH, EQUAL, 52),
                   }) | size(HEIGHT, EQUAL, 9),
               }) |
               flex;
    });

    auto root_with_events = CatchEvent(root, [&](Event event) {
        if (event == Event::Custom) {
            const auto now = std::chrono::steady_clock::now();
            const double delta =
                std::chrono::duration<double>(now - state.last_tick).count();
            state.last_tick = now;
            if (state.playing) {
                const double bounded_delta = std::min(delta, 0.25);
                state.accumulator +=
                    bounded_delta * static_cast<double>(state.tps);
                const std::size_t steps =
                    static_cast<std::size_t>(state.accumulator);
                if (steps > 0) {
                    state.accumulator -= static_cast<double>(steps);
                    advance(state, steps);
                }
            }
            return true;
        }
        if (event == Event::Escape || event == Event::q) {
            screen.Exit();
            return true;
        }
        if (event == Event::Character(' ')) {
            toggle_play(state);
            return true;
        }
        if (event == Event::r) {
            rewind(state, 1);
            return true;
        }
        if (event == Event::R) {
            rewind(state, 10);
            return true;
        }
        if (event == Event::s) {
            rewind(state, 0);
            advance(state, 1);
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
