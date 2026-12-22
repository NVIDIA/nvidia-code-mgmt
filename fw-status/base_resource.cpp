/*
 * SPDX-FileCopyrightText: Copyright (c) 2022-2024 NVIDIA CORPORATION &
 * AFFILIATES. All rights reserved. SPDX-License-Identifier: Apache-2.0
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "base_resource.hpp"

#include <systemd/sd-bus.h>

#include <phosphor-logging/device_error_log.hpp>
#include <xyz/openbmc_project/Logging/Entry/server.hpp>

#include <map>
#include <system_error>

namespace
{

int onEventCreated(sd_bus_message* reply, void*, sd_bus_error*)
{
    if (const auto* err = sd_bus_message_get_error(reply))
    {
        lg2::error("FirmwareInRecovery Create failed: {ERR}", "ERR", err->name);
    }
    return 0;
}

} // namespace

void BaseResource::commitRecoveryModeError(uint8_t eid)
{
    std::string name = path.substr(path.find_last_of('/') + 1);
    if (name.empty())
    {
        name = "EID_" + std::to_string(eid);
    }

    std::map<std::string, std::string> additionalData = {
        {"REDFISH_MESSAGE_ID", "NvidiaUpdate.1.0.FirmwareInRecovery"},
        {"REDFISH_MESSAGE_ARGS", name},
        {"REDFISH_RESOLUTION", "Perform device FW recovery"},
        {"REDFISH_SEVERITY",
         "xyz.openbmc_project.Logging.Entry.Level.Critical"},
        {"REDFISH_ORIGIN_OF_CONDITION", name}};

    lg2::info("Committing recovery mode error for device {DEVICE} (EID: {EID})",
              "DEVICE", name, "EID", eid);

    try
    {
        nv::lg2::CommitDeviceError(
            eid, nv::lg2::ErrorCode::Recovery::IN_RECOVERY,
            nv::lg2::ErrorClass::Recovery, additionalData);
    }
    catch (std::exception& e)
    {
        lg2::error("Failed to commit recovery mode error for device {DEVICE}",
                   "DEVICE", name);
    }
}

void BaseResource::commitRecoveryModeEvent(const std::string& name)
{
    using Level =
        sdbusplus::xyz::openbmc_project::Logging::server::Entry::Level;
    constexpr auto messageId = "NvidiaUpdate.1.0.FirmwareInRecovery";
    std::map<std::string, std::string> additionalData = {
        {"REDFISH_MESSAGE_ID", messageId},
        {"REDFISH_MESSAGE_ARGS", name},
        {"REDFISH_ORIGIN_OF_CONDITION", name}};

    lg2::info("Committing FirmwareInRecovery for {DEVICE}", "DEVICE", name);
    try
    {
        auto method = bus.new_method_call(
            "xyz.openbmc_project.Logging", "/xyz/openbmc_project/logging",
            "xyz.openbmc_project.Logging.Create", "Create");
        method.append(
            messageId,
            sdbusplus::xyz::openbmc_project::Logging::server::convertForMessage(
                Level::Critical),
            additionalData);
        // Floating slot: the bus owns the call, so the caller never waits
        int r = sd_bus_call_async(nullptr, nullptr, method.get(),
                                  onEventCreated, nullptr, 0);
        if (r < 0)
        {
            throw std::system_error(-r, std::generic_category());
        }
    }
    catch (const std::exception& e)
    {
        lg2::error("Failed to commit FirmwareInRecovery for {DEVICE}: {ERR}",
                   "DEVICE", name, "ERR", e.what());
    }
}
