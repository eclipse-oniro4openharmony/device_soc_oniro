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

#ifndef HYBRIS_SENSOR_CLIENT_H
#define HYBRIS_SENSOR_CLIENT_H

#include <cstdint>
#include <string>
#include <vector>

namespace OHOS {
namespace HybrisSensor {

/* One sensor of the container's sensor service. */
struct ContainerSensor {
    int32_t handle = 0;
    int32_t type = 0;       /* Android sensor type */
    std::string name;
    std::string vendor;
    int32_t version = 0;
    float maxRange = 0;
    float resolution = 0;
    float power = 0;
    int32_t minDelayUs = 0;
    int32_t maxDelayUs = 0;
    int32_t fifoMaxEventCount = 0;
    bool wakeUp = false;
};

/* A sample (ASensorEvent, reduced to what the VDI forwards). */
struct ContainerEvent {
    int64_t timestamp = 0;  /* CLOCK_BOOTTIME ns */
    int32_t handle = 0;
    int32_t type = 0;
    float values[16] = {};
};

using ContainerEventSink = void (*)(const ContainerEvent &event, void *ctx);

/* True when the device configuration (init.<device>.cfg) selects this
 * client: hybris.sensor.backend=sensorservice, or mcuhub for the Oppo
 * Watch's sensor hub (hybris_sensor_mcu.cpp). */
bool SensorClientWanted();
bool SensorClientIsMcuHub();

/*
 * Connects to the Halium container's sensor service, reads its sensor list
 * and opens an event queue whose samples go to `sink` on a thread of our
 * own. Blocks until a sensor service with sensors answers, or gives up and
 * returns false. Call once, from a native thread.
 */
bool SensorClientConnect(std::vector<ContainerSensor> &sensors, ContainerEventSink sink, void *ctx);

bool SensorClientEnable(int32_t handle, int32_t samplingPeriodUs, int64_t maxReportLatencyUs);
bool SensorClientDisable(int32_t handle);

} // namespace HybrisSensor
} // namespace OHOS

#endif // HYBRIS_SENSOR_CLIENT_H
