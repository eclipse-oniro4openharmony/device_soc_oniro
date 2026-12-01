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
 * Vibrator VDI for hybris_generic: drives the LED-class vibrator node the
 * MTK/AWinic haptic drivers expose (/sys/class/leds/vibrator — haptic_hv /
 * aw8692x on the Volla Phone Plinius). No HDF kernel driver is involved: a
 * millisecond count goes to the duration node and the activate node
 * starts/stops the motor.
 *
 * Devices without that node but with a force-feedback input device (the
 * Cirrus cs40l26 on the Pixel 6a) are driven through evdev instead: the
 * same FF_PERIODIC/FF_CUSTOM effects the Pixel vibrator HAL uploads, played
 * with EV_FF events.
 */

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <sys/ioctl.h>
#include <map>
#include <mutex>
#include <string>
#include <unistd.h>
#include <hdf_base.h>
#include <hdf_log.h>
#include "ivibrator_interface_vdi.h"

#define HDF_LOG_TAG hybris_vibrator_vdi

namespace OHOS {
namespace HDI {
namespace Vibrator {
namespace V1_1 {
namespace {

constexpr const char *VIB_DIR = "/sys/class/leds/vibrator";

struct VibNodes {
    const char *activate;
    const char *duration;
};

/* The AWinic haptic_hv driver (aw8692x, Volla Phone Plinius) exports *two*
 * interfaces on the same LED class device, and only one of them honours the
 * requested duration:
 *
 *   activate / duration       a timed_output-style compat shim. Writing 1
 *                             arms a hrtimer and only when it expires does
 *                             the driver fire a single fixed-length RAM
 *                             click through the LED brightness path (the
 *                             kernel prints "ram_select_waveform: duration
 *                             time 0 error" — the brightness path never sees
 *                             a duration). Net effect: the buzz is *late by*
 *                             the requested duration instead of *lasting* it.
 *   activate_aw / duration_aw the real interface, and the one the stock MTK
 *                             AIDL HAL writes. The duration picks a waveform
 *                             index, and anything past the short-click
 *                             threshold plays in RAM-loop mode for exactly as
 *                             long as asked.
 *
 * Init() takes the first pair the driver actually exposes, so the _aw pair
 * wins where it exists and the plain LED-class names remain the fallback for
 * drivers that only expose those (e.g. the Volla X23).
 *
 * The choice goes by existence, not by write access: on the X23 the Halium
 * container's init.rc chowns activate/duration back to system during its own
 * boot, after this host has started, and init.x23.cfg hands them to us again
 * only once the container is up.  A pair that is not writable yet just fails
 * the individual writes until then, instead of failing Init() and leaving
 * the framework with no vibrator at all.
 */
constexpr VibNodes VIB_NODES_STD = { "activate", "duration" };
/* The plain pair is the LED "transient" trigger (Android's init.rc selects it
 * at boot).  Its `state` is the level held *during* the pulse, and it starts
 * at 0: activating with state 0 switches the motor off for `duration` and
 * then on for good.  Android's vibrator HAL writes state=1 before every
 * activation; so do we. */
constexpr const char *VIB_TRANSIENT_STATE = "state";
constexpr VibNodes VIB_NODES_AW = { "activate_aw", "duration_aw" };
constexpr VibNodes VIB_NODE_CANDIDATES[] = { VIB_NODES_AW, VIB_NODES_STD };

/* Preset effects: this motor has no waveform library, so every supported
 * effect maps to a plain buzz of a plausible length. Unknown names must
 * fail with HDF_ERR_INVALID_PARAM (the framework and HATS rely on it). */
const std::map<std::string, uint32_t> g_effectDurationMs = {
    { "haptic.default.effect", 40 },
    { "haptic.clock.timer", 30 },
    { "haptic.long_press.light", 40 },
    { "haptic.long_press.medium", 50 },
    { "haptic.long_press.heavy", 60 },
    { "haptic.fail", 60 },
    { "haptic.charging", 50 },
    { "haptic.slide.light", 20 },
    { "haptic.threshold", 30 },
};

constexpr size_t PATH_LEN = 128;

/* Force-feedback backend (cs40l26). The Pixel HAL plays everything from the
 * RAM wavetable bank of the DSP firmware: index 0 is the long vibration,
 * whose length follows replay.length, and index 3 the short one it uses
 * below 50 ms. */
constexpr int16_t FF_RAM_BANK = 0;
constexpr int16_t FF_WAVE_LONG = 0;
constexpr int16_t FF_WAVE_SHORT = 3;
constexpr uint32_t FF_SHORT_THRESHOLD_MS = 50;
constexpr int FF_GAIN_LEVEL = 100; /* cs40l26 gain is a percentage */
constexpr uint32_t FF_MAX_MS = 0xffff; /* replay.length is 16-bit */

bool TestBit(const unsigned long *bits, int bit)
{
    constexpr int BITS = 8 * sizeof(unsigned long);
    return (bits[bit / BITS] >> (bit % BITS)) & 1UL;
}

/* The first evdev node that can play custom periodic effects, opened O_RDWR. */
int OpenFfDevice(std::string &nameOut)
{
    DIR *dir = opendir("/dev/input");
    if (dir == nullptr) {
        return -1;
    }
    int found = -1;
    while (struct dirent *de = readdir(dir)) {
        if (strncmp(de->d_name, "event", strlen("event")) != 0) {
            continue;
        }
        std::string path = std::string("/dev/input/") + de->d_name;
        int fd = open(path.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            continue;
        }
        unsigned long ff[(FF_MAX + 8 * sizeof(unsigned long)) / (8 * sizeof(unsigned long))] = {};
        if (ioctl(fd, EVIOCGBIT(EV_FF, sizeof(ff)), ff) > 0 &&
            TestBit(ff, FF_PERIODIC) && TestBit(ff, FF_CUSTOM)) {
            char name[64] = {};
            ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name);
            nameOut = path + " (" + name + ")";
            found = fd;
            break;
        }
        close(fd);
    }
    closedir(dir);
    return found;
}

bool MakePath(char (&path)[PATH_LEN], const char *file)
{
    return snprintf(path, PATH_LEN, "%s/%s", VIB_DIR, file) >= 0;
}

bool NodeExists(const char *file)
{
    char path[PATH_LEN];
    return MakePath(path, file) && access(path, F_OK) == 0;
}

int32_t WriteSysfs(const char *file, const std::string &value)
{
    char path[PATH_LEN];
    if (!MakePath(path, file)) {
        return HDF_FAILURE;
    }
    int fd = open(path, O_WRONLY);
    if (fd < 0) {
        HDF_LOGE("%{public}s: open %{public}s failed: %{public}d", __func__, path, errno);
        return HDF_FAILURE;
    }
    ssize_t n = write(fd, value.c_str(), value.size());
    close(fd);
    if (n != static_cast<ssize_t>(value.size())) {
        HDF_LOGE("%{public}s: write %{public}s failed: %{public}d", __func__, path, errno);
        return HDF_FAILURE;
    }
    return HDF_SUCCESS;
}

} // namespace

class HybrisVibratorVdi : public IVibratorInterfaceVdi {
public:
    /* The backend may not exist yet when the host starts: the Pixel 6a's
     * cs40l26 registers its input device only once its DSP firmware has
     * loaded, after vibrator_host is up. Init() never fails for that; the
     * entry points retry until a backend turns up. */
    int32_t Init() override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!EnsureBackendLocked()) {
            HDF_LOGW("%{public}s: no vibrator node under %{public}s and no force-feedback device yet, "
                "will retry on use", __func__, VIB_DIR);
        }
        return HDF_SUCCESS;
    }

