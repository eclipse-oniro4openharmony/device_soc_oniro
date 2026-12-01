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
 * HCI over the Halium container's Bluetooth HAL (android.hardware.bluetooth
 * IBluetoothHci, stable AIDL v1), for controllers no kernel device exposes
 * to us (the Pixel 6a's BCM4389, whose HAL bcmbtlinux owns the UART, the
 * firmware download and the power sequencing).
 *
 * The OHOS HCI HDI runs H4 over the fd the vendor library hands it, so the
 * bridge gives it one end of a socketpair: packets read from the other end
 * become sendHciCommand / sendAclData / sendScoData / sendIsoData calls, and
 * the HAL's callbacks are written back with their H4 type byte. The
 * callbacks are synchronous (not oneway): each gets an OK status reply, and
 * the write itself happens on a thread of ours, never a binder thread.
 *
 * The four calls and five callbacks are hand-marshalled on libbinder_ndk's
 * C ABI (bound to the container's libbinder_ndk by the RIL bridge's shim):
 * a byte[] is an int32 length and the bytes, Status is an int, and the
 * transaction codes are FIRST_CALL_TRANSACTION + the method's index in the
 * frozen API (aidl_api/android.hardware.bluetooth/1).
 */

#include "bt_hci_bridge.h"

#include <android/binder_ibinder.h>
#include <android/binder_manager.h>
#include <android/binder_parcel.h>
#include <android/binder_stability.h>
#include <android/binder_status.h>

#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include "hybris_binder_ndk.h"
#include "hybris_ril_log.h"
#include "parameter.h"

namespace OHOS {
namespace HybrisBt {
namespace {

using ::OHOS::HybrisRil::BinderNdkInit;
using ::OHOS::HybrisRil::BinderNdkStartThreadPool;

constexpr const char *HAL_INSTANCE = "android.hardware.bluetooth.IBluetoothHci/default";
constexpr const char *HAL_DESCRIPTOR = "android.hardware.bluetooth.IBluetoothHci";
constexpr const char *CALLBACK_DESCRIPTOR = "android.hardware.bluetooth.IBluetoothHciCallbacks";
constexpr const char *CALLBACK_HASH = "f0eb2eb6d3b970cef8fb1b6e22c4ec39a4da5119";
constexpr int32_t CALLBACK_VERSION = 1;
constexpr const char *CONTAINER_READY_PARAM = "android.composer.ready";

/* IBluetoothHci */
constexpr transaction_code_t TX_CLOSE = FIRST_CALL_TRANSACTION + 0;
constexpr transaction_code_t TX_INITIALIZE = FIRST_CALL_TRANSACTION + 1;
constexpr transaction_code_t TX_SEND_ACL = FIRST_CALL_TRANSACTION + 2;
constexpr transaction_code_t TX_SEND_COMMAND = FIRST_CALL_TRANSACTION + 3;
constexpr transaction_code_t TX_SEND_ISO = FIRST_CALL_TRANSACTION + 4;
constexpr transaction_code_t TX_SEND_SCO = FIRST_CALL_TRANSACTION + 5;
/* IBluetoothHciCallbacks */
constexpr transaction_code_t CB_ACL = FIRST_CALL_TRANSACTION + 0;
constexpr transaction_code_t CB_EVENT = FIRST_CALL_TRANSACTION + 1;
constexpr transaction_code_t CB_INIT_COMPLETE = FIRST_CALL_TRANSACTION + 2;
constexpr transaction_code_t CB_ISO = FIRST_CALL_TRANSACTION + 3;
constexpr transaction_code_t CB_SCO = FIRST_CALL_TRANSACTION + 4;
constexpr transaction_code_t CB_GET_INTERFACE_VERSION = FIRST_CALL_TRANSACTION + 16777214;
constexpr transaction_code_t CB_GET_INTERFACE_HASH = FIRST_CALL_TRANSACTION + 16777213;

constexpr int32_t STATUS_SUCCESS = 0;

constexpr uint8_t H4_COMMAND = 0x01;
constexpr uint8_t H4_ACL = 0x02;
constexpr uint8_t H4_SCO = 0x03;
constexpr uint8_t H4_EVENT = 0x04;
constexpr uint8_t H4_ISO = 0x05;

constexpr int INIT_TIMEOUT_MS = 10000;
constexpr int SERVICE_TIMEOUT_MS = 30000;
constexpr size_t MAX_QUEUED = 1024;

struct State {
    std::mutex lock;
    AIBinder *hal = nullptr;
    AIBinder *callback = nullptr;
    int fd = -1;        /* our end of the socketpair */
    std::thread reader;

