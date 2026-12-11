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
 * ICameraHostVdi over the Halium camera stack.
 *
 * camera_host loads this through HdfLoadVdi (the name comes from vdiLibList in
 * /vendor/etc/hdfconfig/camera_host_config.hcb) and everything above — the
 * stock HDI service, SA 3008, the camera framework — is unmodified.  Below us
 * is the container's CameraService, reached with the camera2 NDK hosted by
 * libhybris.  See device/board/oniro/docs/hybris_generic/camera_enablement_plan.md.
 */

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "hdf_load_vdi.h"
#include "metadata_utils.h"
#include "parameter.h"
#include <unistd.h>

#include "v1_0/icamera_host_vdi.h"

#include "hybris_camera_common.h"
#include "hybris_camera_device_vdi.h"
#include "hybris_camera_metadata.h"
#include "hybris_camera_service_proxy.h"
#include "hybris_ndk_api.h"

namespace OHOS {
namespace HybrisCamera {

using namespace OHOS::VDI::Camera::V1_0;

class HybrisCameraHost : public ICameraHostVdi {
public:
    HybrisCameraHost() = default;
    ~HybrisCameraHost() override;

    // Kicks off the background bring-up; never blocks camera_host's start.
    void Init();

    int32_t SetCallback(const sptr<ICameraHostVdiCallback> &callbackObj) override;
    int32_t GetCameraIds(std::vector<std::string> &cameraIds) override;
    int32_t GetCameraAbility(const std::string &cameraId, std::vector<uint8_t> &cameraAbility) override;
    int32_t OpenCamera(const std::string &cameraId, const sptr<ICameraDeviceVdiCallback> &callbackObj,
                       sptr<ICameraDeviceVdi> &device) override;
    int32_t SetFlashlight(const std::string &cameraId, bool isEnable) override;
    int32_t CloseAllCameras() override;

private:
    void BringUp();
    bool WaitForAndroid();
    bool Enumerate();
    CameraInfo *FindCamera(const std::string &cameraId);
    void AttachAuxLenses(CameraInfo &back, const std::map<std::string, std::shared_ptr<CameraInfo>> &aux);
    // The torch.  MediaTek: the flashlight core, the LEDs the camera HAL fires
    // as flash (both colour-temperature channels of the back flash).  Without
    // that node (Pixel 6a): ICameraDevice.setTorchMode in the provider HAL.
    bool WriteTorch(const CameraInfo &info, bool on);
    void ReportTorch(const std::string &cameraId, VdiFlashlightStatus status);

