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

#include "hybris_stream_operator_vdi.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <unistd.h>

#include "surface_type.h"
#include "surface_buffer.h"
#include "video_key_info.h"

#include "hybris_camera_common.h"
#include "hybris_camera_device_vdi.h"

namespace OHOS {
namespace HybrisCamera {
namespace {

// Buffers requested for a BLOB stream are linear; the reference VDI asks for a
// fixed 24 MB slab because the encoded size is unknown until the frame lands.
constexpr int32_t BLOB_BUFFER_BYTES = 24 * 1024 * 1024;
constexpr int32_t STRIDE_ALIGNMENT = 8;
constexpr int32_t REQUEST_TIMEOUT_MS = 0;
constexpr int32_t READER_MAX_IMAGES = 4;
constexpr int32_t BLOB_READER_MAX_IMAGES = 2;

bool IsBlobFormat(int32_t pixelFormat)
{
    return pixelFormat == GRAPHIC_PIXEL_FMT_BLOB;
}

// Trims the padding the HAL leaves after the JPEG's EOI marker so the photo
// consumer is told the true encoded length.
int32_t JpegLength(const uint8_t *data, int32_t len)
{
    constexpr int32_t MIN_JPEG = 4;
    if (data == nullptr || len < MIN_JPEG) {
        return len;
    }
    for (int32_t i = len - 2; i >= 2; --i) {
        if (data[i] == 0xff && data[i + 1] == 0xd9) {
            return i + 2;
        }
    }
    return len;
}

/* True when the JPEG has an APP1 "Exif" segment before its first scan. */
bool HasExif(const uint8_t *data, int32_t len)
{
    if (data == nullptr || len < 4 || data[0] != 0xff || data[1] != 0xd8) {
        return false;
    }
    int32_t pos = 2;
    while (pos + 4 <= len && data[pos] == 0xff) {
        uint8_t marker = data[pos + 1];
        int32_t segLen = (data[pos + 2] << 8) | data[pos + 3];
        if (marker == 0xda || segLen < 2) {
            return false;
        }
        if (marker == 0xe1 && segLen >= 8 && pos + 10 <= len && memcmp(&data[pos + 4], "Exif\0\0", 6) == 0) {
            return true;
        }
        pos += 2 + segLen;
    }
    return false;
}

/*
 * Copies a JPEG that has no EXIF into dst with a minimal APP1 segment right
 * after the SOI, carrying only the Orientation tag for `degrees` (the
 * clockwise rotation the picture needs to be viewed upright, as asked with
 * ACAMERA_JPEG_ORIENTATION). The Pixel 6a's HAL neither rotates its stills
 * nor writes EXIF, so without this every photo shows sideways. Returns the
 * new length, or -1 if it does not fit.
 */
int32_t CopyWithExifOrientation(uint8_t *dst, int32_t cap, const uint8_t *src, int32_t len, int32_t degrees)
{
    uint16_t orientation = 1;
    switch (((degrees % 360) + 360) % 360) {
        case 90: orientation = 6; break;
        case 180: orientation = 3; break;
        case 270: orientation = 8; break;
        default: break;
    }
    // FFE1, length 34: "Exif\0\0", big-endian TIFF header, IFD0 with one
    // entry (0x0112 SHORT x1), no next IFD.
    const uint8_t app1[] = {
        0xff, 0xe1, 0x00, 0x22, 'E', 'x', 'i', 'f', 0x00, 0x00,
        'M', 'M', 0x00, 0x2a, 0x00, 0x00, 0x00, 0x08,
        0x00, 0x01,
        0x01, 0x12, 0x00, 0x03, 0x00, 0x00, 0x00, 0x01,
        static_cast<uint8_t>(orientation >> 8), static_cast<uint8_t>(orientation & 0xff), 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00,
    };
    const int32_t total = len + static_cast<int32_t>(sizeof(app1));
    if (len < 2 || total > cap) {
        return -1;
    }
    dst[0] = 0xff;
    dst[1] = 0xd8;
    (void)memcpy(dst + 2, app1, sizeof(app1));
    (void)memcpy(dst + 2 + sizeof(app1), src + 2, static_cast<size_t>(len - 2));
    return total;
}

/*
 * Repairs the EXIF orientation tag of a freshly encoded still.
 *
 * When ACAMERA_JPEG_ORIENTATION asks for a rotation, the MT6878 HAL rotates the
 * pixels itself but then writes 0 into the EXIF Orientation tag.  0 is not a
 * legal value (1..8 are), so every decoder is free to guess: OHOS' media
 * library ends up showing such photos rotated in the gallery even though the
 * pixels are already upright.  The pixels are correct, so the honest tag is 1
 * ("upper-left", no further rotation).  Only an out-of-range value is touched --
 * a HAL that writes a real orientation keeps it.
 */
void FixupExifOrientation(uint8_t *data, int32_t len)
{
    constexpr int32_t APP1_MIN = 12;               // SOI + APP1 marker/length/"Exif\0\0"
    constexpr uint16_t TAG_ORIENTATION = 0x0112;
    constexpr int32_t IFD_ENTRY_BYTES = 12;
    if (data == nullptr || len < APP1_MIN || data[0] != 0xff || data[1] != 0xd8) {
        return;
    }
    // Locate the APP1/Exif segment by walking the marker chain from the SOI.
    int32_t pos = 2;
    while (pos + 4 <= len && data[pos] == 0xff) {
        uint8_t marker = data[pos + 1];
        int32_t segLen = (data[pos + 2] << 8) | data[pos + 3];
        if (segLen < 2 || pos + 2 + segLen > len) {
            return;
        }
        if (marker == 0xe1 && segLen >= 8 && memcmp(&data[pos + 4], "Exif\0\0", 6) == 0) {
            break;
        }
        if (marker == 0xda) { // start of scan: no EXIF present
            return;
        }
        pos += 2 + segLen;
    }
    if (pos + 4 > len || data[pos] != 0xff || data[pos + 1] != 0xe1) {
        return;
    }
    const int32_t tiff = pos + 10;                 // start of the TIFF header
    if (tiff + 8 > len) {
        return;
    }
    const bool little = (data[tiff] == 'I' && data[tiff + 1] == 'I');
    const bool big = (data[tiff] == 'M' && data[tiff + 1] == 'M');
    if (!little && !big) { // not a TIFF header after all
        return;
    }
    auto rd16 = [&](int32_t at) -> uint16_t {
        return little ? static_cast<uint16_t>(data[at] | (data[at + 1] << 8))
                      : static_cast<uint16_t>((data[at] << 8) | data[at + 1]);
    };
    auto wr16 = [&](int32_t at, uint16_t v) {
        data[at]     = little ? static_cast<uint8_t>(v & 0xff) : static_cast<uint8_t>(v >> 8);
        data[at + 1] = little ? static_cast<uint8_t>(v >> 8) : static_cast<uint8_t>(v & 0xff);
    };
    uint32_t ifdOff = little
        ? (data[tiff + 4] | (data[tiff + 5] << 8) | (data[tiff + 6] << 16) |
           (static_cast<uint32_t>(data[tiff + 7]) << 24))
        : ((static_cast<uint32_t>(data[tiff + 4]) << 24) | (data[tiff + 5] << 16) |
           (data[tiff + 6] << 8) | data[tiff + 7]);
    const int64_t ifd = static_cast<int64_t>(tiff) + ifdOff;
    if (ifd + 2 > len) {
        return;
    }
    const uint16_t entries = rd16(static_cast<int32_t>(ifd));
    for (uint16_t i = 0; i < entries; i++) {
        const int64_t entry = ifd + 2 + static_cast<int64_t>(i) * IFD_ENTRY_BYTES;
        if (entry + IFD_ENTRY_BYTES > len) {
            return;
        }
        if (rd16(static_cast<int32_t>(entry)) != TAG_ORIENTATION) {
            continue;
        }
        // SHORT value, stored left-aligned in the 4-byte value field.
        const uint16_t value = rd16(static_cast<int32_t>(entry) + 8);
        if (value == 0 || value > 8) {
            wr16(static_cast<int32_t>(entry) + 8, 1);
            HC_LOGI("repaired invalid EXIF orientation %{public}u -> 1", value);
        }
        return;
    }
}

bool HasSize(const std::vector<StreamSize> &sizes, int32_t w, int32_t h)
{
    return std::any_of(sizes.begin(), sizes.end(),
                       [w, h](const StreamSize &s) { return s.width == w && s.height == h; });
}

// The size a lens should produce for a stream it cannot serve at the stream's
// own size: same aspect ratio, the smallest at least as large, else the
// largest; any aspect only if none matches.  `sizes` is sorted largest first.
StreamSize PickLensSize(const std::vector<StreamSize> &sizes, int32_t w, int32_t h)
{
    constexpr double ASPECT_TOLERANCE = 0.02;
    const double aspect = static_cast<double>(w) / h;
    const StreamSize *best = nullptr;
    for (const auto &s : sizes) {
        if (std::fabs(static_cast<double>(s.width) / s.height - aspect) > ASPECT_TOLERANCE) {
            continue;
        }
        if (best == nullptr || (s.width >= w && s.height >= h)) {
            best = &s; // largest first: the last fitting one is the smallest
        }
    }
    if (best == nullptr && !sizes.empty()) {
        best = &sizes[0];
    }
    return best != nullptr ? *best : StreamSize { w, h };
}

} // namespace

HybrisStreamOperator::HybrisStreamOperator(const NdkApi *ndk, HybrisCameraDevice *device,
                                           const sptr<IStreamOperatorVdiCallback> &callback)
    : ndk_(ndk), device_(device), callback_(callback)
{
}

HybrisStreamOperator::~HybrisStreamOperator()
{
    Shutdown();
}

int32_t HybrisStreamOperator::IsStreamsSupported(VdiOperationMode /*mode*/,
                                                 const std::vector<uint8_t> & /*modeSetting*/,
                                                 const std::vector<VdiStreamInfo> &infos,
                                                 VdiStreamSupportType &type)
{
    // camera2 negotiates the real combination at createCaptureSession; anything
    // we would reject here the HAL would reject there with a clearer error.
    type = infos.empty() ? NOT_SUPPORTED : DYNAMIC_SUPPORTED;
    return VDI::Camera::V1_0::NO_ERROR;
}

int32_t HybrisStreamOperator::CreateStreams(const std::vector<VdiStreamInfo> &streamInfos)
{
    std::lock_guard<std::mutex> guard(lock_);
    for (const auto &info : streamInfos) {
        if (streams_.count(info.streamId_) != 0) {
            HC_LOGW("stream %{public}d already exists", info.streamId_);
            continue;
        }
        auto stream = std::make_shared<Stream>();
        stream->info = info;
        stream->isBlob = IsBlobFormat(info.format_);

        if (info.bufferQueue_ == nullptr || info.bufferQueue_->producer_ == nullptr) {
            HC_LOGE("stream %{public}d has no buffer producer", info.streamId_);
            return VDI::Camera::V1_0::INVALID_ARGUMENT;
        }
        stream->surface = OHOS::Surface::CreateSurfaceAsProducer(info.bufferQueue_->producer_);
        if (stream->surface == nullptr) {
            HC_LOGE("stream %{public}d: CreateSurfaceAsProducer failed", info.streamId_);
            return VDI::Camera::V1_0::INSUFFICIENT_RESOURCES;
        }

        int32_t readerFormat = stream->isBlob ? AIMAGE_FORMAT_JPEG : AIMAGE_FORMAT_YUV_420_888;
        int32_t maxImages = stream->isBlob ? BLOB_READER_MAX_IMAGES : READER_MAX_IMAGES;
        media_status_t ms = ndk_->AImageReader_new(info.width_, info.height_, readerFormat,
                                                   maxImages, &stream->reader);
        if (ms != AMEDIA_OK || stream->reader == nullptr) {
            HC_LOGE("stream %{public}d: AImageReader_new(%{public}dx%{public}d fmt=0x%{public}x) "
                    "failed: %{public}d",
                    info.streamId_, info.width_, info.height_, readerFormat, ms);
            return VDI::Camera::V1_0::INSUFFICIENT_RESOURCES;
        }

        stream->listenerCtx = std::make_unique<ListenerCtx>();
        stream->listenerCtx->self = this;
        stream->listenerCtx->streamId = info.streamId_;
        AImageReader_ImageListener listener { stream->listenerCtx.get(), OnImageAvailable };
        ndk_->AImageReader_setImageListener(stream->reader, &listener);

        ndk_->AImageReader_getWindow(stream->reader, &stream->window);
        if (stream->window == nullptr) {
            HC_LOGE("stream %{public}d: AImageReader_getWindow returned null", info.streamId_);
            return VDI::Camera::V1_0::INSUFFICIENT_RESOURCES;
        }
        streams_[info.streamId_] = stream;
        HC_LOGI("created stream %{public}d %{public}dx%{public}d fmt=%{public}d intent=%{public}d "
                "blob=%{public}d",
                info.streamId_, info.width_, info.height_, info.format_,
                static_cast<int>(info.intent_), stream->isBlob ? 1 : 0);
    }
    return VDI::Camera::V1_0::NO_ERROR;
}

void HybrisStreamOperator::DestroyStream(const std::shared_ptr<Stream> &stream)
{
    if (stream->target != nullptr) {
        ndk_->ACameraOutputTarget_free(stream->target);
        stream->target = nullptr;
    }
    if (stream->output != nullptr) {
        // The container itself is rebuilt from scratch on every commit, so the
        // output only has to be freed, never unlinked.
        ndk_->ACaptureSessionOutput_free(stream->output);
        stream->output = nullptr;
    }
    if (stream->reader != nullptr) {
        ndk_->AImageReader_setImageListener(stream->reader, nullptr);
        ndk_->AImageReader_delete(stream->reader);
        stream->reader = nullptr;
        stream->window = nullptr;
    }
    for (auto &entry : stream->lensReaders) {
        if (entry.second.reader != nullptr) {
            ndk_->AImageReader_setImageListener(entry.second.reader, nullptr);
            ndk_->AImageReader_delete(entry.second.reader);
        }
    }
    stream->lensReaders.clear();
    stream->listenerCtx.reset(); // safe now: the reader can no longer call us
    stream->surface = nullptr;
}

void HybrisStreamOperator::CloseSession(ACameraCaptureSession *session, ACaptureRequest *repeating,
                                        ACaptureSessionOutputContainer *outputs)
{
    if (session != nullptr) {
        ndk_->ACameraCaptureSession_stopRepeating(session);
        ndk_->ACameraCaptureSession_close(session);
    }
    if (repeating != nullptr) {
        ndk_->ACaptureRequest_free(repeating);
    }
    if (outputs != nullptr) {
        ndk_->ACaptureSessionOutputContainer_free(outputs);
    }
}

int32_t HybrisStreamOperator::ReleaseStreams(const std::vector<int32_t> &streamIds)
{
    std::vector<std::shared_ptr<Stream>> doomed;
    {
        std::lock_guard<std::mutex> guard(lock_);
        for (int32_t id : streamIds) {
            auto it = streams_.find(id);
            if (it == streams_.end()) {
                continue;
            }
            doomed.push_back(it->second);
            streams_.erase(it);
        }
    }
    for (const auto &stream : doomed) {
        DestroyStream(stream);
        HC_LOGI("released stream %{public}d", stream->info.streamId_);
    }
    return VDI::Camera::V1_0::NO_ERROR;
}

int32_t HybrisStreamOperator::CommitStreams(VdiOperationMode /*mode*/,
                                            const std::vector<uint8_t> &modeSetting)
{
    std::lock_guard<std::mutex> switchGuard(switchLock_);
    // A camera2 session is immutable, so a re-commit means tearing the old one
    // down first — with the lock released (see CloseSession).  The framework
    // does this whenever the stream set changes.
    int want = 0;
    {
        ACameraCaptureSession *oldSession = nullptr;
        ACaptureRequest *oldRepeating = nullptr;
        ACaptureSessionOutputContainer *oldOutputs = nullptr;
        {
            std::lock_guard<std::mutex> guard(lock_);
            std::swap(oldSession, session_);
            std::swap(oldRepeating, repeatingRequest_);
            std::swap(oldOutputs, outputs_);
            committed_ = false;
            want = device_ != nullptr ? DesiredLensLocked() : 0;
        }
        CloseSession(oldSession, oldRepeating, oldOutputs);
    }
    // No session left on the device, so this is the moment to change lens.
    if (device_ != nullptr && want != device_->ActiveLens()) {
        (void)device_->SwitchLens(want);
    }

    std::lock_guard<std::mutex> guard(lock_);
    if (device_ == nullptr || device_->NdkDevice() == nullptr) {
        return VDI::Camera::V1_0::CAMERA_CLOSED;
    }
    if (streams_.empty()) {
        return VDI::Camera::V1_0::INVALID_ARGUMENT;
    }
    int32_t rc = BuildSessionLocked();
    if (rc == VDI::Camera::V1_0::NO_ERROR) {
        HC_LOGI("committed %{public}zu stream(s) on the %{public}s lens, modeSetting=%{public}zu bytes",
                streams_.size(), device_->ActiveLensInfo().role.c_str(), modeSetting.size());
    }
    return rc;
}

ANativeWindow *HybrisStreamOperator::WindowForLensLocked(Stream &stream, int lens)
{
    const CameraInfo *info = device_->Info();
    if (lens == 0 || lens < 0 || static_cast<size_t>(lens) >= info->lenses.size()) {
        return stream.window;
    }
    const LensInfo &lensInfo = info->lenses[lens];
    const auto &sizes = stream.isBlob ? lensInfo.jpegSizes : lensInfo.yuvSizes;
    if (HasSize(sizes, stream.info.width_, stream.info.height_)) {
        return stream.window;
    }
    auto it = stream.lensReaders.find(lens);
    if (it != stream.lensReaders.end()) {
        return it->second.window;
    }
    StreamSize size = PickLensSize(sizes, stream.info.width_, stream.info.height_);
    LensReader lr;
    int32_t readerFormat = stream.isBlob ? AIMAGE_FORMAT_JPEG : AIMAGE_FORMAT_YUV_420_888;
    int32_t maxImages = stream.isBlob ? BLOB_READER_MAX_IMAGES : READER_MAX_IMAGES;
    if (ndk_->AImageReader_new(size.width, size.height, readerFormat, maxImages, &lr.reader) != AMEDIA_OK ||
        lr.reader == nullptr) {
        HC_LOGE("stream %{public}d: no %{public}dx%{public}d reader for the %{public}s lens",
                stream.info.streamId_, size.width, size.height, lensInfo.role.c_str());
        return nullptr;
    }
    AImageReader_ImageListener listener { stream.listenerCtx.get(), OnImageAvailable };
    ndk_->AImageReader_setImageListener(lr.reader, &listener);
    ndk_->AImageReader_getWindow(lr.reader, &lr.window);
    stream.lensReaders[lens] = lr;
    HC_LOGI("stream %{public}d (%{public}dx%{public}d): the %{public}s lens delivers %{public}dx%{public}d",
            stream.info.streamId_, stream.info.width_, stream.info.height_, lensInfo.role.c_str(),
            size.width, size.height);
    return lr.window;
}

int32_t HybrisStreamOperator::BuildSessionLocked()
{
    const int lens = device_->ActiveLens();
    ndk_->ACaptureSessionOutputContainer_create(&outputs_);
    if (outputs_ == nullptr) {
        return VDI::Camera::V1_0::INSUFFICIENT_RESOURCES;
    }
    for (auto &entry : streams_) {
        auto &stream = entry.second;
        if (stream->output != nullptr) {
            ndk_->ACaptureSessionOutput_free(stream->output);
            stream->output = nullptr;
        }
        if (stream->target != nullptr) {
            ndk_->ACameraOutputTarget_free(stream->target);
            stream->target = nullptr;
        }
        ANativeWindow *window = WindowForLensLocked(*stream, lens);
        if (window == nullptr) {
            return VDI::Camera::V1_0::INSUFFICIENT_RESOURCES;
        }
        camera_status_t st = ndk_->ACaptureSessionOutput_create(window, &stream->output);
        if (st != ACAMERA_OK) {
            HC_LOGE("stream %{public}d: ACaptureSessionOutput_create -> %{public}s", entry.first,
                    NdkStatusName(st));
            return VDI::Camera::V1_0::INSUFFICIENT_RESOURCES;
        }
        ndk_->ACaptureSessionOutputContainer_add(outputs_, stream->output);
        ndk_->ACameraOutputTarget_create(window, &stream->target);
    }

    ACameraCaptureSession_stateCallbacks stateCb {};
    stateCb.context = this;
    stateCb.onClosed = OnSessionClosed;
    stateCb.onReady = OnSessionReady;
    stateCb.onActive = OnSessionActive;

    camera_status_t st = ndk_->ACameraDevice_createCaptureSession(device_->NdkDevice(), outputs_,
                                                                 &stateCb, &session_);
    if (st != ACAMERA_OK || session_ == nullptr) {
        HC_LOGE("createCaptureSession -> %{public}s (%{public}zu streams)", NdkStatusName(st),
                streams_.size());
        session_ = nullptr;
        return VDI::Camera::V1_0::DEVICE_ERROR;
    }
    committed_ = true;
    return VDI::Camera::V1_0::NO_ERROR;
}

int HybrisStreamOperator::DesiredLensLocked()
{
    const CameraInfo *info = device_->Info();
    if (info->lenses.size() <= 1) {
        return 0;
    }
    float zoom = 1.0f;
    bool macro = false;
    // The capture's settings are a snapshot from when it started; what the
    // device was told since is newer.
    ReadLensControls(streamingSettings_, zoom, macro);
    ReadLensControls(device_->LatestSettings(), zoom, macro);
    if (macro && info->macro >= 0) {
        return info->macro;
    }
    constexpr float EPSILON = 0.001f;
    if (zoom < 1.0f - EPSILON && info->ultraWide >= 0) {
        return info->ultraWide;
    }
    return 0;
}

bool HybrisStreamOperator::AnyStreamingLocked()
{
    return std::any_of(streams_.begin(), streams_.end(), [](const auto &entry) {
        return entry.second->streaming && entry.second->captureId >= 0;
    });
}

void HybrisStreamOperator::SettingsChanged()
{
    std::lock_guard<std::mutex> switchGuard(switchLock_);
    ACameraCaptureSession *oldSession = nullptr;
    ACaptureRequest *oldRepeating = nullptr;
    ACaptureSessionOutputContainer *oldOutputs = nullptr;
    int want = 0;
    {
        std::lock_guard<std::mutex> guard(lock_);
        if (!committed_ || session_ == nullptr || device_ == nullptr) {
            return; // the next commit picks the lens and settings up
        }
        want = DesiredLensLocked();
        if (want == device_->ActiveLens()) {
            if (AnyStreamingLocked()) {
                (void)RepeatLocked();
            }
            return;
        }
        std::swap(oldSession, session_);
        std::swap(oldRepeating, repeatingRequest_);
        std::swap(oldOutputs, outputs_);
        committed_ = false;
    }
    HC_LOGI("switching %{public}s to its %{public}s lens", device_->Info()->vdiId.c_str(),
            device_->Info()->lenses[want].role.c_str());
    CloseSession(oldSession, oldRepeating, oldOutputs);
    (void)device_->SwitchLens(want);

    std::lock_guard<std::mutex> guard(lock_);
    if (device_->NdkDevice() == nullptr || BuildSessionLocked() != VDI::Camera::V1_0::NO_ERROR) {
        HC_LOGE("no session after the lens switch");
        device_->ReportError(VdiErrorType::DRIVER_ERROR, 0);
        return;
    }
    if (AnyStreamingLocked()) {
        (void)RepeatLocked();
    }
}

int32_t HybrisStreamOperator::GetStreamAttributes(std::vector<VdiStreamAttribute> &attributes)
{
    std::lock_guard<std::mutex> guard(lock_);
    attributes.clear();
    for (const auto &entry : streams_) {
        const auto &stream = entry.second;
        VdiStreamAttribute attr {};
        attr.streamId_ = stream->info.streamId_;
        attr.width_ = stream->info.width_;
        attr.height_ = stream->info.height_;
        attr.overrideFormat_ = stream->info.format_;
        attr.overrideDataspace_ = stream->info.dataspace_;
        attr.producerUsage_ = static_cast<int32_t>(BUFFER_USAGE_CPU_READ | BUFFER_USAGE_CPU_WRITE |
                                                  BUFFER_USAGE_MEM_DMA);
        attr.producerBufferCount_ = stream->isBlob ? BLOB_READER_MAX_IMAGES : READER_MAX_IMAGES;
        attr.maxBatchCaptureCount_ = 1;
        attr.maxCaptureCount_ = 1;
        attributes.push_back(attr);
    }
    return VDI::Camera::V1_0::NO_ERROR;
}

int32_t HybrisStreamOperator::AttachBufferQueue(int32_t streamId,
                                                const sptr<BufferProducerSequenceable> &bufferProducer)
{
    std::lock_guard<std::mutex> guard(lock_);
    auto it = streams_.find(streamId);
    if (it == streams_.end() || bufferProducer == nullptr ||
        bufferProducer->producer_ == nullptr) {
        return VDI::Camera::V1_0::INVALID_ARGUMENT;
    }
    it->second->surface = OHOS::Surface::CreateSurfaceAsProducer(bufferProducer->producer_);
    return it->second->surface != nullptr ? VDI::Camera::V1_0::NO_ERROR
                                          : VDI::Camera::V1_0::INSUFFICIENT_RESOURCES;
}

int32_t HybrisStreamOperator::DetachBufferQueue(int32_t streamId)
{
    std::lock_guard<std::mutex> guard(lock_);
    auto it = streams_.find(streamId);
    if (it == streams_.end()) {
        return VDI::Camera::V1_0::INVALID_ARGUMENT;
    }
    it->second->surface = nullptr;
    return VDI::Camera::V1_0::NO_ERROR;
}

int32_t HybrisStreamOperator::Capture(int32_t captureId, const VdiCaptureInfo &info, bool isStreaming)
{
    std::vector<int32_t> targets;
    int32_t rc;
    {
        std::lock_guard<std::mutex> switchGuard(switchLock_);
        rc = SubmitCapture(captureId, info, isStreaming, targets);
    }
    if (rc != VDI::Camera::V1_0::NO_ERROR) {
        return rc;
    }
    // Outside the lock: this is a binder call back into the framework.
    sptr<IStreamOperatorVdiCallback> cb;
    {
        std::lock_guard<std::mutex> guard(lock_);
        cb = callback_;
    }
    if (cb != nullptr) {
        cb->OnCaptureStarted(captureId, targets);
    }
    HC_LOGI("capture %{public}d started (streaming=%{public}d, %{public}zu stream(s))", captureId,
            isStreaming ? 1 : 0, targets.size());
    return VDI::Camera::V1_0::NO_ERROR;
}

int32_t HybrisStreamOperator::SubmitCapture(int32_t captureId, const VdiCaptureInfo &info,
                                            bool isStreaming, std::vector<int32_t> &targets)
{
    std::lock_guard<std::mutex> guard(lock_);
    if (!committed_ || session_ == nullptr || device_ == nullptr) {
        HC_LOGE("capture %{public}d before a session exists", captureId);
        return VDI::Camera::V1_0::INVALID_ARGUMENT;
    }

    for (int32_t streamId : info.streamIds_) {
        auto it = streams_.find(streamId);
        if (it == streams_.end() || it->second->target == nullptr) {
            HC_LOGE("capture %{public}d references unknown stream %{public}d", captureId, streamId);
            return VDI::Camera::V1_0::INVALID_ARGUMENT;
        }
    }

    /*
     * Streaming captures share the session's single repeating request.  OHOS
     * runs preview and video as two concurrent streaming captures, so each
     * one must ADD its streams to the repeat rather than replace it:
     * replacing it made the viewfinder freeze the moment recording started
     * (the repeat then only fed the encoder).
     */
    if (isStreaming) {
        for (int32_t streamId : info.streamIds_) {
            auto &stream = streams_[streamId];
            stream->captureId = captureId;
            stream->streaming = true;
            stream->shutterCallback = info.enableShutterCallback_;
            stream->frameCount = 0;
            targets.push_back(streamId);
        }
        streamingSettings_ = info.captureSetting_;
        return RepeatLocked();
    }

    ACaptureRequest *request = nullptr;
    camera_status_t st = ndk_->ACameraDevice_createCaptureRequest(device_->NdkDevice(),
                                                                  TEMPLATE_STILL_CAPTURE, &request);
    if (st != ACAMERA_OK || request == nullptr) {
        HC_LOGE("createCaptureRequest -> %{public}s", NdkStatusName(st));
        return VDI::Camera::V1_0::DEVICE_ERROR;
    }

    int32_t jpegOrientation = 0;
    if (!FindJpegOrientation(info.captureSetting_, jpegOrientation)) {
        (void)FindJpegOrientation(device_->LatestSettings(), jpegOrientation);
    }
    for (int32_t streamId : info.streamIds_) {
        auto it = streams_.find(streamId);
        it->second->jpegOrientation = jpegOrientation;
        ndk_->ACaptureRequest_addTarget(request, it->second->target);
        it->second->captureId = captureId;
        it->second->streaming = isStreaming;
        it->second->shutterCallback = info.enableShutterCallback_;
        it->second->frameCount = 0;
        targets.push_back(streamId);
    }

    // Device-wide settings first (UpdateSettings), then whatever this capture
    // carries — the per-capture settings win, matching the OHOS contract.
    ApplySettingsToRequest(ndk_, device_->LatestSettings(), *device_->Info(), device_->ActiveLensInfo(), request);
    ApplySettingsToRequest(ndk_, info.captureSetting_, *device_->Info(), device_->ActiveLensInfo(), request);

    ACameraCaptureSession_captureCallbacks capCb {};
    capCb.context = this;
    capCb.onCaptureStarted = OnCaptureStartedCb;
    capCb.onCaptureProgressed = nullptr;
    capCb.onCaptureCompleted = OnCaptureCompletedCb;
    capCb.onCaptureFailed = OnCaptureFailedCb;
    capCb.onCaptureSequenceCompleted = OnSequenceCompletedCb;
    capCb.onCaptureSequenceAborted = OnSequenceAbortedCb;
    capCb.onCaptureBufferLost = OnBufferLostCb;

    st = ndk_->ACameraCaptureSession_capture(session_, &capCb, 1, &request, nullptr);
    ndk_->ACaptureRequest_free(request);
    if (st != ACAMERA_OK) {
        HC_LOGE("capture -> %{public}s", NdkStatusName(st));
        return VDI::Camera::V1_0::DEVICE_ERROR;
    }
    return VDI::Camera::V1_0::NO_ERROR;
}

int32_t HybrisStreamOperator::RepeatLocked()
{
    bool hasVideo = false;
    std::vector<int32_t> ids;
    for (auto &entry : streams_) {
        auto &stream = entry.second;
        if (stream->streaming && stream->captureId >= 0 && stream->target != nullptr) {
            ids.push_back(entry.first);
            hasVideo = hasVideo || stream->info.intent_ == VDI::Camera::V1_0::VIDEO;
        }
    }
    if (ids.empty()) {
        return VDI::Camera::V1_0::NO_ERROR;
    }
    // RECORD keeps the frame rate steady and enables the video 3A tuning.
    ACameraDevice_request_template tmpl = hasVideo ? TEMPLATE_RECORD : TEMPLATE_PREVIEW;
    ACaptureRequest *request = nullptr;
    camera_status_t st = ndk_->ACameraDevice_createCaptureRequest(device_->NdkDevice(), tmpl, &request);
    if (st != ACAMERA_OK || request == nullptr) {
        HC_LOGE("createCaptureRequest -> %{public}s", NdkStatusName(st));
        return VDI::Camera::V1_0::DEVICE_ERROR;
    }
    for (int32_t id : ids) {
        ndk_->ACaptureRequest_addTarget(request, streams_[id]->target);
    }
    // The capture's snapshot first, then what the device was told since.
    ApplySettingsToRequest(ndk_, streamingSettings_, *device_->Info(), device_->ActiveLensInfo(), request);
    ApplySettingsToRequest(ndk_, device_->LatestSettings(), *device_->Info(), device_->ActiveLensInfo(), request);

    ACameraCaptureSession_captureCallbacks capCb {};
    capCb.context = this;
    capCb.onCaptureStarted = OnCaptureStartedCb;
    capCb.onCaptureProgressed = nullptr;
    capCb.onCaptureCompleted = OnCaptureCompletedCb;
    capCb.onCaptureFailed = OnCaptureFailedCb;
    capCb.onCaptureSequenceCompleted = OnSequenceCompletedCb;
    capCb.onCaptureSequenceAborted = OnSequenceAbortedCb;
    capCb.onCaptureBufferLost = OnBufferLostCb;

    // setRepeatingRequest replaces the running repeat in place, so there is
    // no gap and no stopRepeating (which would wait on callbacks that need
    // lock_).  The NDK keeps its own copy of the request.
    st = ndk_->ACameraCaptureSession_setRepeatingRequest(session_, &capCb, 1, &request, nullptr);
    if (st != ACAMERA_OK) {
        HC_LOGE("setRepeatingRequest -> %{public}s", NdkStatusName(st));
        ndk_->ACaptureRequest_free(request);
        return VDI::Camera::V1_0::DEVICE_ERROR;
    }
    if (repeatingRequest_ != nullptr) {
        ndk_->ACaptureRequest_free(repeatingRequest_);
    }
    repeatingRequest_ = request;
    HC_LOGI("repeating %{public}zu stream(s), template %{public}s", ids.size(),
            hasVideo ? "RECORD" : "PREVIEW");
    return VDI::Camera::V1_0::NO_ERROR;
}

int32_t HybrisStreamOperator::CancelCapture(int32_t captureId)
{
    std::vector<VdiCaptureEndedInfo> ended;
    ACameraCaptureSession *stopSession = nullptr;
    ACaptureRequest *staleRequest = nullptr;
    sptr<IStreamOperatorVdiCallback> cb;
    {
        std::lock_guard<std::mutex> guard(lock_);
        bool wasStreaming = false;
        for (auto &entry : streams_) {
            auto &stream = entry.second;
            if (stream->captureId != captureId) {
                continue;
            }
            wasStreaming = wasStreaming || stream->streaming;
            VdiCaptureEndedInfo info {};
            info.streamId_ = stream->info.streamId_;
            info.frameCount_ = static_cast<int32_t>(stream->frameCount);
            ended.push_back(info);
            stream->captureId = -1;
            stream->streaming = false;
        }
        if (wasStreaming) {
            bool othersStreaming = false;
            for (auto &entry : streams_) {
                othersStreaming = othersStreaming || (entry.second->streaming && entry.second->captureId >= 0);
            }
            if (othersStreaming) {
                // e.g. recording stopped while the preview runs on: keep the rest.
                (void)RepeatLocked();
            } else {
                stopSession = session_;
                std::swap(staleRequest, repeatingRequest_);
            }
        }
        cb = callback_;
    }
    // stopRepeating waits for capture callbacks, which take lock_.
    if (stopSession != nullptr) {
        ndk_->ACameraCaptureSession_stopRepeating(stopSession);
    }
    if (staleRequest != nullptr) {
        ndk_->ACaptureRequest_free(staleRequest);
    }
    if (cb != nullptr && !ended.empty()) {
        cb->OnCaptureEnded(captureId, ended);
    }
    HC_LOGI("capture %{public}d cancelled (%{public}zu stream(s))", captureId, ended.size());
    return VDI::Camera::V1_0::NO_ERROR;
}

int32_t HybrisStreamOperator::ChangeToOfflineStream(const std::vector<int32_t> & /*streamIds*/,
                                                    const sptr<IStreamOperatorVdiCallback> & /*cb*/,
                                                    sptr<IOfflineStreamOperatorVdi> & /*op*/)
{
    return VDI::Camera::V1_0::METHOD_NOT_SUPPORTED;
}

void HybrisStreamOperator::Shutdown()
{
    ACameraCaptureSession *session = nullptr;
    ACaptureRequest *repeating = nullptr;
    ACaptureSessionOutputContainer *outputs = nullptr;
    std::map<int32_t, std::shared_ptr<Stream>> streams;
    {
        std::lock_guard<std::mutex> guard(lock_);
        std::swap(session, session_);
        std::swap(repeating, repeatingRequest_);
        std::swap(outputs, outputs_);
        streams.swap(streams_);
        committed_ = false;
    }
    // Session first: it must stop feeding the readers before they are deleted.
    CloseSession(session, repeating, outputs);
    for (auto &entry : streams) {
        DestroyStream(entry.second);
    }
}

std::shared_ptr<HybrisStreamOperator::Stream> HybrisStreamOperator::FindStream(int32_t streamId)
{
    auto it = streams_.find(streamId);
    return it == streams_.end() ? nullptr : it->second;
}

// ─── frame delivery ─────────────────────────────────────────────────────────

void HybrisStreamOperator::OnImageAvailable(void *context, AImageReader *reader)
{
    auto *ctx = static_cast<ListenerCtx *>(context);
    if (ctx != nullptr && ctx->self != nullptr) {
        ctx->self->HandleImage(ctx->streamId, reader);
    }
}

void HybrisStreamOperator::HandleImage(int32_t streamId, AImageReader *reader)
{
    AImage *image = nullptr;
    if (ndk_->AImageReader_acquireNextImage(reader, &image) != AMEDIA_OK || image == nullptr) {
        return;
    }
    int64_t timestamp = 0;
    ndk_->AImage_getTimestamp(image, &timestamp);

    std::shared_ptr<Stream> stream;
    int32_t captureId = -1;
    bool shutter = false;
    bool streaming = false;
    bool firstImage = false;
    {
        std::lock_guard<std::mutex> guard(lock_);
        stream = FindStream(streamId);
        if (stream == nullptr || stream->surface == nullptr) {
            ndk_->AImage_delete(image);
            return;
        }
        captureId = stream->captureId;
        shutter = stream->shutterCallback;
        streaming = stream->streaming;
        firstImage = stream->frameCount == 0;
    }

    bool delivered = stream->isBlob ? DeliverBlob(*stream, image, timestamp)
                                    : DeliverYuv(*stream, image, timestamp);
    if (firstImage) {
        int32_t w = 0;
        int32_t h = 0;
        int32_t fmt = 0;
        ndk_->AImage_getWidth(image, &w);
        ndk_->AImage_getHeight(image, &h);
        ndk_->AImage_getFormat(image, &fmt);
        HC_LOGI("stream %{public}d: first image %{public}dx%{public}d fmt=0x%{public}x "
                "delivered=%{public}d captureId=%{public}d",
                streamId, w, h, fmt, delivered ? 1 : 0, captureId);
    }
    ndk_->AImage_delete(image);
    if (!delivered || captureId < 0) {
        return;
    }

    uint32_t count = 0;
    {
        std::lock_guard<std::mutex> guard(lock_);
        stream->frameCount++;
        count = stream->frameCount;
    }
    if (callback_ == nullptr) {
        return;
    }
    if (shutter) {
        callback_->OnFrameShutter(captureId, { streamId }, static_cast<uint64_t>(timestamp));
    }
    if (!streaming) {
        // A one-shot capture is only complete once its buffer has been handed
        // to the consumer; without this the photo path waits forever.
        VdiCaptureEndedInfo ended {};
        ended.streamId_ = streamId;
        ended.frameCount_ = static_cast<int32_t>(count);
        callback_->OnCaptureEnded(captureId, { ended });
        std::lock_guard<std::mutex> guard(lock_);
        stream->captureId = -1;
    }
}

bool HybrisStreamOperator::DeliverYuv(Stream &stream, AImage *image, int64_t timestamp)
{
    int32_t planeCount = 0;
    ndk_->AImage_getNumberOfPlanes(image, &planeCount);
    constexpr int32_t YUV_PLANES = 3;
    if (planeCount < YUV_PLANES) {
        HC_LOGE("stream %{public}d: expected 3 planes, got %{public}d", stream.info.streamId_,
                planeCount);
        return false;
    }
    int32_t width = 0;
    int32_t height = 0;
    ndk_->AImage_getWidth(image, &width);
    ndk_->AImage_getHeight(image, &height);
    if (width != stream.info.width_ || height != stream.info.height_) {
        return DeliverYuvScaled(stream, image, timestamp, width, height);
    }

    uint8_t *y = nullptr;
    uint8_t *u = nullptr;
    uint8_t *v = nullptr;
    int yLen = 0;
    int uLen = 0;
    int vLen = 0;
    int32_t yStride = 0;
    int32_t uStride = 0;
    int32_t uPixStride = 0;
    ndk_->AImage_getPlaneData(image, 0, &y, &yLen);
    ndk_->AImage_getPlaneData(image, 1, &u, &uLen);
    ndk_->AImage_getPlaneData(image, 2, &v, &vLen);
    ndk_->AImage_getPlaneRowStride(image, 0, &yStride);
    ndk_->AImage_getPlaneRowStride(image, 1, &uStride);
    ndk_->AImage_getPlanePixelStride(image, 1, &uPixStride);
    if (y == nullptr || u == nullptr || v == nullptr) {
        return false;
    }

    OHOS::sptr<OHOS::SurfaceBuffer> sb = nullptr;
    int32_t fence = -1;
    OHOS::BufferRequestConfig config {};
    config.width = stream.info.width_;
    config.height = stream.info.height_;
    config.format = stream.info.format_;
    config.strideAlignment = STRIDE_ALIGNMENT;
    config.usage = BUFFER_USAGE_CPU_READ | BUFFER_USAGE_CPU_WRITE | BUFFER_USAGE_MEM_DMA;
    config.timeout = REQUEST_TIMEOUT_MS;
    OHOS::SurfaceError err = stream.surface->RequestBuffer(sb, fence, config);
    if (fence >= 0) {
        close(fence);
    }
    if (err != OHOS::SURFACE_ERROR_OK || sb == nullptr) {
        // Dropping is the right answer: blocking here stalls the Android
        // reader and the HAL starts losing buffers instead.
        if (stream.frameCount == 0) {
            HC_LOGE("stream %{public}d: RequestBuffer(%{public}dx%{public}d fmt=%{public}d) "
                    "failed: %{public}d", stream.info.streamId_, config.width, config.height,
                    config.format, err);
        }
        return false;
    }

    auto *dst = static_cast<uint8_t *>(sb->GetVirAddr());
    int32_t dstStride = sb->GetStride();
    if (dst == nullptr || dstStride <= 0) {
        stream.surface->CancelBuffer(sb);
        return false;
    }
    int32_t copyWidth = std::min(width, dstStride);
    // Never trust the geometry over the allocation: a buffer sized for luma
    // only would otherwise have its chroma written past the end of the mapping.
    const size_t dstBytes = sb->GetSize();
    const size_t lumaBytes = static_cast<size_t>(dstStride) * height;
    const size_t neededBytes = lumaBytes + lumaBytes / 2;
    if (dstBytes < neededBytes) {
        if (stream.frameCount == 0) {
            HC_LOGE("stream %{public}d: buffer is %{public}zu bytes but NV21 %{public}dx%{public}d "
                    "needs %{public}zu — dropping frames rather than overrunning it",
                    stream.info.streamId_, dstBytes, dstStride, height, neededBytes);
        }
        stream.surface->CancelBuffer(sb);
        return false;
    }
    for (int32_t row = 0; row < height; ++row) {
        (void)memcpy(dst + static_cast<size_t>(row) * dstStride,
                     y + static_cast<size_t>(row) * yStride, static_cast<size_t>(copyWidth));
    }

    // Semi-planar chroma in the order the consumer asked for: NV21 (V first,
    // YCRCB_420_SP — preview and the camera's own streams) or NV12 (U first,
    // YCBCR_420_SP — what a video encoder's input surface may request; writing
    // NV21 there swaps the colour channels of the recording).  When the HAL's
    // semi-planar buffer is already in that order (v == u - 1 for NV21, the
    // MT6878 case) the whole plane is one memcpy per row; otherwise interleave.
    const bool nv12 = stream.info.format_ == GRAPHIC_PIXEL_FMT_YCBCR_420_SP;
    const uint8_t *first = nv12 ? u : v;
    const uint8_t *second = nv12 ? v : u;
    uint8_t *dstChroma = dst + static_cast<size_t>(dstStride) * height;
    int32_t chromaRows = height / 2;
    if (uPixStride == 2 && first + 1 == second) {
        for (int32_t row = 0; row < chromaRows; ++row) {
            (void)memcpy(dstChroma + static_cast<size_t>(row) * dstStride,
                         first + static_cast<size_t>(row) * uStride, static_cast<size_t>(copyWidth));
        }
    } else {
        int32_t chromaCols = copyWidth / 2;
        for (int32_t row = 0; row < chromaRows; ++row) {
            uint8_t *out = dstChroma + static_cast<size_t>(row) * dstStride;
            const uint8_t *srcFirst = first + static_cast<size_t>(row) * uStride;
            const uint8_t *srcSecond = second + static_cast<size_t>(row) * uStride;
            for (int32_t col = 0; col < chromaCols; ++col) {
                out[col * 2] = srcFirst[col * uPixStride];
                out[col * 2 + 1] = srcSecond[col * uPixStride];
            }
        }
    }

    const OHOS::sptr<OHOS::BufferExtraData> &extra = sb->GetExtraData();
    if (extra != nullptr) {
        extra->ExtraSet(OHOS::Camera::dataSize, static_cast<int32_t>(neededBytes));
        extra->ExtraSet(OHOS::Camera::timeStamp, timestamp);
        extra->ExtraSet(OHOS::Camera::streamId, stream.info.streamId_);
        extra->ExtraSet(OHOS::Camera::captureId, stream.captureId);
        extra->ExtraSet(OHOS::Camera::dataWidth, stream.info.width_);
        extra->ExtraSet(OHOS::Camera::dataHeight, stream.info.height_);
        extra->ExtraSet(OHOS::Camera::isKeyFrame, 1);
    }
    OHOS::BufferFlushConfig flush {};
    flush.damage.x = 0;
    flush.damage.y = 0;
    flush.damage.w = stream.info.width_;
    flush.damage.h = stream.info.height_;
    flush.timestamp = timestamp;
    stream.surface->FlushBuffer(sb, -1, flush);
    return true;
}

/*
 * A frame from a lens that cannot produce the stream's size (its LensReader):
 * nearest-neighbour scaled into the stream's buffer, in the chroma order the
 * consumer asked for.  The sizes differ by little in practice (a 1408x1056
 * macro frame into a 1440x1080 preview), so sampling is good enough.
 */
bool HybrisStreamOperator::DeliverYuvScaled(Stream &stream, AImage *image, int64_t timestamp,
                                            int32_t width, int32_t height)
{
    uint8_t *y = nullptr;
    uint8_t *u = nullptr;
    uint8_t *v = nullptr;
    int yLen = 0;
    int uLen = 0;
    int vLen = 0;
    int32_t yStride = 0;
    int32_t uStride = 0;
    int32_t uPixStride = 0;
    ndk_->AImage_getPlaneData(image, 0, &y, &yLen);
    ndk_->AImage_getPlaneData(image, 1, &u, &uLen);
    ndk_->AImage_getPlaneData(image, 2, &v, &vLen);
    ndk_->AImage_getPlaneRowStride(image, 0, &yStride);
    ndk_->AImage_getPlaneRowStride(image, 1, &uStride);
    ndk_->AImage_getPlanePixelStride(image, 1, &uPixStride);
    if (y == nullptr || u == nullptr || v == nullptr || width < 2 || height < 2) {
        return false;
    }
    const int32_t dstW = stream.info.width_;
    const int32_t dstH = stream.info.height_;

    OHOS::sptr<OHOS::SurfaceBuffer> sb = nullptr;
    int32_t fence = -1;
    OHOS::BufferRequestConfig config {};
    config.width = dstW;
    config.height = dstH;
    config.format = stream.info.format_;
    config.strideAlignment = STRIDE_ALIGNMENT;
    config.usage = BUFFER_USAGE_CPU_READ | BUFFER_USAGE_CPU_WRITE | BUFFER_USAGE_MEM_DMA;
    config.timeout = REQUEST_TIMEOUT_MS;
    OHOS::SurfaceError err = stream.surface->RequestBuffer(sb, fence, config);
    if (fence >= 0) {
        close(fence);
    }
    if (err != OHOS::SURFACE_ERROR_OK || sb == nullptr) {
        return false;
    }
    auto *dst = static_cast<uint8_t *>(sb->GetVirAddr());
    const int32_t dstStride = sb->GetStride();
    const size_t lumaBytes = static_cast<size_t>(dstStride) * dstH;
    const size_t neededBytes = lumaBytes + lumaBytes / 2;
    if (dst == nullptr || dstStride < dstW || sb->GetSize() < neededBytes) {
        stream.surface->CancelBuffer(sb);
        return false;
    }
    std::vector<int32_t> xmap(dstW);
    for (int32_t x = 0; x < dstW; ++x) {
        xmap[x] = static_cast<int32_t>(static_cast<int64_t>(x) * width / dstW);
    }
    for (int32_t row = 0; row < dstH; ++row) {
        const uint8_t *src = y + static_cast<size_t>(static_cast<int64_t>(row) * height / dstH) * yStride;
        uint8_t *out = dst + static_cast<size_t>(row) * dstStride;
        for (int32_t x = 0; x < dstW; ++x) {
            out[x] = src[xmap[x]];
        }
    }
    const bool nv12 = stream.info.format_ == GRAPHIC_PIXEL_FMT_YCBCR_420_SP;
    const uint8_t *first = nv12 ? u : v;
    const uint8_t *second = nv12 ? v : u;
    uint8_t *dstChroma = dst + lumaBytes;
    const int32_t chromaW = dstW / 2;
    const int32_t chromaH = dstH / 2;
    const int32_t srcChromaW = width / 2;
    const int32_t srcChromaH = height / 2;
    for (int32_t row = 0; row < chromaH; ++row) {
        const size_t srcRow = static_cast<size_t>(static_cast<int64_t>(row) * srcChromaH / chromaH) * uStride;
        uint8_t *out = dstChroma + static_cast<size_t>(row) * dstStride;
        for (int32_t col = 0; col < chromaW; ++col) {
            const size_t sc = static_cast<size_t>(static_cast<int64_t>(col) * srcChromaW / chromaW) * uPixStride;
            out[col * 2] = first[srcRow + sc];
            out[col * 2 + 1] = second[srcRow + sc];
        }
    }

    const OHOS::sptr<OHOS::BufferExtraData> &extra = sb->GetExtraData();
    if (extra != nullptr) {
        extra->ExtraSet(OHOS::Camera::dataSize, static_cast<int32_t>(neededBytes));
        extra->ExtraSet(OHOS::Camera::timeStamp, timestamp);
        extra->ExtraSet(OHOS::Camera::streamId, stream.info.streamId_);
        extra->ExtraSet(OHOS::Camera::captureId, stream.captureId);
        extra->ExtraSet(OHOS::Camera::dataWidth, dstW);
        extra->ExtraSet(OHOS::Camera::dataHeight, dstH);
        extra->ExtraSet(OHOS::Camera::isKeyFrame, 1);
    }
    OHOS::BufferFlushConfig flush {};
    flush.damage.w = dstW;
    flush.damage.h = dstH;
    flush.timestamp = timestamp;
    stream.surface->FlushBuffer(sb, -1, flush);
    return true;
}

bool HybrisStreamOperator::DeliverBlob(Stream &stream, AImage *image, int64_t timestamp)
{
    uint8_t *data = nullptr;
    int len = 0;
    ndk_->AImage_getPlaneData(image, 0, &data, &len);
    if (data == nullptr || len <= 0) {
        return false;
    }
    int32_t jpegLen = JpegLength(data, len);

    OHOS::sptr<OHOS::SurfaceBuffer> sb = nullptr;
    int32_t fence = -1;
    OHOS::BufferRequestConfig config {};
    // BLOB buffers are linear; the encoded size is only known now, so ask for a
    // slab that any still can fit into (the reference VDI does the same).
    config.width = BLOB_BUFFER_BYTES;
    config.height = 1;
    config.format = stream.info.format_;
    config.strideAlignment = STRIDE_ALIGNMENT;
    config.usage = BUFFER_USAGE_CPU_READ | BUFFER_USAGE_CPU_WRITE | BUFFER_USAGE_MEM_DMA;
    config.timeout = REQUEST_TIMEOUT_MS;
    OHOS::SurfaceError err = stream.surface->RequestBuffer(sb, fence, config);
    if (fence >= 0) {
        close(fence);
    }
    if (err != OHOS::SURFACE_ERROR_OK || sb == nullptr) {
        HC_LOGE("stream %{public}d: RequestBuffer for a %{public}d-byte still failed: %{public}d",
                stream.info.streamId_, jpegLen, err);
        return false;
    }
    auto *dst = static_cast<uint8_t *>(sb->GetVirAddr());
    if (dst == nullptr) {
        stream.surface->CancelBuffer(sb);
        return false;
    }
    const int32_t cap = static_cast<int32_t>(sb->GetSize());
    int32_t copyLen = -1;
    if (!HasExif(data, jpegLen)) {
        copyLen = CopyWithExifOrientation(dst, cap, data, jpegLen, stream.jpegOrientation);
    }
    if (copyLen < 0) {
        copyLen = std::min<int32_t>(jpegLen, cap);
        (void)memcpy(dst, data, static_cast<size_t>(copyLen));
        FixupExifOrientation(dst, copyLen);
    }

    const OHOS::sptr<OHOS::BufferExtraData> &extra = sb->GetExtraData();
    if (extra != nullptr) {
        // dataSize is what the photo consumer reads to find the JPEG's length.
        extra->ExtraSet(OHOS::Camera::dataSize, copyLen);
        extra->ExtraSet(OHOS::Camera::timeStamp, timestamp);
        extra->ExtraSet(OHOS::Camera::streamId, stream.info.streamId_);
        extra->ExtraSet(OHOS::Camera::captureId, stream.captureId);
        // A still from another lens may be smaller than the stream's size.
        int32_t imageW = stream.info.width_;
        int32_t imageH = stream.info.height_;
        ndk_->AImage_getWidth(image, &imageW);
        ndk_->AImage_getHeight(image, &imageH);
        extra->ExtraSet(OHOS::Camera::dataWidth, imageW);
        extra->ExtraSet(OHOS::Camera::dataHeight, imageH);
        extra->ExtraSet(OHOS::Camera::isKeyFrame, 1);
        extra->ExtraSet(OHOS::Camera::deferredImageFormat, 1);
    }
    OHOS::BufferFlushConfig flush {};
    flush.damage.w = BLOB_BUFFER_BYTES;
    flush.damage.h = 1;
    flush.timestamp = timestamp;
    stream.surface->FlushBuffer(sb, -1, flush);
    HC_LOGI("stream %{public}d: delivered %{public}d-byte still (raw blob %{public}d)",
            stream.info.streamId_, copyLen, len);
    return true;
}

// ─── camera2 session/capture callbacks ──────────────────────────────────────

void HybrisStreamOperator::OnSessionClosed(void * /*context*/, ACameraCaptureSession * /*session*/)
{
    HC_LOGI("capture session closed");
}

void HybrisStreamOperator::OnSessionReady(void * /*context*/, ACameraCaptureSession * /*session*/)
{
    HC_LOGI("capture session ready");
}

void HybrisStreamOperator::OnSessionActive(void * /*context*/, ACameraCaptureSession * /*session*/)
{
    HC_LOGI("capture session active");
}

void HybrisStreamOperator::OnCaptureStartedCb(void * /*context*/, ACameraCaptureSession * /*s*/,
                                              const ACaptureRequest * /*request*/,
                                              int64_t /*timestamp*/)
{
    // OHOS's OnCaptureStarted is per-capture, not per-frame; it is already sent
    // synchronously from Capture().
}

void HybrisStreamOperator::OnCaptureCompletedCb(void *context, ACameraCaptureSession * /*session*/,
                                                ACaptureRequest * /*request*/,
                                                const ACameraMetadata *result)
{
    auto *self = static_cast<HybrisStreamOperator *>(context);
    if (self == nullptr || self->device_ == nullptr) {
        return;
    }
    ACameraMetadata_const_entry entry {};
    int64_t timestamp = 0;
    if (self->ndk_->ACameraMetadata_getConstEntry(result, ACAMERA_SENSOR_TIMESTAMP, &entry) ==
            ACAMERA_OK && entry.count > 0) {
        timestamp = entry.data.i64[0];
    }
    self->device_->ReportResult(result, timestamp);
}

void HybrisStreamOperator::OnCaptureFailedCb(void *context, ACameraCaptureSession * /*session*/,
                                             ACaptureRequest * /*request*/,
                                             ACameraCaptureFailure *failure)
{
    auto *self = static_cast<HybrisStreamOperator *>(context);
    if (self == nullptr || self->callback_ == nullptr || failure == nullptr) {
        return;
    }
    std::vector<VdiCaptureErrorInfo> infos;
    int32_t captureId = -1;
    {
        std::lock_guard<std::mutex> guard(self->lock_);
        for (const auto &entry : self->streams_) {
            if (entry.second->captureId < 0) {
                continue;
            }
            captureId = entry.second->captureId;
            VdiCaptureErrorInfo info {};
            info.streamId_ = entry.first;
            info.error_ = BUFFER_LOST;
            infos.push_back(info);
        }
    }
    HC_LOGE("capture failed: sequence %{public}d frame %{public}lld", failure->sequenceId,
            static_cast<long long>(failure->frameNumber));
    if (captureId >= 0) {
        self->callback_->OnCaptureError(captureId, infos);
    }
}

void HybrisStreamOperator::OnSequenceCompletedCb(void * /*context*/, ACameraCaptureSession * /*s*/,
                                                 int sequenceId, int64_t /*frameNumber*/)
{
    HC_LOGD("capture sequence %{public}d completed", sequenceId);
}

void HybrisStreamOperator::OnSequenceAbortedCb(void * /*context*/, ACameraCaptureSession * /*s*/,
                                               int sequenceId)
{
    HC_LOGW("capture sequence %{public}d aborted", sequenceId);
}

void HybrisStreamOperator::OnBufferLostCb(void *context, ACameraCaptureSession * /*session*/,
                                          ACaptureRequest * /*request*/,
                                          ACameraWindowType * /*window*/, int64_t frameNumber)
{
    (void)context;
    HC_LOGW("buffer lost for frame %{public}lld", static_cast<long long>(frameNumber));
}

} // namespace HybrisCamera
} // namespace OHOS