    std::condition_variable initCv;
    bool initReported = false;
    bool initOk = false;

    std::mutex outLock;
    std::condition_variable outCv;
    std::deque<std::vector<uint8_t>> out;
    bool writerStarted = false;
};

State &S()
{
    static State *state = new State(); /* never destroyed: binder threads outlive exit */
    return *state;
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

bool ByteAllocator(void *data, int32_t length, int8_t **buffer)
{
    auto *vec = static_cast<std::vector<uint8_t> *>(data);
    if (length < 0) {
        vec->clear();
        *buffer = nullptr;
        return true;
    }
    vec->resize(static_cast<size_t>(length));
    *buffer = reinterpret_cast<int8_t *>(vec->data());
    return true;
}

/* Queues one H4 packet for the HDI; written by WriterLoop. */
void PostH4(uint8_t type, std::vector<uint8_t> &&payload)
{
    State &s = S();
    payload.insert(payload.begin(), type);
    std::lock_guard<std::mutex> guard(s.outLock);
    if (s.out.size() >= MAX_QUEUED) {
        s.out.pop_front();
    }
    s.out.push_back(std::move(payload));
    s.outCv.notify_one();
}

void WriterLoop()
{
    State &s = S();
    for (;;) {
        std::vector<uint8_t> pkt;
        {
            std::unique_lock<std::mutex> guard(s.outLock);
            s.outCv.wait(guard, [&s]() { return !s.out.empty(); });
            pkt = std::move(s.out.front());
            s.out.pop_front();
        }
        int fd;
        {
            std::lock_guard<std::mutex> guard(s.lock);
            fd = s.fd;
        }
        size_t done = 0;
        while (fd >= 0 && done < pkt.size()) {
            ssize_t n = write(fd, pkt.data() + done, pkt.size() - done);
            if (n > 0) {
                done += static_cast<size_t>(n);
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else {
                break; /* the HDI closed its end: drop it */
            }
        }
    }
}

void ReportInit(bool ok)
{
    State &s = S();
    std::lock_guard<std::mutex> guard(s.lock);
    s.initReported = true;
    s.initOk = ok;
    s.initCv.notify_all();
}

/* Runs on the container's binder threads: parse, queue, reply. */
binder_status_t OnCallbackTransact(AIBinder *binder, transaction_code_t code, const AParcel *in, AParcel *out)
{
    (void)binder;
    AStatus *ok = AStatus_newOk();
    binder_status_t st = STATUS_OK;
    switch (code) {
        case CB_ACL:
        case CB_EVENT:
        case CB_ISO:
        case CB_SCO: {
            std::vector<uint8_t> data;
            st = AParcel_readByteArray(in, &data, ByteAllocator);
            if (st == STATUS_OK) {
                uint8_t type = code == CB_EVENT ? H4_EVENT : code == CB_ACL ? H4_ACL : code == CB_SCO ? H4_SCO : H4_ISO;
                PostH4(type, std::move(data));
                st = AParcel_writeStatusHeader(out, ok);
            }
            break;
        }
        case CB_INIT_COMPLETE: {
            int32_t status = -1;
            st = AParcel_readInt32(in, &status);
            if (st == STATUS_OK) {
                HR_LOGI("initializationComplete: status %{public}d", status);
                ReportInit(status == STATUS_SUCCESS);
                st = AParcel_writeStatusHeader(out, ok);
            }
            break;
        }
        case CB_GET_INTERFACE_VERSION:
            st = AParcel_writeStatusHeader(out, ok);
            if (st == STATUS_OK) {
                st = AParcel_writeInt32(out, CALLBACK_VERSION);
            }
            break;
        case CB_GET_INTERFACE_HASH:
            st = AParcel_writeStatusHeader(out, ok);
            if (st == STATUS_OK) {
                st = AParcel_writeString(out, CALLBACK_HASH, static_cast<int32_t>(strlen(CALLBACK_HASH)));
            }
            break;
        default:
            st = STATUS_UNKNOWN_TRANSACTION;
            break;
    }
    AStatus_delete(ok);
    return st;
}

void *OnCreate(void *args)
{
    return args;
}

void OnDestroy(void *userData)
{
    (void)userData;
}

binder_status_t OnProxyTransact(AIBinder *, transaction_code_t, const AParcel *, AParcel *)
{
    return STATUS_UNKNOWN_TRANSACTION;
}

/* Transacts; true when the reply carries an OK status. */
template <typename Writer>
bool Call(AIBinder *binder, transaction_code_t code, Writer write)
{
    AParcel *in = nullptr;
    binder_status_t st = AIBinder_prepareTransaction(binder, &in);
    if (st != STATUS_OK) {
        HR_LOGE("prepareTransaction %{public}u: %{public}d", code, st);
        return false;
    }
    if (!write(in)) {
        AParcel_delete(in);
        return false;
    }
    AParcel *reply = nullptr;
    st = AIBinder_transact(binder, code, &in, &reply, 0);
    if (st != STATUS_OK) {
        HR_LOGE("transaction %{public}u: %{public}d", code, st);
        return false;
    }
    AStatus *status = nullptr;
    bool ok = AParcel_readStatusHeader(reply, &status) == STATUS_OK && status != nullptr && AStatus_isOk(status);
    if (!ok && status != nullptr) {
        HR_LOGE("transaction %{public}u: exception %{public}d, service-specific %{public}d", code,
                AStatus_getExceptionCode(status), AStatus_getServiceSpecificError(status));
    }
    if (status != nullptr) {
        AStatus_delete(status);
    }
    AParcel_delete(reply);
    return ok;
}

bool SendBytes(AIBinder *hal, transaction_code_t code, const uint8_t *data, size_t len)
{
    return Call(hal, code, [data, len](AParcel *in) {
        return AParcel_writeByteArray(in, reinterpret_cast<const int8_t *>(data), static_cast<int32_t>(len)) ==
            STATUS_OK;
    });
}

bool ReadExact(int fd, uint8_t *buf, size_t len)
{
    size_t done = 0;
    while (done < len) {
        ssize_t n = read(fd, buf + done, len - done);
        if (n > 0) {
            done += static_cast<size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            return false;
        }
    }
    return true;
}

/* H4 from the HDI → HAL calls, until the stream closes. */
void ReaderLoop(int fd, AIBinder *hal)
{
    std::vector<uint8_t> pkt;
    for (;;) {
        uint8_t type = 0;
        if (!ReadExact(fd, &type, 1)) {
            break;
        }
        size_t hdrLen = 0;
        transaction_code_t code = 0;
        switch (type) {
            case H4_COMMAND: hdrLen = 3; code = TX_SEND_COMMAND; break;
            case H4_ACL: hdrLen = 4; code = TX_SEND_ACL; break;
            case H4_SCO: hdrLen = 3; code = TX_SEND_SCO; break;
            case H4_ISO: hdrLen = 4; code = TX_SEND_ISO; break;
            default:
                HR_LOGE("unknown H4 type 0x%{public}02x from the stack, closing", type);
                return;
        }
        pkt.resize(hdrLen);
        if (!ReadExact(fd, pkt.data(), hdrLen)) {
            break;
        }
        size_t len = 0;
        if (type == H4_COMMAND || type == H4_SCO) {
            len = pkt[2];
        } else if (type == H4_ACL) {
            len = pkt[2] | (pkt[3] << 8);
        } else {
            len = (pkt[2] | (pkt[3] << 8)) & 0x3FFF;
        }
        pkt.resize(hdrLen + len);
        if (len > 0 && !ReadExact(fd, pkt.data() + hdrLen, len)) {
            break;
        }
        if (!SendBytes(hal, code, pkt.data(), pkt.size())) {
            HR_LOGE("send of H4 type 0x%{public}02x failed", type);
        }
    }
    HR_LOGI("stack closed the HCI stream");
}

AIBinder *WaitForHal()
{
    constexpr int32_t POLL_MS = 500;
    for (int32_t waited = 0; waited < SERVICE_TIMEOUT_MS; waited += POLL_MS) {
        AIBinder *b = AServiceManager_checkService(HAL_INSTANCE);
        if (b != nullptr) {
            static AIBinder_Class *cls = AIBinder_Class_define(HAL_DESCRIPTOR, OnCreate, OnDestroy, OnProxyTransact);
            if (cls == nullptr || !AIBinder_associateClass(b, cls)) {
                HR_LOGE("cannot associate %{public}s", HAL_DESCRIPTOR);
                AIBinder_decStrong(b);
                return nullptr;
            }
            return b;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(POLL_MS));
    }
    return nullptr;
}

} // namespace

bool HciBridgeWanted()
{
    char value[16] = { 0 };
    return GetParameter("hybris.bt.backend", "", value, sizeof(value)) > 0 && strcmp(value, "hal") == 0;
}

bool HciBridgeOpen(int &stackFd)
{
    State &s = S();
    WaitForContainer();
    if (!BinderNdkInit()) {
        HR_LOGE("libbinder_ndk unavailable");
        return false;
    }
    HciBridgeClose();

    std::unique_lock<std::mutex> guard(s.lock);
    if (s.hal == nullptr) {
        s.hal = WaitForHal();
        if (s.hal == nullptr) {
            HR_LOGE("%{public}s not found", HAL_INSTANCE);
            return false;
        }
    }
    if (s.callback == nullptr) {
        static AIBinder_Class *cls =
            AIBinder_Class_define(CALLBACK_DESCRIPTOR, OnCreate, OnDestroy, OnCallbackTransact);
        s.callback = cls != nullptr ? AIBinder_new(cls, nullptr) : nullptr;
        if (s.callback == nullptr) {
            HR_LOGE("callback binder creation failed");
            return false;
        }
        AIBinder_markVintfStability(s.callback); /* the HAL refuses a system-stability binder */
        BinderNdkStartThreadPool(2);
    }
    {
        std::lock_guard<std::mutex> out(s.outLock);
        s.out.clear();
        if (!s.writerStarted) {
            s.writerStarted = true;
            std::thread(WriterLoop).detach();
        }
    }

    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) < 0) {
        HR_LOGE("socketpair: %{public}s", strerror(errno));
        return false;
    }
    s.fd = sv[1];
    s.initReported = false;
    s.initOk = false;
    AIBinder *hal = s.hal;
    AIBinder *callback = s.callback;
    s.reader = std::thread(ReaderLoop, sv[1], hal);
    guard.unlock();

