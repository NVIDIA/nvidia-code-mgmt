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

#include "config.h"

#include "ap_resource.hpp"
#include "connectx_resource.hpp"
#include "cpld_resource.hpp"
#include "dbusutils.hpp"
#include "em_recovery_config.hpp"
#include "erot_resource.hpp"
#include "gpio_resource.hpp"
#include "gpu_resource.hpp"
#include "mctp_endpoint_discovery.hpp"
#include "mctp_endpoint_status_resource.hpp"
#include "mctp_vdm_helper.hpp"
#include "mcu_recovery_manager.hpp"
#include "mcu_recovery_mode_manager.hpp"
#include "mcu_resource.hpp"
#include "nvlinkmgmt_nic_resource.hpp"
#include "nvswitch_resource.hpp"
#include "recovery_resource_refresh.hpp"
#include "udev_monitor.hpp"
#include "usb_i2c_mapper.hpp"
#include "usb_rcm_resource.hpp"
#include "usbrcm_recovery_manager.hpp"
#ifdef USBDFU_RECOVERY_SUPPORT
#include "usb_dfu_resource.hpp"
#include "usbdfu_recovery_manager.hpp"
#endif

#include <phosphor-logging/lg2.hpp>
#include <sdbusplus/bus.hpp>
#include <sdbusplus/server.hpp>
#include <sdbusplus/server/manager.hpp>
#include <sdbusplus/timer.hpp>
#include <sdeventplus/event.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <limits>
#include <map>
#include <optional>
#include <variant>

constexpr auto entityManagerService = "xyz.openbmc_project.EntityManager";
constexpr auto entityManagerObjManager = "/xyz/openbmc_project/inventory";
constexpr auto ocpObjInterface =
    "xyz.openbmc_project.Configuration.OCPRecovery";
constexpr auto glacierCrisisObjInterface =
    "xyz.openbmc_project.Configuration.GlacierCrisisRecovery";
constexpr auto gpioErotObjInterface =
    "xyz.openbmc_project.Configuration.GPIOERoTRecovery";
constexpr auto mcuObjInterface =
    "xyz.openbmc_project.Configuration.MCURecovery";
constexpr auto connectxObjInterface =
    "xyz.openbmc_project.Configuration.ConnectXRecovery";
constexpr auto mctpEndpointStatusInterface =
    "xyz.openbmc_project.Configuration.MCTPEndpointStatus";
constexpr auto nvswitchObjInterface =
    "xyz.openbmc_project.Configuration.NVSwitchRecovery";
constexpr auto nvlinkMgmtNicObjInterface =
    "xyz.openbmc_project.Configuration.NVLinkManagementNICRecovery";
constexpr auto usbRcmForceRecoveryObjInterface =
    "xyz.openbmc_project.Configuration.USBRCMForceRecovery";
constexpr auto usbRcmObjInterface =
    "xyz.openbmc_project.Configuration.USBRCMRecovery";
#ifdef USBDFU_RECOVERY_SUPPORT
constexpr auto usbDfuObjInterface =
    "xyz.openbmc_project.Configuration.USBDFURecovery";
constexpr auto usbDfuPolicyInterface =
    "xyz.openbmc_project.Configuration.USBDFURecoveryPolicy";
#endif
constexpr auto cpldMonitorObjInterface =
    "xyz.openbmc_project.Configuration.CPLDGPIOMonitor";
constexpr auto fwStatusService = "com.Nvidia.FWStatus";
constexpr auto fwStatusObjManager = "/";
constexpr auto recoveryConfigIntfName =
    "xyz.openbmc_project.Inventory.Item.Recovery_Config";
constexpr auto probeIntfName = "xyz.openbmc_project.Configuration.Probe";
constexpr auto recoveryConfigType = "Recovery_Config";
constexpr auto chassisInterface = "xyz.openbmc_project.State.Chassis";
constexpr auto chassisPowerStateOff =
    "xyz.openbmc_project.State.Chassis.PowerState.Off";
constexpr auto stateBasePath = "/xyz/openbmc_project/state";

// Delay after chassis power-on before re-checking fw-status of devices. Gives
// devices time to enumerate over MCTP/I2C before the fallback health evaluation
// runs. Not applied on power-off, which triggers an immediate health update.
// Configurable via the FWSTATUS_POWER_STATE_SETTLE_DELAY_SEC meson option.
constexpr auto powerStateSettleDelaySeconds =
    FWSTATUS_POWER_STATE_SETTLE_DELAY_SEC;

using namespace phosphor::logging;
using namespace nvidia::software::updater;
using namespace mctp_vdm;

std::vector<std::unique_ptr<BaseResource>> resources;

std::unique_ptr<sdbusplus::bus::match_t> entityManagerServiceMatch;
std::unique_ptr<sdbusplus::bus::match_t> chassisPowerStateMatch;
std::unique_ptr<sdbusplus::bus::match_t> chassisDiscoveryRetryMatch;

// One-shot timer used to defer the fw-status re-check after a chassis power
// state change. Restarted on every power transition so a burst of changes
// collapses into a single refresh once the chassis has settled.
std::unique_ptr<sdbusplus::Timer> powerStateRefreshTimer;

std::vector<std::unique_ptr<nvidia::recovery::RecoveryModeManagerBase>>
    recoveryModeManagers;

std::shared_ptr<MCTPVdmHelper> mctpVdmHelper;
std::shared_ptr<mcu_recovery_manager::MCURecoveryManager> mcuRecoveryManager;
std::shared_ptr<UdevMonitor> udevMonitor;

void checkEntityManagerAvailability();
bool startCentralizedPowerStateWatcher();
void armCentralizedPowerStateWatcherRetry();
void schedulePowerStateHealthRefresh();
void refreshChassisPoweredResourcesHealth();

auto& getBus()
{
    static auto bus = sdbusplus::bus::new_default();
    return bus;
}

auto& getEvent()
{
    static auto event = sdeventplus::Event::get_default();
    return event;
}

/**
 * @brief Get the software D-Bus object path
 *
 * @param[in] path The filesystem path
 *
 * @return Software D-Bus object path string
 */
std::string getSoftwareDBusObjectPath(const std::filesystem::path& path)
{
    std::string name = path.filename();
    return "/xyz/openbmc_project/software/" + name;
}

std::string getChassisObjPath(const std::string& chassisName)
{
    return "/xyz/openbmc_project/inventory/system/chassis/" + chassisName;
}

static std::string getString(const InterfaceMap& interfaces,
                             const Interface& interface,
                             const Property& property)
{
    try
    {
        return std::get<std::string>(interfaces.at(interface).at(property));
    }
    catch (std::exception& e)
    {
        lg2::error("Failed to get property {NAME}. {ERR}", "NAME", property,
                   "ERR", e.what());
        return {};
    }
}

static uint64_t getUint64(const InterfaceMap& interfaces,
                          const Interface& interface, const Property& property)
{
    try
    {
        return std::get<uint64_t>(interfaces.at(interface).at(property));
    }
    catch (std::exception& e)
    {
        lg2::error("Failed to get property {NAME}. {ERR}", "NAME", property,
                   "ERR", e.what());
        return {};
    }
}

static bool getBool(const InterfaceMap& interfaces, const Interface& interface,
                    const Property& property)
{
    try
    {
        return std::get<bool>(interfaces.at(interface).at(property));
    }
    catch (std::exception& e)
    {
        lg2::error("Failed to get property {NAME}. {ERR}", "NAME", property,
                   "ERR", e.what());
        return {};
    }
}

static std::optional<uint8_t> getUint8(const InterfaceMap& interfaces,
                                       const Interface& interface,
                                       const Property& property)
{
    try
    {
        // Entity Manager stores small integers as uint64_t
        auto value = std::get<uint64_t>(interfaces.at(interface).at(property));
        if (value > 0xFF)
        {
            lg2::error("Property {NAME} value {VALUE} exceeds uint8_t range",
                       "NAME", property, "VALUE", value);
            return std::nullopt;
        }
        return static_cast<uint8_t>(value);
    }
    catch (std::exception& e)
    {
        lg2::error("Failed to get property {NAME}. {ERR}", "NAME", property,
                   "ERR", e.what());
        return std::nullopt;
    }
}

static std::vector<std::string> getStringVec(const InterfaceMap& interfaces,
                                             const Interface& interface,
                                             const Property& property)
{
    try
    {
        return std::get<std::vector<std::string>>(
            interfaces.at(interface).at(property));
    }
    catch (std::exception& e)
    {
        lg2::error("Failed to get string array property {NAME}. {ERR}", "NAME",
                   property, "ERR", e.what());
        return {};
    }
}

/**
 * @brief Narrow an entity-manager numeric array element to int.
 *
 * Entity Manager values come from board-vendor JSON, so an element may be
 * non-integral, out of int range, or (for double) NaN/infinite. A bare
 * static_cast would be undefined behavior for the out-of-range double case
 * and would silently truncate the rest. Return nullopt instead so the caller
 * can discard the whole array rather than substitute a wrong value.
 */
static std::optional<int> narrowToInt(double x, const Property& property)
{
    // INT_MIN and INT_MAX are both exactly representable as double, so these
    // comparisons are exact rather than approximate.
    if (!std::isfinite(x) || x != std::trunc(x) ||
        x < static_cast<double>(std::numeric_limits<int>::min()) ||
        x > static_cast<double>(std::numeric_limits<int>::max()))
    {
        lg2::error("Element {VALUE} of int array property {NAME} is not a "
                   "representable integer",
                   "VALUE", x, "NAME", property);
        return std::nullopt;
    }
    return static_cast<int>(x);
}

static std::optional<int> narrowToInt(uint64_t x, const Property& property)
{
    if (x > static_cast<uint64_t>(std::numeric_limits<int>::max()))
    {
        lg2::error("Element {VALUE} of int array property {NAME} exceeds "
                   "int range",
                   "VALUE", x, "NAME", property);
        return std::nullopt;
    }
    return static_cast<int>(x);
}

