/*
 * Copyright (c) 2024 Eclipse Oniro for OpenHarmony contributors.
 * SPDX-License-Identifier: Apache-2.0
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

#include "hybris_display.h"
#include "hybris_composer_vdi_impl.h"
#include <hdf_base.h>
#include <cstring>
#include <ctime>
#include <memory>
#include <vector>
#include <unordered_map>
#include "display_common.h"
#include "hybris_buffer_layout.h"
#include <hardware/hwcomposer2.h>
#include <system/window.h>
#include <cutils/native_handle.h>
extern "C" {
#include <hybris/common/binding.h>
}

/*
 * Forward-declare the HWC2 C++ types we need for the getChangedCompositionTypes
 * dlsym call without pulling in the heavy HWC2.h (libui, libhardware, etc.).
 *
 * hwcomposer2.h defines the namespace HWC2 block only under HWC2_USE_CPP11,
 * which is not set in our build.  We redeclare the two types we need:
 *   - HWC2::Layer   (opaque class, used as pointer key only)
 *   - HWC2::Composition (enum class : int32_t, values from hwc2_composition_t)
 */
namespace HWC2 {
    class Layer;
    enum class Composition : int32_t {
        Invalid    = 0,  /* HWC2_COMPOSITION_INVALID    */
        Client     = 1,  /* HWC2_COMPOSITION_CLIENT     */
        Device     = 2,  /* HWC2_COMPOSITION_DEVICE     */
        SolidColor = 3,  /* HWC2_COMPOSITION_SOLID_COLOR */
        Cursor     = 4,  /* HWC2_COMPOSITION_CURSOR     */
        Sideband   = 5,  /* HWC2_COMPOSITION_SIDEBAND   */
    };
}

