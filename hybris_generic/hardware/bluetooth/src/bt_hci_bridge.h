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

#ifndef BT_HCI_BRIDGE_H
#define BT_HCI_BRIDGE_H

namespace OHOS {
namespace HybrisBt {

/* True when the device configuration (init.<device>.cfg) selects this
 * backend: hybris.bt.backend=hal. */
bool HciBridgeWanted();

/*
 * Opens the bridge: asks the HAL to initialise the controller and returns,
 * in fd, one end of a stream that carries H4 framing both ways. Returns
 * false if the HAL cannot be reached.
 */
bool HciBridgeOpen(int &fd);

/* Calls done(ok) from a thread of its own once the HAL has reported
 * initializationComplete (or failed to within its timeout), and not before
 * minDelayMs. */
void HciBridgeReportInit(void (*done)(bool ok), int minDelayMs);

/* Closes the HAL session and the stream. */
void HciBridgeClose();

} // namespace HybrisBt
} // namespace OHOS

#endif // BT_HCI_BRIDGE_H
