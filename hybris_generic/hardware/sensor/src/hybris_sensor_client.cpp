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
 * Sensor client for devices whose sensors sit behind an Android sensor HAL
 * (the Pixel 6a's AoC hub): a client of the Halium container's
 * SensorService, the same one Android apps use, loaded in sensor_host
 * through libhybris.
 *
 *  - The sensor list comes from libandroid's C API (ASensorManager_*,
 *    ASensor_*); an ASensorRef is an android::Sensor *, so the few getters
 *    the C API lacks are libsensor's own member functions.
 *  - Events come from libsensor's SensorEventQueue directly: enableSensor,
 *    read() on its socket and sendAck(). The NDK's ASensorEventQueue needs
 *    an ALooper, whose C++ thread_local needs bionic TLS that an OHOS
 *    thread does not have (ALooper_prepare faults in
 *    __cxa_thread_atexit_impl).
 *
 * Halium's minimediaservice registers a placeholder "sensorservice" with no
 * sensors (camera code only needs the name to exist), and its
 * android.frameworks.sensorservice frontends stay bound to it. The device's
 * Halium overlay starts the real /system/bin/sensorservice after
 * minimediaservice so the real one holds the name; a SensorManager created
 * while the placeholder still holds it sees no sensors, so each attempt
 * below uses a fresh package name (one SensorManager instance each).
 */

#include "hybris_sensor_client.h"

#include <cerrno>
#include <chrono>
#include <cstring>
#include <dlfcn.h>
#include <map>
#include <mutex>
#include <poll.h>
#include <string>
#include <thread>
#include <utility>

#include "hybris_ril_dl.h"
#include "hybris_ril_log.h"
#include "hybris_sensor_mcu.h"
#include "parameter.h"