namespace OHOS {
namespace HDI {
namespace DISPLAY {

HybrisDisplay::HybrisDisplay(uint32_t devId, hwc2_compat_display_t* display, hwc2_display_t hwc2Id)
    : devId_(devId), display_(display), hwc2DisplayId_(hwc2Id)
{
}

void HybrisDisplay::Activate()
{
    if (active_) {
        return;
    }
    active_ = true;
    /* Turn on vsync immediately so we get timing from the start */
    hwc2_compat_display_set_vsync_enabled(display_, HWC2_VSYNC_ENABLE);
    hwc2_compat_display_set_power_mode(display_, HWC2_POWER_MODE_ON);
}

HybrisDisplay::~HybrisDisplay()
{
    swVsyncRun_ = false;
    if (swVsyncThread_.joinable()) {
        swVsyncThread_.join();
    }
    if (pendingFences_) {
        hwc2_compat_out_fences_destroy(pendingFences_);
        pendingFences_ = nullptr;
    }
    FreeRetired();
    /* Layers are owned by unique_ptr — destroyed automatically */
}

void HybrisDisplay::FreeRetired()
{
    for (native_handle_t* nh : retiredHandles_) {
        /* The fds belong to the OHOS BufferHandle: delete, never close. */
        native_handle_delete(nh);
    }
    retiredHandles_.clear();
    for (HybrisNativeBuffer* nb : retiredBuffers_) {
        HybrisLayer::FreeNativeBuffer(nb);
    }
    retiredBuffers_.clear();
}

/* ── Layer management ─────────────────────────────────────────────────────── */

int32_t HybrisDisplay::CreateLayer(const LayerInfo& info, uint32_t& layerId)
{
    hwc2_compat_layer_t* hwc2Layer = hwc2_compat_display_create_layer(display_);
    DISPLAY_CHK_RETURN(hwc2Layer == nullptr, HDF_FAILURE,
        DISPLAY_LOGE("hwc2_compat_display_create_layer failed for display %u", devId_));

    layerId = nextLayerId_++;
    auto layer = std::make_unique<HybrisLayer>(hwc2Layer, layerId);

    /*
     * Start all layers as CLIENT composition.
     *
     * Bug 8.16: the MTK HAL often accepts DEVICE for newly created overlay
     * layers (status bar, nav bar) even though they need alpha blending that
     * only works correctly with GPU composition.  When the HAL presents these
     * layers in DEVICE mode, they may be invisible or incorrectly composited
     * until the HAL eventually requests CLIENT on a later frame (which may
     * require a touch interaction or several seconds).
     *
     * By starting all layers as CLIENT and immediately adding them to the
     * sticky set, GPU composition is guaranteed from the first frame.  The
     * HAL sees CLIENT, agrees (numTypes=0), and the client target always
     * contains the correctly blended result.
     */
    CompositionType compType = COMPOSITION_CLIENT;
    if (info.type == LAYER_TYPE_CURSOR) {
        compType = COMPOSITION_CURSOR;
    }
    layer->SetLayerCompositionType(compType);

    /* Initial display frame covering the whole display */
    HWC2DisplayConfig* cfg = hwc2_compat_display_get_active_config(display_);
    if (cfg) {
        IRect region = {0, 0, cfg->width, cfg->height};
        layer->SetLayerRegion(region);
        layer->SetLayerCrop(region);
        free(cfg);
    }

    layers_[layerId] = std::move(layer);

    /* Add to sticky set so PrepareDisplayLayers forces CLIENT before every
     * validateDisplay call.  See Bug 8.16 comment above. */
    stickyClientLayers_[layerId] = static_cast<int32_t>(HWC2::Composition::Client);
    DISPLAY_LOGI("Created layer %u on display %u (sticky CLIENT, %zu total)",
        layerId, devId_, stickyClientLayers_.size());
    return HDF_SUCCESS;
}

int32_t HybrisDisplay::DestroyLayer(uint32_t layerId)
{
    auto it = layers_.find(layerId);
    DISPLAY_CHK_RETURN(it == layers_.end(), HDF_FAILURE,
        DISPLAY_LOGE("Layer %u not found on display %u", layerId, devId_));

    hwc2_compat_display_destroy_layer(display_, it->second->GetHwc2Layer());
    /* A setLayerBuffer of this frame may still be queued in the writer. */
    if (HybrisNativeBuffer* nb = it->second->TakeCurrentBuffer()) {
        retiredBuffers_.push_back(nb);
    }
    layers_.erase(it);
    stickyClientLayers_.erase(layerId);
    pendingClientLayers_.erase(layerId);
    DISPLAY_LOGI("Destroyed layer %u on display %u", layerId, devId_);
    return HDF_SUCCESS;
}

HybrisLayer* HybrisDisplay::GetLayer(uint32_t layerId)
{
    auto it = layers_.find(layerId);
    if (it == layers_.end()) {
        return nullptr;
    }
    return it->second.get();
}

/* ── Display capability / mode queries ───────────────────────────────────── */

int32_t HybrisDisplay::GetDisplayCapability(DisplayCapability& info)
{
    /* Millimetres per inch, for the pixel-density → physical-size conversion. */
    constexpr float MM_PER_INCH = 25.4f;
    /* Volla X23 (6.3", 720×1560) — used when the HAL reports no usable DPI. */
    constexpr uint32_t FALLBACK_PHY_WIDTH_MM  = 65;
    constexpr uint32_t FALLBACK_PHY_HEIGHT_MM = 141;

    info.name = "hybris-hwc2-display";
    info.type = DISP_INTF_MIPI; /* both supported devices have internal MIPI DSI panels */
    info.supportLayers = 16;
    info.virtualDispCount = 0;
    info.supportWriteBack = false;
    info.propertyCount = 0;

    /*
     * phyWidth / phyHeight are the physical panel dimensions in millimetres;
     * DMS turns them back into the xDpi/yDpi it reports to applications
     * (xDpi = pixelWidth * 25.4 / phyWidth_mm).  Derive them from the DPI the
     * Android HWC advertises for the active config rather than hardcoding one
     * device's panel — that keeps the density we report identical to the one
     * the vendor stack uses, on whichever panel we are running.
     *
     * Note this is the *reported* density, not the UI scale factor: OHOS takes
     * its virtual-pixel ratio from the `dpi` entry of the per-device
     * display_manager_config.xml (see
     * vendor/oniro/hybris_generic/custom_conf/window/devices/).
     */
    info.phyWidth  = FALLBACK_PHY_WIDTH_MM;
    info.phyHeight = FALLBACK_PHY_HEIGHT_MM;

    HWC2DisplayConfig* cfg = hwc2_compat_display_get_active_config(display_);
    if (cfg != nullptr) {
        DISPLAY_LOGI("GetDisplayCapability: HWC active config %{public}dx%{public}d "
                     "dpi=%{public}.1fx%{public}.1f",
                     cfg->width, cfg->height, cfg->dpiX, cfg->dpiY);
        if (cfg->dpiX > 0.0f && cfg->width > 0) {
            info.phyWidth = static_cast<uint32_t>(cfg->width * MM_PER_INCH / cfg->dpiX + 0.5f);
        }
        if (cfg->dpiY > 0.0f && cfg->height > 0) {
            info.phyHeight = static_cast<uint32_t>(cfg->height * MM_PER_INCH / cfg->dpiY + 0.5f);
        }
        free(cfg);
    } else {
        DISPLAY_LOGW("GetDisplayCapability: no active config, using fallback panel size");
    }
    DISPLAY_LOGI("GetDisplayCapability: phyWidth=%{public}u mm phyHeight=%{public}u mm",
                 info.phyWidth, info.phyHeight);
    return HDF_SUCCESS;
}

/*
 * HWC2 display configs through the compat layer's C++ API.
 *
 * The C wrapper only exposes the active config, but libhwc2_compat_layer.so
 * exports HWC2::impl::Display::getConfigs() and setActiveConfigWithConstraints(),
 * and hwc2_compat_display_t is { HWC2::Display* self } (impl::Display derives
 * from HWC2::Display alone, so self is a valid impl `this`).  Same ABI
 * reasoning as getChangedCompositionTypes below: libc++ std::__1 on both
 * sides and one shared heap.
 *
 * HWC2::Display::Config layout (libhybris compat/hwc2/HWC2.h):
 *   Display& mDisplay; HWConfigId mId; int32_t mWidth, mHeight;
 *   nsecs_t mVsyncPeriod; float mDpiX, mDpiY; int32_t mConfigGroup;
 * The layout is checked against the active config before it is trusted.
 */
namespace {
struct HwcConfigLayout {
    void* display;
    uint32_t id;
    int32_t width;
    int32_t height;
    int64_t vsyncPeriod;
    float dpiX;
    float dpiY;
    int32_t configGroup;
};
struct VsyncPeriodChangeConstraints {   /* composer V2_4::IComposerClient */
    int64_t desiredTimeNanos;
    bool seamlessRequired;
};
struct VsyncPeriodChangeTimeline {
    int64_t newVsyncAppliedTimeNanos;
    bool refreshRequired;
    int64_t refreshTimeNanos;
};
using GetConfigsFn = std::vector<std::shared_ptr<const HwcConfigLayout>> (*)(const void* self);
using SetActiveConfigFn = int32_t (*)(void* self, uint32_t configId,
    const VsyncPeriodChangeConstraints& constraints, VsyncPeriodChangeTimeline* timeline);

struct HwcDisplaySelf {
    void* self;   /* the layout of hwc2_compat_display_t */
};

void* CompatLayerHandle()
{
    static void* handle = android_dlopen("libhwc2_compat_layer.so", RTLD_LAZY);
    return handle;
}

GetConfigsFn LoadGetConfigsFn()
{
    void* handle = CompatLayerHandle();
    return handle == nullptr ? nullptr : reinterpret_cast<GetConfigsFn>(
        android_dlsym(handle, "_ZNK7android4HWC24impl7Display10getConfigsEv"));
}

SetActiveConfigFn LoadSetActiveConfigFn()
{
    void* handle = CompatLayerHandle();
    return handle == nullptr ? nullptr : reinterpret_cast<SetActiveConfigFn>(android_dlsym(handle,
        "_ZN7android4HWC24impl7Display30setActiveConfigWithConstraintsEjRKNS_8hardware8graphics8"
        "composer4V2_415IComposerClient28VsyncPeriodChangeConstraintsEPNS6_25VsyncPeriodChangeTimelineE"));
}

uint32_t RefreshRateHz(int64_t vsyncPeriodNs)
{
    constexpr int64_t NS_PER_S = 1000000000LL;
    return vsyncPeriodNs > 0 ? static_cast<uint32_t>((NS_PER_S + vsyncPeriodNs / 2) / vsyncPeriodNs) : 60u;
}
} // namespace

void HybrisDisplay::LoadHwcModes()
{
    if (hwcModesLoaded_) {
        return;
    }
    hwcModesLoaded_ = true;
    HWC2DisplayConfig* active = hwc2_compat_display_get_active_config(display_);
    static GetConfigsFn getConfigs = LoadGetConfigsFn();
    if (getConfigs != nullptr && active != nullptr) {
        void* self = reinterpret_cast<HwcDisplaySelf*>(display_)->self;
        auto configs = getConfigs(self);
        bool layoutOk = false;
        for (const auto& c : configs) {
            if (c && c->id == active->id && c->width == active->width && c->height == active->height &&
                c->vsyncPeriod == active->vsyncPeriod) {
                layoutOk = true;
            }
        }
        if (layoutOk) {
            for (const auto& c : configs) {
                if (c) {
                    hwcModes_.push_back({ c->id, c->width, c->height, c->vsyncPeriod });
                    DISPLAY_LOGI("HWC config %{public}u: %{public}dx%{public}d @ %{public}u Hz "
                        "(vsync %{public}lld ns, group %{public}d)", c->id, c->width, c->height,
                        RefreshRateHz(c->vsyncPeriod), static_cast<long long>(c->vsyncPeriod), c->configGroup);
                }
            }
        } else {
            DISPLAY_LOGE("getConfigs: %{public}zu config(s), none matches the active one; "
                "Config layout differs, reporting the active mode only", configs.size());
        }
    }
    if (hwcModes_.empty() && active != nullptr) {
        hwcModes_.push_back({ active->id, active->width, active->height, active->vsyncPeriod });
    }
    if (active != nullptr) {
        if (active->vsyncPeriod > 0) {
            swPeriodNs_ = active->vsyncPeriod;
        }
        free(active);
    }
}

int32_t HybrisDisplay::GetDisplaySupportedModes(std::vector<DisplayModeInfo>& modes)
{
    LoadHwcModes();
    if (hwcModes_.empty()) {
        DISPLAY_LOGE("No display config for display %u", devId_);
        return HDF_FAILURE;
    }
    for (const auto& m : hwcModes_) {
        DisplayModeInfo mode;
        mode.width = m.width;
        mode.height = m.height;
        mode.freshRate = RefreshRateHz(m.vsyncPeriodNs);
        mode.id = static_cast<int32_t>(m.id);
        modes.push_back(mode);
    }
    return HDF_SUCCESS;
}

int32_t HybrisDisplay::GetDisplayMode(uint32_t& modeId)
{
    HWC2DisplayConfig* cfg = hwc2_compat_display_get_active_config(display_);
    DISPLAY_CHK_RETURN(cfg == nullptr, HDF_FAILURE,
        DISPLAY_LOGE("hwc2_compat_display_get_active_config failed"));
    modeId = static_cast<uint32_t>(cfg->id);
    free(cfg);
    return HDF_SUCCESS;
}

int32_t HybrisDisplay::SetDisplayMode(uint32_t modeId)
{
    LoadHwcModes();
    const HwcMode* target = nullptr;
    for (const auto& m : hwcModes_) {
        if (m.id == modeId) {
            target = &m;
        }
    }
    DISPLAY_CHK_RETURN(target == nullptr, HDF_ERR_INVALID_PARAM,
        DISPLAY_LOGE("SetDisplayMode: no mode %{public}u", modeId));
    static SetActiveConfigFn setActive = LoadSetActiveConfigFn();
    DISPLAY_CHK_RETURN(setActive == nullptr, HDF_ERR_NOT_SUPPORT,
        DISPLAY_LOGE("SetDisplayMode: setActiveConfigWithConstraints not found"));
    VsyncPeriodChangeConstraints constraints { NowNs(), false };
    VsyncPeriodChangeTimeline timeline {};
    void* self = reinterpret_cast<HwcDisplaySelf*>(display_)->self;
    int32_t err = setActive(self, modeId, constraints, &timeline);
    DISPLAY_LOGI("SetDisplayMode %{public}u (%{public}u Hz) -> %{public}d, applied in %{public}lld us, "
        "refresh required %{public}d", modeId, RefreshRateHz(target->vsyncPeriodNs), err,
        static_cast<long long>((timeline.newVsyncAppliedTimeNanos - constraints.desiredTimeNanos) / 1000),
        timeline.refreshRequired ? 1 : 0);
    DISPLAY_CHK_RETURN(err != 0, HDF_FAILURE, DISPLAY_LOGE("setActiveConfigWithConstraints failed"));
    swPeriodNs_ = target->vsyncPeriodNs;
    return HDF_SUCCESS;
}

int32_t HybrisDisplay::GetDisplayPowerStatus(DispPowerStatus& status)
{
    status = powerStatus_;
    return HDF_SUCCESS;
}

int32_t HybrisDisplay::SetDisplayPowerStatus(DispPowerStatus status)
{
    DISPLAY_LOGI("HybrisDisplay::SetDisplayPowerStatus devId=%u status=%d", devId_, status);
    int hwc2Mode = OhosToHwc2PowerMode(status);
    hwc2_error_t err = hwc2_compat_display_set_power_mode(display_, hwc2Mode);
    DISPLAY_CHK_RETURN(err != HWC2_ERROR_NONE, HDF_FAILURE,
        DISPLAY_LOGE("hwc2_compat_display_set_power_mode failed: %d", err));
    powerStatus_ = status;

    /*
     * Belt-and-braces: HWC2's POWER_OFF blanks panel composition but does NOT
     * drive the backlight on MediaTek Halium devices (backlight is a separate
     * LED/PWM controller).  Force the backlight to 0 here so the display
     * fully blanks even if the OHOS brightness path is bypassed.
     */
    if (status == POWER_STATUS_OFF) {
        HybrisComposerVdiImpl::WriteBacklight(0);
    }
    return HDF_SUCCESS;
}

/* ── Vsync ────────────────────────────────────────────────────────────────── */

int32_t HybrisDisplay::SetDisplayVsyncEnabled(bool enabled)
{
    DISPLAY_LOGI("HybrisDisplay::SetDisplayVsyncEnabled devId=%u enabled=%d", devId_, enabled);
    vsyncEnabled_ = enabled;
    if (enabled) {
        EnsureSwVsyncThread();
    }
    int hwc2Enabled = enabled ? HWC2_VSYNC_ENABLE : HWC2_VSYNC_DISABLE;
    hwc2_error_t err = hwc2_compat_display_set_vsync_enabled(display_, hwc2Enabled);
    DISPLAY_CHK_RETURN(err != HWC2_ERROR_NONE, HDF_FAILURE,
        DISPLAY_LOGE("hwc2_compat_display_set_vsync_enabled failed: %d", err));
    return HDF_SUCCESS;
}

int32_t HybrisDisplay::RegDisplayVBlankCallback(VBlankCallback cb, void* data)
{
    DISPLAY_LOGI("RegDisplayVBlankCallback devId=%u cb=%{public}d", devId_, cb != nullptr);
    vblankCb_ = cb;
    vblankData_ = data;
    return HDF_SUCCESS;
}

void HybrisDisplay::OnVsync(int64_t timestampNs)
{
    lastHwVsyncNs_ = NowNs();
    if (vblankCb_) {
        vblankCb_(vsyncSeq_++, static_cast<uint64_t>(timestampNs), vblankData_);
    }
}

int64_t HybrisDisplay::NowNs()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

void HybrisDisplay::EnsureSwVsyncThread()
{
    bool expected = false;
    if (!swVsyncRun_.compare_exchange_strong(expected, true)) {
        return; /* already running */
    }
    swVsyncThread_ = std::thread([this]() { SwVsyncLoop(); });
}

void HybrisDisplay::SwVsyncLoop()
{
    /* The active mode's period: the sampler in render_service phase-locks
     * to whatever cadence we deliver. */
    /* Consider hardware vsync "alive" if a callback landed in the last 100 ms;
     * the fallback then stays silent and the real signal wins. */
    constexpr int64_t kHwSilenceNs = 100000000;
    bool active = false;
    int64_t lastIdleLogNs = 0;
    while (swVsyncRun_) {
        struct timespec ts = { 0, static_cast<long>(swPeriodNs_.load()) };
        nanosleep(&ts, nullptr);
        if (!vsyncEnabled_ || vblankCb_ == nullptr) {
            int64_t now = NowNs();
            if (now - lastIdleLogNs > 5000000000LL) {
                DISPLAY_LOGI("sw-vsync idle: enabled=%{public}d cb=%{public}d",
                    vsyncEnabled_.load(), vblankCb_ != nullptr);
                lastIdleLogNs = now;
            }
            continue;
        }
        int64_t now = NowNs();
        if (now - lastHwVsyncNs_.load() < kHwSilenceNs) {
            if (active) {
                DISPLAY_LOGI("sw-vsync: hardware vsync alive — fallback yielding");
                active = false;
            }
            continue;
        }
        if (!active) {
            DISPLAY_LOGI("sw-vsync: no hardware vsync — fallback generating %{public}lld ns ticks",
                static_cast<long long>(swPeriodNs_.load()));
            active = true;
        }
        if (now - lastIdleLogNs > 5000000000LL) {
            DISPLAY_LOGI("sw-vsync active: seq=%{public}u", vsyncSeq_.load());
            lastIdleLogNs = now;
        }
        vblankCb_(vsyncSeq_++, static_cast<uint64_t>(now), vblankData_);
    }
}

/* ── Composition ─────────────────────────────────────────────────────────── */

/*
 * HWC2::Display::getChangedCompositionTypes function pointer.
 *
 * This C++ method exists in the prebuilt libhwc2_compat_layer.so but has no
 * C wrapper.  We load it once via android_dlsym using its mangled name.
 *
 * Calling convention (ARM64 AAPCS):
 *   x0 = this (HWC2::Display*)
 *   x1 = outTypes (std::unordered_map<HWC2::Layer*, HWC2::Composition>*)
 *   return x0 = HWC2::Error (int32_t, 0 = None)
 *
 * ABI assumption: both Android 12 and OHOS 6.1 use LLVM libc++ (std::__1).
 * The std::__1::unordered_map internal layout is stable across LLVM versions
 * 12–17, and libhybris hooks malloc/free so both sides share one heap.
 */
using GetChangedTypesFn = int32_t(*)(void* displaySelf,
    std::unordered_map<HWC2::Layer*, HWC2::Composition>* outTypes);

static GetChangedTypesFn LoadGetChangedTypesFn()
{
    void* handle = android_dlopen("libhwc2_compat_layer.so", RTLD_LAZY);
    if (!handle) {
        DISPLAY_LOGW("android_dlopen libhwc2_compat_layer.so failed");
        return nullptr;
    }
    auto fn = reinterpret_cast<GetChangedTypesFn>(android_dlsym(handle,
        "_ZN4HWC27Display26getChangedCompositionTypesEPNSt3__113unordered_mapIPNS_5LayerENS_"
        "11CompositionENS1_4hashIS4_EENS1_8equal_toIS4_EENS1_9allocatorINS1_4pairIKS4_S5_EEEEEE"));
    DISPLAY_LOGI("getChangedCompositionTypes symbol: %s", fn ? "FOUND" : "NOT FOUND");
    return fn;
}

int32_t HybrisDisplay::PrepareDisplayLayers(bool& needFlushFb)
{
    uint32_t numTypes = 0;
    uint32_t numRequests = 0;

    /*
     * Force all sticky CLIENT layers to CLIENT on the HAL before validateDisplay.
     *
     * render_service calls SetLayerCompositionType(DEVICE) for every layer at
     * the start of each frame (its default).  If validateDisplay sees DEVICE for
     * a sticky CLIENT layer, the MTK HAL may accept it (numTypes=0) →
     * acceptDisplayChanges commits DEVICE → presentDisplay ignores the client
     * target, scanning out raw layer buffers instead → status bar / nav bar
     * disappear on every other frame (the frames where the HAL accepted DEVICE
     * rather than requesting CLIENT).
     *
     * By setting CLIENT on sticky layers before validate, the HAL always sees
     * CLIENT for them → numTypes=0 (no disagreement) → acceptDisplayChanges
     * commits CLIENT → presentDisplay always uses the GPU client target.
     */
    for (const auto& kv : stickyClientLayers_) {
        auto it = layers_.find(kv.first);
        if (it != layers_.end()) {
            it->second->SetLayerCompositionType(COMPOSITION_CLIENT);
        }
    }

    hwc2_error_t err = hwc2_compat_display_validate(display_, &numTypes, &numRequests);

    if (err != HWC2_ERROR_HAS_CHANGES && err != HWC2_ERROR_NONE) {
        DISPLAY_LOGE("hwc2_compat_display_validate failed: %d", err);
        needFlushFb = true;
        return HDF_FAILURE;
    }

    /*
     * Accept HAL composition changes immediately after validate, before
     * returning to render_service.  This keeps the accept call spec-compliant:
     * render_service's SetLayerCompositionType calls happen after accept (allowed),
     * not between validate and accept (forbidden by HWC2 spec).
     */
    hwc2_compat_display_accept_changes(display_);

    if (numTypes == 0) {
        if (stickyClientLayers_.empty()) {
            /* Pure DEVICE steady-state — no GPU composite needed */
            DISPLAY_LOGD("PrepareDisplayLayers devId=%u: numTypes=0 numRequests=%u (DEVICE)",
                devId_, numRequests);
            needFlushFb = false;
            needsClientComposition_ = false;
            pendingClientLayers_.clear();
        } else {
            /*
             * HAL agrees with the current composition types (numTypes==0).
             * Because render_service already set the sticky CLIENT layers to CLIENT
             * on the previous frame, the HAL sees CLIENT for them and returns
             * numTypes==0.  We must keep reporting them as CLIENT and keep
             * needFlushFb=true so render_service continues to GPU-composite and
             * call SetDisplayClientBuffer — otherwise the HAL would present a stale
             * client target.
             */
            DISPLAY_LOGD("PrepareDisplayLayers devId=%u: numTypes=0 numRequests=%u "
                "(%zu sticky CLIENT layer(s) — maintaining)",
                devId_, numRequests, stickyClientLayers_.size());
            pendingClientLayers_ = stickyClientLayers_;
            needsClientComposition_ = true;
            needFlushFb = true;
        }
        return HDF_SUCCESS;
    }

    /*
     * numTypes > 0: HAL wants to change some layers' composition type.
     *
     * Use getChangedCompositionTypes (dlsym'd from the prebuilt .so) to find
     * exactly which layers the HAL changed to CLIENT.  Add them to
     * stickyClientLayers_ — from this point on they stay CLIENT permanently
     * (until destroyed).  This prevents the DEVICE↔CLIENT oscillation that
     * causes the EGL surface destruction race / status-bar flicker.
     *
     * Fallback (symbol unavailable): pendingClientLayers_ stays empty, which
     * suppresses layer transitions and avoids the HAL freeze from a missing
     * SetDisplayClientBuffer (stale client target risk, but no worse than before).
     */
    static GetChangedTypesFn s_fn = LoadGetChangedTypesFn();

    if (s_fn) {
        /*
         * Read HWC2::Display* from the opaque hwc2_compat_display_t.
         * struct hwc2_compat_display { HWC2::Display* self; } — first field.
         */
        void* displaySelf = *reinterpret_cast<void**>(display_);

        std::unordered_map<HWC2::Layer*, HWC2::Composition> changedTypes;
        int32_t fnErr = s_fn(displaySelf, &changedTypes);

        if (fnErr == 0 /* HWC2::Error::None */) {
            /*
             * Reverse-map HWC2::Layer* → our layer ID.
             * struct hwc2_compat_layer_t { HWC2::Layer* self; } — first field.
             */
            for (const auto& entry : changedTypes) {
                void* hwc2LayerPtr = entry.first;
                HWC2::Composition comp = entry.second;
                for (const auto& kv : layers_) {
                    void* layerSelf = *reinterpret_cast<void**>(kv.second->GetHwc2Layer());
                    if (layerSelf == hwc2LayerPtr) {
                        uint32_t layerId = kv.first;
                        int32_t compInt = static_cast<int32_t>(comp);
                        bool isNew = (stickyClientLayers_.find(layerId) == stickyClientLayers_.end());
                        stickyClientLayers_[layerId] = compInt;
                        DISPLAY_LOGW("PrepareDisplayLayers devId=%u: layer %u → "
                            "composition %d (%s sticky CLIENT)",
                            devId_, layerId, compInt, isNew ? "NEW" : "already");
                        break;
                    }
                }
            }
            DISPLAY_LOGW("PrepareDisplayLayers devId=%u: %u HAL-changed layer(s); "
                "%zu total sticky CLIENT layer(s)",
                devId_, static_cast<uint32_t>(changedTypes.size()),
                stickyClientLayers_.size());
        } else {
            DISPLAY_LOGW("PrepareDisplayLayers devId=%u: getChangedCompositionTypes "
                "returned error %d", devId_, fnErr);
        }
    } else {
        DISPLAY_LOGW("PrepareDisplayLayers devId=%u: %u type change(s), "
            "getChangedCompositionTypes unavailable — suppressing layer transitions",
            devId_, numTypes);
    }

    /* Report all sticky CLIENT layers (new ones trigger one-time transition) */
    pendingClientLayers_ = stickyClientLayers_;
    needsClientComposition_ = !pendingClientLayers_.empty();
    needFlushFb = true;  /* always provide client target when numTypes > 0 */
    return HDF_SUCCESS;
}

int32_t HybrisDisplay::GetDisplayCompChange(std::vector<uint32_t>& layerIds,
    std::vector<int32_t>& types)
{
    layerIds.clear();
    types.clear();

    if (!needsClientComposition_ || pendingClientLayers_.empty()) {
        /*
         * Either steady-state DEVICE (numTypes==0) or fallback mode where we
         * suppress all layer transitions to avoid the EGL surface destruction race.
         */
        return HDF_SUCCESS;
    }

    /*
     * Report exactly the layers the HAL changed to CLIENT (from
     * getChangedCompositionTypes).  render_service will call
     * SetLayerCompositionType(CLIENT) only for these layers and
     * GPU-composite them into the client target.  All other layers keep
     * their DEVICE EGL window surfaces — no destruction race.
     */
    for (const auto& entry : pendingClientLayers_) {
        uint32_t layerId = entry.first;
        int32_t comp     = entry.second;
        /* Only report CLIENT transitions — Device/Cursor etc. are already set */
        if (comp == static_cast<int32_t>(HWC2::Composition::Client)) {
            layerIds.push_back(layerId);
            types.push_back(COMPOSITION_CLIENT);
        }
    }
    return HDF_SUCCESS;
}

int32_t HybrisDisplay::SetDisplayClientBuffer(const BufferHandle& buffer, int32_t fence)
{
    /*
     * Build an ANativeWindowBuffer from the OHOS BufferHandle so we can pass
     * it to hwc2_compat_display_set_client_target.
     */
    int numFds = 1 + buffer.reserveFds;
    /* The trailing kPtrSlots slots are the buffer VDI's bookkeeping, not part
     * of the handle — exclude them before handing the handle to HWC2. */
    int numInts = (buffer.reserveInts >= kPtrSlots) ? (buffer.reserveInts - kPtrSlots)
                                                    : buffer.reserveInts;

    native_handle_t* nh = native_handle_create(numFds, numInts);
    DISPLAY_CHK_RETURN(nh == nullptr, HDF_FAILURE,
        DISPLAY_LOGE("native_handle_create failed for client buffer"));

    nh->data[0] = buffer.fd;
    for (uint32_t i = 0; i < buffer.reserveFds; i++) {
        nh->data[1 + i] = buffer.reserve[i];
    }
    for (int i = 0; i < numInts; i++) {
        nh->data[numFds + i] = buffer.reserve[buffer.reserveFds + i];
    }

    ANativeWindowBuffer nb;
    memset(&nb, 0, sizeof(nb));
    nb.common.magic   = ANDROID_NATIVE_BUFFER_MAGIC;
    nb.common.version = sizeof(ANativeWindowBuffer);
    nb.width  = buffer.width;
    nb.height = buffer.height;
    /* OHOS stores stride in BYTES; Android ANativeWindowBuffer expects PIXELS. */
    {
        uint32_t bpp = HybrisBytesPerPixelOhos(static_cast<uint32_t>(buffer.format));
        nb.stride = (bpp > 0) ? (buffer.stride / static_cast<int32_t>(bpp)) : buffer.stride;
    }
    nb.format = buffer.format;
    nb.usage  = static_cast<uint64_t>(buffer.usage);
    nb.layerCount = 1;
    nb.handle = nh;

    DISPLAY_LOGD("SetDisplayClientBuffer fd=%{public}d fence=%{public}d", buffer.fd, fence);
    hwc2_error_t err = hwc2_compat_display_set_client_target(display_,
        0, &nb, fence, HAL_DATASPACE_UNKNOWN);

    // Not freed here: the composer's command writer serialises the handle
    // only at the next execute() (see retiredHandles_). The FDs inside belong
    // to the OHOS BufferHandle and are never closed by us.
    retiredHandles_.push_back(nh);

    DISPLAY_CHK_RETURN(err != HWC2_ERROR_NONE, HDF_FAILURE,
        DISPLAY_LOGE("hwc2_compat_display_set_client_target failed: %d", err));
    return HDF_SUCCESS;
}

int32_t HybrisDisplay::GetDisplayReleaseFence(std::vector<uint32_t>& layerIds,
    std::vector<int32_t>& fences)
{
    if (!pendingFences_) {
        layerIds.clear();
        fences.clear();
        return HDF_SUCCESS;
    }

    for (auto& kv : layers_) {
        int32_t fd = hwc2_compat_out_fences_get_fence(pendingFences_,
            kv.second->GetHwc2Layer());
        if (fd >= 0) {
            layerIds.push_back(kv.first);
            fences.push_back(fd);
        }
    }

    hwc2_compat_out_fences_destroy(pendingFences_);
    pendingFences_ = nullptr;
    return HDF_SUCCESS;
}

int32_t HybrisDisplay::Commit(int32_t& fence)
{
    /* acceptDisplayChanges was already called in PrepareDisplayLayers */

    if (pendingFences_) {
        hwc2_compat_out_fences_destroy(pendingFences_);
        pendingFences_ = nullptr;
    }

    hwc2_error_t err = hwc2_compat_display_get_release_fences(display_, &pendingFences_);
    if (err != HWC2_ERROR_NONE) {
        DISPLAY_LOGW("hwc2_compat_display_get_release_fences failed: %d", err);
    }

    int32_t presentFence = -1;
    err = hwc2_compat_display_present(display_, &presentFence);
    /* execute() has serialised (or dropped) every queued handle by now. */
    FreeRetired();
    DISPLAY_LOGD("HybrisDisplay::Commit devId=%{public}u presentFence=%{public}d err=%{public}d", devId_, presentFence, err);
    DISPLAY_CHK_RETURN(err != HWC2_ERROR_NONE, HDF_FAILURE,
        DISPLAY_LOGE("hwc2_compat_display_present failed: %d", err));

    fence = presentFence;
    return HDF_SUCCESS;
}

/* ── Static helpers ──────────────────────────────────────────────────────── */

int32_t HybrisDisplay::OhosToHwc2PowerMode(DispPowerStatus status)
{
    switch (status) {
        case POWER_STATUS_ON:      return HWC2_POWER_MODE_ON;
        case POWER_STATUS_STANDBY: return HWC2_POWER_MODE_DOZE;
        case POWER_STATUS_SUSPEND: return HWC2_POWER_MODE_DOZE_SUSPEND;
        case POWER_STATUS_OFF:     return HWC2_POWER_MODE_OFF;
        default:                   return HWC2_POWER_MODE_ON;
    }
}

} // namespace DISPLAY
} // namespace HDI
} // namespace OHOS
