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
 * Counts steps from the acceleration at the wrist, for a watch whose sensor
 * hub does not do it. It works on the length of the acceleration, so it does
 * not matter how the watch is turned.
 *
 * 1. A band-pass (two one-pole low-passes minus a slow one) keeps the rhythm
 *    of walking.
 * 2. A step is a peak that stands out from the recent swing, with a pause of
 *    at least MIN_GAP to the one before.
 * 3. Hands move all day long. Steps count only once RUN of them followed each
 *    other in a similar rhythm; these are then added at once.
 */
#ifndef ONIRO_STEP_COUNTER_H
#define ONIRO_STEP_COUNTER_H

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace OHOS {
namespace HybrisSensor {

/* Tuned on the wrist recordings of 15 people of Clemson University's
 * pedometer data set (steps marked by hand) and checked on 15 others: 2 %
 * mean error for regular walking, 7 % for walking around a building, 18 %
 * for moving about a room. */
struct StepTuning {
    float highHz = 5.3f;    /* low-pass corner */
    float lowHz = 1.35f;    /* what is slower than this is posture */
    float minSwing = 0.55f; /* m/s2, smallest peak above the mean */
    float share = 0.21f;    /* of the recent peak height */
    float minGap = 0.26f;   /* s between two steps */
    float maxGap = 2.1f;    /* s; longer ends a run */
    float ratio = 1.52f;    /* largest change of the gap from step to step */
    int run = 5;            /* steps before anything counts */
};

class StepCounter {
public:
    explicit StepCounter(const StepTuning &tuning = StepTuning()) : t_(tuning) {}

    /* One sample: time in seconds, acceleration in m/s2. Returns how many steps it adds. */
    int Add(double time, float x, float y, float z)
    {
        float a = std::sqrt(x * x + y * y + z * z);
        double dt = time - last_;
        last_ = time;
        if (!started_ || dt <= 0 || dt > MAX_HOLE) {
            started_ = true;
            fast1_ = fast2_ = slow_ = a;
            prev_ = 0;
            rising_ = false;
            peak_ = 0;
            EndRun();
            return 0;
        }
        fast1_ += Gain(dt, t_.highHz) * (a - fast1_);
        fast2_ += Gain(dt, t_.highHz) * (fast1_ - fast2_);
        slow_ += Gain(dt, t_.lowHz) * (fast2_ - slow_);
        float v = fast2_ - slow_;
        peak_ *= std::exp(static_cast<float>(-dt / PEAK_MEMORY));
        int steps = 0;
        if (rising_ && v < prev_ && armed_) {
            /* prev_ was a top */
            if (prev_ > t_.minSwing && prev_ > t_.share * peak_ && time - lastStep_ >= t_.minGap) {
                steps = Step(time);
                armed_ = false;
            }
            peak_ = std::max(peak_, prev_);
        }
        /* The next step needs a valley first: one step can have two tops. */
        if (v < 0) {
            armed_ = true;
        }
        rising_ = v > prev_;
        prev_ = v;
        return steps;
    }

private:
    static constexpr double MAX_HOLE = 0.5;    /* s without samples */
    static constexpr double PEAK_MEMORY = 3.0; /* s */

    static float Gain(double dt, float hz)
    {
        constexpr double TURN = 6.283185307;
        return static_cast<float>(1.0 - std::exp(-dt * TURN * hz));
    }

    void EndRun()
    {
        run_ = 0;
        gap_ = 0;
    }

    int Step(double time)
    {
        double gap = time - lastStep_;
        lastStep_ = time;
        if (gap > t_.maxGap) {
            EndRun();
            run_ = 1;
            return 0;
        }
        /* A missed or an extra top must not end a long walk, only a short run. */
        bool even = gap_ <= 0 || (gap < gap_ * t_.ratio && gap > gap_ / t_.ratio);
        gap_ = gap_ <= 0 ? gap : gap_ + 0.3 * (gap - gap_);
        if (!even && run_ < t_.run) {
            run_ = 1;
            gap_ = 0;
            return 0;
        }
        run_++;
        return run_ < t_.run ? 0 : run_ == t_.run ? t_.run : 1;
    }

    StepTuning t_;
    bool started_ = false;
    bool rising_ = false;
    bool armed_ = true;
    double last_ = 0;
    double lastStep_ = -10;
    double gap_ = 0;
    float fast1_ = 0;
    float fast2_ = 0;
    float slow_ = 0;
    float prev_ = 0;
    float peak_ = 0;
    int run_ = 0;
};

} // namespace HybrisSensor
} // namespace OHOS

#endif // ONIRO_STEP_COUNTER_H