namespace OHOS {
namespace HybrisSensor {
namespace {

using ::OHOS::HybrisRil::HybrisDlopen;
using ::OHOS::HybrisRil::HybrisDlsym;
using ::OHOS::HybrisRil::HybrisDlerror;

/* Set by androidd once the container serves binder (the gate every hybris
 * bridge uses). */
constexpr const char *CONTAINER_READY_PARAM = "android.composer.ready";

/* ASensorEvent (android/sensor.h): a frozen NDK ABI. */
struct ASensorEventAbi {
    int32_t version;
    int32_t sensor;
    int32_t type;
    int32_t reserved0;
    int64_t timestamp;
    float data[16];
    uint32_t flags;
    int32_t reserved1[3];
};
static_assert(sizeof(ASensorEventAbi) == 104, "ASensorEvent layout");

constexpr int32_t SENSOR_TYPE_META_DATA = 0;
constexpr int32_t SENSOR_TYPE_ADDITIONAL_INFO = 33;

/* Objects returned by value: sp<T> is one pointer with a non-trivial
 * destructor, so AAPCS64 returns it through x8; this struct is declared the
 * same way so the compiler does that too. Never destroyed (the reference is
 * kept for the life of the process). */
struct SpRet {
    void *ptr;
    ~SpRet() {}
};
/* android::String8 / String16: one pointer into a SharedBuffer. */
struct StrObj {
    void *data;
};

struct Api {
    void *(*getInstanceForPackage)(const char *);
    int (*getSensorList)(void *, const void *const **);
    const char *(*getName)(const void *);
    const char *(*getVendor)(const void *);
    int (*getType)(const void *);
    float (*getResolution)(const void *);
    int (*getMinDelay)(const void *);
    int (*getHandle)(const void *);
    bool (*isWakeUp)(const void *);
    int (*getFifoMax)(const void *);
    float (*getMaxValue)(const void *);
    float (*getPowerUsage)(const void *);
    int32_t (*getMaxDelay)(const void *);
    int32_t (*getVersion)(const void *);
    void (*string8)(StrObj *, const char *);
    void (*string16)(StrObj *);
    SpRet (*createEventQueue)(void *, StrObj *, int, StrObj *);
    int (*enableSensor)(void *, int32_t, int32_t, int64_t, int);
    int (*disableSensor)(void *, int32_t);
    int (*getFd)(void *);
    long (*read)(void *, ASensorEventAbi *, size_t);
    long (*sendAck)(void *, const ASensorEventAbi *, int);
};

struct State {
    std::mutex lock;
    Api api = {};
    void *queue = nullptr;  /* android::SensorEventQueue * */
    int fd = -1;
    int attempt = 0;
    std::map<int32_t, std::pair<int32_t, int64_t>> active; /* handle -> period, latency */
    ContainerEventSink sink = nullptr;
    void *ctx = nullptr;
};

State &S()
{
    static State *state = new State(); /* never destroyed */
    return *state;
}

template <typename T>
bool Sym(void *lib, const char *name, T &out)
{
    out = reinterpret_cast<T>(HybrisDlsym(lib, name));
    if (out == nullptr) {
        HR_LOGE("missing %{public}s", name);
        return false;
    }
    return true;
}

bool LoadApi(Api &a)
{
    void *android = HybrisDlopen("libandroid.so", RTLD_NOW);
    void *sensor = HybrisDlopen("libsensor.so", RTLD_NOW);
    void *utils = HybrisDlopen("libutils.so", RTLD_NOW);
    if (android == nullptr || sensor == nullptr || utils == nullptr) {
        HR_LOGE("cannot load the container's sensor client libraries: %{public}s", HybrisDlerror());
        return false;
    }
    return Sym(android, "ASensorManager_getInstanceForPackage", a.getInstanceForPackage) &&
        Sym(android, "ASensorManager_getSensorList", a.getSensorList) &&
        Sym(android, "ASensor_getName", a.getName) && Sym(android, "ASensor_getVendor", a.getVendor) &&
        Sym(android, "ASensor_getType", a.getType) && Sym(android, "ASensor_getResolution", a.getResolution) &&
        Sym(android, "ASensor_getMinDelay", a.getMinDelay) && Sym(android, "ASensor_getHandle", a.getHandle) &&
        Sym(android, "ASensor_isWakeUpSensor", a.isWakeUp) &&
        Sym(android, "ASensor_getFifoMaxEventCount", a.getFifoMax) &&
        Sym(sensor, "_ZNK7android6Sensor11getMaxValueEv", a.getMaxValue) &&
        Sym(sensor, "_ZNK7android6Sensor13getPowerUsageEv", a.getPowerUsage) &&
        Sym(sensor, "_ZNK7android6Sensor11getMaxDelayEv", a.getMaxDelay) &&
        Sym(sensor, "_ZNK7android6Sensor10getVersionEv", a.getVersion) &&
        Sym(utils, "_ZN7android7String8C1EPKc", a.string8) && Sym(utils, "_ZN7android8String16C1Ev", a.string16) &&
        Sym(sensor, "_ZN7android13SensorManager16createEventQueueENS_7String8EiNS_8String16E",
            a.createEventQueue) &&
        Sym(sensor, "_ZNK7android16SensorEventQueue12enableSensorEiili", a.enableSensor) &&
        Sym(sensor, "_ZNK7android16SensorEventQueue13disableSensorEi", a.disableSensor) &&
        Sym(sensor, "_ZNK7android16SensorEventQueue5getFdEv", a.getFd) &&
        Sym(sensor, "_ZN7android16SensorEventQueue4readEP12ASensorEventm", a.read) &&
        Sym(sensor, "_ZN7android16SensorEventQueue7sendAckEPK12ASensorEventi", a.sendAck);
}

void WaitForContainer()
{
    constexpr int32_t POLL_MS = 500;
    constexpr int32_t TIMEOUT_MS = 180000;
    for (int32_t waited = 0; waited < TIMEOUT_MS; waited += POLL_MS) {
        char value[16] = { 0 };
        if (GetParameter(CONTAINER_READY_PARAM, "0", value, sizeof(value)) > 0 && value[0] == '1') {
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(POLL_MS));
    }
    HR_LOGW("%{public}s never set, continuing without it", CONTAINER_READY_PARAM);
}

/* A SensorManager bound to a sensor service that has sensors; nullptr if
 * none turned up in time. Each attempt is a new package, hence a new
 * SensorManager that looks the service up again. */
void *FindManagerLocked(State &s, const void *const **list, int &count)
{
    constexpr int ATTEMPTS = 60;
    constexpr int RETRY_MS = 2000;
    for (int i = 0; i < ATTEMPTS; i++) {
        std::string pkg = "oniro.sensor_host." + std::to_string(s.attempt++);
        void *mgr = s.api.getInstanceForPackage(pkg.c_str());
        count = mgr != nullptr ? s.api.getSensorList(mgr, list) : 0;
        if (count > 0) {
            return mgr;
        }
        if (i == 0) {
            HR_LOGW("the sensor service has no sensors yet (placeholder?), retrying");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(RETRY_MS));
    }
    return nullptr;
}

bool OpenQueueLocked(State &s, void *mgr)
{
    StrObj pkg;
    StrObj tag;
    s.api.string8(&pkg, "");
    s.api.string16(&tag);
    SpRet q = s.api.createEventQueue(mgr, &pkg, 0, &tag);
    if (q.ptr == nullptr) {
        HR_LOGE("createEventQueue failed");
        return false;
    }
    s.queue = q.ptr;
    s.fd = s.api.getFd(s.queue);
    for (const auto &kv : s.active) {
        int rc = s.api.enableSensor(s.queue, kv.first, kv.second.first, kv.second.second, 0);
        if (rc != 0) {
            HR_LOGW("re-enable of sensor %{public}d failed: %{public}d", kv.first, rc);
        }
    }
    return true;
}

void Reconnect()
{
    State &s = S();
    HR_LOGW("sensor service connection lost, reconnecting");
    for (;;) {
        std::lock_guard<std::mutex> guard(s.lock);
        s.queue = nullptr; /* the old queue's reference is leaked on purpose */
        s.fd = -1;
        const void *const *list = nullptr;
        int count = 0;
        void *mgr = FindManagerLocked(s, &list, count);
        if (mgr != nullptr && OpenQueueLocked(s, mgr)) {
            HR_LOGI("reconnected, %{public}d sensors", count);
            return;
        }
    }
}

void ReaderLoop()
{
    State &s = S();
    constexpr size_t BATCH = 16;
    ASensorEventAbi events[BATCH];
    for (;;) {
        void *queue = nullptr;
        int fd = -1;
        {
            std::lock_guard<std::mutex> guard(s.lock);
            queue = s.queue;
            fd = s.fd;
        }
        struct pollfd pfd = { fd, POLLIN, 0 };
        int pr = poll(&pfd, 1, -1);
        if (pr < 0 && errno == EINTR) {
            continue;
        }
        if (pr < 0 || (pfd.revents & (POLLHUP | POLLERR | POLLNVAL))) {
            Reconnect();
            continue;
        }
        long n = s.api.read(queue, events, BATCH);
        if (n <= 0) {
            continue; /* -EAGAIN: woken without a whole event */
        }
        /* Wake-up sensors hold a wake lock in the service until acked;
         * sendAck skips the events that need none. */
        s.api.sendAck(queue, events, static_cast<int>(n));
        for (long i = 0; i < n; i++) {
            const ASensorEventAbi &e = events[i];
            if (e.type == SENSOR_TYPE_META_DATA || e.type == SENSOR_TYPE_ADDITIONAL_INFO) {
                continue;
            }
            ContainerEvent ev;
            ev.timestamp = e.timestamp;
            ev.handle = e.sensor;
            ev.type = e.type;
            memcpy(ev.values, e.data, sizeof(ev.values));
            s.sink(ev, s.ctx);
        }
    }
}

} // namespace

static bool BackendIs(const char *name)
{
    char value[32] = { 0 };
    return GetParameter("hybris.sensor.backend", "", value, sizeof(value)) > 0 && strcmp(value, name) == 0;
}

bool SensorClientIsMcuHub()
{
    static const bool mcu = BackendIs("mcuhub");
    return mcu;
}

bool SensorClientWanted()
{
    return SensorClientIsMcuHub() || BackendIs("sensorservice");
}

bool SensorClientConnect(std::vector<ContainerSensor> &sensors, ContainerEventSink sink, void *ctx)
{
    WaitForContainer();
    if (SensorClientIsMcuHub()) {
        return McuConnect(sensors, sink, ctx);
    }
    State &s = S();
    std::lock_guard<std::mutex> guard(s.lock);
    if (!LoadApi(s.api)) {
        return false;
    }
    const void *const *list = nullptr;
    int count = 0;
    void *mgr = FindManagerLocked(s, &list, count);
    if (mgr == nullptr) {
        HR_LOGE("no sensor service with sensors");
        return false;
    }
    for (int i = 0; i < count; i++) {
        const void *r = list[i];
        ContainerSensor cs;
        cs.handle = s.api.getHandle(r);
        cs.type = s.api.getType(r);
        cs.name = s.api.getName(r) ? s.api.getName(r) : "";
        cs.vendor = s.api.getVendor(r) ? s.api.getVendor(r) : "";
        cs.version = s.api.getVersion(r);
        cs.maxRange = s.api.getMaxValue(r);
        cs.resolution = s.api.getResolution(r);
        cs.power = s.api.getPowerUsage(r);
        cs.minDelayUs = s.api.getMinDelay(r);
        cs.maxDelayUs = s.api.getMaxDelay(r);
        cs.fifoMaxEventCount = s.api.getFifoMax(r);
        cs.wakeUp = s.api.isWakeUp(r);
        sensors.push_back(std::move(cs));
    }
    if (!OpenQueueLocked(s, mgr)) {
        return false;
    }
    s.sink = sink;
    s.ctx = ctx;
    std::thread(ReaderLoop).detach();
    HR_LOGI("connected, %{public}d sensors", count);
    return true;
}

bool SensorClientEnable(int32_t handle, int32_t samplingPeriodUs, int64_t maxReportLatencyUs)
{
    if (SensorClientIsMcuHub()) {
        return McuEnable(handle, samplingPeriodUs, maxReportLatencyUs);
    }
    State &s = S();
    std::lock_guard<std::mutex> guard(s.lock);
    s.active[handle] = { samplingPeriodUs, maxReportLatencyUs };
    if (s.queue == nullptr) {
        return false;
    }
    int rc = s.api.enableSensor(s.queue, handle, samplingPeriodUs, maxReportLatencyUs, 0);
    if (rc != 0) {
        HR_LOGE("enableSensor %{public}d: %{public}d", handle, rc);
    }
    return rc == 0;
}

bool SensorClientDisable(int32_t handle)
{
    if (SensorClientIsMcuHub()) {
        return McuDisable(handle);
    }
    State &s = S();
    std::lock_guard<std::mutex> guard(s.lock);
    s.active.erase(handle);
    return s.queue == nullptr || s.api.disableSensor(s.queue, handle) == 0;
}

} // namespace HybrisSensor
} // namespace OHOS
