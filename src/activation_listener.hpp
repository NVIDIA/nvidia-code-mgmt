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

#pragma once

#include <sdbusplus/bus.hpp>

#include <filesystem>
#include <string>
#include <vector>

namespace nvidia
{
namespace software
{
namespace updater
{
class Version;
}
} // namespace software
}; // namespace nvidia

using Version = nvidia::software::updater::Version;

/**
 * @brief Enumeration for target filter types
 *
 */
enum class TargetFilterType
{
    UpdateNone,
    UpdateSelected,
    UpdateAll
};

/**
 * @brief Target filter struct contains type of target filter and targets to
 * update.
 *
 */
struct TargetFilter
{
    TargetFilterType type;
    std::vector<std::string> targets;
};

class ActivationListener
{
  public:
    /**
     * @brief
     * @param
     * @return
     */
    virtual ~ActivationListener() = default;
};

/**
 * @brief Utility super class for ItemUpdater
 * @since Wed Aug 04 2021
 */
class ItemUpdaterUtils
{
  public:
    /**
     * @brief Destroy the Item Updater Utils object
     *
     */
    virtual ~ItemUpdaterUtils() = default;

    /**
     * @brief Get the Item Updater Inventory Paths object
     *
     * @return std::vector<std::string>
     */
    virtual std::vector<std::string> getItemUpdaterInventoryPaths() = 0;

    /**
     * @brief Get the Service Name object
     *
     * @return std::string
     */
    virtual std::string getServiceName() const = 0;

    /**
     * @brief Get the Image Upload Dir object
     *
     * @return std::string
     */
    virtual void cleanupImageUploadDir(const std::filesystem::path& path,
                                       Version* version) const = 0;

    /**
     * @brief Indicates wheather to do update all together at once
     *
     * @return true
     * @return false
     */
    virtual bool updateAllTogether() const = 0;

    /**
     * @brief Get the Update Service With Args object
     *
     * @param inventoryPath
     * @param imagePath
     * @param version
     * @param targetFilter
     * @return std::string
     */
    virtual std::string getUpdateServiceWithArgs(
        const std::string& inventoryPath, const std::string& imagePath,
        const std::string& version, const TargetFilter& targetFilter) const = 0;

    /**
     * @brief Get the Name object
     *
     * @return std::string
     */
    virtual std::string getName() const = 0;

    /**
     * @brief read the existing f/w
     *
     */
    virtual void readExistingFirmWare() = 0;

    /**
     * @brief Get D-Bus service name
     *
     * @param const char* path - D-Bus object path
     * @param const char* interface - D-Bus interface
     * @return std::string
     */
    virtual std::string getDbusService(const std::string& path,
                                       const std::string& interface) = 0;

    /**
     * @brief apply target filters for non-pldm devices
     *
     * @param targets
     * @return TargetFilter
     */
    virtual TargetFilter applyTargetFilters(
        const std::vector<sdbusplus::object_path>& targets) = 0;

    /**
     * @brief Get timeout for non-pldm devices
     *
     * @return uint32_t
     */
    virtual uint32_t getTimeout() = 0;

    /**
     * @brief method to check if inventory is supported, if inventory is not
     * supported then D-Bus calls to check compatibility can be ignored
     *
     * @return true - if inventory is supported else false
     */
    virtual bool inventorySupported() = 0;

    /**
     * @brief method to check if signature verification is needed
     *
     * @return true - if signature verification is required, false otherwise
     */
    virtual bool needVerify() const = 0;

    /**
     * @brief method to perform signature verification on the given image
     *
     * @param imagePath - path to the image file to be verified
     * @return true - if signature verification succeeds, false otherwise
     */
    virtual bool doVerify(const std::string& imagePath) const = 0;

    /**
     * @brief Opt in to the Update message registry entries reported into
     *        the running task
     *
     *        The activation flow only learns that the update unit exited
     *        zero, which is not a result for every device type, so an
     *        updater has to assert that it is one.
     *
     * @return bool - true when the messages should be reported
     */
    virtual bool reportsTaskMessages() const
    {
        return false;
    }

    /**
     * @brief Whether the activation leaves the image staged
     *
     * @return bool - true when an activation cycle is required
     */
    virtual bool requiresActivationCycle() const
    {
        return false;
    }

    /**
     * @brief Whether this item updater recovers a device in recovery mode,
     *        published as com.nvidia.Software.UpdaterType by the Item Updater
     *
     * @return bool - true for recovery item updaters
     */
    virtual bool isRecovery() const
    {
        return false;
    }

    /**
     * @brief Whether the device is flashed by this activation
     *
     * @param inventoryPath - inventory path of the device
     * @param targetFilter - the filter applied to this activation
     *
     * @return bool - true when the device is updated, false when target
     *         filtering excluded it
     */
    virtual bool deviceWillBeUpdated(
        [[maybe_unused]] const std::string& inventoryPath,
        [[maybe_unused]] const TargetFilter& targetFilter) const
    {
        return true;
    }

    /**
     * @brief Get the Redfish visible name of an individual device
     *
     * @param inventoryPath - inventory path of the device
     *
     * @return std::string - the device name, defaulting to the item
     *         updater name
     */
    virtual std::string
        getDeviceName([[maybe_unused]] const std::string& inventoryPath) const
    {
        return getName();
    }
};
