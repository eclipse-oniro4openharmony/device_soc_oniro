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
 */

/*
 * Stub android.hardware.ICameraServiceProxy for the Halium container.
 *
 * Why this exists: AOSP's CameraService asks "media.camera.proxy" whether a
 * device-policy admin has disabled the camera, and CameraServiceProxyWrapper
 * returns *true* (disabled) when the service is missing.  On a normal Android
 * that service is system_server; Halium has no system_server, so every camera2
 * connectDevice() is refused with ERROR_DISABLED before it reaches the HAL.
 * Registering a permissive stub is enough to open the gate, and leaves the
 * real CameraService in charge of everything else.
 *
 * Implemented over libbinder_ndk (stable C ABI) rather than libbinder's C++
 * ABI, so libhybris only has to carry plain function pointers.  The headers
 * are not vendored in-tree, so the handful of entry points used here are
 * declared locally; they are ABI-frozen NDK API.
 */

#include "hybris_camera_service_proxy.h"

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include <dlfcn.h>

#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "hybris_dl.h"

namespace OHOS {
namespace HybrisCamera {
namespace {

// ─── libbinder_ndk ABI ──────────────────────────────────────────────────────

struct AIBinder;
struct AIBinder_Class;
struct AParcel;
struct AStatus;

using binder_status_t = int32_t;
using transaction_code_t = uint32_t;

using AIBinder_Class_onCreate = void *(*)(void *args);
using AIBinder_Class_onDestroy = void (*)(void *userData);
using AIBinder_Class_onTransact = binder_status_t (*)(AIBinder *binder, transaction_code_t code,
                                                      const AParcel *in, AParcel *out);

using FnClassDefine = AIBinder_Class *(*)(const char *, AIBinder_Class_onCreate,
                                          AIBinder_Class_onDestroy, AIBinder_Class_onTransact);
using FnBinderNew = AIBinder *(*)(const AIBinder_Class *, void *);
using FnAddService = binder_status_t (*)(AIBinder *, const char *);
using FnCheckService = AIBinder *(*)(const char *);
using FnDecStrong = void (*)(AIBinder *);
using FnStartThreadPool = void (*)();
using FnSetMaxThreads = bool (*)(uint32_t);
using FnStatusNewOk = AStatus *(*)();
using FnStatusDelete = void (*)(AStatus *);
using FnWriteStatusHeader = binder_status_t (*)(AParcel *, const AStatus *);
using FnWriteInt32 = binder_status_t (*)(AParcel *, int32_t);

FnClassDefine g_classDefine = nullptr;
FnBinderNew g_binderNew = nullptr;
FnAddService g_addService = nullptr;
FnCheckService g_checkService = nullptr;
FnDecStrong g_decStrong = nullptr;
FnStartThreadPool g_startThreadPool = nullptr;
FnSetMaxThreads g_setMaxThreads = nullptr;
FnStatusNewOk g_statusNewOk = nullptr;
FnStatusDelete g_statusDelete = nullptr;
FnWriteStatusHeader g_writeStatusHeader = nullptr;
FnWriteInt32 g_writeInt32 = nullptr;

constexpr const char *kProxyDescriptor = "android.hardware.ICameraServiceProxy";
constexpr const char *kProxyInstance = "media.camera.proxy";

/*
 * ICameraServiceProxy on Android 14, in declaration order:
 *   1 pingForUserUpdate()            oneway
 *   2 notifyCameraState(stats)       oneway
 *   3 getRotateAndCropOverride(...)  -> int
 *   4 getAutoframingOverride(...)    -> int
 *   5 isCameraDisabled(userId)       -> boolean
 * Every non-oneway method returns an int-sized value (AIDL marshals boolean as
 * int32), so one reply shape — status header OK followed by 0 — is a correct
 * answer to all of them: no rotate/crop override, no autoframing override,
 * camera not disabled.  That keeps the stub valid across interface revisions
 * as long as the two oneway methods stay first, which is why codes below
 * kFirstReplyingCode are answered without touching the reply parcel.
 */
constexpr transaction_code_t kFirstReplyingCode = 3;

void DefaultLog(const char *msg)
{
    printf("[camera-proxy] %s\n", msg);
    fflush(stdout);
}

ProxyLogFn g_log = DefaultLog;

void Logf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void Logf(const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (g_log != nullptr) {
        g_log(buf);
    }
}

// Codes already reported once, so a chatty CameraService cannot flood the log.
uint32_t g_seenCodes = 0;

binder_status_t OnTransact(AIBinder * /*binder*/, transaction_code_t code, const AParcel * /*in*/,
                           AParcel *out)
{
    if (code < 32 && (g_seenCodes & (1u << code)) == 0) {
        g_seenCodes |= (1u << code);
        Logf("ICameraServiceProxy transaction %u (first time)", code);
    }
    if (code < kFirstReplyingCode || out == nullptr) {
        return 0; // STATUS_OK — oneway, nothing to reply with
    }
    AStatus *ok = g_statusNewOk();
    if (ok != nullptr) {
        g_writeStatusHeader(out, ok);
        g_statusDelete(ok);
    }
    g_writeInt32(out, 0);
    return 0; // STATUS_OK
}

void *OnCreate(void *args)
{
    return args;
}

void OnDestroy(void * /*userData*/) {}

bool LoadBinderNdk()
{
    if (g_classDefine != nullptr) {
        return true;
    }
    void *lib = HybrisDlopen("libbinder_ndk.so", RTLD_LAZY);
    if (lib == nullptr) {
        Logf("HybrisDlopen(libbinder_ndk.so) failed: %s", HybrisDlerror());
        return false;
    }
    struct {
        const char *name;
        void **slot;
    } syms[] = {
        { "AIBinder_Class_define", reinterpret_cast<void **>(&g_classDefine) },
        { "AIBinder_new", reinterpret_cast<void **>(&g_binderNew) },
        { "AServiceManager_addService", reinterpret_cast<void **>(&g_addService) },
        { "AServiceManager_checkService", reinterpret_cast<void **>(&g_checkService) },
        { "AIBinder_decStrong", reinterpret_cast<void **>(&g_decStrong) },
        { "ABinderProcess_startThreadPool", reinterpret_cast<void **>(&g_startThreadPool) },
        { "ABinderProcess_setThreadPoolMaxThreadCount", reinterpret_cast<void **>(&g_setMaxThreads) },
        { "AStatus_newOk", reinterpret_cast<void **>(&g_statusNewOk) },
        { "AStatus_delete", reinterpret_cast<void **>(&g_statusDelete) },
        { "AParcel_writeStatusHeader", reinterpret_cast<void **>(&g_writeStatusHeader) },
        { "AParcel_writeInt32", reinterpret_cast<void **>(&g_writeInt32) },
    };
    for (const auto &s : syms) {
        *s.slot = HybrisDlsym(lib, s.name);
        if (*s.slot == nullptr) {
            Logf("dlsym(%s) failed", s.name);
            g_classDefine = nullptr;
            return false;
        }
    }
    return true;
}


// ─── Torch through the camera provider HAL ──────────────────────────────────
//
// The NDK has no torch call, and CameraService's own setTorchMode() takes
// framework parcelables that change every Android release.  The provider HAL
// interfaces are frozen VINTF AIDL instead, so the transaction codes below
// hold for every version: ICameraProvider.getCameraIdList (3) and
// getCameraDeviceInterface (4), ICameraDevice.setTorchMode (7).

using FnAssociateClass = bool (*)(AIBinder *, const AIBinder_Class *);
using FnPrepareTransaction = binder_status_t (*)(AIBinder *, AParcel **);
using FnTransact = binder_status_t (*)(AIBinder *, transaction_code_t, AParcel **, AParcel **, uint32_t);
using FnParcelDelete = void (*)(AParcel *);
using FnReadStatusHeader = binder_status_t (*)(const AParcel *, AStatus **);
using FnStatusIsOk = bool (*)(const AStatus *);
using FnStatusGetDescription = const char *(*)(const AStatus *);
using FnStatusDeleteDescription = void (*)(const char *);
using FnWriteString = binder_status_t (*)(AParcel *, const char *, int32_t);
using FnWriteBool = binder_status_t (*)(AParcel *, bool);
using FnReadStrongBinder = binder_status_t (*)(const AParcel *, AIBinder **);
using StringArrayAllocator = bool (*)(void *, int32_t);
// length counts the NUL terminator, as in the NDK's own std::string helpers.
using StringArrayElementAllocator = bool (*)(void *, size_t, int32_t, char **);
using FnReadStringArray = binder_status_t (*)(const AParcel *, void *, StringArrayAllocator,
                                              StringArrayElementAllocator);

FnAssociateClass g_associateClass = nullptr;
FnPrepareTransaction g_prepareTransaction = nullptr;
FnTransact g_transact = nullptr;
FnParcelDelete g_parcelDelete = nullptr;
FnReadStatusHeader g_readStatusHeader = nullptr;
FnStatusIsOk g_statusIsOk = nullptr;
FnStatusGetDescription g_statusGetDescription = nullptr;
FnStatusDeleteDescription g_statusDeleteDescription = nullptr;
FnWriteString g_writeString = nullptr;
FnWriteBool g_writeBool = nullptr;
FnReadStrongBinder g_readStrongBinder = nullptr;
FnReadStringArray g_readStringArray = nullptr;

constexpr const char *kProviderDescriptor = "android.hardware.camera.provider.ICameraProvider";
constexpr const char *kProviderInstance = "android.hardware.camera.provider.ICameraProvider/internal/0";
constexpr const char *kDeviceDescriptor = "android.hardware.camera.device.ICameraDevice";
constexpr transaction_code_t kGetCameraIdList = 3;
constexpr transaction_code_t kGetCameraDeviceInterface = 4;
constexpr transaction_code_t kSetTorchMode = 7;

binder_status_t NoTransact(AIBinder *, transaction_code_t, const AParcel *, AParcel *)
{
    return -38; // STATUS_INVALID_OPERATION: client-side class only
}

bool LoadTorchSymbols()
{
    if (g_readStringArray != nullptr) {
        return true;
    }
    if (!LoadBinderNdk()) {
        return false;
    }
    void *lib = HybrisDlopen("libbinder_ndk.so", RTLD_LAZY);
    if (lib == nullptr) {
        return false;
    }
    struct {
        const char *name;
        void **slot;
    } syms[] = {
        { "AIBinder_associateClass", reinterpret_cast<void **>(&g_associateClass) },
        { "AIBinder_prepareTransaction", reinterpret_cast<void **>(&g_prepareTransaction) },
        { "AIBinder_transact", reinterpret_cast<void **>(&g_transact) },
        { "AParcel_delete", reinterpret_cast<void **>(&g_parcelDelete) },
        { "AParcel_readStatusHeader", reinterpret_cast<void **>(&g_readStatusHeader) },
        { "AStatus_isOk", reinterpret_cast<void **>(&g_statusIsOk) },
        { "AStatus_getDescription", reinterpret_cast<void **>(&g_statusGetDescription) },
        { "AStatus_deleteDescription", reinterpret_cast<void **>(&g_statusDeleteDescription) },
        { "AParcel_writeString", reinterpret_cast<void **>(&g_writeString) },
        { "AParcel_writeBool", reinterpret_cast<void **>(&g_writeBool) },
        { "AParcel_readStrongBinder", reinterpret_cast<void **>(&g_readStrongBinder) },
        { "AParcel_readStringArray", reinterpret_cast<void **>(&g_readStringArray) },
    };
    for (const auto &s : syms) {
        *s.slot = HybrisDlsym(lib, s.name);
        if (*s.slot == nullptr) {
            Logf("torch: dlsym(%s) failed", s.name);
            g_readStringArray = nullptr;
            return false;
        }
    }
    return true;
}

// Sends one transaction and leaves the reply positioned after an OK status
// header; returns nullptr (and logs) on any failure.
AParcel *Call(AIBinder *binder, transaction_code_t code, const char *what,
              const std::function<bool(AParcel *)> &writeArgs)
{
    AParcel *in = nullptr;
    if (g_prepareTransaction(binder, &in) != 0 || in == nullptr) {
        Logf("torch: %s: prepareTransaction failed", what);
        return nullptr;
    }
    if (writeArgs && !writeArgs(in)) {
        g_parcelDelete(in);
        Logf("torch: %s: cannot write arguments", what);
        return nullptr;
    }
    AParcel *out = nullptr;
    binder_status_t st = g_transact(binder, code, &in, &out, 0); // takes `in`
    if (st != 0 || out == nullptr) {
        Logf("torch: %s: transact failed: %d", what, st);
        if (out != nullptr) {
            g_parcelDelete(out);
        }
        return nullptr;
    }
    AStatus *status = nullptr;
    if (g_readStatusHeader(out, &status) != 0 || status == nullptr || !g_statusIsOk(status)) {
        const char *desc = status != nullptr ? g_statusGetDescription(status) : nullptr;
        Logf("torch: %s failed: %s", what, desc != nullptr ? desc : "no status");
        if (desc != nullptr) {
            g_statusDeleteDescription(desc);
        }
        if (status != nullptr) {
            g_statusDelete(status);
        }
        g_parcelDelete(out);
        return nullptr;
    }
    g_statusDelete(status);
    return out;
}

// The provider's device names look like "device@1.1/internal/0": pick the one
// whose id (the part after the last '/') is the NDK camera id.
std::string HalDeviceName(AIBinder *provider, const std::string &cameraId)
{
    AParcel *out = Call(provider, kGetCameraIdList, "getCameraIdList", nullptr);
    if (out == nullptr) {
        return {};
    }
    std::vector<std::string> names;
    auto alloc = [](void *data, int32_t length) -> bool {
        auto *v = static_cast<std::vector<std::string> *>(data);
        v->resize(length < 0 ? 0 : static_cast<size_t>(length));
        return true;
    };
    auto element = [](void *data, size_t index, int32_t length, char **buffer) -> bool {
        auto *v = static_cast<std::vector<std::string> *>(data);
        if (length <= 0 || index >= v->size()) {
            return false; // a null name: not one of ours
        }
        (*v)[index].resize(static_cast<size_t>(length) - 1); // std::string keeps room for the NUL
        *buffer = &(*v)[index][0];
        return true;
    };
    binder_status_t st = g_readStringArray(out, &names, alloc, element);
    g_parcelDelete(out);
    if (st != 0) {
        Logf("torch: cannot read the camera id list: %d", st);
        return {};
    }
    for (const auto &name : names) {
        size_t slash = name.rfind('/');
        if (slash != std::string::npos && name.compare(slash + 1, std::string::npos, cameraId) == 0) {
            return name;
        }
    }
    Logf("torch: the provider has no device for camera %s", cameraId.c_str());
    return {};
}

} // namespace

void SetProxyLogger(ProxyLogFn fn)
{
    g_log = (fn != nullptr) ? fn : DefaultLog;
}

bool EnsureCameraServiceProxy()
{
    static bool registered = false;
    if (registered) {
        return true;
    }
    if (!LoadBinderNdk()) {
        return false;
    }

    AIBinder *existing = g_checkService(kProxyInstance);
    if (existing != nullptr) {
        g_decStrong(existing);
        Logf("%s already registered — leaving it alone", kProxyInstance);
        registered = true;
        return true;
    }

    if (g_setMaxThreads != nullptr) {
        g_setMaxThreads(2);
    }
    g_startThreadPool();

    AIBinder_Class *clazz = g_classDefine(kProxyDescriptor, OnCreate, OnDestroy, OnTransact);
    if (clazz == nullptr) {
        Logf("AIBinder_Class_define(%s) failed", kProxyDescriptor);
        return false;
    }
    // Deliberately never released: the stub lives as long as the process.
    AIBinder *binder = g_binderNew(clazz, nullptr);
    if (binder == nullptr) {
        Logf("AIBinder_new failed");
        return false;
    }
    binder_status_t st = g_addService(binder, kProxyInstance);
    if (st != 0) {
        Logf("AServiceManager_addService(%s) failed: %d", kProxyInstance, st);
        return false;
    }
    Logf("registered stub %s (%s)", kProxyInstance, kProxyDescriptor);
    registered = true;
    return true;
}

bool HalSetTorchMode(const std::string &cameraId, bool on)
{
    static std::mutex lock;
    // ICameraDevice binders of cameras whose torch is on.  Held while lit so
    // a HAL that ties the torch to the client object does not drop it.
    static std::map<std::string, AIBinder *> lit;
    std::lock_guard<std::mutex> guard(lock);
    if (!LoadTorchSymbols()) {
        return false;
    }
    static AIBinder_Class *providerClass = g_classDefine(kProviderDescriptor, OnCreate, OnDestroy, NoTransact);
    static AIBinder_Class *deviceClass = g_classDefine(kDeviceDescriptor, OnCreate, OnDestroy, NoTransact);
    if (providerClass == nullptr || deviceClass == nullptr) {
        return false;
    }

    AIBinder *device = nullptr;
    auto held = lit.find(cameraId);
    if (held != lit.end()) {
        device = held->second;
        lit.erase(held);
    } else {
        AIBinder *provider = g_checkService(kProviderInstance);
        if (provider == nullptr) {
            Logf("torch: %s is not running", kProviderInstance);
            return false;
        }
        if (!g_associateClass(provider, providerClass)) {
            Logf("torch: the provider is not a %s", kProviderDescriptor);
            g_decStrong(provider);
            return false;
        }
        std::string name = HalDeviceName(provider, cameraId);
        AParcel *out = name.empty() ? nullptr :
            Call(provider, kGetCameraDeviceInterface, "getCameraDeviceInterface",
                 [&name](AParcel *in) { return g_writeString(in, name.c_str(), name.size()) == 0; });
        g_decStrong(provider);
        if (out == nullptr) {
            return false;
        }
        binder_status_t st = g_readStrongBinder(out, &device);
        g_parcelDelete(out);
        if (st != 0 || device == nullptr) {
            Logf("torch: no ICameraDevice for %s", name.c_str());
            return false;
        }
        if (!g_associateClass(device, deviceClass)) {
            Logf("torch: %s is not a %s", name.c_str(), kDeviceDescriptor);
            g_decStrong(device);
            return false;
        }
    }

    AParcel *out = Call(device, kSetTorchMode, on ? "setTorchMode(on)" : "setTorchMode(off)",
                        [on](AParcel *in) { return g_writeBool(in, on) == 0; });
    bool ok = out != nullptr;
    if (out != nullptr) {
        g_parcelDelete(out);
    }
    if (ok && on) {
        lit[cameraId] = device;
    } else {
        g_decStrong(device);
    }
    Logf("torch: HAL camera %s %s%s", cameraId.c_str(), on ? "on" : "off", ok ? "" : " FAILED");
    return ok;
}


} // namespace HybrisCamera
} // namespace OHOS
