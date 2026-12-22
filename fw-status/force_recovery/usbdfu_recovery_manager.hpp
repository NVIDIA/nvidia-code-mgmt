// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.

#pragma once

#include "perform_dfu_recovery.hpp"
#include "recovery_mode_manager_base.hpp"

#include <map>
#include <optional>
#include <string>

namespace nvidia::recovery
{

/** fw-status view of one Configuration.USBDFURecovery record of an HMC. */
struct UsbDfuFwStatusConfig
{
    UsbDfuRecovery::Config recovery;
    std::string forceRecoveryChassisObject; // empty: no force recovery
    std::string recoverySoftwareId;
};

/** Parses record FW_HMC_<n>: health item FW_RECOVERY_HGX_FW_BMC_<n>, and
 *  for n = 0 the force action on Chassis_0. Returns an error message for an
 *  invalid value. */
std::optional<std::string>
    parseUsbDfuFwStatusConfig(const std::map<std::string, std::string>& props,
                              UsbDfuFwStatusConfig& cfg);

/** Whether a usb-dfu-recovery@ unit is running; nullopt on a D-Bus error. */
std::optional<bool> isUsbDfuWorkerActive(sdbusplus::bus_t& bus);

/** SetRecoveryMode that puts the HMC into BootROM USB DFU. */
class USBDFURecoveryManager : public RecoveryModeManagerBase
{
  public:
    USBDFURecoveryManager(sdbusplus::bus_t& bus, std::string chassisName,
                          std::string objPath, UsbDfuRecovery::Config cfg);

  protected:
    void performForceRecovery() override;

  private:
    sdbusplus::bus_t& bus;
    UsbDfuRecovery::Config cfg;
};

} // namespace nvidia::recovery
