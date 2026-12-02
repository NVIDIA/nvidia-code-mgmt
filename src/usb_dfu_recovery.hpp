// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.
// All rights reserved.

#pragma once
#include "config.h"

#include "base_item_updater.hpp"

#include <algorithm>
#include <string>
#include <vector>

namespace nvidia
{
namespace software
{
namespace updater
{

/**
 * @brief USB DFU recovery item updater (HMC / AST2700)
 *
 * The recovery package carries the preliminary boot bundle and the SPI
 * image as separate components (usbdfu::componentMap).  They are staged to
 *   <IMG_UPLOAD_DIR>/USBDFURecovery/<UUID>/<component id>/<file>
 * and, when activated, usb-dfu-recovery@<UUID dir>.service is started.  The
 * worker (usb-dfu-recovery) resolves the components from that directory,
 * reads the GPIO strap names from Entity Manager
 * (xyz.openbmc_project.Configuration.USBDFURecovery), performs the recovery
 * and reports progress through the Redfish message registry.  Only the
 * package path crosses the systemd boundary, like USBRCMRecovery.
 */
class USBDFURecovery : public BaseItemUpdater
{
  public:
    explicit USBDFURecovery(sdbusplus::bus_t& bus) :
        BaseItemUpdater(bus, USBDFU_RECOVERY_SUPPORTED_MODEL,
                        USBDFU_RECOVERY_INVENTORY_IFACE, USBDFU_RECOVERY_NAME,
                        USBDFU_RECOVERY_BUSNAME_UPDATER,
                        USBDFU_RECOVERY_UPDATE_SERVICE, false,
                        USBDFU_RECOVERY_BUSNAME_INVENTORY)
    {}

    std::string getVersion(const std::string& inventoryPath) const override;
    std::string getManufacturer(
        [[maybe_unused]] const std::string& inventoryPath) const override;
    std::string getModel(
        [[maybe_unused]] const std::string& inventoryPath) const override;

    /**
     * @brief Build the systemd instance argument: the package directory only.
     *
     * The unit is usb-dfu-recovery@<escaped path>.service; systemd's %I turns
     * the escaped string back into the path handed to the worker.
     */
    std::string getServiceArgs(
        [[maybe_unused]] const std::string& inventoryPath,
        const std::string& imagePath,
        [[maybe_unused]] const std::string& version,
        [[maybe_unused]] const TargetFilter& targetFilter) const override
    {
        // The systemd unit shall be escaped
        std::string args = "";
        args += "\\x20";
        args += imagePath;
        std::replace(args.begin(), args.end(), '/', '-');
        return args;
    }

    std::vector<std::string> getItemUpdaterInventoryPaths() override
    {
        return {std::string(SOFTWARE_OBJPATH) + "/" + USBDFU_RECOVERY_NAME};
    }

    uint32_t getTimeout() override
    {
        return USBDFU_RECOVERY_TIMEOUT;
    }

    bool inventorySupported() override
    {
        return false;
    }

    /** @brief Recovery item updater: no activation step is pending */
    bool isRecovery() const override
    {
        return true;
    }
};

} // namespace updater
} // namespace software
} // namespace nvidia