static std::vector<int> getIntVec(const InterfaceMap& interfaces,
                                  const Interface& interface,
                                  const Property& property)
{
    try
    {
        const auto& val = interfaces.at(interface).at(property);
        std::vector<int> result;
        // Newer entity-manager uses vector<double> (ad), older uses
        // vector<uint64_t> (at) for integer JSON arrays.
        //
        // A single bad element discards the whole array: callers validate
        // array length against StrapPins, so returning {} makes the config
        // fail that check and be rejected as a unit.
        if (auto* v = std::get_if<std::vector<double>>(&val))
        {
            result.reserve(v->size());
            for (double x : *v)
            {
                auto narrowed = narrowToInt(x, property);
                if (!narrowed)
                {
                    return {};
                }
                result.push_back(*narrowed);
            }
        }
        else if (auto* v = std::get_if<std::vector<uint64_t>>(&val))
        {
            result.reserve(v->size());
            for (uint64_t x : *v)
            {
                auto narrowed = narrowToInt(x, property);
                if (!narrowed)
                {
                    return {};
                }
                result.push_back(*narrowed);
            }
        }
        else
        {
            lg2::error("Unexpected type for int array property {NAME}", "NAME",
                       property);
        }
        return result;
    }
    catch (std::exception& e)
    {
        lg2::error("Failed to get int array property {NAME}. {ERR}", "NAME",
                   property, "ERR", e.what());
        return {};
    }
}

/**
 * @brief Check if a property exists in a D-Bus interface
 */
static bool hasProperty(const InterfaceMap& interfaces,
                        const Interface& interface, const Property& property)
{
    try
    {
        return interfaces.at(interface).contains(property);
    }
    catch (std::exception& e)
    {
        lg2::error("Failed to check property {NAME}. {ERR}", "NAME", property,
                   "ERR", e.what());
        return false;
    }
}

static std::optional<uint64_t> getOptionalUint64(const InterfaceMap& interfaces,
                                                 const Interface& interface,
                                                 const Property& property)
{
    if (!hasProperty(interfaces, interface, property))
    {
        return std::nullopt;
    }

    try
    {
        const auto& value = interfaces.at(interface).at(property);
        if (const auto* parsed = std::get_if<uint64_t>(&value))
        {
            return *parsed;
        }
    }
    catch (const std::exception& e)
    {
        lg2::warning("Failed to get optional property {NAME}. {ERR}", "NAME",
                     property, "ERR", e.what());
        return std::nullopt;
    }

    lg2::warning("Invalid type for optional property {NAME}", "NAME", property);
    return std::nullopt;
}

void applyChassisConnectionAndRefresh(const InterfaceMap& interfaces,
                                      const Interface& interface,
                                      BaseResource& resource,
                                      const std::string& initialPowerState)
{
    if (hasProperty(interfaces, interface, "hasChassisPowerSource"))
    {
        resource.setConnectedToChassis(
            getBool(interfaces, interface, "hasChassisPowerSource"));
        if (resource.hasChassisPowerSource())
        {
            resource.setChassisPowerState(initialPowerState);
        }
    }

    // Always trigger the first updateHealth() here.
    // By this point the chassis power state (if any) has been set
    // so the first probe sees correct state
    try
    {
        resource.updateHealth();
    }
    catch (const std::exception& e)
    {
        lg2::error("Failed to refresh health for resource {PATH}: {ERROR}",
                   "PATH", resource.getObjectPath(), "ERROR", e.what());
    }
}

/**
 * @brief Retrieves MCU configuration information from Entity Manager D-Bus
 * interface
 *
 * This function queries the Entity Manager D-Bus service to collect
 * configuration information for all MCU (Microcontroller Unit) devices. It
 * looks for objects implementing the MCU Recovery interface and extracts their
 * properties including:
 * - USB port identifier
 * - Reset GPIO name
 * - Recovery GPIO name
 * - Functional Product ID
 *
 * The function processes each MCU configuration object found in the Entity
 * Manager. If a required property is missing for a particular MCU, that MCU
 * is skipped and processing continues with the next one. This allows partial
 * configuration to be loaded even if some MCUs have incomplete configuration.
 *
 * @return std::map<std::string, mcu_recovery_manager::MCUInfo> A map where:
 *         - Key: USB port identifier
 *         - Value: MCUInfo structure containing device configuration
 *         Returns an empty map if:
 *         - No MCU configurations are found
 *         - D-Bus query fails
 */
std::map<std::string, mcu_recovery_manager::MCUInfo> getMCUConfig(
    const nvidia::software::updater::ObjectValueTree& managedObjects)
{
    std::map<std::string, mcu_recovery_manager::MCUInfo> mcuMap;

    for (const auto& [emObjectPath, interfaces] : managedObjects)
    {
        if (interfaces.contains(mcuObjInterface))
        {
            std::string interfaceType = "USB";
            if (hasProperty(interfaces, mcuObjInterface, "Interface"))
            {
                interfaceType =
                    getString(interfaces, mcuObjInterface, "Interface");
            }

            if (!hasProperty(interfaces, mcuObjInterface, "Name"))
            {
                continue;
            }
            const auto deviceName =
                getString(interfaces, mcuObjInterface, "Name");

            if (!hasProperty(interfaces, mcuObjInterface, "ResetGpioName"))
            {
                continue;
            }
            const auto resetGpioName =
                getString(interfaces, mcuObjInterface, "ResetGpioName");

            if (!hasProperty(interfaces, mcuObjInterface, "RecoveryGpioName"))
            {
                continue;
            }
            const auto recoveryGpioName =
                getString(interfaces, mcuObjInterface, "RecoveryGpioName");

            mcu_recovery_manager::MCUInfo info;
            info.device = deviceName;
            info.resetGpioName = resetGpioName;
            info.recoveryGpioName = recoveryGpioName;
            info.resetActiveLow = true;
            if (hasProperty(interfaces, mcuObjInterface, "ResetGpioPolarity"))
            {
                const auto pol =
                    getString(interfaces, mcuObjInterface, "ResetGpioPolarity");
                const auto parsed =
                    mcu_recovery_manager::parseActiveLowPolarity(pol);
                if (!parsed)
                {
                    lg2::error(
                        "Invalid ResetGpioPolarity '{POL}' for MCU {DEV}; "
                        "skipping entry. Expected 'ActiveLow' or 'ActiveHigh'.",
                        "POL", pol, "DEV", deviceName);
                    continue;
                }
                info.resetActiveLow = *parsed;
            }
            info.recoveryActiveLow = true;
            if (hasProperty(interfaces, mcuObjInterface,
                            "RecoveryGpioPolarity"))
            {
                const auto pol = getString(interfaces, mcuObjInterface,
                                           "RecoveryGpioPolarity");
                const auto parsed =
                    mcu_recovery_manager::parseActiveLowPolarity(pol);
                if (!parsed)
                {
                    lg2::error(
                        "Invalid RecoveryGpioPolarity '{POL}' for MCU {DEV}; "
                        "skipping entry. Expected 'ActiveLow' or 'ActiveHigh'.",
                        "POL", pol, "DEV", deviceName);
                    continue;
                }
                info.recoveryActiveLow = *parsed;
            }

            if (interfaceType == "I2C")
            {
                if (!hasProperty(interfaces, mcuObjInterface, "I2CBus") ||
                    !hasProperty(interfaces, mcuObjInterface,
                                 "NormalI2CAddress") ||
                    !hasProperty(interfaces, mcuObjInterface,
                                 "RecoveryI2CAddress"))
                {
                    lg2::error("Missing I2C properties for {PATH}", "PATH",
                               emObjectPath);
                    continue;
                }
                info.interfaceType =
                    mcu_recovery_manager::MCUInfo::InterfaceType::I2C;
                info.i2cBus = static_cast<uint8_t>(
                    getUint64(interfaces, mcuObjInterface, "I2CBus"));
                info.normalI2cAddress = static_cast<uint16_t>(
                    getUint64(interfaces, mcuObjInterface, "NormalI2CAddress"));
                info.recoveryI2cAddress = static_cast<uint16_t>(getUint64(
                    interfaces, mcuObjInterface, "RecoveryI2CAddress"));
            }
            else
            {
                if (!hasProperty(interfaces, mcuObjInterface, "USBPort") ||
                    !hasProperty(interfaces, mcuObjInterface, "ProductId"))
                {
                    lg2::error("Missing USB properties for {PATH}", "PATH",
                               emObjectPath);
                    continue;
                }
                info.interfaceType =
                    mcu_recovery_manager::MCUInfo::InterfaceType::USB;
                info.usbPort =
                    getString(interfaces, mcuObjInterface, "USBPort");
                info.functionalPid =
                    getUint64(interfaces, mcuObjInterface, "ProductId");
            }

            mcuMap[info.device] = info;
        }
    }

    return mcuMap;
}

std::map<std::string, mcu_recovery_manager::MCUInfo> getMCUConfig()
{
    auto dbusUtil = nvidia::software::updater::DBUSUtils(getBus());
    try
    {
        return getMCUConfig(dbusUtil.getManagedObjects(
            entityManagerService, entityManagerObjManager));
    }
    catch (const std::exception& e)
    {
        lg2::error("Failed to get MCU configuration objects: {ERR}", "ERR",
                   e.what());
        return {};
    }
}

/**
 * @brief Re-evaluate health/state for every registered resource.
 *
 * Used as the recovery-complete callback for the SetRecoveryMode managers: once
 * a force recovery is confirmed, the dependent resources (e.g. the USB RCM
 * SBIOS_FMC/SBIOS_FW objects) must refresh so the firmware inventory reports
 * the in-recovery state immediately, rather than waiting for a udev/MCTP/power
 * event that may not occur on the recovery transition. updateHealth() only
 * updates D-Bus properties (no object creation), so it is safe to call
 * repeatedly.
 */
