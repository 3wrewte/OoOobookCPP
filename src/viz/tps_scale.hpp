#pragma once

#include <algorithm>
#include <cmath>

namespace vizui {

// One slider notch multiplies/decreases TPS by this fixed factor.
constexpr int kTpsMaxStep = 20;  // 2^20 = 1,048,576 orders/trades per second

inline int tps_from_step(int step) {
    step = std::clamp(step, 0, kTpsMaxStep);
    return 1 << step;
}

inline int tps_step_from_value(int tps) {
    if (tps <= 1) return 0;
    const double raw = std::log2(static_cast<double>(tps));
    return std::clamp(static_cast<int>(std::lround(raw)), 0, kTpsMaxStep);
}

}  // namespace vizui