    /* The HAL powers the controller and downloads its firmware after this
     * returns, then calls initializationComplete. */
    if (!Call(hal, TX_INITIALIZE, [callback](AParcel *in) {
            return AParcel_writeStrongBinder(in, callback) == STATUS_OK;
        })) {
        HR_LOGE("initialize failed");
        close(sv[0]);
        HciBridgeClose();
        return false;
    }
    HR_LOGI("HAL initialising the controller");
    stackFd = sv[0];
    return true;
}

void HciBridgeReportInit(void (*done)(bool ok), int minDelayMs)
{
    std::thread([done, minDelayMs]() {
        State &s = S();
        auto start = std::chrono::steady_clock::now();
        bool ok = false;
        {
            std::unique_lock<std::mutex> guard(s.lock);
            if (s.initCv.wait_for(guard, std::chrono::milliseconds(INIT_TIMEOUT_MS), [&s]() { return s.initReported; })) {
                ok = s.initOk;
            } else {
                HR_LOGE("no initializationComplete after %{public}d ms", INIT_TIMEOUT_MS);
            }
        }
        auto elapsed = std::chrono::steady_clock::now() - start;
        auto minDelay = std::chrono::milliseconds(minDelayMs);
        if (elapsed < minDelay) {
            std::this_thread::sleep_for(minDelay - elapsed);
        }
        done(ok);
    }).detach();
}

void HciBridgeClose()
{
    State &s = S();
    std::thread reader;
    AIBinder *hal = nullptr;
    {
        std::lock_guard<std::mutex> guard(s.lock);
        if (s.fd < 0) {
            return;
        }
        hal = s.hal;
        shutdown(s.fd, SHUT_RDWR); /* wakes the reader */
        reader = std::move(s.reader);
    }
    if (reader.joinable()) {
        reader.join();
    }
    if (hal != nullptr && !Call(hal, TX_CLOSE, [](AParcel *) { return true; })) {
        HR_LOGW("close failed");
    }
    std::lock_guard<std::mutex> guard(s.lock);
    close(s.fd);
    s.fd = -1;
    HR_LOGI("HAL session closed");
}

} // namespace HybrisBt
} // namespace OHOS
