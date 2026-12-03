#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "ftxui/dom/elements.hpp"
#include "ftxui/dom/node.hpp"
#include "ftxui/dom/requirement.hpp"
#include "ftxui/screen/color.hpp"
#include "ftxui/screen/screen.hpp"

namespace vizui {

constexpr std::size_t kMaxSourceSamples = 4096;
constexpr double kChartRangeScale = 1.0;

// Persistent vertical viewport.  The centre follows the data, but the span
// only expands: that keeps candle bodies stable while the price ladder still
// slides with the market.
struct ChartScale {
    bool initialized = false;
    double center = 0.0;
    double half_span = 1.0;

    void update(double data_min, double data_max) {
        if (data_max < data_min) std::swap(data_min, data_max);
        const double desired_half =
            std::max(2.5, 0.5 * (data_max - data_min) * kChartRangeScale);
        if (!initialized) {
            initialized = true;
            center = 0.5 * (data_min + data_max);
            half_span = desired_half;
            return;
        }
        center = 0.5 * (data_min + data_max);
        half_span = std::max(half_span, desired_half);
    }

    double min() const { return center - half_span; }
    double max() const { return center + half_span; }
};

namespace detail {

// A compact candlestick chart node.  Each terminal column is one candle; the
// body and wick are drawn with Unicode block/line characters so the element
// stays responsive to the terminal layout.
class CandleChart : public ftxui::Node {
public:
    CandleChart(std::vector<double> values, ChartScale& scale)
        : values_(std::move(values)), scale_(scale) {}

    void ComputeRequirement() override {
        requirement_.flex_grow_x = 1;
        requirement_.flex_grow_y = 1;
        requirement_.flex_shrink_x = 1;
        requirement_.flex_shrink_y = 1;
        requirement_.min_x = 12;
        requirement_.min_y = 3;
    }