void refreshAllResourceHealth()
{
    for (auto& resource : resources)
    {
        try
        {
            resource->updateHealth();
        }
        catch (const std::exception& e)
        {
            lg2::error("Failed to refresh health for resource {PATH}: {ERR}",
                       "PATH", resource->getObjectPath(), "ERR", e.what());
        }
    }
}

/**
 * @brief Refresh CPU firmware health before completing CPU force recovery.
 *
 * Unrelated MCU probes can retry for several seconds each. Keep them out of
 * the synchronous SetRecoveryMode reply, while still publishing both CPU
 * firmware objects through USBRcmResource's companion resource.
 */
static void refreshUSBRCMResourceHealth()
{
    refreshRecoveryResourceHealth<USBRcmResource>(resources);
}

#ifdef USBDFU_RECOVERY_SUPPORT
// HMC-only refresh keeps slow MCU probes out of the SetRecoveryMode reply
static void refreshUSBDfuResourceHealth()
{
    refreshRecoveryResourceHealth<USBDfuResource>(resources);
}
#endif

/**
 * @brief Correct cached chassis power state that no longer matches D-Bus.
 *
 * Behaves as if the missed PropertiesChanged signal had arrived, same as the
 * centralized watcher: Off refreshes health now, On defers to the settle
 * timer. Empty (failed Get) is ignored, and resources whose cache already
 * matches are left alone.
 */
void reconcileChassisPowerState(const std::string& powerState)
{
    if (powerState.empty())
    {
        return;
    }

    const bool poweringOff = powerState == chassisPowerStateOff;
    std::string previous;
    bool changed = false;

    for (auto& resource : resources)
    {
        if (!resource->hasChassisPowerSource() ||
            resource->getChassisPowerState() == powerState)
        {
            continue;
        }

        previous = resource->getChassisPowerState();
        changed = true;
        resource->setChassisPowerState(powerState);
        resource->setPowerOnSettling(!poweringOff);

        if (poweringOff)
        {
            try
            {
                resource->updateHealth();
            }
            catch (const std::exception& e)
            {
                lg2::error(
                    "Failed to update health for resource {PATH} on power-off: {ERR}",
                    "PATH", resource->getObjectPath(), "ERR", e.what());
            }
        }
    }

    if (!changed)
    {
        return;
    }

    lg2::info(
        "Reconciled cached chassis power state from {PREVIOUS} to {STATE}",
        "PREVIOUS", previous, "STATE", powerState);

    if (poweringOff)
    {
        if (powerStateRefreshTimer)
        {
            powerStateRefreshTimer->stop();
        }
    }
    else
    {
        schedulePowerStateHealthRefresh();
    }
}

// Periodic timer that re-runs publishDBusRecoveryObject() while a recovery
// record is withheld for a missing usb<N>/busnum. Nothing signals that file
// appearing, so without it such a device stays unpublished until an unrelated
// entity-manager signal arrives. It is periodic because sdbusplus::Timer stops
// a one-shot source again when the callback that re-armed it returns.
std::unique_ptr<sdbusplus::Timer> busnumRetryTimer;
size_t busnumRetries = 0;
void publishDBusRecoveryObject();

void scheduleBusnumRetry()
{
    namespace rec = nvidia::software::updater::em_recovery;
    if (rec::withheldRecords() == 0)
    {
        busnumRetries = 0;
        if (busnumRetryTimer)
        {
            busnumRetryTimer->stop();
        }
        return;
    }
    // A signal must neither spend attempts nor restart a running timer.
    if (busnumRetryTimer && busnumRetryTimer->isRunning())
    {
        return;
    }
    if (!rec::busRetryDue(busnumRetries))
    {
        return;
    }
    if (!busnumRetryTimer)
    {
        busnumRetryTimer =
            std::make_unique<sdbusplus::Timer>(getEvent().get(), []() {
                publishDBusRecoveryObject();
                if (!nvidia::software::updater::em_recovery::busRetryDue(
                        busnumRetries))
                {
                    busnumRetryTimer->stop();
                }
            });
    }
    try
    {
        busnumRetryTimer->start(
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::seconds(rec::busRetryIntervalSeconds)),
            true);
    }
    catch (const std::exception& e)
    {
        lg2::error("Failed to start the busnum retry timer: {ERR}", "ERR",
                   e.what());
    }
}

/**
 * @brief Publish the D-Bus recovery object
 *
 * @return None
 */