    int32_t StartOnce(uint32_t duration) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return BuzzLocked(duration);
    }

    int32_t Start(const std::string &effectType) override
    {
        auto it = g_effectDurationMs.find(effectType);
        if (it == g_effectDurationMs.end()) {
            HDF_LOGW("%{public}s: unknown effect [%{public}s]", __func__, effectType.c_str());
            return HDF_ERR_INVALID_PARAM;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        return BuzzLocked(it->second);
    }

    /* The framework's preset path (MiscdeviceService::PlayPrimitiveEffect →
     * VibratorThread) calls StartByIntensity, never Start(), so without this
     * override every haptic.* preset fell through to the base class, which
     * just logs "only in Hdi return" and reports success — the caller saw no
     * error and the motor never moved. Intensity is ignored on purpose:
     * GetVibratorInfo advertises no intensity support, so the aw8692x `gain`
     * node is left at its calibrated default. */
    int32_t StartByIntensity(const std::string &effectType, uint16_t intensity) override
    {
        HDF_LOGD("%{public}s: effect [%{public}s] intensity %{public}u (intensity ignored)",
            __func__, effectType.c_str(), intensity);
        return Start(effectType);
    }

    int32_t Stop(HdfVibratorModeVdi mode) override
    {
        if (mode >= VDI_VIBRATOR_MODE_BUTT) {
            return HDF_ERR_INVALID_PARAM;
        }
        if (mode == VDI_VIBRATOR_MODE_HDHAPTIC) {
            return HDF_ERR_NOT_SUPPORT; /* no HD-haptic waveform engine on this motor */
        }
        std::lock_guard<std::mutex> lock(mutex_);
        running_ = false;
        if (!EnsureBackendLocked()) {
            return HDF_SUCCESS; /* nothing can be running */
        }
        if (ffFd_ >= 0) {
            return ffPlaying_ < 0 ? HDF_SUCCESS : FfPlayLocked(ffPlaying_, false);
        }
        return WriteSysfs(nodes_.activate, "0");
    }

    int32_t GetVibratorInfo(std::vector<HdfVibratorInfoVdi> &vibratorInfo) override
    {
        HdfVibratorInfoVdi info = {};
        info.isSupportIntensity = false;
        info.isSupportFrequency = false;
        info.intensityMaxValue = 0;
        info.intensityMinValue = 0;
        info.frequencyMaxValue = 0;
        info.frequencyMinValue = 0;
        info.deviceId = -1;
        info.vibratorId = 1;
        info.position = 0;
        info.isLocal = 1;
        vibratorInfo.push_back(info);
        return HDF_SUCCESS;
    }

    int32_t GetDeviceVibratorInfo(std::vector<HdfVibratorInfoVdi> &vibratorInfo) override
    {
        return GetVibratorInfo(vibratorInfo);
    }

    int32_t GetEffectInfo(const std::string &effectType, HdfEffectInfoVdi &effectInfo) override
    {
        auto it = g_effectDurationMs.find(effectType);
        if (it == g_effectDurationMs.end()) {
            effectInfo.isSupportEffect = false;
            effectInfo.duration = 0;
        } else {
            effectInfo.isSupportEffect = true;
            effectInfo.duration = static_cast<int32_t>(it->second);
        }
        return HDF_SUCCESS;
    }

    int32_t IsVibratorRunning(bool &state) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        state = running_;
        return HDF_SUCCESS;
    }

