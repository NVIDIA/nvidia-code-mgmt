/*
 * SPDX-FileCopyrightText: Copyright (c) 2022-2025 NVIDIA CORPORATION &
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

#pragma once
#include "config.h"

#include "base_item_updater.hpp"

#include "fstream"

#include <filesystem>

namespace nvidia
{
namespace software
{
namespace updater
{

class ConnectXRecoveryUpdater : public BaseItemUpdater
{
  public:
    ConnectXRecoveryUpdater(sdbusplus::bus::bus& bus) :
        BaseItemUpdater(
            bus, CONNECTX_RECOVERY_SUPPORTED_MODEL,
            CONNECTX_RECOVERY_INVENTORY_IFACE, CONNECTX_RECOVERY_NAME,
            CONNECTX_RECOVERY_BUSNAME_UPDATER, CONNECTX_RECOVERY_UPDATE_SERVICE,
            false, CONNECTX_RECOVERY_BUSNAME_INVENTORY)
    {}

    /**
     * @brief Get the Version
     *
     * @param inventoryPath
     * @return std::string
     */
    std::string getVersion(
        [[maybe_unused]] const std::string& inventoryPath) const override;

    /**
     * @brief Get the Manufacturer
     *
     * @param inventoryPath
     * @return std::string
     */
    std::string getManufacturer(
        [[maybe_unused]] const std::string& inventoryPath) const override;

    /**
     * @brief Get the Model
     *
     * @param inventoryPath
     * @return std::string
     */
    std::string getModel(
        [[maybe_unused]] const std::string& inventoryPath) const override;

    /**
     * @brief Get the Service Args object
     *
     * @param inventoryPath
     * @param imagePath
     * @param version
     * @param targetFilter
     * @return std::string
     */
    std::string getServiceArgs(
        [[maybe_unused]] const std::string& inventoryPath,
        const std::string& imagePath,
        [[maybe_unused]] const std::string& version,
        [[maybe_unused]] const TargetFilter& targetFilter) const override
    {
        std::string args = imagePath;
        std::replace(args.begin(), args.end(), '/', '-');
        return args;
    }

    /**
     * @brief Get the Item Updater Inventory Paths object
     *
     * @return std::vector<std::string>
     */
    std::vector<std::string> getItemUpdaterInventoryPaths() override
    {
        // This list is also used as the update queue (one service run per
        // entry), so it must stay a single entry regardless of how many
        // software objects are published; see readDeviceDetails().
        std::vector<std::string> ret;
        std::string invPath =
            std::string(SOFTWARE_OBJPATH) + "/" + CONNECTX_RECOVERY_NAME;
        ret.emplace_back(invPath);
        return ret;
    }

    /**
     * @brief Publish the software objects. With several supported UUIDs every
     *        UUID gets its own object (<invPath>/<uuid>) so that pldmd can
     *        match each fwpkg descriptor UUID against its own D-Bus object.
     *        A single UUID keeps the original single object.
     *
     * @param p
     */
    void readDeviceDetails(std::string& p) override
    {
        if (!hasMultipleUUIDs())
        {
            BaseItemUpdater::readDeviceDetails(p);
            return;
        }
        for (const auto& [uuid, _] : deviceIds)
        {
            createSoftwareObject(p + "/" + uuid, getVersion(p));
        }
    }

    /**
     * @brief Software object id. With several supported UUIDs every UUID gets
     *        its own object (<name>/<uuid>); the identifier is the image
     *        upload sub directory, i.e. the UUID.
     *
     * @param identifier
     * @return std::string
     */
    std::string getIdProperty(const std::string& identifier) override
    {
        if (hasMultipleUUIDs() && deviceIds.find(identifier) != deviceIds.end())
        {
            return getName() + "/" + identifier;
        }
        return getName();
    }

    /**
     * @brief Object id for the software object created for an inventory path
     *
     * @param inventoryPath
     * @param deviceVersion
     * @return std::string
     */
    std::string getIdPropertyForInventory(
        const std::string& inventoryPath,
        [[maybe_unused]] const std::string& deviceVersion) override
    {
        return getIdProperty(uuidFromInventoryPath(inventoryPath));
    }

    /**
     * @brief UUID of the software object created for an inventory path
     *
     * @param inventoryPath
     * @param model
     * @param manufacture
     * @return std::string
     */
    std::string getUUIDForInventory(
        const std::string& inventoryPath, const std::string& model,
        const std::string& manufacture) const override
    {
        if (!hasMultipleUUIDs())
        {
            return getUUID(model, manufacture);
        }
        // Several UUIDs: only per-UUID paths may create a software object.
        // Any other path (e.g. an Entity Manager object) must not fall back
        // to the first UUID, that would publish a duplicate UUID.
        return uuidFromInventoryPath(inventoryPath);
    }

    /**
     * @brief Get timeout from config file
     *
     * @return uint32_t
     */
    uint32_t getTimeout() override
    {
        return CONNECTX_RECOVERY_TIMEOUT;
    }

    /**
     * @brief method to check if inventory is supported, if inventory is not
     * supported then D-Bus calls to check compatibility can be ignored
     *
     * @return false - for connectx recovery inventory check is not required
     */
    bool inventorySupported() override
    {
        return false;
    }

  private:
    bool hasMultipleUUIDs() const
    {
        return deviceIds.size() > 1;
    }

    /**
     * @brief UUID encoded in a per-UUID inventory path
     *        (<SOFTWARE_OBJPATH>/<name>/<uuid>), or empty if the path is the
     *        single legacy object path or the UUID is not supported.
     */
    std::string uuidFromInventoryPath(const std::string& inventoryPath) const
    {
        if (!hasMultipleUUIDs())
        {
            return "";
        }
        auto uuid = std::filesystem::path(inventoryPath).filename().string();
        return deviceIds.find(uuid) != deviceIds.end() ? uuid : "";
    }
};

} // namespace updater
} // namespace software
} // namespace nvidia