    void Render(ftxui::Screen& screen) override {
        const int total_width = box_.x_max - box_.x_min + 1;
        const int height = box_.y_max - box_.y_min + 1;
        const int axis_width = kPriceLabelWidth;
        const int width = total_width - axis_width - 1;
        if (total_width <= 0 || width <= 0 || height <= 0 ||
            values_.empty()) {
            return;
        }

        // Fixed-size buckets keep old candles unchanged as new data arrives.
        // This avoids the whole chart re-grouping (and red/green flickering)
        // every time the time window slides.
        const std::size_t samples_per_candle =
            static_cast<std::size_t>(std::max(1, kTimeScale));
        const std::size_t total_buckets =
            (values_.size() + samples_per_candle - 1) / samples_per_candle;
        const std::size_t first_bucket =
            total_buckets > static_cast<std::size_t>(width)
                ? total_buckets - static_cast<std::size_t>(width)
                : 0;

        struct Candle {
            std::size_t bucket;
            double open;
            double high;
            double low;
            double close;
        };
        std::vector<Candle> candles;
        candles.reserve(total_buckets - first_bucket);
        for (std::size_t bucket = first_bucket; bucket < total_buckets;
             ++bucket) {
            const std::size_t start = bucket * samples_per_candle;
            if (start >= values_.size()) break;
            const std::size_t end =
                std::min(values_.size(), start + samples_per_candle);

            // The first visible candle opens at the previous sample so a
            // one-sample bucket still has a meaningful up/down colour.
            const double open =
                start > 0 ? values_[start - 1] : values_[start];
            const double close = values_[end - 1];
            double high = std::max(open, close);
            double low = std::min(open, close);
            for (std::size_t i = start; i < end; ++i) {
                high = std::max(high, values_[i]);
                low = std::min(low, values_[i]);
            }
            candles.push_back(Candle{bucket, open, high, low, close});
        }
        if (candles.empty()) {
            return;
        }

        const double data_min =
            *std::min_element(values_.begin(), values_.end());
        const double data_max =
            *std::max_element(values_.begin(), values_.end());
        scale_.update(data_min, data_max);
        const double chart_min = scale_.min();
        const double chart_max = scale_.max();
        const double chart_span = std::max(1e-9, chart_max - chart_min);

        const auto row_for = [&](double value) {
            const double normalized = (value - chart_min) / chart_span;
            int row = box_.y_min + static_cast<int>(std::llround(
                                      (1.0 - normalized) *
                                      static_cast<double>(height - 1)));
            return std::clamp(row, box_.y_min, box_.y_max);
        };

        const int axis_x = box_.x_min + axis_width;
        for (int y = box_.y_min; y <= box_.y_max; ++y) {
            auto& cell = screen.CellAt(axis_x, y);
            cell.character = "│";
            cell.foreground_color = ftxui::Color::GrayDark;
        }

        // Labels are attached to round price values (multiples of 5), not to
        // fixed screen rows.  As the visible range shifts, the whole ladder of
        // labels slides with the market, making momentum easier to read.
        int price_step = 5;
        const int max_labels = std::max(2, height / 2);
        while (chart_span / static_cast<double>(price_step) >
               static_cast<double>(max_labels)) {
            price_step += 5;
        }
        const long long first_price =
            static_cast<long long>(std::ceil(chart_min /
                                             static_cast<double>(price_step))) *
            price_step;
        const long long last_price =
            static_cast<long long>(std::floor(chart_max /
                                              static_cast<double>(price_step))) *
            price_step;

        std::vector<long long> label_prices;
        for (long long price = first_price; price <= last_price;
             price += price_step) {
            label_prices.push_back(price);
        }
        if (label_prices.empty()) {
            label_prices.push_back(
                static_cast<long long>(
                    std::llround(0.5 * (chart_min + chart_max) /
                                 static_cast<double>(price_step))) *
                price_step);
        }

        int last_label_row = -2;
        for (long long price : label_prices) {
            const int row = row_for(static_cast<double>(price));
            if (row == last_label_row) continue;
            last_label_row = row;

            std::string label = std::to_string(price);
            const std::size_t max_label_width =
                static_cast<std::size_t>(axis_width - 2);
            if (label.size() > max_label_width) {
                label = label.substr(label.size() - max_label_width);
            }
            for (std::size_t i = 0; i < label.size(); ++i) {
                const int x = axis_x - 1 - static_cast<int>(label.size() - i);
                if (x < box_.x_min || x >= axis_x) continue;
                auto& cell = screen.CellAt(x, row);
                cell.character = std::string(1, label[i]);
                cell.foreground_color = ftxui::Color::GrayLight;
            }
            auto& tick = screen.CellAt(axis_x, row);
            tick.character = "├";
            tick.foreground_color = ftxui::Color::GrayLight;
        }

        for (std::size_t i = 0; i < candles.size(); ++i) {
            const Candle& candle = candles[i];
            const int x = axis_x + 1 + static_cast<int>(i);
            const bool up = candle.close >= candle.open;
            const ftxui::Color candle_color =
                up ? ftxui::Color::GreenLight : ftxui::Color::RedLight;

            const int wick_top = row_for(candle.high);
            const int wick_bottom = row_for(candle.low);
            for (int y = wick_top; y <= wick_bottom; ++y) {
                auto& cell = screen.CellAt(x, y);
                cell.character = "│";
                cell.foreground_color = candle_color;
            }

            const int body_top =
                std::min(row_for(candle.open), row_for(candle.close));
            const int body_bottom =
                std::max(row_for(candle.open), row_for(candle.close));
            for (int y = body_top; y <= body_bottom; ++y) {
                auto& cell = screen.CellAt(x, y);
                cell.character = "█";
                cell.foreground_color = candle_color;
            }
        }
    }


private:
    static constexpr int kTimeScale = 1;
    static constexpr int kPriceLabelWidth = 8;

    std::vector<double> values_;
    ChartScale& scale_;
};

}  // namespace detail

inline ftxui::Element candle_chart(std::vector<double> values,
                                   ChartScale& scale) {
    return std::make_shared<detail::CandleChart>(std::move(values), scale);
}

}  // namespace vizui