void publishDBusRecoveryObject()
{
    auto dbusUtil = nvidia::software::updater::DBUSUtils(getBus());
    const auto managedObjects = dbusUtil.getManagedObjects(
        entityManagerService, entityManagerObjManager);
    // expand() withheld what lacks a usb<N>/busnum; look again shortly.
    scheduleBusnumRetry();
    const auto initialChassisPowerState = dbusUtil.getHostPwrStatus();
    auto& event = getEvent();

    auto mcuMap = getMCUConfig(managedObjects);

    // EntityManager publishes recovery configs incrementally, so this function
    // may run more than once (see checkEntityManagerAvailability). Guard the
    // MCU recovery manager singleton so a later invocation does not rebuild it.
    if (!mcuRecoveryManager && !mcuMap.empty())
    {
        mcuRecoveryManager =
            std::make_shared<mcu_recovery_manager::MCURecoveryManager>();
        auto messageRegistry = std::make_unique<MessageRegistry>(getBus());
        if (!mcuRecoveryManager->initialize(mcuMap, std::move(messageRegistry)))
        {
            lg2::error("Failed to initialize MCU recovery manager");
        }
    }
    else if (mcuRecoveryManager &&
             !mcuRecoveryManager->updateConfiguration(mcuMap))
    {
        lg2::error("Failed to update MCU recovery configuration");
    }

    // Recovery-mode managers (SetRecoveryMode interface) are not tracked in
    // `resources`, so unlike resources they are not dedup'd by the object-path
    // check below. Guard against re-creating a manager on a chassis path that
    // already has one when this function runs again for late-published configs;
    // re-registering an existing sdbusplus object would throw.
    auto recoveryManagerExists = [](const std::string& path) {
        return std::find_if(recoveryModeManagers.begin(),
                            recoveryModeManagers.end(),
                            [&path](const auto& mgr) {
                                return mgr->getObjectPath() == path;
                            }) != recoveryModeManagers.end();
    };

#ifdef USBDFU_RECOVERY_SUPPORT
    // HMC force recovery and health are on only with the platform policy
    const bool hmcRecoveryPolicy =
        std::ranges::any_of(managedObjects, [](const auto& object) {
            const auto& ifaces = object.second;
            return ifaces.contains(usbDfuPolicyInterface) &&
                   getString(ifaces, usbDfuPolicyInterface, "DeviceType") ==
                       "HMC";
        });
#endif

    for (const auto& [emObjectPath, interfaces] : managedObjects)
    {
        const auto objPath =
            getSoftwareDBusObjectPath(std::string(emObjectPath));

        // Check if the object path already exists
        if (std::find_if(resources.begin(), resources.end(),
                         [&objPath](const auto& resource) {
                             return resource->getObjectPath() == objPath;
                         }) != resources.end())
        {
            continue; // Skip registration
        }

        if (interfaces.contains(ocpObjInterface))
        {
            lg2::info("Found OCP recovery config Object: {PATH}", "PATH",
                      emObjectPath);

            uint64_t i2cBus = 0;
            const auto i2cAddress =
                getUint64(interfaces, ocpObjInterface, "I2CAddress");

            const auto eidOpt =
                getUint8(interfaces, ocpObjInterface, "MctpEID");
            if (!eidOpt.has_value())
            {
                lg2::error("Error in Entity Manager configuration: No MctpEID "
                           "found in OCP recovery config Object: {PATH}",
                           "PATH", emObjectPath);
                continue;
            }

            const auto eid = eidOpt.value();

            const auto chassisName =
                getString(interfaces, ocpObjInterface, "ChassisName");
            const auto chassisObjPath = getChassisObjPath(chassisName);

            // Only create SetRecoveryMode interface if
            // ForceRecoveryChassisObject is specified
            std::string forceRecoveryChassisObjPath;
            if (hasProperty(interfaces, ocpObjInterface,
                            "ForceRecoveryChassisObject"))
            {
                const auto forceRecoveryChassisName = getString(
                    interfaces, ocpObjInterface, "ForceRecoveryChassisObject");
                forceRecoveryChassisObjPath =
                    getChassisObjPath(forceRecoveryChassisName);
            }

            std::string inforomObjPath;
            if (hasProperty(interfaces, ocpObjInterface, "InfoRomName"))
            {
                const auto inforomName =
                    getString(interfaces, ocpObjInterface, "InfoRomName");
                inforomObjPath = getSoftwareDBusObjectPath(inforomName);
            }

            std::string disasterRecoveryGpioName;
            if (hasProperty(interfaces, ocpObjInterface,
                            "DisasterRecoveryGPIO"))
            {
                disasterRecoveryGpioName = getString(
                    interfaces, ocpObjInterface, "DisasterRecoveryGPIO");
            }

            if (hasProperty(interfaces, ocpObjInterface, "I2CBus"))
            {
                i2cBus = getUint64(interfaces, ocpObjInterface, "I2CBus");
            }
            else
            {
                if (hasProperty(interfaces, ocpObjInterface, "USBPort"))
                {
                    const auto usbPort =
                        getString(interfaces, ocpObjInterface, "USBPort");
                    const auto busAddr =
                        recovery_tool::usb_i2c::getI2CBusFromUSBPort(usbPort,
                                                                     false);
                    if (busAddr < 0)
                    {
                        lg2::error(
                            "Failed to get I2C bus from USB port {USBPORT}",
                            "USBPORT", usbPort);
                        continue;
                    }

                    i2cBus = busAddr;
                }
                else
                {
                    lg2::error(
                        "No I2CBus or USBPort found in OCP recovery config Object: {PATH}",
                        "PATH", emObjectPath);
                    continue;
                }
            }

            if (hasProperty(interfaces, ocpObjInterface, "SMAEID"))
            {
                const auto smaEidOpt =
                    getUint8(interfaces, ocpObjInterface, "SMAEID");
                if (!smaEidOpt.has_value())
                {
                    lg2::error(
                        "Failed to get SMAEID in OCP recovery config Object: {PATH}",
                        "PATH", emObjectPath);
                    continue;
                }

                const auto smaEID = smaEidOpt.value();

                resources.push_back(std::make_unique<GpuResource>(
                    getBus(), objPath, chassisObjPath,
                    forceRecoveryChassisObjPath, i2cBus, i2cAddress, eid,
                    smaEID, inforomObjPath, disasterRecoveryGpioName));
            }
            else
            {
                resources.push_back(std::make_unique<GpuResource>(
                    getBus(), objPath, chassisObjPath,
                    forceRecoveryChassisObjPath, i2cBus, i2cAddress, eid,
                    inforomObjPath, disasterRecoveryGpioName));
            }

            applyChassisConnectionAndRefresh(interfaces, ocpObjInterface,
                                             *resources.back(),
                                             initialChassisPowerState);
        }
        else if (interfaces.contains(mctpEndpointStatusInterface))
        {
            const auto eid =
                getUint8(interfaces, mctpEndpointStatusInterface, "EID");
            if (!eid)
            {
                lg2::error("Invalid EID in MCTP endpoint status config: {PATH}",
                           "PATH", emObjectPath);
                continue;
            }

            resources.push_back(std::make_unique<MCTPEndpointStatusResource>(
                getBus(), objPath, *eid));
            applyChassisConnectionAndRefresh(
                interfaces, mctpEndpointStatusInterface, *resources.back(),
                initialChassisPowerState);
        }
        else if (interfaces.contains(connectxObjInterface))
        {
            lg2::info("Found ConnectX recovery config Object: {PATH}", "PATH",
                      emObjectPath);

            const auto eidOpt =
                getUint8(interfaces, connectxObjInterface, "EID");
            if (!eidOpt.has_value())
            {
                lg2::error(
                    "No EID found in ConnectX recovery config Object: {PATH}",
                    "PATH", emObjectPath);
                continue;
            }

            const auto eid = eidOpt.value();

            if (!hasProperty(interfaces, connectxObjInterface, "I2CBus"))
            {
                lg2::error(
                    "No I2CBus found in ConnectX recovery config Object: {PATH}",
                    "PATH", emObjectPath);
                continue;
            }

            const auto i2cBus =
                getUint64(interfaces, connectxObjInterface, "I2CBus");

            if (!hasProperty(interfaces, connectxObjInterface, "I2CAddress"))
            {
                lg2::error(
                    "No I2CAddress found in ConnectX recovery config Object: {PATH}",
                    "PATH", emObjectPath);
                continue;
            }

            const auto i2cAddress =
                getUint64(interfaces, connectxObjInterface, "I2CAddress");

            const auto chassisName =
                getString(interfaces, connectxObjInterface, "ChassisName");
            const auto chassisObjPath = getChassisObjPath(chassisName);

            // Only create SetRecoveryMode interface if
            // ForceRecoveryChassisObject is specified
            std::string forceRecoveryChassisObjPath;
            if (hasProperty(interfaces, connectxObjInterface,
                            "ForceRecoveryChassisObject"))
            {
                const auto forceRecoveryChassisName =
                    getString(interfaces, connectxObjInterface,
                              "ForceRecoveryChassisObject");
                forceRecoveryChassisObjPath =
                    getChassisObjPath(forceRecoveryChassisName);
            }

            const auto smaEidOpt =
                getUint8(interfaces, connectxObjInterface, "SMAEID");
            if (!smaEidOpt.has_value())
            {
                lg2::error(
                    "Failed to get SMAEID in ConnectX recovery config Object: {PATH}",
                    "PATH", emObjectPath);
                continue;
            }

            const auto smaEID = smaEidOpt.value();

            std::string resetGpioName;
            if (hasProperty(interfaces, connectxObjInterface, "ResetGPIO"))
            {
                resetGpioName =
                    getString(interfaces, connectxObjInterface, "ResetGPIO");
            }

            std::string flashNotPresentGpioName;
            if (hasProperty(interfaces, connectxObjInterface,
                            "FlashNotPresentGPIO"))
            {
                flashNotPresentGpioName = getString(
                    interfaces, connectxObjInterface, "FlashNotPresentGPIO");
            }

            int fnpPolarity = 0;
            if (hasProperty(interfaces, connectxObjInterface,
                            "FlashNotPresentPolarity"))
            {
                fnpPolarity =
                    static_cast<int>(getUint64(interfaces, connectxObjInterface,
                                               "FlashNotPresentPolarity"));
            }

            resources.push_back(std::make_unique<ConnectXResource>(
                getBus(), objPath, chassisObjPath, forceRecoveryChassisObjPath,
                i2cBus, i2cAddress, eid, smaEID, resetGpioName,
                flashNotPresentGpioName, fnpPolarity));

            applyChassisConnectionAndRefresh(interfaces, connectxObjInterface,
                                             *resources.back(),
                                             initialChassisPowerState);
        }
        else if (interfaces.contains(nvlinkMgmtNicObjInterface))
        {
            lg2::info(
                "Found NVLink Management NIC recovery config Object: {PATH}",
                "PATH", emObjectPath);

            const auto eidOpt =
                getUint8(interfaces, nvlinkMgmtNicObjInterface, "EID");
            if (!eidOpt.has_value())
            {
                lg2::error(
                    "No EID found in NVLink Management NIC recovery config Object: {PATH}",
                    "PATH", emObjectPath);
                continue;
            }

            const auto eid = eidOpt.value();

            if (!hasProperty(interfaces, nvlinkMgmtNicObjInterface, "I2CBus"))
            {
                lg2::error(
                    "No I2CBus found in NVLink Management NIC recovery config Object: {PATH}",
                    "PATH", emObjectPath);
                continue;
            }

            const auto i2cBus =
                getUint64(interfaces, nvlinkMgmtNicObjInterface, "I2CBus");

            if (!hasProperty(interfaces, nvlinkMgmtNicObjInterface,
                             "I2CAddress"))
            {
                lg2::error(
                    "No I2CAddress found in NVLink Management NIC recovery config Object: {PATH}",
                    "PATH", emObjectPath);
                continue;
            }

            const auto i2cAddress =
                getUint64(interfaces, nvlinkMgmtNicObjInterface, "I2CAddress");

            const auto chassisName =
                getString(interfaces, nvlinkMgmtNicObjInterface, "ChassisName");
            const auto chassisObjPath = getChassisObjPath(chassisName);

            std::string forceRecoveryChassisObjPath;
            if (hasProperty(interfaces, nvlinkMgmtNicObjInterface,
                            "ForceRecoveryChassisObject"))
            {
                const auto forceRecoveryChassisName =
                    getString(interfaces, nvlinkMgmtNicObjInterface,
                              "ForceRecoveryChassisObject");
                forceRecoveryChassisObjPath =
                    getChassisObjPath(forceRecoveryChassisName);
            }

            const auto smaEidOpt =
                getUint8(interfaces, nvlinkMgmtNicObjInterface, "SMAEID");
            if (!smaEidOpt.has_value())
            {
                lg2::error(
                    "Failed to get SMAEID in NVLink Management NIC recovery config Object: {PATH}",
                    "PATH", emObjectPath);
                continue;
            }

            const auto smaEID = smaEidOpt.value();

            std::string resetGpioName;
            if (hasProperty(interfaces, nvlinkMgmtNicObjInterface, "ResetGPIO"))
            {
                resetGpioName = getString(interfaces, nvlinkMgmtNicObjInterface,
                                          "ResetGPIO");
            }

            std::string flashNotPresentGpioName;
            if (hasProperty(interfaces, nvlinkMgmtNicObjInterface,
                            "FlashNotPresentGPIO"))
            {
                flashNotPresentGpioName =
                    getString(interfaces, nvlinkMgmtNicObjInterface,
                              "FlashNotPresentGPIO");
            }

            resources.push_back(std::make_unique<NVLinkMgmtNicResource>(
                getBus(), objPath, chassisObjPath, forceRecoveryChassisObjPath,
                i2cBus, i2cAddress, eid, smaEID, resetGpioName,
                flashNotPresentGpioName));

            applyChassisConnectionAndRefresh(
                interfaces, nvlinkMgmtNicObjInterface, *resources.back(),
                initialChassisPowerState);
        }
        else if (interfaces.contains(nvswitchObjInterface))
        {
            lg2::info("Found NVSwitch recovery config Object: {PATH}", "PATH",
                      emObjectPath);

            const auto eidOpt =
                getUint8(interfaces, nvswitchObjInterface, "EID");
            if (!eidOpt.has_value())
            {
                lg2::error(
                    "No EID found in NVSwitch recovery config Object: {PATH}",
                    "PATH", emObjectPath);
                continue;
            }

            const auto eid = eidOpt.value();

            if (!hasProperty(interfaces, nvswitchObjInterface, "I2CBus"))
            {
                lg2::error(
                    "No I2CBus found in NVSwitch recovery config Object: {PATH}",
                    "PATH", emObjectPath);
                continue;
            }

            const auto i2cBus =
                getUint64(interfaces, nvswitchObjInterface, "I2CBus");

            if (!hasProperty(interfaces, nvswitchObjInterface, "I2CAddress"))
            {
                lg2::error(
                    "No I2CAddress found in NVSwitch recovery config Object: {PATH}",
                    "PATH", emObjectPath);
                continue;
            }

            const auto i2cAddress =
                getUint64(interfaces, nvswitchObjInterface, "I2CAddress");

            const auto chassisName =
                getString(interfaces, nvswitchObjInterface, "ChassisName");
            const auto chassisObjPath = getChassisObjPath(chassisName);

            // Only create SetRecoveryMode interface if
            // ForceRecoveryChassisObject is specified
            std::string forceRecoveryChassisObjPath;
            if (hasProperty(interfaces, nvswitchObjInterface,
                            "ForceRecoveryChassisObject"))
            {
                const auto forceRecoveryChassisName =
                    getString(interfaces, nvswitchObjInterface,
                              "ForceRecoveryChassisObject");
                forceRecoveryChassisObjPath =
                    getChassisObjPath(forceRecoveryChassisName);
            }

            const auto smaEidOpt =
                getUint8(interfaces, nvswitchObjInterface, "SMAEID");
            if (!smaEidOpt.has_value())
            {
                lg2::error(
                    "Failed to get SMAEID in NVSwitch recovery config Object: {PATH}",
                    "PATH", emObjectPath);
                continue;
            }

            const auto smaEID = smaEidOpt.value();

            std::string resetGpioName;
            if (hasProperty(interfaces, nvswitchObjInterface, "ResetGPIO"))
            {
                resetGpioName =
                    getString(interfaces, nvswitchObjInterface, "ResetGPIO");
            }

            std::string flashNotPresentGpioName;
            if (hasProperty(interfaces, nvswitchObjInterface,
                            "FlashNotPresentGPIO"))
            {
                flashNotPresentGpioName = getString(
                    interfaces, nvswitchObjInterface, "FlashNotPresentGPIO");
            }

            resources.push_back(std::make_unique<NVSwitchResource>(
                getBus(), objPath, chassisObjPath, forceRecoveryChassisObjPath,
                i2cBus, i2cAddress, eid, smaEID, resetGpioName,
                flashNotPresentGpioName));

            applyChassisConnectionAndRefresh(interfaces, nvswitchObjInterface,
                                             *resources.back(),
                                             initialChassisPowerState);
        }
        else if (interfaces.contains(nvlinkMgmtNicObjInterface))
        {
            lg2::info("Found NVLinkMgmtNic recovery config Object: {PATH}",
                      "PATH", emObjectPath);

            const auto eidOpt =
                getUint8(interfaces, nvlinkMgmtNicObjInterface, "EID");
            if (!eidOpt.has_value())
            {
                lg2::error(
                    "No EID found in NVLinkMgmtNic recovery config Object: {PATH}",
                    "PATH", emObjectPath);
                continue;
            }

            const auto eid = eidOpt.value();

            if (!hasProperty(interfaces, nvlinkMgmtNicObjInterface, "I2CBus"))
            {
                lg2::error(
                    "No I2CBus found in NVLinkMgmtNic recovery config Object: {PATH}",
                    "PATH", emObjectPath);
                continue;
            }

            const auto i2cBus =
                getUint64(interfaces, nvlinkMgmtNicObjInterface, "I2CBus");

            if (!hasProperty(interfaces, nvlinkMgmtNicObjInterface,
                             "I2CAddress"))
            {
                lg2::error(
                    "No I2CAddress found in NVLinkMgmtNic recovery config Object: {PATH}",
                    "PATH", emObjectPath);
                continue;
            }

            const auto i2cAddress =
                getUint64(interfaces, nvlinkMgmtNicObjInterface, "I2CAddress");

            const auto chassisName =
                getString(interfaces, nvlinkMgmtNicObjInterface, "ChassisName");
            const auto chassisObjPath = getChassisObjPath(chassisName);

            std::string forceRecoveryChassisObjPath;
            if (hasProperty(interfaces, nvlinkMgmtNicObjInterface,
                            "ForceRecoveryChassisObject"))
            {
                const auto forceRecoveryChassisName =
                    getString(interfaces, nvlinkMgmtNicObjInterface,
                              "ForceRecoveryChassisObject");
                forceRecoveryChassisObjPath =
                    getChassisObjPath(forceRecoveryChassisName);
            }

            const auto smaEidOpt =
                getUint8(interfaces, nvlinkMgmtNicObjInterface, "SMAEID");
            if (!smaEidOpt.has_value())
            {
                lg2::error(
                    "Failed to get SMAEID in NVLinkMgmtNic recovery config Object: {PATH}",
                    "PATH", emObjectPath);
                continue;
            }

            const auto smaEID = smaEidOpt.value();

            std::string resetGpioName;
            if (hasProperty(interfaces, nvlinkMgmtNicObjInterface, "ResetGPIO"))
            {
                resetGpioName = getString(interfaces, nvlinkMgmtNicObjInterface,
                                          "ResetGPIO");
            }

            std::string flashNotPresentGpioName;
            if (hasProperty(interfaces, nvlinkMgmtNicObjInterface,
                            "FlashNotPresentGPIO"))
            {
                flashNotPresentGpioName =
                    getString(interfaces, nvlinkMgmtNicObjInterface,
                              "FlashNotPresentGPIO");
            }

            resources.push_back(std::make_unique<NVLinkMgmtNicResource>(
                getBus(), objPath, chassisObjPath, forceRecoveryChassisObjPath,
                i2cBus, i2cAddress, eid, smaEID, resetGpioName,
                flashNotPresentGpioName));

            applyChassisConnectionAndRefresh(
                interfaces, nvlinkMgmtNicObjInterface, *resources.back(),
                initialChassisPowerState);
        }
        else if (interfaces.contains(glacierCrisisObjInterface))
        {
            lg2::info("Found Glacier Crisis recovery config Object: {PATH}",
                      "PATH", emObjectPath);
            const auto isRecoverable =
                getBool(interfaces, glacierCrisisObjInterface, "isRecoverable");

            uint64_t i2cBus = 0, i2cAddress = 0;
            if (isRecoverable)
            {
                i2cBus =
                    getUint64(interfaces, glacierCrisisObjInterface, "I2CBus");
                i2cAddress = getUint64(interfaces, glacierCrisisObjInterface,
                                       "I2CAddress");
            }

            const auto eidOpt =
                getUint8(interfaces, glacierCrisisObjInterface, "MctpEID");
            if (!eidOpt.has_value())
            {
                lg2::error(
                    "No MctpEID found in Glacier Crisis recovery config Object: {PATH}",
                    "PATH", emObjectPath);
                continue;
            }

            const auto eid = eidOpt.value();
            const auto apBootStatusType = getString(
                interfaces, glacierCrisisObjInterface, "APBootStatusType");
            const auto chassisName =
                getString(interfaces, glacierCrisisObjInterface, "ChassisName");
            const auto chassisObjPath = getChassisObjPath(chassisName);
            if (!apBootStatusType.empty())
            {
                lg2::info(
                    "Found AP config on Glacier Crisis recovery config Object: {PATH}",
                    "PATH", emObjectPath);
                if (isRecoverable)
                {
                    const auto apEidOpt = getUint8(
                        interfaces, glacierCrisisObjInterface, "APEID");
                    if (!apEidOpt.has_value())
                    {
                        lg2::error(
                            "No APEID found in Glacier Crisis recovery config Object: {PATH}",
                            "PATH", emObjectPath);
                        continue;
                    }

                    const auto apEid = apEidOpt.value();
                    const auto apName = getString(
                        interfaces, glacierCrisisObjInterface, "APName");
                    const auto apObjPath = getSoftwareDBusObjectPath(apName);
                    resources.push_back(std::make_unique<ERoTResource>(
                        getBus(), objPath, event, i2cBus, i2cAddress, eid,
                        apEid, chassisObjPath, apObjPath, isRecoverable,
                        mctpVdmHelper));
                }
                else
                {
                    resources.push_back(std::make_unique<ERoTResource>(
                        getBus(), objPath, event, eid, chassisObjPath,
                        isRecoverable, mctpVdmHelper));
                }

                applyChassisConnectionAndRefresh(
                    interfaces, glacierCrisisObjInterface, *resources.back(),
                    initialChassisPowerState);
            }
        }
        else if (interfaces.contains(gpioErotObjInterface))
        {
            const auto eidOpt =
                getUint8(interfaces, gpioErotObjInterface, "MctpEID");
            if (!eidOpt.has_value())
            {
                lg2::error(
                    "No MctpEID found in GPIO ERoT recovery config Object: {PATH}",
                    "PATH", emObjectPath);
                continue;
            }

            const auto eid = eidOpt.value();
            const auto gpio =
                getString(interfaces, gpioErotObjInterface, "GPIO");
            bool hideWhenHealthy = false;
            if (hasProperty(interfaces, gpioErotObjInterface,
                            "HideWhenHealthy"))
            {
                hideWhenHealthy = getBool(interfaces, gpioErotObjInterface,
                                          "HideWhenHealthy");
            }

            lg2::info("Found GPIO ERoT recovery Object: {PATH}", "PATH",
                      emObjectPath);
            const auto i2cBus =
                getUint64(interfaces, gpioErotObjInterface, "I2CBus");
            const auto i2cAddress =
                getUint64(interfaces, gpioErotObjInterface, "I2CAddress");
            std::string target;
            if (hasProperty(interfaces, gpioErotObjInterface, "Target"))
            {
                target = getString(interfaces, gpioErotObjInterface, "Target");
            }
            std::string monitorMode;
            if (hasProperty(interfaces, gpioErotObjInterface, "MonitorMode"))
            {
                monitorMode =
                    getString(interfaces, gpioErotObjInterface, "MonitorMode");
            }

            std::optional<uint64_t> pollingIntervalMs;
            pollingIntervalMs = getOptionalUint64(
                interfaces, gpioErotObjInterface, "PollingIntervalMs");

            std::string polarity;
            if (hasProperty(interfaces, gpioErotObjInterface, "Polarity"))
            {
                polarity =
                    getString(interfaces, gpioErotObjInterface, "Polarity");
            }

            std::string apName;
            if (hasProperty(interfaces, gpioErotObjInterface, "APName"))
            {
                apName = getString(interfaces, gpioErotObjInterface, "APName");
            }

            const auto apBootStatusRetryIntervalMs =
                getOptionalUint64(interfaces, gpioErotObjInterface,
                                  "APBootStatusRetryIntervalMs");
            const auto apBootStatusMaxRetries = getOptionalUint64(
                interfaces, gpioErotObjInterface, "APBootStatusMaxRetries");

            std::string recoveryExitCheck;
            if (hasProperty(interfaces, gpioErotObjInterface,
                            "RecoveryExitCheck"))
            {
                recoveryExitCheck = getString(interfaces, gpioErotObjInterface,
                                              "RecoveryExitCheck");
            }

            std::string mctpInterface;
            if (hasProperty(interfaces, gpioErotObjInterface, "MctpInterface"))
            {
                mctpInterface = getString(interfaces, gpioErotObjInterface,
                                          "MctpInterface");
            }

            resources.push_back(std::make_unique<GPIOResource>(
                getBus(), objPath, event, i2cBus, i2cAddress, eid, gpio, target,
                monitorMode, pollingIntervalMs, polarity, apName,
                apBootStatusRetryIntervalMs, apBootStatusMaxRetries,
                mctpVdmHelper, hideWhenHealthy, recoveryExitCheck,
                mctpInterface));

            applyChassisConnectionAndRefresh(interfaces, gpioErotObjInterface,
                                             *resources.back(),
                                             initialChassisPowerState);
        }
        else if (interfaces.contains(cpldMonitorObjInterface))
        {
            lg2::info("Found CPLD monitor config Object: {PATH}", "PATH",
                      emObjectPath);

            const auto smaEidOpt =
                getUint8(interfaces, cpldMonitorObjInterface, "SMAEID");
            if (!smaEidOpt.has_value())
            {
                lg2::error(
                    "No SMAEID found in CPLD monitor config Object: {PATH}",
                    "PATH", emObjectPath);
                continue;
            }

            if (!hasProperty(interfaces, cpldMonitorObjInterface, "DeviceId"))
            {
                lg2::error(
                    "No DeviceId found in CPLD monitor config Object: {PATH}",
                    "PATH", emObjectPath);
                continue;
            }

            const auto deviceId =
                getString(interfaces, cpldMonitorObjInterface, "DeviceId");
            if (deviceId.empty())
            {
                lg2::error(
                    "Empty DeviceId in CPLD monitor config Object: {PATH}",
                    "PATH", emObjectPath);
                continue;
            }

            resources.push_back(std::make_unique<CpldResource>(
                getBus(), objPath, smaEidOpt.value(), deviceId));

            applyChassisConnectionAndRefresh(
                interfaces, cpldMonitorObjInterface, *resources.back(),
                initialChassisPowerState);
        }
        else if (interfaces.contains(mcuObjInterface))
        {
            lg2::info("Found MCU recovery config Object: {PATH}", "PATH",
                      emObjectPath);

            std::string interfaceType = "USB";
            if (hasProperty(interfaces, mcuObjInterface, "Interface"))
            {
                interfaceType =
                    getString(interfaces, mcuObjInterface, "Interface");
            }

            const auto deviceName =
                getString(interfaces, mcuObjInterface, "Name");

            const auto eidOpt =
                getUint8(interfaces, mcuObjInterface, "MctpEID");
            if (!eidOpt.has_value())
            {
                lg2::error("Failed to get EID in MCU recovery config "
                           "Object: {PATH}",
                           "PATH", emObjectPath);
                continue;
            }

            const auto eid = eidOpt.value();

            resources.push_back(std::make_unique<MCUResource>(
                getBus(), objPath, eid, deviceName, mcuRecoveryManager));

            applyChassisConnectionAndRefresh(interfaces, mcuObjInterface,
                                             *resources.back(),
                                             initialChassisPowerState);

            std::string forceRecoveryChassisObjPath;
            std::string forceRecoveryChassisName;
            if (hasProperty(interfaces, mcuObjInterface,
                            "ForceRecoveryChassisObject"))
            {
                forceRecoveryChassisName = getString(
                    interfaces, mcuObjInterface, "ForceRecoveryChassisObject");
                forceRecoveryChassisObjPath =
                    getChassisObjPath(forceRecoveryChassisName);
            }

            // Create MCURecoveryModeManager for D-Bus SetRecoveryMode interface
            if (mcuRecoveryManager && !forceRecoveryChassisObjPath.empty() &&
                !deviceName.empty() &&
                !recoveryManagerExists(forceRecoveryChassisObjPath))
            {
                try
                {
                    lg2::info(
                        "Creating MCURecoveryModeManager: {CHASSIS}, device: {DEV}",
                        "CHASSIS", forceRecoveryChassisName, "DEV", deviceName);
                    recoveryModeManagers.push_back(
                        std::make_unique<
                            nvidia::recovery::MCURecoveryModeManager>(
                            getBus(), forceRecoveryChassisName,
                            forceRecoveryChassisObjPath, mcuRecoveryManager,
                            deviceName));
                    recoveryModeManagers.back()->setRecoveryCompleteCallback(
                        refreshAllResourceHealth);
                }
                catch (const std::exception& e)
                {
                    lg2::error("Failed to create MCURecoveryModeManager: {ERR}",
                               "ERR", e.what());
                }
            }
        }
        else if (interfaces.contains(usbRcmForceRecoveryObjInterface))
        {
            const auto& iface = usbRcmForceRecoveryObjInterface;

            bool hasResetPins = hasProperty(interfaces, iface, "ResetPins");
            bool hasResetDbus =
                hasProperty(interfaces, iface, "ResetDbusService") &&
                hasProperty(interfaces, iface, "ResetDbusObject") &&
                hasProperty(interfaces, iface, "ResetDbusInterface") &&
                hasProperty(interfaces, iface, "ResetDbusMethod");

            if (!hasProperty(interfaces, iface, "ForceRecoveryChassisObject") ||
                !hasProperty(interfaces, iface, "StrapPins") ||
                !hasProperty(interfaces, iface, "StrapActiveValues") ||
                !hasProperty(interfaces, iface, "StrapDefaultValues") ||
                (!hasResetPins && !hasResetDbus))
            {
                lg2::error(
                    "USBRCMForceRecovery config missing required properties "
                    "(needs StrapPins/Active/Default + ResetPins or "
                    "ResetDbus*) at {PATH}",
                    "PATH", emObjectPath);
                continue;
            }

            auto chassisName =
                getString(interfaces, iface, "ForceRecoveryChassisObject");
            auto chassisObjPath = getChassisObjPath(chassisName);

            RecoveryPinConfig cfg;
            cfg.strapPins = getStringVec(interfaces, iface, "StrapPins");
            cfg.strapActiveValues =
                getIntVec(interfaces, iface, "StrapActiveValues");
            cfg.strapDefaultValues =
                getIntVec(interfaces, iface, "StrapDefaultValues");

            // Reject configs where the three strap arrays are inconsistent —
            // forceRecoveryMode and setGPIODefaultPinStates both index
            // strapActiveValues[i] and strapDefaultValues[i] inside a loop
            // over strapPins, so mismatched lengths would be UB.
            if (cfg.strapPins.empty() ||
                cfg.strapActiveValues.size() != cfg.strapPins.size() ||
                cfg.strapDefaultValues.size() != cfg.strapPins.size())
            {
                lg2::error("USBRCMForceRecovery strap arrays missing or length "
                           "mismatch at {PATH} (pins={NPINS} active={NACT} "
                           "default={NDEF})",
                           "PATH", emObjectPath, "NPINS", cfg.strapPins.size(),
                           "NACT", cfg.strapActiveValues.size(), "NDEF",
                           cfg.strapDefaultValues.size());
                continue;
            }

            // Strap values are driven straight onto GPIO output lines, where
            // only 0 and 1 are meaningful. Reject anything else here rather
            // than letting libgpiod coerce an out-of-domain value into a
            // level the board was never meant to be strapped to.
            auto hasNonBinary = [](const std::vector<int>& values) {
                return std::any_of(values.begin(), values.end(),
                                   [](int x) { return x != 0 && x != 1; });
            };
            if (hasNonBinary(cfg.strapActiveValues) ||
                hasNonBinary(cfg.strapDefaultValues))
            {
                lg2::error("USBRCMForceRecovery strap values must be 0 or 1 "
                           "at {PATH}",
                           "PATH", emObjectPath);
                continue;
            }

            if (hasResetPins)
            {
                cfg.resetPins = getStringVec(interfaces, iface, "ResetPins");
                if (cfg.resetPins.empty())
                {
                    lg2::error(
                        "USBRCMForceRecovery ResetPins is empty at {PATH}",
                        "PATH", emObjectPath);
                    continue;
                }
            }
            else
            {
                cfg.dbusService =
                    getString(interfaces, iface, "ResetDbusService");
                cfg.dbusObject =
                    getString(interfaces, iface, "ResetDbusObject");
                cfg.dbusInterface =
                    getString(interfaces, iface, "ResetDbusInterface");
                cfg.dbusMethod =
                    getString(interfaces, iface, "ResetDbusMethod");

                // Presence alone is not enough: an empty destination would
                // only surface as a failed method call at reset time, long
                // after the manager was published. Reject it here instead.
                if (cfg.dbusService.empty() || cfg.dbusObject.empty() ||
                    cfg.dbusInterface.empty() || cfg.dbusMethod.empty())
                {
                    lg2::error("USBRCMForceRecovery ResetDbus* properties must "
                               "be non-empty at {PATH}",
                               "PATH", emObjectPath);
                    continue;
                }
            }

            if (!recoveryManagerExists(chassisObjPath))
            {
                try
                {
                    recoveryModeManagers.push_back(
                        std::make_unique<
                            nvidia::recovery::USBRCMRecoveryManager>(
                            getBus(), chassisName, chassisObjPath,
                            std::move(cfg)));
                    recoveryModeManagers.back()->setRecoveryCompleteCallback(
                        refreshUSBRCMResourceHealth);
                }
                catch (const std::exception& e)
                {
                    lg2::error("Failed to create USBRCMRecoveryManager: {ERR}",
                               "ERR", e.what());
                }
            }
        }
        else if (interfaces.contains(usbRcmObjInterface))
        {
            lg2::info("Found USB RCM recovery config Object: {PATH}", "PATH",
                      emObjectPath);

            if (!hasProperty(interfaces, usbRcmObjInterface, "USBPort"))
            {
                lg2::error("No USBPort found in USB RCM recovery config "
                           "Object: {PATH}",
                           "PATH", emObjectPath);
                continue;
            }

            const auto usbPort =
                getString(interfaces, usbRcmObjInterface, "USBPort");

            if (usbPort.empty())
            {
                lg2::error("Empty USBPort in USB RCM recovery config "
                           "Object: {PATH}",
                           "PATH", emObjectPath);
                continue;
            }

            const auto eidOpt =
                getUint8(interfaces, usbRcmObjInterface, "MctpEID");
            if (!eidOpt.has_value())
            {
                lg2::error("No EID found in USB RCM recovery config "
                           "Object: {PATH}",
                           "PATH", emObjectPath);
                continue;
            }

            const auto eid = eidOpt.value();

            if (!hasProperty(interfaces, usbRcmObjInterface,
                             "FMCComponentName"))
            {
                lg2::error(
                    "No FMCComponentName found in USB RCM recovery config "
                    "Object: {PATH}",
                    "PATH", emObjectPath);
                continue;
            }

            const auto fmcComponentName =
                getString(interfaces, usbRcmObjInterface, "FMCComponentName");

            if (fmcComponentName.empty())
            {
                lg2::error("Empty FMCComponentName in USB RCM recovery config "
                           "Object: {PATH}",
                           "PATH", emObjectPath);
                continue;
            }

            if (!hasProperty(interfaces, usbRcmObjInterface,
                             "FWSComponentName"))
            {
                lg2::error(
                    "No FWSComponentName found in USB RCM recovery config "
                    "Object: {PATH}",
                    "PATH", emObjectPath);
                continue;
            }

            const auto fwsComponentName =
                getString(interfaces, usbRcmObjInterface, "FWSComponentName");

            if (fwsComponentName.empty())
            {
                lg2::error("Empty FWSComponentName in USB RCM recovery config "
                           "Object: {PATH}",
                           "PATH", emObjectPath);
                continue;
            }

            const std::string softwareObjPath =
                "/xyz/openbmc_project/software/";
            const auto primaryObjPath = softwareObjPath + fmcComponentName;
            const auto companionObjPath = softwareObjPath + fwsComponentName;

            // The top-of-loop dedup keys on the EM object path
            // (e.g. FW_CPU_0), which differs from this resource's software path
            // (e.g. SBIOS_FMC_0), so guard explicitly here. Without this, a
            // re-publish for late-added configs would attempt to re-register an
            // existing object and fail with "File exists".
            if (std::find_if(resources.begin(), resources.end(),
                             [&primaryObjPath](const auto& resource) {
                                 return resource->getObjectPath() ==
                                        primaryObjPath;
                             }) != resources.end())
            {
                lg2::info("USB RCM resource already registered: {PATH}", "PATH",
                          primaryObjPath);
                continue;
            }

            resources.push_back(std::make_unique<USBRcmResource>(
                getBus(), primaryObjPath, eid, usbPort, companionObjPath,
                udevMonitor));

            applyChassisConnectionAndRefresh(interfaces, usbRcmObjInterface,
                                             *resources.back(),
                                             initialChassisPowerState);
        }
#ifdef USBDFU_RECOVERY_SUPPORT
        else if (interfaces.contains(usbDfuObjInterface))
        {
            if (!hmcRecoveryPolicy)
            {
                continue;
            }
            std::map<std::string, std::string> props;
            for (const auto& [name, value] : interfaces.at(usbDfuObjInterface))
            {
                if (const auto* str = std::get_if<std::string>(&value))
                {
                    props.emplace(name, *str);
                }
            }
            nvidia::recovery::UsbDfuFwStatusConfig cfg;
            if (auto err =
                    nvidia::recovery::parseUsbDfuFwStatusConfig(props, cfg))
            {
                lg2::error("Invalid USBDFURecovery {PATH}: {ERR}", "PATH",
                           emObjectPath, "ERR", *err);
                continue;
            }

            if (const auto& chassis = cfg.forceRecoveryChassisObject;
                !chassis.empty())
            {
                const auto hmcObjPath =
                    "/xyz/openbmc_project/recovery/hmc/" + chassis;
                if (!recoveryManagerExists(hmcObjPath))
                {
                    try
                    {
                        recoveryModeManagers.push_back(
                            std::make_unique<
                                nvidia::recovery::USBDFURecoveryManager>(
                                getBus(), chassis, hmcObjPath, cfg.recovery));
                        recoveryModeManagers.back()
                            ->setRecoveryCompleteCallback(
                                refreshUSBDfuResourceHealth);
                    }
                    catch (const std::exception& e)
                    {
                        lg2::error(
                            "Failed to create USBDFURecoveryManager: {ERR}",
                            "ERR", e.what());
                    }
                }
            }

            if (!cfg.recovery.functionalUsbId)
            {
                lg2::error("HMC health at {PATH} needs FunctionalUsbId", "PATH",
                           emObjectPath);
                continue;
            }
            const auto healthObjPath =
                getSoftwareDBusObjectPath(cfg.recoverySoftwareId);
            if (std::find_if(resources.begin(), resources.end(),
                             [&healthObjPath](const auto& resource) {
                                 return resource->getObjectPath() ==
                                        healthObjPath;
                             }) != resources.end())
            {
                continue;
            }

            resources.push_back(std::make_unique<USBDfuResource>(
                getBus(), cfg.recoverySoftwareId, cfg.recovery, []() {
                    return nvidia::recovery::isUsbDfuWorkerActive(getBus());
                }));
            auto* resource = resources.back().get();
            if (udevMonitor)
            {
                udevMonitor->registerAddRemoveCallback(
                    cfg.recovery.usbPortFilter,
                    [resource]() { resource->updateHealth(); });
            }
            applyChassisConnectionAndRefresh(interfaces, usbDfuObjInterface,
                                             *resource,
                                             initialChassisPowerState);
        }
#endif
    }

    if (!startCentralizedPowerStateWatcher())
    {
        armCentralizedPowerStateWatcherRetry();
    }
}

