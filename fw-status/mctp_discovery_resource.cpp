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

#include "mctp_discovery_resource.hpp"

#include "dbusutils.hpp"

#include <utility>

std::string MCTPDiscoveryResource::getMCTPObjectPath()
{
    auto dbusUtil = nvidia::software::updater::DBUSUtils(bus);
    const auto objects =
        dbusUtil.getManagedObjects(mctpService, mctpObjMgrPath.data());

    for (const auto& [objectPath, interfaces] : objects)
    {
        if (!interfaces.contains(mctpEndpointIntfName))
        {
            continue;
        }
        const auto* mctpEID = std::get_if<uint8_t>(
            &interfaces.at(mctpEndpointIntfName).at("EID"));
        if (!mctpEID)
        {
            continue;
        }
        if (*mctpEID == eid)
        {
            return objectPath;
        }
    }
    return {};
}

void MCTPDiscoveryResource::monitorMCTPEndpoint()
{
    // Register D-Bus signal matches FIRST, before querying current state.
    // This closes a race window where an endpoint could be added between
    // the initial query and the match registration, causing the signal to
    // be missed. With matches registered first, any endpoint added after
    // this point will be caught by the callback.
    if (!endpointAddedMatch)
    {
        endpointAddedMatch = std::make_unique<sdbusplus::bus::match_t>(
            bus,
            MatchRules::interfacesAdded(mctpObjMgrPath.data()) +
                MatchRules::sender(mctpService),
            [this](sdbusplus::message::message& msg) {
                try
                {
                    sdbusplus::message::object_path addedPath;
                    nvidia::software::updater::InterfaceMap interfaces;
                    msg.read(addedPath, interfaces);

                    if (!interfaces.contains(mctpEndpointIntfName))
                    {
                        return;
                    }

                    const auto* mctpEID = std::get_if<uint8_t>(
                        &interfaces.at(mctpEndpointIntfName).at("EID"));
                    if (mctpEID && *mctpEID == eid)
                    {
                        mctpObjectPath = addedPath.str;
                        wasEnumeratedOnce = true;
                        updateHealth();
                    }
                }
                catch (const std::exception& e)
                {
                    lg2::error(
                        "Failed to process MCTP interfacesAdded signal: {ERROR}",
                        "ERROR", e);
                }
            });
    }

    if (!endpointRemovedMatch)
    {
        endpointRemovedMatch = std::make_unique<sdbusplus::bus::match_t>(
            bus,
            MatchRules::interfacesRemoved(mctpObjMgrPath.data()) +
                MatchRules::sender(mctpService),
            [this](sdbusplus::message::message& msg) {
                try
                {
                    sdbusplus::message::object_path removedPath;
                    msg.read(removedPath);

                    if (removedPath.str == mctpObjectPath)
                    {
                        mctpObjectPath.clear();
                        updateHealth();
                    }
                }
                catch (const std::exception& e)
                {
                    lg2::error(
                        "Failed to process MCTP interfacesRemoved signal: {ERROR}",
                        "ERROR", e);
                }
            });
    }

    if (!mctpOwnerChangedMatch)
    {
        mctpOwnerChangedMatch = std::make_unique<sdbusplus::bus::match_t>(
            bus, MatchRules::nameOwnerChanged(mctpService),
            [this](sdbusplus::message::message& msg) {
                try
                {
                    std::string name, oldOwner, newOwner;
                    msg.read(name, oldOwner, newOwner);

                    // A disconnect can remove all endpoints without an
                    // InterfacesRemoved signal from the old owner.
                    auto path = newOwner.empty() ? std::string{}
                                                 : getMCTPObjectPath();
                    if (path == mctpObjectPath)
                    {
                        return;
                    }

                    mctpObjectPath = std::move(path);
                    wasEnumeratedOnce = wasEnumeratedOnce || isDeviceEnumerated();
                    updateHealth();
                }
                catch (const std::exception& e)
                {
                    lg2::error("Failed to process MCTP owner change: {ERROR}",
                               "ERROR", e.what());
                }
            });
    }

    // Now query current state AFTER matches are registered.
    // Any endpoint that existed before matches were set up is caught here.
    // Any endpoint added after matches were set up is caught by the callback.
    mctpObjectPath = getMCTPObjectPath();
    if (!mctpObjectPath.empty())
    {
        wasEnumeratedOnce = true;
    }
}