    std::mutex lock_;
    const NdkApi *ndk_ = nullptr;
    ACameraManager *manager_ = nullptr;
    std::vector<std::shared_ptr<CameraInfo>> cameras_;
    // Weak on purpose: the only owners of an open device are the HDI service's
    // CameraDeviceService stub and, through it, the client.  Holding a strong
    // reference here would keep the camera open forever when a client dies
    // without calling Close() -- every later OpenCamera would then get
    // CAMERA_BUSY until camera_host was restarted.  With a weak reference the
    // stub's destruction drops the last strong ref and ~HybrisCameraDevice
    // closes the camera for us.
    std::map<std::string, wptr<HybrisCameraDevice>> openDevices_;
    sptr<ICameraHostVdiCallback> callback_;
    std::thread bringUpThread_;
    bool enabled_ = false;
    bool ready_ = false;
    bool torchOn_ = false;
};

namespace {

constexpr int PARAM_VALUE_MAX = 64;
constexpr const char *TORCH_NODE = "/sys/class/flashlight_core/flashlight/flashlight_torch";
constexpr const char *TORCH_CHANNELS[] = { "0 0 0", "0 1 0" }; // type 0 (back), ct 0/1, part 0

bool ParamEquals(const char *key, const char *expected)
{
    char value[PARAM_VALUE_MAX] = { 0 };
    int len = GetParameter(key, "", value, sizeof(value));
    return len > 0 && strcmp(value, expected) == 0;
}

std::string ParamString(const char *key)
{
    char value[PARAM_VALUE_MAX] = { 0 };
    int len = GetParameter(key, "", value, sizeof(value));
    return len > 0 ? std::string(value) : std::string();
}

} // namespace

HybrisCameraHost::~HybrisCameraHost()
{
    if (bringUpThread_.joinable()) {
        bringUpThread_.join();
    }
    (void)CloseAllCameras();
}

void HybrisCameraHost::Init()
{
    enabled_ = ParamEquals(HDI_IMPL_PARAM, HDI_IMPL_VDI);
    if (!enabled_) {
        // Dormant: camera_host binds cleanly and reports no cameras, which is
        // exactly the pre-existing behaviour on devices without this bridge.
        HC_LOGI("%{public}s is not \"%{public}s\" — hybris camera bridge stays dormant",
                HDI_IMPL_PARAM, HDI_IMPL_VDI);
        return;
    }
    HC_LOGI("hybris camera bridge enabled, bringing up in the background");
    bringUpThread_ = std::thread([this]() { BringUp(); });
}

bool HybrisCameraHost::WaitForAndroid()
{
    // Same signal the display and audio bridges wait on: androidd raises it
    // once the container's HAL fleet is up.  minimediaservice (CameraService)
    // and camerahalserver come up in the same wave.
    for (int i = 0; i < ANDROID_READY_TIMEOUT_S; ++i) {
        if (ParamEquals(ANDROID_READY_PARAM, "1")) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    HC_LOGE("%{public}s never came up; giving up on the camera bridge", ANDROID_READY_PARAM);
    return false;
}

void HybrisCameraHost::BringUp()
{
    if (!WaitForAndroid()) {
        return;
    }
    const NdkApi *ndk = LoadNdkApi();
    if (ndk == nullptr) {
        return;
    }

    // Without a media.camera.proxy in the container, CameraService's
    // device-policy query fails closed and every connectDevice() is refused
    // with ERROR_DISABLED.  Halium has no system_server to provide it.
    SetProxyLogger([](const char *msg) { HC_LOGI("%{public}s", msg); });
    if (!EnsureCameraServiceProxy()) {
        HC_LOGE("could not register media.camera.proxy — openCamera will be refused");
    }

    ACameraManager *manager = ndk->ACameraManager_create();
    if (manager == nullptr) {
        HC_LOGE("ACameraManager_create returned null");
        return;
    }
    {
        std::lock_guard<std::mutex> guard(lock_);
        ndk_ = ndk;
        manager_ = manager;
    }

    // CameraService may register after us; poll rather than fail the bind.
    constexpr int ENUM_ATTEMPTS = 30;
    for (int attempt = 0; attempt < ENUM_ATTEMPTS; ++attempt) {
        if (Enumerate()) {
            return;
        }
        std::this_thread::sleep_for(std::chrono::seconds(2));
    }
    HC_LOGE("no cameras appeared after %{public}d attempts", ENUM_ATTEMPTS);
}

bool HybrisCameraHost::Enumerate()
{
    ACameraIdList *ids = nullptr;
    camera_status_t st = ndk_->ACameraManager_getCameraIdList(manager_, &ids);
    if (st != ACAMERA_OK || ids == nullptr) {
        HC_LOGW("getCameraIdList -> %{public}s", NdkStatusName(st));
        return false;
    }
    if (ids->numCameras <= 0) {
        ndk_->ACameraManager_deleteCameraIdList(ids);
        return false;
    }

    // OHOS has one logical camera per position: the primary back and front
    // cameras are exposed, and auxiliary back lenses named by the device
    // params (const.oniro.camera.back_ultrawide / back_macro) join the back
    // camera as lenses (AttachLens) instead of being cameras of their own.
    std::vector<std::shared_ptr<CameraInfo>> found;
    std::map<std::string, std::shared_ptr<CameraInfo>> aux;
    bool haveBack = false;
    bool haveFront = false;
    for (int i = 0; i < ids->numCameras; ++i) {
        ACameraMetadata *chars = nullptr;
        if (ndk_->ACameraManager_getCameraCharacteristics(manager_, ids->cameraIds[i], &chars) !=
                ACAMERA_OK || chars == nullptr) {
            continue;
        }
        auto info = std::make_shared<CameraInfo>();
        info->androidId = ids->cameraIds[i];
        info->vdiId = std::string("android:") + info->androidId;
        bool ok = BuildCameraAbility(ndk_, chars, *info);
        ndk_->ACameraMetadata_free(chars);
        if (!ok) {
            continue;
        }
        if (info->position == OHOS_CAMERA_POSITION_BACK && !haveBack) {
            info->vdiId = CAMERA_ID_BACK;
            haveBack = true;
        } else if (info->position == OHOS_CAMERA_POSITION_FRONT && !haveFront) {
            info->vdiId = CAMERA_ID_FRONT;
            haveFront = true;
        } else {
            aux[info->androidId] = info;
            continue;
        }
        found.push_back(info);
    }
    ndk_->ACameraManager_deleteCameraIdList(ids);
    for (auto &info : found) {
        if (info->position == OHOS_CAMERA_POSITION_BACK) {
            AttachAuxLenses(*info, aux);
        }
    }

    if (found.empty()) {
        return false;
    }
    // Back first so it becomes lcam001 — the framework's default camera.
    std::sort(found.begin(), found.end(),
              [](const std::shared_ptr<CameraInfo> &a, const std::shared_ptr<CameraInfo> &b) {
                  return a->position == OHOS_CAMERA_POSITION_BACK &&
                         b->position != OHOS_CAMERA_POSITION_BACK;
              });

    sptr<ICameraHostVdiCallback> cb;
    {
        std::lock_guard<std::mutex> guard(lock_);
        cameras_ = found;
        ready_ = true;
        cb = callback_;
    }
    HC_LOGI("hybris camera bridge ready with %{public}zu camera(s)", found.size());
    if (cb != nullptr) {
        for (const auto &info : found) {
            cb->OnCameraEvent(info->vdiId, CAMERA_EVENT_DEVICE_ADD);
            cb->OnCameraStatus(info->vdiId, VdiCameraStatus::AVAILABLE);
        }
    }
    return true;
}

void HybrisCameraHost::AttachAuxLenses(CameraInfo &back,
                                       const std::map<std::string, std::shared_ptr<CameraInfo>> &aux)
{
    auto lookup = [&aux](const std::string &id) -> const CameraInfo * {
        auto it = aux.find(id);
        return it == aux.end() ? nullptr : it->second.get();
    };
    std::string uwId = ParamString("const.oniro.camera.back_ultrawide");
    if (const CameraInfo *uw = lookup(uwId)) {
        float scale = std::strtof(ParamString("const.oniro.camera.back_ultrawide_scale").c_str(), nullptr);
        if (!AttachLens(back, *uw, "ultra-wide", scale)) {
            HC_LOGE("android camera %{public}s: not usable as the ultra-wide lens (scale %{public}.2f)",
                    uwId.c_str(), scale);
        }
    } else if (!uwId.empty()) {
        HC_LOGE("ultra-wide lens: no auxiliary back camera \"%{public}s\"", uwId.c_str());
    }
    std::string macroId = ParamString("const.oniro.camera.back_macro");
    if (const CameraInfo *macro = lookup(macroId)) {
        (void)AttachLens(back, *macro, "macro", 1.0f);
    } else if (!macroId.empty()) {
        HC_LOGE("macro lens: no auxiliary back camera \"%{public}s\"", macroId.c_str());
    }
}

CameraInfo *HybrisCameraHost::FindCamera(const std::string &cameraId)
{
    for (const auto &info : cameras_) {
        if (info->vdiId == cameraId) {
            return info.get();
        }
    }
    return nullptr;
}

int32_t HybrisCameraHost::SetCallback(const sptr<ICameraHostVdiCallback> &callbackObj)
{
    std::vector<std::shared_ptr<CameraInfo>> known;
    {
        std::lock_guard<std::mutex> guard(lock_);
        callback_ = callbackObj;
        known = cameras_;
    }
    // Enumeration may already have finished while nobody was listening; the
    // framework only learns about cameras through this callback.
    if (callbackObj != nullptr) {
        for (const auto &info : known) {
            callbackObj->OnCameraStatus(info->vdiId, VdiCameraStatus::AVAILABLE);
        }
    }
    return VDI::Camera::V1_0::NO_ERROR;
}

int32_t HybrisCameraHost::GetCameraIds(std::vector<std::string> &cameraIds)
{
    std::lock_guard<std::mutex> guard(lock_);
    cameraIds.clear();
    for (const auto &info : cameras_) {
        cameraIds.push_back(info->vdiId);
    }
    return VDI::Camera::V1_0::NO_ERROR;
}

int32_t HybrisCameraHost::GetCameraAbility(const std::string &cameraId,
                                           std::vector<uint8_t> &cameraAbility)
{
    std::lock_guard<std::mutex> guard(lock_);
    CameraInfo *info = FindCamera(cameraId);
    if (info == nullptr || info->ability == nullptr) {
        HC_LOGE("no ability for %{public}s", cameraId.c_str());
        return VDI::Camera::V1_0::INVALID_ARGUMENT;
    }
    if (!OHOS::Camera::MetadataUtils::ConvertMetadataToVec(info->ability, cameraAbility)) {
        return VDI::Camera::V1_0::DEVICE_ERROR;
    }
    return VDI::Camera::V1_0::NO_ERROR;
}

int32_t HybrisCameraHost::OpenCamera(const std::string &cameraId,
                                     const sptr<ICameraDeviceVdiCallback> &callbackObj,
                                     sptr<ICameraDeviceVdi> &device)
{
    sptr<HybrisCameraDevice> hybrisDevice;
    ACameraManager *manager = nullptr;
    std::string torchOffForOpen;
    {
        std::lock_guard<std::mutex> guard(lock_);
        CameraInfo *info = FindCamera(cameraId);
        if (info == nullptr || ndk_ == nullptr) {
            HC_LOGE("open of unknown camera %{public}s", cameraId.c_str());
            return VDI::Camera::V1_0::INVALID_ARGUMENT;
        }
        auto existing = openDevices_.find(cameraId);
        if (existing != openDevices_.end()) {
            // A stale entry means the previous owner is gone (a client that
            // died without calling Close()); its device has already closed the
            // camera from ~HybrisCameraDevice, so the id is free again.
            sptr<HybrisCameraDevice> live = existing->second.promote();
            if (live != nullptr && live->IsOpen()) {
                HC_LOGW("camera %{public}s is already open", cameraId.c_str());
                return VDI::Camera::V1_0::CAMERA_BUSY;
            }
            HC_LOGI("reclaiming camera %{public}s from a departed client", cameraId.c_str());
            openDevices_.erase(existing);
        }
        if (info->flashAvailable && torchOn_) {
            // The HAL drives the same LEDs as flash; like Android, opening
            // the camera turns the torch off.
            torchOn_ = !WriteTorch(*info, false);
            if (!torchOn_) {
                torchOffForOpen = info->vdiId;
            }
        }
        hybrisDevice = new (std::nothrow) HybrisCameraDevice(ndk_, info, callbackObj);
        if (hybrisDevice == nullptr) {
            return VDI::Camera::V1_0::INSUFFICIENT_RESOURCES;
        }
        manager = manager_;
    }

    if (!torchOffForOpen.empty()) {
        ReportTorch(torchOffForOpen, VdiFlashlightStatus::FLASHLIGHT_OFF);
    }
    if (!hybrisDevice->Open(manager)) {
        return VDI::Camera::V1_0::DEVICE_ERROR;
    }
    {
        std::lock_guard<std::mutex> guard(lock_);
        openDevices_[cameraId] = hybrisDevice;
    }
    device = hybrisDevice;
    HC_LOGI("opened camera %{public}s", cameraId.c_str());
    return VDI::Camera::V1_0::NO_ERROR;
}

bool HybrisCameraHost::WriteTorch(const CameraInfo &info, bool on)
{
    if (access(TORCH_NODE, W_OK) != 0) {
        return HalSetTorchMode(info.androidId, on);
    }
    bool ok = true;
    if (ParamEquals("ohos.hybris.torch_format", "single")) {
        // Volla Tablet (mimir): this kernel's node takes one value, "1" or
        // "0", and drives the back LED(s) itself; "<type> <ct> <part> <on>"
        // parses as off.
        FILE *fp = fopen(TORCH_NODE, "w");
        if (fp == nullptr) {
            HC_LOGE("torch: cannot open %{public}s: %{public}s", TORCH_NODE, strerror(errno));
            return false;
        }
        ok = fprintf(fp, "%d", on ? 1 : 0) > 0;
        ok = fclose(fp) == 0 && ok;
        HC_LOGI("torch %{public}s%{public}s", on ? "on" : "off", ok ? "" : " (write failed)");
        return ok;
    }
    for (const char *channel : TORCH_CHANNELS) {
        // The node parses one "<type> <ct> <part> <on>" line per write.
        FILE *fp = fopen(TORCH_NODE, "w");
        if (fp == nullptr) {
            HC_LOGE("torch: cannot open %{public}s: %{public}s", TORCH_NODE, strerror(errno));
            return false;
        }
        ok = fprintf(fp, "%s %d", channel, on ? 1 : 0) > 0 && ok;
        ok = fclose(fp) == 0 && ok;
    }
    HC_LOGI("torch %{public}s%{public}s", on ? "on" : "off", ok ? "" : " (write failed)");
    return ok;
}

void HybrisCameraHost::ReportTorch(const std::string &cameraId, VdiFlashlightStatus status)
{
    sptr<ICameraHostVdiCallback> cb;
    {
        std::lock_guard<std::mutex> guard(lock_);
        cb = callback_;
    }
    if (cb != nullptr) {
        cb->OnFlashlightStatus(cameraId, status);
    }
}

int32_t HybrisCameraHost::SetFlashlight(const std::string &cameraId, bool isEnable)
{
    {
        std::lock_guard<std::mutex> guard(lock_);
        CameraInfo *info = FindCamera(cameraId);
        if (info == nullptr || !info->flashAvailable) {
            HC_LOGE("SetFlashlight: %{public}s has no flash", cameraId.c_str());
            return VDI::Camera::V1_0::INVALID_ARGUMENT;
        }
        auto open = openDevices_.find(cameraId);
        if (open != openDevices_.end()) {
            sptr<HybrisCameraDevice> live = open->second.promote();
            if (live != nullptr && live->IsOpen()) {
                return VDI::Camera::V1_0::CAMERA_BUSY; // the camera owns the LEDs now
            }
        }
        if (!WriteTorch(*info, isEnable)) {
            return VDI::Camera::V1_0::DEVICE_ERROR;
        }
        torchOn_ = isEnable;
    }
    ReportTorch(cameraId, isEnable ? VdiFlashlightStatus::FLASHLIGHT_ON : VdiFlashlightStatus::FLASHLIGHT_OFF);
    return VDI::Camera::V1_0::NO_ERROR;
}

int32_t HybrisCameraHost::CloseAllCameras()
{
    std::map<std::string, wptr<HybrisCameraDevice>> devices;
    {
        std::lock_guard<std::mutex> guard(lock_);
        devices.swap(openDevices_);
    }
    // Entries that no longer promote belong to departed clients and have
    // already closed themselves; only the live ones need an explicit Close.
    for (auto &entry : devices) {
        sptr<HybrisCameraDevice> live = entry.second.promote();
        if (live != nullptr) {
            (void)live->Close();
        }
    }
    return VDI::Camera::V1_0::NO_ERROR;
}

// ─── HDF VDI plumbing ───────────────────────────────────────────────────────

static int CreateCameraHostVdiInstance(struct HdfVdiBase *vdiBase)
{
    auto *wrapper = reinterpret_cast<struct VdiWrapperCameraHost *>(vdiBase);
    auto *host = new (std::nothrow) HybrisCameraHost();
    if (host == nullptr) {
        HC_LOGE("failed to allocate the hybris camera host");
        return HDF_FAILURE;
    }
    host->Init();
    wrapper->module = host;
    return HDF_SUCCESS;
}

static int DestoryCameraHostVdiInstance(struct HdfVdiBase *vdiBase)
{
    auto *wrapper = reinterpret_cast<struct VdiWrapperCameraHost *>(vdiBase);
    auto *host = reinterpret_cast<HybrisCameraHost *>(wrapper->module);
    delete host;
    wrapper->module = nullptr;
    return HDF_SUCCESS;
}

static struct VdiWrapperCameraHost g_vdiCameraHost = {
    .base = {
        .moduleVersion = 1,
        .moduleName = "HybrisCameraHostVdi",
        .CreateVdiInstance = CreateCameraHostVdiInstance,
        .DestoryVdiInstance = DestoryCameraHostVdiInstance,
    },
    .module = nullptr,
};

} // namespace HybrisCamera
} // namespace OHOS

HDF_VDI_INIT(OHOS::HybrisCamera::g_vdiCameraHost);