/**
 * @brief Start a single centralized watcher for chassis power state changes.
 *
 * Instead of each resource creating its own D-Bus propertiesChanged matcher,
 * this function creates one global matcher that iterates all resources and
 * updates each resource's cached chassis power state when the chassis power
 * state changes.
 */
bool startCentralizedPowerStateWatcher()
{
    if (chassisPowerStateMatch)
    {
        return true;
    }

    std::string chassisPath;
    try
    {
        auto method = getBus().new_method_call(
            MAPPER_BUSNAME, MAPPER_PATH, MAPPER_INTERFACE, "GetSubTreePaths");
        method.append(stateBasePath);
        method.append(0);
        method.append(std::vector<std::string>({chassisInterface}));

        auto reply = getBus().call(method);
        std::vector<std::string> chassisPaths;
        reply.read(chassisPaths);

        if (!chassisPaths.empty())
        {
            chassisPath = chassisPaths[0];
        }
    }
    catch (const std::exception& e)
    {
        lg2::error(
            "Failed to discover chassis path for centralized watcher: {ERROR}",
            "ERROR", e.what());
        return false;
    }

    if (chassisPath.empty())
    {
        lg2::warning(
            "No chassis path found, centralized power state watcher not started");
        return false;
    }

    chassisPowerStateMatch = std::make_unique<sdbusplus::bus::match_t>(
        getBus(), MatchRules::propertiesChanged(chassisPath, chassisInterface),
        [](sdbusplus::message::message& msg) {
            std::string interface;
            std::map<std::string, std::variant<std::string>> properties;

            try
            {
                msg.read(interface, properties);

                auto it = properties.find("CurrentPowerState");
                if (it == properties.end())
                {
                    return;
                }

                const auto& powerState = std::get<std::string>(it->second);
                lg2::info(
                    "Chassis power state changed to {STATE}, updating cached power state for all resources",
                    "STATE", powerState);

                const bool poweringOff =
                    powerState ==
                    "xyz.openbmc_project.State.Chassis.PowerState.Off";

                for (auto& resource : resources)
                {
                    if (!resource->hasChassisPowerSource())
                    {
                        continue;
                    }

                    const auto objectPath = resource->getObjectPath();
                    lg2::info(
                        "Updating cached chassis power state for resource {PATH} to {STATE}",
                        "PATH", objectPath, "STATE", powerState);
                    resource->setChassisPowerState(powerState);

                    if (poweringOff)
                    {
                        resource->setPowerOnSettling(false);
                        try
                        {
                            resource->updateHealth();
                        }
                        catch (const std::exception& e)
                        {
                            lg2::error(
                                "Failed to update health for resource {PATH} on power-off: {ERR}",
                                "PATH", objectPath, "ERR", e.what());
                        }
                    }
                    else
                    {
                        resource->setPowerOnSettling(true);
                    }
                }

                if (poweringOff)
                {
                    if (powerStateRefreshTimer)
                    {
                        powerStateRefreshTimer->stop();
                    }
                }
                else
                {
                    schedulePowerStateHealthRefresh();
                }
            }
            catch (const std::exception& e)
            {
                lg2::error(
                    "Failed to process centralized power state change: {ERROR}",
                    "ERROR", e.what());
            }
        });

    lg2::info(
        "Started centralized chassis power state watcher at {CHASSIS_PATH}",
        "CHASSIS_PATH", chassisPath);

    // The read at the start of publish can be stale by the time this match
    // exists. The interfacesAdded retry creates the match here, so it reads
    // again too.
    auto dbusUtil = nvidia::software::updater::DBUSUtils(getBus());
    reconcileChassisPowerState(dbusUtil.getHostPwrStatus());
    return true;
}