    /* DeviceVibratorInfo overloads (V2_0 service paths) — same single motor. */
    int32_t StartOnce(const V2_0::DeviceVibratorInfo &, uint32_t duration) override
    {
        return StartOnce(duration);
    }

    int32_t Start(const V2_0::DeviceVibratorInfo &, const std::string &effectType) override
    {
        return Start(effectType);
    }

    int32_t StartByIntensity(const V2_0::DeviceVibratorInfo &, const std::string &effectType,
        uint16_t intensity) override
    {
        return StartByIntensity(effectType, intensity);
    }

    int32_t Stop(const V2_0::DeviceVibratorInfo &, HdfVibratorModeVdi mode) override
    {
        return Stop(mode);
    }

    int32_t GetEffectInfo(const V2_0::DeviceVibratorInfo &, const std::string &effectType,
        HdfEffectInfoVdi &effectInfo) override
    {
        return GetEffectInfo(effectType, effectInfo);
    }

    int32_t IsVibratorRunning(const V2_0::DeviceVibratorInfo &, bool &state) override
    {
        return IsVibratorRunning(state);
    }

private:
    bool EnsureBackendLocked()
    {
        if (haveBackend_) {
            return true;
        }
        for (const VibNodes &candidate : VIB_NODE_CANDIDATES) {
            if (!NodeExists(candidate.activate)) {
                continue;
            }
            nodes_ = candidate;
            haveBackend_ = true;
            HDF_LOGI("%{public}s: using %{public}s/{%{public}s,%{public}s}",
                __func__, VIB_DIR, nodes_.duration, nodes_.activate);
            return true;
        }
        std::string ffName;
        ffFd_ = OpenFfDevice(ffName);
        if (ffFd_ >= 0) {
            haveBackend_ = true;
            HDF_LOGI("%{public}s: using force-feedback device %{public}s", __func__, ffName.c_str());
            return true;
        }
        return false;
    }

    int32_t BuzzLocked(uint32_t durationMs)
    {
        /* duration=0 must still succeed (HATS 0300). Don't arm the motor for
         * it: the driver ignores a 0 written to duration_aw, so activating
         * anyway would replay whatever duration was set last. */
        if (durationMs == 0) {
            return HDF_SUCCESS;
        }
        if (!EnsureBackendLocked()) {
            HDF_LOGE("%{public}s: no vibrator backend", __func__);
            return HDF_FAILURE;
        }
        if (ffFd_ >= 0) {
            return FfBuzzLocked(durationMs);
        }
        if (strcmp(nodes_.activate, VIB_NODES_STD.activate) == 0 && NodeExists(VIB_TRANSIENT_STATE) &&
            WriteSysfs(VIB_TRANSIENT_STATE, "1") != HDF_SUCCESS) {
            return HDF_FAILURE;
        }
        if (WriteSysfs(nodes_.duration, std::to_string(durationMs)) != HDF_SUCCESS) {
            return HDF_FAILURE;
        }
        int32_t ret = WriteSysfs(nodes_.activate, "1");
        if (ret == HDF_SUCCESS) {
            running_ = true;
        }
        return ret;
    }

