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

// Bring-up tool: records the screen to an MP4 with AVScreenCapture's file
// mode (the path a screen-recorder app takes: virtual screen -> recorder ->
// AVC encoder), to measure the frame rate the encoder sustains.
//
//   screencap_probe [out.mp4] [seconds] [width] [height] [fps] [bitrate] [max screen rate]
//
// Run as root: the server then skips the user privacy dialog.

#include <fcntl.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>

#include "screen_capture.h"

using namespace OHOS::Media;

namespace {
class Cb : public ScreenCaptureCallBack {
public:
    void OnError(ScreenCaptureErrorType type, int32_t code) override
    {
        printf("error type %d code %d\n", static_cast<int>(type), code);
    }
    void OnAudioBufferAvailable(bool, AudioCaptureSourceType) override {}
    void OnVideoBufferAvailable(bool) override {}
    void OnStateChange(AVScreenCaptureStateCode code) override
    {
        printf("state %d\n", static_cast<int>(code));
    }
};
} // namespace

int main(int argc, char **argv)
{
    const char *out = argc > 1 ? argv[1] : "/data/local/tmp/screencap.mp4";
    int secs = argc > 2 ? atoi(argv[2]) : 10;
    int width = argc > 3 ? atoi(argv[3]) : 1080;
    int height = argc > 4 ? atoi(argv[4]) : 2400;
    int fps = argc > 5 ? atoi(argv[5]) : 60;
    int bitrate = argc > 6 ? atoi(argv[6]) : 16000000;
    // Virtual screen rate cap; the encoder config itself is limited to 60.
    int maxRate = argc > 7 ? atoi(argv[7]) : fps;

    int fd = open(out, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        perror("open");
        return 1;
    }

    auto cap = ScreenCaptureFactory::CreateScreenCapture();
    if (cap == nullptr) {
        printf("create failed\n");
        return 1;
    }
    cap->SetScreenCaptureCallback(std::make_shared<Cb>());

    AVScreenCaptureConfig cfg;
    cfg.captureMode = CAPTURE_HOME_SCREEN;
    cfg.dataType = CAPTURE_FILE;
    cfg.audioInfo.innerCapInfo.audioSampleRate = 48000;
    cfg.audioInfo.innerCapInfo.audioChannels = 2;
    cfg.audioInfo.innerCapInfo.audioSource = ALL_PLAYBACK;
    cfg.audioInfo.audioEncInfo.audioBitrate = 128000;
    cfg.audioInfo.audioEncInfo.audioCodecformat = AudioCodecFormat::AAC_LC;
    cfg.videoInfo.videoCapInfo.displayId = 0;
    cfg.videoInfo.videoCapInfo.videoFrameWidth = width;
    cfg.videoInfo.videoCapInfo.videoFrameHeight = height;
    cfg.videoInfo.videoCapInfo.videoSource = VIDEO_SOURCE_SURFACE_RGBA;
    cfg.videoInfo.videoEncInfo.videoCodec = VideoCodecFormat::H264;
    cfg.videoInfo.videoEncInfo.videoBitrate = bitrate;
    cfg.videoInfo.videoEncInfo.videoFrameRate = fps;
    cfg.recorderInfo.url = "fd://" + std::to_string(fd);
    cfg.recorderInfo.fileFormat = "mp4";

    int ret = cap->Init(cfg);
    printf("init %d (%dx%d @%d fps, %d bps)\n", ret, width, height, fps, bitrate);
    if (ret != 0) {
        return 1;
    }
    ret = cap->StartScreenRecording();
    printf("start %d\n", ret);
    if (ret != 0) {
        cap->Release();
        return 1;
    }
    // Only accepted once capture is active; caps the virtual screen's rate.
    if (maxRate > 0) {
        printf("setMaxFrameRate %d -> %d\n", maxRate, cap->SetMaxVideoFrameRate(maxRate));
    }
    sleep(secs);
    printf("stop %d\n", cap->StopScreenRecording());
    cap->Release();
    close(fd);
    return 0;
}