/**
 * @brief Re-evaluate health/state for every chassis-powered resource.
 *
 * This is the body invoked when the deferred power-state refresh timer expires.
 * Only resources tied to chassis power are probed; updateHealth() exceptions
 * are caught so one failing resource does not prevent the others from
 * refreshing.
 */
void refreshChassisPoweredResourcesHealth()
{
    lg2::info(
        "Power state settle delay elapsed; refreshing fw-status for all chassis-powered resources");
    for (auto& resource : resources)
    {
        if (!resource->hasChassisPowerSource())
        {
            continue;
        }
        resource->setPowerOnSettling(false);
        try
        {
            resource->updateHealth();
        }
        catch (const std::exception& e)
        {
            lg2::error(
                "Failed to update health for resource at {PATH} after power state settle delay: {ERR}",
                "PATH", resource->getObjectPath(), "ERR", e.what());
        }
    }
}

/**
 * @brief Defer the fw-status re-check after chassis power-on.
 *
 * Starts (or restarts) a one-shot timer that, on expiry, re-evaluates the
 * health/state of every chassis-powered resource. Deferring the probe by
 * powerStateSettleDelaySeconds gives devices time to enumerate over MCTP/I2C
 * before the fallback health evaluation runs. Only called on power-on;
 * power-off triggers an immediate updateHealth() instead.
 *
 * start() stops any in-flight timer first, so a burst of power-on events
 * collapses into a single refresh, fired once the chassis has been stable for
 * the full settle delay.
 */
