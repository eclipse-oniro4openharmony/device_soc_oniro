/*
 * Copyright (c) 2022 Huawei Device Co., Ltd.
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
#include "drm_allocator.h"
#include <cinttypes>
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#include <securec.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include "display_common.h"
#include "drm_fourcc.h"
#include "virtgpu_drm.h"
namespace OHOS {
namespace HDI {
namespace DISPLAY {
namespace {
// From the virgl protocol (virgl_hw.h, p_defines.h), which has no uapi header.
constexpr uint32_t VIRGL_TARGET_TEXTURE_2D = 2;
constexpr uint32_t VIRGL_BIND_RENDER_TARGET = 1U << 1;
constexpr uint32_t VIRGL_BIND_SAMPLER_VIEW = 1U << 3;
constexpr uint32_t VIRGL_FORMAT_NONE = 0;
constexpr uint32_t VIRGL_FORMAT_B8G8R8A8_UNORM = 1;
constexpr uint32_t VIRGL_FORMAT_B8G8R8X8_UNORM = 2;
constexpr uint32_t VIRGL_FORMAT_B5G6R5_UNORM = 7;
constexpr uint32_t VIRGL_FORMAT_R8G8B8A8_UNORM = 67;
constexpr uint32_t VIRGL_FORMAT_R8G8B8X8_UNORM = 134;

// The formats Mesa's OHOS platform imports as textures. Everything else (YUV)
// is only read by the CPU and stays in plain guest memory.
uint32_t ConvertToVirglFormat(PixelFormat format)
{
    switch (format) {
        case PIXEL_FMT_BGRA_8888:
            return VIRGL_FORMAT_B8G8R8A8_UNORM;
        case PIXEL_FMT_BGRX_8888:
            return VIRGL_FORMAT_B8G8R8X8_UNORM;
        case PIXEL_FMT_RGBA_8888:
            return VIRGL_FORMAT_R8G8B8A8_UNORM;
        case PIXEL_FMT_RGBX_8888:
            return VIRGL_FORMAT_R8G8B8X8_UNORM;
        case PIXEL_FMT_RGB_565:
            return VIRGL_FORMAT_B5G6R5_UNORM;
        default:
            return VIRGL_FORMAT_NONE;
    }
}
} // namespace

int32_t DrmAllocator::Init()
{
    DISPLAY_LOGD();
    int32_t ret;
    drmFd_ = open(FILE_PATH, O_RDWR);
    DISPLAY_CHK_RETURN((drmFd_ < 0), DISPLAY_FAILURE,
        DISPLAY_LOGE("can not open drm file : %{public}s errno: %{public}d ", FILE_PATH, errno));
    ret = drmDropMaster(drmFd_);
    if (ret != 0) {
        DISPLAY_LOGW("can not drop master");
    }
    int32_t has3d = 0;
    struct drm_virtgpu_getparam param = {0};
    param.param = VIRTGPU_PARAM_3D_FEATURES;
    param.value = reinterpret_cast<uintptr_t>(&has3d);
    hasVirgl_ = (drmIoctl(drmFd_, DRM_IOCTL_VIRTGPU_GETPARAM, &param) == 0) && (has3d != 0);
    return DISPLAY_SUCCESS;
}

bool DrmAllocator::IsHostTexture(PixelFormat format) const
{
    return hasVirgl_ && (ConvertToVirglFormat(format) != VIRGL_FORMAT_NONE);
}

void DrmAllocator::CloseGemHandle(uint32_t gemHandle)
{
    struct drm_gem_close gemClose = {0};
    gemClose.handle = gemHandle;
    if (drmIoctl(drmFd_, DRM_IOCTL_GEM_CLOSE, &gemClose) != 0) {
        DISPLAY_LOGW("can not close gem handle errno: %{public}d", errno);
    }
}

// A dumb buffer does not work as a GPU buffer under virgl. The kernel uploads
// its guest pages on every page flip, over what the GPU rendered; its host
// texture is upside down for the GPU; and the texture has the padded width,
// which Mesa takes for the image width. Create the texture explicitly instead.
int32_t DrmAllocator::AllocateHostTexture(const BufferInfo &bufferInfo, BufferHandle &handle)
{
    if ((handle.usage & HBM_USE_MEM_FB) != 0) {
        handle.format = PIXEL_FMT_BGRX_8888;
    }
    // Transfers take no stride for these resources: rows are tightly packed.
    const uint32_t stride = bufferInfo.width_ * bufferInfo.bytesPerPixel_;
    struct drm_virtgpu_resource_create create = {0};
    create.target = VIRGL_TARGET_TEXTURE_2D;
    create.format = ConvertToVirglFormat(static_cast<PixelFormat>(handle.format));
    create.bind = VIRGL_BIND_RENDER_TARGET | VIRGL_BIND_SAMPLER_VIEW;
    create.width = bufferInfo.width_;
    create.height = bufferInfo.height_;
    create.depth = 1;
    create.array_size = 1;
    create.size = AlignUp(stride * bufferInfo.heightStride_, static_cast<uint32_t>(getpagesize()));
    create.stride = stride;
    int32_t ret = drmIoctl(drmFd_, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE, &create);
    DISPLAY_CHK_RETURN((ret != 0), DISPLAY_FAILURE,
        DISPLAY_LOGE("DRM_IOCTL_VIRTGPU_RESOURCE_CREATE failed errno %{public}d", errno));

    int32_t fd = -1;
    ret = drmPrimeHandleToFD(drmFd_, create.bo_handle, DRM_CLOEXEC | DRM_RDWR, &fd);
    const int32_t err = errno;
    CloseGemHandle(create.bo_handle);
    DISPLAY_CHK_RETURN((ret != 0), DISPLAY_FAILURE,
        DISPLAY_LOGE("can not get fd from prime handle errno: %{public}d", err));

    handle.fd = fd;
    handle.stride = stride;
    handle.size = create.size;
    // The image framework flushes only buffers marked as cached.
    if ((handle.usage & HBM_USE_CPU_WRITE) != 0) {
        handle.usage |= HBM_USE_MEM_MMZ_CACHE;
    }
    DISPLAY_LOGI("fmt 0x%{public}x host texture %{public}ux%{public}u stride %{public}u usage 0x%{public}" PRIx64,
        handle.format, create.width, create.height, stride, handle.usage);
    return DISPLAY_SUCCESS;
}

int32_t DrmAllocator::TransferHostTexture(const BufferHandle &handle, bool toHost)
{
    std::lock_guard<std::mutex> lock(transferMutex_);
    uint32_t gemHandle = 0;
    int32_t ret = drmPrimeFDToHandle(drmFd_, handle.fd, &gemHandle);
    DISPLAY_CHK_RETURN((ret != 0), DISPLAY_FAILURE,
        DISPLAY_LOGE("can not import fd %{public}d errno: %{public}d", handle.fd, errno));

    struct drm_virtgpu_3d_box box = {0};
    box.w = static_cast<uint32_t>(handle.width);
    box.h = static_cast<uint32_t>(handle.height);
    box.d = 1;
    if (toHost) {
        // The host runs this before any GPU work submitted later: no need to wait.
        struct drm_virtgpu_3d_transfer_to_host transfer = {0};
        transfer.bo_handle = gemHandle;
        transfer.box = box;
        ret = drmIoctl(drmFd_, DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST, &transfer);
    } else {
        struct drm_virtgpu_3d_transfer_from_host transfer = {0};
        transfer.bo_handle = gemHandle;
        transfer.box = box;
        ret = drmIoctl(drmFd_, DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST, &transfer);
        if (ret == 0) {
            struct drm_virtgpu_3d_wait wait = {0};
            wait.handle = gemHandle;
            do {
                ret = drmIoctl(drmFd_, DRM_IOCTL_VIRTGPU_WAIT, &wait);
            } while (ret != 0 && errno == EBUSY);
        }
    }
    const int32_t err = errno;
    CloseGemHandle(gemHandle);
    DISPLAY_CHK_RETURN((ret != 0), DISPLAY_FAILURE,
        DISPLAY_LOGE("transfer (to host: %{public}d) failed errno: %{public}d", toHost, err));
    return DISPLAY_SUCCESS;
}

int32_t DrmAllocator::FlushCache(BufferHandle *handle)
{
    DISPLAY_CHK_RETURN((handle == nullptr), DISPLAY_NULL_PTR, DISPLAY_LOGE("buffer is null"));
    if (IsHostTexture(static_cast<PixelFormat>(handle->format))) {
        return TransferHostTexture(*handle, true);
    }
    return Allocator::FlushCache(handle);
}

int32_t DrmAllocator::InvalidateCache(BufferHandle *handle)
{
    DISPLAY_CHK_RETURN((handle == nullptr), DISPLAY_NULL_PTR, DISPLAY_LOGE("buffer is null"));
    if (IsHostTexture(static_cast<PixelFormat>(handle->format))) {
        return TransferHostTexture(*handle, false);
    }
    return Allocator::InvalidateCache(handle);
}

int32_t DrmAllocator::Allocate(const BufferInfo &bufferInfo, BufferHandle &handle)
{
    if (IsHostTexture(bufferInfo.format_)) {
        return AllocateHostTexture(bufferInfo, handle);
    }
    int32_t ret;
    int32_t fd;
    struct drm_mode_create_dumb dumb = {0};
    // create_dumb
    dumb.width = bufferInfo.widthStride_;
    dumb.height = bufferInfo.heightStride_;
    dumb.flags = 0;
    dumb.bpp = bufferInfo.bitsPerPixel_;
    // virtio-gpu only creates 32 bpp dumb buffers. Anything else (YUV camera
    // and video buffers, 16/24 bpp RGB) is backed by a 32 bpp buffer of the
    // same byte stride and at least the size the format needs; the planes are
    // laid out by the stride and size in the handle, not by the dumb buffer.
    constexpr uint32_t DUMB_BPP = 32;
    constexpr uint32_t DUMB_BYTES_PER_PIXEL = DUMB_BPP / 8;
    if (dumb.bpp != DUMB_BPP) {
        uint32_t rowBytes = bufferInfo.widthStride_ * bufferInfo.bytesPerPixel_;
        if (rowBytes % DUMB_BYTES_PER_PIXEL != 0 || rowBytes == 0) {
            DISPLAY_LOGE("unsupported row size %{public}u for format 0x%{public}x", rowBytes, bufferInfo.format_);
            return DISPLAY_NOT_SUPPORT;
        }
        dumb.width = rowBytes / DUMB_BYTES_PER_PIXEL;
        dumb.height = (bufferInfo.size_ + rowBytes - 1) / rowBytes;
        dumb.bpp = DUMB_BPP;
    }
    DISPLAY_LOGD();
    ret = drmIoctl(drmFd_, DRM_IOCTL_MODE_CREATE_DUMB, &dumb);
    DISPLAY_LOGI("fmt 0x%{public}x create dumb width: %{public}d  height: %{public}d bpp: %{public}u pitch %{public}d "
                 "size %{public}llu",
        handle.format, dumb.width, dumb.height, dumb.bpp, dumb.pitch, dumb.size);
    DISPLAY_CHK_RETURN(
        (ret != 0), DISPLAY_FAILURE, DISPLAY_LOGE("DRM_IOCTL_MODE_CREATE_DUMB failed errno %{public}d", errno));

    ret = drmPrimeHandleToFD(drmFd_, dumb.handle, DRM_CLOEXEC | DRM_RDWR, &fd);
    DISPLAY_CHK_RETURN(
        (ret != 0), DISPLAY_FAILURE, DISPLAY_LOGE("can not get fd from prime handle errno: %{public}d", errno));
    handle.fd = fd;
    handle.size = dumb.size;
    //handle.phyAddr = GetPhysicalAddr(handle.fd);
    // handle.format = bufferInfo.format_;    //PIXEL_FMT_BGRA_8888

    if ((handle.usage & HBM_USE_MEM_FB) != 0) {
        handle.format = PIXEL_FMT_BGRX_8888;
        DISPLAY_LOGI("drm Allocate set to PIXEL_FMT_BGRA_8888 for FB");
    }

    struct drm_mode_destroy_dumb destoryDumb = {0};
    destoryDumb.handle = dumb.handle;
    ret = drmIoctl(drmFd_, DRM_IOCTL_MODE_DESTROY_DUMB, &destoryDumb);
    if (ret != 0) {
        DISPLAY_LOGW("can not destroy dumb errno: %{public}d", errno);
    }

    return DISPLAY_SUCCESS;
}

uint64_t DrmAllocator::GetPhysicalAddr(int primeFd)
{
    DISPLAY_LOGE("DRM_IOCTL_HISILICON_GEM_FD_TO_PHYADDR not support \n");
    return 0;
}

DrmAllocator::~DrmAllocator()
{
    DISPLAY_LOGD();
    if (drmFd_ >= 0) {
        close(drmFd_);
        drmFd_ = -1;
    }
}
} // namespace DISPLAY
} // namespace HDI
} // namespace OHOS