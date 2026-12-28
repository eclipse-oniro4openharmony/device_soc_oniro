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
 * Sensor client for the Oppo Watch (beluga). All of its sensors sit behind a
 * separate sensor hub chip: apps' requests and samples travel as small
 * messages over /dev/std_sns, and Oppo's `deamonserver` in the Android
 * container moves those messages to and from the chip. The modem DSP is not
 * involved and stays off.
 *
 * The message format is only known to Oppo's sensor HAL, whose
 * android::MCUSensor class is a plain wrapper around /dev/std_sns (open,
 * activate, batch, blocking read) with no binder or service dependency. So
 * the class is called directly here, in sensor_host, through libhybris; the
 * Android sensor HAL service and SensorService are not started at all (two
 * readers of /dev/std_sns would steal each other's samples).
 *
 * The hub lists a step counter and a step detector but never reports a step.
 * So the accelerometer stays on for good and the steps are counted here
 * (step_counter.h); the total starts at 0 with this process.
 *
 * The hub has a wrist gesture of its own (WRIST_TILT), but the hub's gestures
 * have proved unreliable, so the accelerometer is watched for it as well
 * (wrist_raise.h). OpenHarmony has no sensor type for it. It goes out as
 * SIGNIFICANT_MOTION, whose hub version nobody uses on a watch: 1 when the
 * wearer lifts the arm to look at the watch, 0 when it goes down again.
 *
 * An on-change sensor reports its value when it changes; a client that comes
 * later gets the last one (ON_CHANGE below).
 */

#include "hybris_sensor_mcu.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <type_traits>
#include <unistd.h>

#include "hybris_ril_dl.h"
#include "hybris_ril_log.h"
#include "step_counter.h"
#include "wrist_raise.h"

namespace OHOS {
namespace HybrisSensor {
namespace {

using ::OHOS::HybrisRil::HybrisDlerror;
using ::OHOS::HybrisRil::HybrisDlopen;
using ::OHOS::HybrisRil::HybrisDlsym;

constexpr const char *HAL_LIB = "/android/vendor/lib/hw/android.hardware.sensors@1.0-impl.so";
constexpr const char *HUB_DEV = "/dev/std_sns";

/* hardware/sensors.h: sensor_t and sensors_event_t, frozen HAL ABIs. */
struct SensorAbi {
    const char *name;
    const char *vendor;
    int32_t version;
    int32_t handle;
    int32_t type;
    float maxRange;
    float resolution;
    float power;
    int32_t minDelay;
    uint32_t fifoReserved;
    uint32_t fifoMax;
    const char *stringType;
    const char *requiredPermission;
    long maxDelay;
    unsigned long flags;
    void *reserved[2];
};
struct SensorEventAbi {
    int32_t version;
    int32_t sensor;
    int32_t type;
    int32_t reserved0;
    int64_t timestamp;
    float data[16];
    uint32_t flags;
    uint32_t reserved1[3];
};
static_assert(sizeof(SensorEventAbi) == 104, "sensors_event_t layout");
constexpr unsigned long SENSOR_FLAG_WAKE_UP = 1;

/* Handles equal the Android sensor types on this hub. */
constexpr int32_t ACCELEROMETER = 1;
constexpr int32_t SIGNIFICANT_MOTION = 17;
constexpr int32_t STEP_DETECTOR = 18;
constexpr int32_t STEP_COUNTER = 19;
constexpr int32_t HEART_RATE = 21;
constexpr int32_t WRIST_TILT = 26;
constexpr int32_t OFFBODY = 34;
constexpr int64_t STEP_PERIOD_NS = 40000000; /* accelerometer rate for counting steps */
constexpr int32_t ON_CHANGE[] = { STEP_COUNTER, OFFBODY };

struct Api {
    void (*construct)(void *self);
    int (*getSensorList)(void *self, const SensorAbi **list);
    int (*activate)(void *self, int handle, int enabled);
    int (*batch)(void *self, int handle, int64_t periodNs, int64_t latencyNs);
    int (*poll)(void *self, SensorEventAbi *events, uint32_t count);
};

struct State {
    std::mutex lock; /* one request at a time: the driver holds one */
    Api api = {};
    bool ready = false;
    ContainerEventSink sink = nullptr;
    void *ctx = nullptr;
    std::mutex lastLock;
    std::map<int32_t, ContainerEvent> last; /* of the ON_CHANGE sensors */
    std::set<int32_t> wanted;               /* what clients switched on; under lastLock */
    /* The MCUSensor object: five words in this library. */
    alignas(16) uint8_t self[1024] = {};
};

/* Never destroyed: the reader thread runs for the life of the process. */
State &S()
{
    static State *s = new State();
    return *s;
}

bool LoadApi(Api &api)
{
    void *lib = HybrisDlopen(HAL_LIB, 2 /* RTLD_NOW */);
    if (lib == nullptr) {
        HR_LOGE("%{public}s: %{public}s", HAL_LIB, HybrisDlerror());
        return false;
    }
    auto sym = [lib](auto &fn, const char *name) {
        fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(HybrisDlsym(lib, name));
        return fn != nullptr;
    };
    bool ok = sym(api.construct, "_ZN7android9MCUSensorC1Ev") &&
        sym(api.getSensorList, "_ZN7android9MCUSensor13getSensorListEPPK8sensor_t") &&
        sym(api.activate, "_ZN7android9MCUSensor8activateEii") &&
        sym(api.batch, "_ZN7android9MCUSensor5batchEixx") &&
        sym(api.poll, "_ZN7android9MCUSensor4pollEP15sensors_event_tj");
    if (!ok) {
        HR_LOGE("%{public}s lacks the MCUSensor class", HAL_LIB);
    }
    return ok;
}

/* The heart rate uses another member of the event's data union than the floats.
 * Returns false for a sample that must not reach anyone. */
bool Convert(const SensorEventAbi &raw, ContainerEvent &ev)
{
    if (raw.sensor == STEP_COUNTER || raw.sensor == STEP_DETECTOR || raw.sensor == SIGNIFICANT_MOTION) {
        return false; /* made here */
    }
    if (raw.sensor == HEART_RATE) {
        /* heart_rate_event_t: float bpm, then the status: -1 no contact,
         * 0 unreliable, 1 to 3 low to high accuracy. The hub makes up a
         * pulse from whatever it sees, such as a charger. */
        int8_t status = 0;
        (void)memcpy(&status, &raw.data[1], sizeof(status));
        ev.values[1] = 0;
        return status > 0;
    }
    return true;
}

/* Keeps the value of an on-change sensor and passes on what a client wants. */
void Report(State &s, const ContainerEvent &ev)
{
    {
        std::lock_guard<std::mutex> guard(s.lastLock);
        for (int32_t handle : ON_CHANGE) {
            if (handle == ev.handle) {
                s.last[handle] = ev;
            }
        }
        if (s.wanted.count(ev.handle) == 0) {
            return;
        }
    }
    s.sink(ev, s.ctx);
}

void CountSteps(State &s, const ContainerEvent &accel)
{
    static StepCounter counter;
    static uint32_t total = 0;
    constexpr double NS = 1e-9;
    /* Once: the counter depends on the hub's time stamps and rate. */
    constexpr int CHECK_SAMPLES = 250;
    static int samples = 0;
    static int64_t first = 0;
    if (samples < CHECK_SAMPLES && samples++ == 0) {
        first = accel.timestamp;
    } else if (samples == CHECK_SAMPLES) {
        samples++;
        HR_LOGI("counting steps: %{public}d samples in %{public}.2f s, length %{public}.2f", CHECK_SAMPLES,
            (accel.timestamp - first) * NS, std::hypot(accel.values[0], accel.values[1], accel.values[2]));
    }
    int steps = counter.Add(accel.timestamp * NS, accel.values[0], accel.values[1], accel.values[2]);
    if (steps == 0) {
        return;
    }
    total += static_cast<uint32_t>(steps);
    ContainerEvent ev = {};
    ev.timestamp = accel.timestamp;
    ev.handle = ev.type = STEP_COUNTER;
    ev.values[0] = static_cast<float>(total);
    Report(s, ev);
    ev.handle = ev.type = STEP_DETECTOR;
    ev.values[0] = 1;
    Report(s, ev);
}

void ReportWrist(State &s, int64_t timestamp, bool raised)
{
    ContainerEvent ev = {};
    ev.timestamp = timestamp;
    ev.handle = ev.type = SIGNIFICANT_MOTION;
    ev.values[0] = raised ? 1 : 0;
    Report(s, ev);
}

void WatchWrist(State &s, const ContainerEvent &accel)
{
    static WristRaise wrist;
    constexpr double NS = 1e-9;
    WristRaise::Event e = wrist.Add(accel.timestamp * NS, accel.values[0], accel.values[1], accel.values[2]);
    if (e != WristRaise::NONE) {
        HR_LOGI("wrist %{public}s", e == WristRaise::RAISED ? "raised" : "lowered");
        ReportWrist(s, accel.timestamp, e == WristRaise::RAISED);
    }
}

void McuReaderLoop()
{
    constexpr uint32_t MAX_EVENTS = 64;
    constexpr int RETRY_MS = 200;
    static SensorEventAbi events[MAX_EVENTS];
    State &s = S();
    for (;;) {
        int n = s.api.poll(s.self, events, MAX_EVENTS);
        if (n <= 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(RETRY_MS));
            continue;
        }
        for (int i = 0; i < n && i < static_cast<int>(MAX_EVENTS); i++) {
            ContainerEvent ev;
            ev.timestamp = events[i].timestamp;
            ev.handle = events[i].sensor;
            ev.type = events[i].type;
            static_assert(sizeof(ev.values) == sizeof(events[i].data), "same payload");
            (void)memcpy(ev.values, events[i].data, sizeof(ev.values));
            if (!Convert(events[i], ev)) {
                continue;
            }
            if (ev.handle == ACCELEROMETER) {
                CountSteps(s, ev);
                WatchWrist(s, ev);
            } else if (ev.handle == WRIST_TILT) {
                HR_LOGI("wrist gesture of the hub: %{public}.1f", ev.values[0]);
                ReportWrist(s, ev.timestamp, true);
                continue;
            }
            Report(s, ev);
        }
    }
}

/* From a thread of its own: the caller holds the VDI's lock, and the sensor
 * service only takes samples once its enable call has returned. */
void RepeatLast(int32_t handle)
{
    std::thread([handle] {
        constexpr int SETTLE_MS = 200;
        std::this_thread::sleep_for(std::chrono::milliseconds(SETTLE_MS));
        State &s = S();
        ContainerEvent ev;
        {
            std::lock_guard<std::mutex> guard(s.lastLock);
            auto it = s.last.find(handle);
            if (it == s.last.end()) {
                return;
            }
            ev = it->second;
        }
        s.sink(ev, s.ctx);
    }).detach();
}

bool SwitchOnLocked(State &s, int32_t handle, int64_t periodNs, int64_t latencyNs)
{
    int rc = s.api.batch(s.self, handle, periodNs, latencyNs);
    if (rc == 0) {
        rc = s.api.activate(s.self, handle, 1);
    }
    if (rc != 0) {
        HR_LOGE("enable %{public}d: %{public}d", handle, rc);
    }
    return rc == 0;
}

} // namespace

bool McuConnect(std::vector<ContainerSensor> &sensors, ContainerEventSink sink, void *ctx)
{
    State &s = S();
    std::lock_guard<std::mutex> guard(s.lock);
    /* The class opens the node once, in its constructor, and does not retry. */
    if (access(HUB_DEV, R_OK | W_OK) != 0) {
        HR_LOGE("%{public}s: %{public}d", HUB_DEV, errno);
        return false;
    }
    if (!LoadApi(s.api)) {
        return false;
    }
    s.api.construct(s.self);
    const SensorAbi *list = nullptr;
    int count = s.api.getSensorList(s.self, &list);
    for (int i = 0; i < count && list != nullptr; i++) {
        ContainerSensor cs;
        cs.handle = list[i].handle;
        cs.type = list[i].type;
        cs.name = list[i].name != nullptr ? list[i].name : "";
        cs.vendor = list[i].vendor != nullptr ? list[i].vendor : "";
        cs.version = list[i].version;
        cs.maxRange = list[i].maxRange;
        cs.resolution = list[i].resolution;
        cs.power = list[i].power;
        cs.minDelayUs = list[i].minDelay;
        cs.maxDelayUs = static_cast<int32_t>(list[i].maxDelay);
        cs.fifoMaxEventCount = static_cast<int32_t>(list[i].fifoMax);
        cs.wakeUp = (list[i].flags & SENSOR_FLAG_WAKE_UP) != 0;
        sensors.push_back(std::move(cs));
    }
    s.sink = sink;
    s.ctx = ctx;
    s.ready = true;
    {
        std::lock_guard<std::mutex> last(s.lastLock);
        ContainerEvent none = {};
        none.handle = none.type = STEP_COUNTER;
        s.last[STEP_COUNTER] = none;
    }
    std::thread(McuReaderLoop).detach();
    (void)SwitchOnLocked(s, ACCELEROMETER, STEP_PERIOD_NS, 0);
    (void)SwitchOnLocked(s, WRIST_TILT, STEP_PERIOD_NS, 0);
    HR_LOGI("sensor hub: %{public}d sensors", count);
    return count > 0;
}

bool McuEnable(int32_t handle, int32_t samplingPeriodUs, int64_t maxReportLatencyUs)
{
    constexpr int64_t NS_PER_US = 1000;
    State &s = S();
    std::lock_guard<std::mutex> guard(s.lock);
    if (!s.ready) {
        return false;
    }
    {
        std::lock_guard<std::mutex> last(s.lastLock);
        s.wanted.insert(handle);
    }
    for (int32_t onChange : ON_CHANGE) {
        if (onChange == handle) {
            RepeatLast(handle);
        }
    }
    if (handle == STEP_COUNTER || handle == STEP_DETECTOR || handle == SIGNIFICANT_MOTION) {
        return true;
    }
    int64_t periodNs = samplingPeriodUs * NS_PER_US;
    int64_t latencyNs = maxReportLatencyUs * NS_PER_US;
    if (handle == ACCELEROMETER) {
        periodNs = std::min(periodNs, STEP_PERIOD_NS);
    }
    return SwitchOnLocked(s, handle, periodNs, latencyNs);
}

bool McuDisable(int32_t handle)
{
    State &s = S();
    std::lock_guard<std::mutex> guard(s.lock);
    if (!s.ready) {
        return false;
    }
    {
        std::lock_guard<std::mutex> last(s.lastLock);
        s.wanted.erase(handle);
    }
    if (handle == STEP_COUNTER || handle == STEP_DETECTOR || handle == SIGNIFICANT_MOTION) {
        return true;
    }
    if (handle == ACCELEROMETER) {
        return SwitchOnLocked(s, handle, STEP_PERIOD_NS, 0); /* back to the slow rate */
    }
    return s.api.activate(s.self, handle, 0) == 0;
}

} // namespace HybrisSensor
} // namespace OHOS