void schedulePowerStateHealthRefresh()
{
    if (!powerStateRefreshTimer)
    {
        powerStateRefreshTimer = std::make_unique<sdbusplus::Timer>(
            getEvent().get(), []() { refreshChassisPoweredResourcesHealth(); });
    }

    try
    {
        powerStateRefreshTimer->start(
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::seconds(powerStateSettleDelaySeconds)));
    }
    catch (const std::exception& e)
    {
        lg2::error("Failed to start power state health refresh timer: {ERR}",
                   "ERR", e.what());
    }
}

void armCentralizedPowerStateWatcherRetry()
{
    if (chassisPowerStateMatch || chassisDiscoveryRetryMatch)
    {
        return;
    }

    chassisDiscoveryRetryMatch = std::make_unique<sdbusplus::bus::match_t>(
        getBus(), MatchRules::interfacesAdded(stateBasePath),
        [](sdbusplus::message::message& msg) {
            try
            {
                sdbusplus::object_path objPath;
                std::map<std::string, std::map<std::string, Value>> interfaces;

                msg.read(objPath, interfaces);

                if (!interfaces.contains(chassisInterface))
                {
                    return;
                }

                lg2::info(
                    "Detected chassis interface at {PATH}; retrying centralized "
                    "power state watcher setup",
                    "PATH", std::string(objPath));

                if (startCentralizedPowerStateWatcher())
                {
                    chassisDiscoveryRetryMatch.reset();
                }
            }
            catch (const std::exception& e)
            {
                lg2::error(
                    "Failed to process chassis discovery retry signal: {ERROR}",
                    "ERROR", e.what());
            }
        });

    lg2::info(
        "Armed centralized power state watcher retry on interfacesAdded for {PATH}",
        "PATH", stateBasePath);

    // Close a race where the chassis object appears between initial discovery
    // failure and retry matcher registration.
    if (startCentralizedPowerStateWatcher())
    {
        chassisDiscoveryRetryMatch.reset();
    }
}

