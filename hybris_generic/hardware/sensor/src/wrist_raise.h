/*
 * Copyright (c) 2026 Eclipse Oniro for OpenHarmony contributors.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 * Tells from the acceleration of a watch when its wearer lifts the arm to
 * look at it, and when the arm goes down again.
 *
 * Axes of a watch lying face up: x to the right (along the forearm), y to the
 * top, z out of the screen. "Looking" means that the screen points up or
 * towards the face; "away" that the forearm hangs or the screen is turned
 * off. Only going from away to looking, quickly, and then holding still
 * counts, so a wrist resting on a desk stays silent.
 */

#ifndef HYBRIS_WRIST_RAISE_H
#define HYBRIS_WRIST_RAISE_H

#include <algorithm>
#include <cmath>

namespace OHOS {
namespace HybrisSensor {

class WristRaise {
public:
    enum Event { NONE = -1, LOWERED = 0, RAISED = 1 };

    /* t in seconds, acceleration in m/s2. */
    Event Add(double t, double x, double y, double z)
    {
        const double dt = t - last_;
        last_ = t;
        if (!(dt > 0) || dt > GAP_S) {
            *this = WristRaise();
            last_ = t;
            gx_ = x;
            gy_ = y;
            gz_ = z;
            return NONE;
        }
        const double k = dt / (dt + SMOOTH_S);
        gx_ += k * (x - gx_);
        gy_ += k * (y - gy_);
        gz_ += k * (z - gz_);
        const double shake = std::hypot(x - gx_, y - gy_, z - gz_);

        const bool away = std::fabs(gx_) > 6.0 || gz_ < 1.0 || gy_ < -5.0;
        const bool looking = std::fabs(gx_) < 4.5 && gz_ > 3.0 && gy_ > -2.5;
        awayFor_ = away ? awayFor_ + dt : 0;
        if (awayFor_ >= AWAY_S) {
            armed_ = t;
        }
        stillFor_ = looking && shake < STILL ? stillFor_ + dt : 0;

        if (raised_) {
            if (awayFor_ >= LOWERED_S) {
                raised_ = false;
                return LOWERED;
            }
            return NONE;
        }
        if (stillFor_ >= HOLD_S && armed_ >= 0 && t - armed_ <= MOVE_S) {
            raised_ = true;
            armed_ = -1;
            return RAISED;
        }
        return NONE;
    }

private:
    static constexpr double GAP_S = 1.0;
    static constexpr double SMOOTH_S = 0.12;
    static constexpr double AWAY_S = 0.4;    /* this long away before a raise counts */
    static constexpr double MOVE_S = 1.3;    /* the move and the hold together */
    static constexpr double HOLD_S = 0.2;
    static constexpr double LOWERED_S = 0.5;
    static constexpr double STILL = 2.5;

    double last_ = -1e9;
    double gx_ = 0;
    double gy_ = 0;
    double gz_ = 0;
    double awayFor_ = 0;
    double stillFor_ = 0;
    double armed_ = -1;
    bool raised_ = false;
};

} // namespace HybrisSensor
} // namespace OHOS

#endif // HYBRIS_WRIST_RAISE_H