    /* Uploads (or re-uploads, to change its length) the effect for this
     * duration and plays it once. The gain is device-wide and the guest's
     * vibrator HAL changes it too, so it is set before every play. */
    int32_t FfBuzzLocked(uint32_t durationMs)
    {
        int slot = durationMs < FF_SHORT_THRESHOLD_MS ? 1 : 0;
        int16_t wave = slot ? FF_WAVE_SHORT : FF_WAVE_LONG;
        int16_t custom[2] = { FF_RAM_BANK, wave };
        struct ff_effect effect = {};
        effect.type = FF_PERIODIC;
        effect.id = ffIds_[slot];
        effect.replay.length = static_cast<uint16_t>(durationMs > FF_MAX_MS ? FF_MAX_MS : durationMs);
        effect.u.periodic.waveform = FF_CUSTOM;
        effect.u.periodic.custom_data = custom;
        effect.u.periodic.custom_len = 2;
        if (ioctl(ffFd_, EVIOCSFF, &effect) < 0) {
            HDF_LOGE("%{public}s: EVIOCSFF wave %{public}d: %{public}d", __func__, wave, errno);
            return HDF_FAILURE;
        }
        ffIds_[slot] = effect.id;
        struct input_event gain = {};
        gain.type = EV_FF;
        gain.code = FF_GAIN;
        gain.value = FF_GAIN_LEVEL;
        if (write(ffFd_, &gain, sizeof(gain)) != sizeof(gain)) {
            HDF_LOGW("%{public}s: FF_GAIN: %{public}d", __func__, errno);
        }
        if (ffPlaying_ >= 0 && ffPlaying_ != effect.id) {
            FfPlayLocked(ffPlaying_, false);
        }
        int32_t ret = FfPlayLocked(effect.id, true);
        if (ret == HDF_SUCCESS) {
            running_ = true;
        }
        return ret;
    }

    int32_t FfPlayLocked(int id, bool play)
    {
        struct input_event ev = {};
        ev.type = EV_FF;
        ev.code = static_cast<uint16_t>(id);
        ev.value = play ? 1 : 0;
        if (write(ffFd_, &ev, sizeof(ev)) != sizeof(ev)) {
            HDF_LOGE("%{public}s: %{public}s effect %{public}d: %{public}d", __func__,
                play ? "play" : "stop", id, errno);
            return HDF_FAILURE;
        }
        ffPlaying_ = play ? id : -1;
        return HDF_SUCCESS;
    }

    std::mutex mutex_;
    bool running_ = false;
    VibNodes nodes_ = VIB_NODES_STD;
    bool haveBackend_ = false;
    int ffFd_ = -1;
    int ffIds_[2] = { -1, -1 };  /* uploaded long / short effects */
    int ffPlaying_ = -1;
};

static int32_t CreateVibratorVdiInstance(struct HdfVdiBase *vdiBase)
{
    if (vdiBase == nullptr) {
        return HDF_FAILURE;
    }
    struct VdiWrapperVibrator *wrapper = reinterpret_cast<struct VdiWrapperVibrator *>(vdiBase);
    wrapper->vibratorModule = new (std::nothrow) HybrisVibratorVdi();
    return wrapper->vibratorModule ? HDF_SUCCESS : HDF_FAILURE;
}

static int32_t DestroyVibratorVdiInstance(struct HdfVdiBase *vdiBase)
{
    if (vdiBase == nullptr) {
        return HDF_FAILURE;
    }
    struct VdiWrapperVibrator *wrapper = reinterpret_cast<struct VdiWrapperVibrator *>(vdiBase);
    auto *impl = static_cast<HybrisVibratorVdi *>(wrapper->vibratorModule);
    delete impl;
    wrapper->vibratorModule = nullptr;
    return HDF_SUCCESS;
}

static struct VdiWrapperVibrator g_hybrisVibratorVdi = {
    .base = {
        .moduleVersion = 1,
        .moduleName = "vibrator_service",
        .CreateVdiInstance = CreateVibratorVdiInstance,
        .DestoryVdiInstance = DestroyVibratorVdiInstance,
    },
    .vibratorModule = nullptr,
};

extern "C" HDF_VDI_INIT(g_hybrisVibratorVdi);

} // namespace V1_1
} // namespace Vibrator
} // namespace HDI
} // namespace OHOS