/**
 * @brief Checks whether an EntityManager object is a recovery config board.
 *
 * Older EntityManager marks recovery config boards with the
 * 'recoveryConfigIntfName' interface. Newer EntityManager only exports
 * Inventory.Item.<Type> for a fixed set of upstream types and publishes the
 * board Type on Configuration.Probe instead, so accept either.
 *
 * @param[in] interfaces - Interfaces of the EntityManager object
 *
 * @return True if the object is a recovery config board, false otherwise
 */
bool isRecoveryConfigObject(const InterfaceMap& interfaces)
{
    if (interfaces.contains(recoveryConfigIntfName))
    {
        return true;
    }

    // Platform topology configs: the recovery records are derived from them.
    if (nvidia::software::updater::em_recovery::isConfigObject(interfaces))
    {
        return true;
    }

    auto probe = interfaces.find(probeIntfName);
    if (probe == interfaces.end())
    {
        return false;
    }

    auto type = probe->second.find("Type");
    if (type == probe->second.end())
    {
        return false;
    }

    const auto* typeName = std::get_if<std::string>(&type->second);
    return typeName != nullptr && *typeName == recoveryConfigType;
}

/**
 * @brief Get recovery configurations from the D-Bus
 *
 * @return True when configurations are available on D-Bus,
 *          and false otherwise
 */
bool checkForRecoveryConfigEMObjects()
{
    auto dbusUtil = nvidia::software::updater::DBUSUtils(getBus());
    const auto managedObjects = dbusUtil.getManagedObjects(
        entityManagerService, entityManagerObjManager);

    for (const auto& [emObjectPath, interfaces] : managedObjects)
    {
        if (isRecoveryConfigObject(interfaces))
        {
            return true;
        }
    }

    return false;
}

/**
 * @brief Checks the availability of the EntityManager service and triggers
 *        the publishing of the D-Bus recovery objects.
 *
 * EntityManager publishes recovery configuration objects incrementally, and the
 * different recovery types (Glacier, MCU, USBRCM, ...) all share the generic
 * 'recoveryConfigIntfName' marker interface. A single snapshot taken when the
 * first config appears can therefore miss configs (e.g. USBRCM) that are
 * published a moment later, which would leave their D-Bus objects (including
 * the USBRCM 'com.nvidia.SetRecoveryMode' interface on the chassis)
 * unregistered.
 *
 * To be robust against this startup race, the interfacesAdded match is kept
 * armed for the lifetime of the service and 'publishDBusRecoveryObject()' is
 * (re)invoked every time a recovery config interface is added. That function is
 * idempotent: existing resources and recovery-mode managers are not recreated,
 * so late-published configs are picked up while already-created ones are left
 * untouched. Any configs already present are published immediately as well.
 */
void checkEntityManagerAvailability()
{
    if (!entityManagerServiceMatch)
    {
        entityManagerServiceMatch = std::make_unique<sdbusplus::bus::match_t>(
            getBus(), MatchRules::interfacesAdded(entityManagerObjManager),
            []([[maybe_unused]] sdbusplus::message::message& msg) {
                sdbusplus::object_path objPath;
                InterfaceMap interfaces;
                msg.read(objPath, interfaces);

                // entity-manager sends the NvDevice interface and its nested
                // Recovery/Transport interfaces in separate signals, so the
                // signal is judged on its own interfaces (touchesConfig), not
                // as a full object (isRecoveryConfigObject).
                if (isRecoveryConfigObject(interfaces) ||
                    nvidia::software::updater::em_recovery::touchesConfig(
                        interfaces)
#ifdef USBDFU_RECOVERY_SUPPORT
                    || interfaces.contains(usbDfuPolicyInterface)
#endif
                )
                {
                    // Idempotent: only newly-published configs are acted on.
                    publishDBusRecoveryObject();
                }
            });
    }

    if (checkForRecoveryConfigEMObjects())
    {
        publishDBusRecoveryObject();
    }
}

/**
 * @brief Main function to initialize and start the service
 *
 * @return int Exit status
 */
int main()
try
{
    auto& bus = getBus();
    bus.request_name(fwStatusService);

    sdbusplus::server::manager_t mgr{bus, fwStatusObjManager};

    auto& event = getEvent();
    bus.attach_event(event.get(), SD_EVENT_PRIORITY_NORMAL);

    try
    {
        udevMonitor = std::make_shared<UdevMonitor>(event);
    }
    catch (const std::exception& e)
    {
        lg2::warning(
            "Failed to initialize UdevMonitor, USB monitoring disabled: {ERR}",
            "ERR", e.what());
    }

    mctp_socket::Manager sockManager;
    mctp_vdm::InstanceIdMgr instanceIdMgr;

    requester::Handler reqHandler(event, instanceIdMgr, sockManager);
    mctp_socket::Handler sockHandler(event, reqHandler, sockManager);

    mctpVdmHelper = std::make_shared<MCTPVdmHelper>(getBus(), reqHandler,
                                                    sockHandler, instanceIdMgr);

    std::unique_ptr<mctp_vdm::MctpDiscovery> mctpDiscoveryHandler =
        std::make_unique<mctp_vdm::MctpDiscovery>(
            getBus(), sockHandler,
            std::initializer_list<mctp_vdm::MctpDiscoveryHandlerIntf*>{
                mctpVdmHelper.get()});

    checkEntityManagerAvailability();

    event.loop();
}
catch (const std::exception&)
{
    return EXIT_FAILURE;
}
catch (...)
{
    return EXIT_FAILURE;
}
