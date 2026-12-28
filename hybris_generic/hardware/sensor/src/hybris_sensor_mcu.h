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

#ifndef HYBRIS_SENSOR_MCU_H
#define HYBRIS_SENSOR_MCU_H

#include "hybris_sensor_client.h"

namespace OHOS {
namespace HybrisSensor {

/* The Oppo Watch's sensor hub (hybris.sensor.backend=mcuhub), behind the
 * same contract as the SensorClient* functions, which dispatch here. */
bool McuConnect(std::vector<ContainerSensor> &sensors, ContainerEventSink sink, void *ctx);
bool McuEnable(int32_t handle, int32_t samplingPeriodUs, int64_t maxReportLatencyUs);
bool McuDisable(int32_t handle);

} // namespace HybrisSensor
} // namespace OHOS

#endif // HYBRIS_SENSOR_MCU_H
