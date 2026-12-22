// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.

#include "usbdfu_recovery_manager.hpp"

#include "usb_sysfs.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <vector>

namespace nvidia::recovery
{

namespace
{

std::string lookup(const std::map<std::string, std::string>& p, const char* key)
{
    auto it = p.find(key);
    return it == p.end() ? std::string{} : it->second;
}

} // namespace

std::optional<std::string>
    parseUsbDfuFwStatusConfig(const std::map<std::string, std::string>& props,
                              UsbDfuFwStatusConfig& cfg)
{
    auto& rc = cfg.recovery;
    rc.recoveryGpioName = lookup(props, "RecoveryGpioName");
    rc.resetGpioName = lookup(props, "ResetGpioName");
    rc.spiMuxGpioName = lookup(props, "SpiMuxGpioName");
    rc.usbPortFilter = lookup(props, "UsbPort");

    constexpr std::string_view hmcPrefix = "FW_HMC_";
    const auto name = lookup(props, "Name");
    const auto index = std::string_view(name).substr(
        name.starts_with(hmcPrefix) ? hmcPrefix.size() : name.size());
    if (index.empty() || !std::ranges::all_of(index, [](unsigned char c) {
            return std::isdigit(c);
        }))
    {
        return "Name '" + name + "' is not FW_HMC_<n>";
    }
    cfg.recoverySoftwareId = "FW_RECOVERY_HGX_FW_BMC_" + std::string(index);
    if (index == "0")
    {
        cfg.forceRecoveryChassisObject = "Chassis_0";
    }

    const std::pair<const char*, bool&> polarities[] = {
        {"RecoveryGpioPolarity", rc.recoveryActiveLow},
        {"ResetGpioPolarity", rc.resetActiveLow},
    };
    for (const auto& [key, dest] : polarities)
    {
        if (auto value = lookup(props, key); !value.empty())
        {
            auto activeLow = usbdfu::parseActiveLowPolarity(value);
            if (!activeLow)
            {
                return std::string(key) + " is invalid: '" + value + "'";
            }
            dest = *activeLow;
        }
    }

    if (auto id = lookup(props, "FunctionalUsbId"); !id.empty())
    {
        rc.functionalUsbId = usbdfu::UsbId::parse(id);
        if (!rc.functionalUsbId)
        {
            return "FunctionalUsbId is invalid: '" + id + "'";
        }
    }
    return std::nullopt;
}

std::optional<bool> isUsbDfuWorkerActive(sdbusplus::bus_t& bus)
{
    using UnitInfo =
        std::tuple<std::string, std::string, std::string, std::string,
                   std::string, std::string, sdbusplus::object_path, uint32_t,
                   std::string, sdbusplus::object_path>;
    try
    {
        auto method = bus.new_method_call(
            "org.freedesktop.systemd1", "/org/freedesktop/systemd1",
            "org.freedesktop.systemd1.Manager", "ListUnitsByPatterns");
        method.append(std::vector<std::string>{"active", "activating"},
                      std::vector<std::string>{
                          std::string(usbdfu::workerUnitPrefix) + "*.service"});
        std::vector<UnitInfo> units;
        bus.call(method).read(units);
        return !units.empty();
    }
    catch (const std::exception& e)
    {
        lg2::error("ListUnitsByPatterns failed: {ERR}", "ERR", e.what());
        return std::nullopt;
    }
}

USBDFURecoveryManager::USBDFURecoveryManager(sdbusplus::bus_t& bus,
                                             std::string chassisName,
                                             std::string objPath,
                                             UsbDfuRecovery::Config cfg) :
    RecoveryModeManagerBase(bus, std::move(chassisName), std::move(objPath)),
    bus(bus), cfg(std::move(cfg))
{}

void USBDFURecoveryManager::performForceRecovery()
{
    if (isUsbDfuWorkerActive(bus).value_or(true))
    {
        throw std::runtime_error("usb-dfu-recovery worker running or unknown");
    }
    if (usb_sysfs::findDevice(cfg.usbSysfsRoot, cfg.dfuVendorId,
                              cfg.dfuProductId, cfg.usbPortFilter))
    {
        lg2::info("HMC for {CHASSIS} is already in USB DFU", "CHASSIS",
                  chassisName);
        return;
    }
    nlohmann::json out;
    if (!UsbDfuRecovery(cfg).forceRecoveryMode(out))
    {
        throw std::runtime_error(out.value("Error", "unknown error"));
    }
}

} // namespace nvidia::recovery
