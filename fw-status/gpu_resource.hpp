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
#include "recovery_commands.hpp"
#include "recoverytool_utils.hpp"

#include <gpiod.hpp>
#include <sdbusplus/exception.hpp>
#include <sdbusplus/timer.hpp>

#include <chrono>
#include <cstdint>
#include <exception>
#include <format>
#include <memory>
#include <string>
#include <system_error>
#include <tuple>
#include <vector>

/**@class GpuResource
 *
 *  Represents a MCTPDiscoveryResource whose recovery is performed through
 *  the OCP Recovery Protocol
 *
 *  With a recovery GPIO and the chassis off, SetRecoveryMode asserts the GPIO
 *  instead, so the GPU boots into recovery mode at power-on. The GPIO is
 *  released once OCP recovery is done.
 *
 */
class GpuResource : public MCTPDiscoveryResource
{
  public:
    /**@brief Constructor for the GpuResource Class
     * Updates Health and Status of the D-Bus object on startup
     *
     * @param bus - SystemD bus to publish the object
     * @param objPath - Path of D-Bus object to publish
     * @param chassisObjPath - Path of D-Bus object for boot status
     * @param forceRecoveryChassisObjPath - Path for SetRecoveryMode interface
     * @param i2cBus - I2C Bus where the resource is present
     * @param i2cAddress - I2C Address of the resource
     * @param eid - MCTP Endpoint ID of the Resource
     * @param inforomObjPath - Path of companion InfoROM D-Bus object (optional)
     * @param disasterRecoveryGpioName - GPIO line that boots the GPU into
     * recovery mode (optional)
     *
     */
    GpuResource(sdbusplus::bus::bus& bus, const std::string& objPath,
                const std::string& chassisObjPath,
                const std::string& forceRecoveryChassisObjPath,
                const uint64_t i2cBus, const uint64_t i2cAddress, uint8_t eid,
                const std::string& inforomObjPath = "",
                const std::string& disasterRecoveryGpioName = "") :
        MCTPDiscoveryResource(bus, objPath, eid),
        disasterRecoveryGpioName(disasterRecoveryGpioName)
    {
        if (!inforomObjPath.empty())
        {
            inforomResource =
                std::make_unique<BaseResource>(bus, inforomObjPath);
        }

        ocpRecoveryCommands = std::make_unique<
            recovery_tool::recovery_commands::OCPRecoveryCommands>(
            i2cBus, i2cAddress, false, false);

        bootStatus = std::make_unique<BootStatus>(bus, chassisObjPath);
        bootStatus->bootStatusType(
            BootStatusServer::BootStatusTypes::OCPDeviceStatus);

        createRecoveryModeInterface(bus, forceRecoveryChassisObjPath);
        driveDisasterRecoveryGpioLow();
    }

    /**@brief Constructor for the GpuResource Class
     * Updates Health and Status of the D-Bus object on startup
     *
     * @param bus - SystemD bus to publish the object
     * @param objPath - Path of D-Bus object to publish
     * @param chassisObjPath - Path of D-Bus object for boot status
     * @param forceRecoveryChassisObjPath - Path for SetRecoveryMode interface
     * @param i2cBus - I2C Bus where the resource is present
     * @param i2cAddress - I2C Address of the resource
     * @param eid - MCTP Endpoint ID of the Resource
     * @param smaEid - EID of the SMA
     * @param inforomObjPath - Path of companion InfoROM D-Bus object (optional)
     * @param disasterRecoveryGpioName - GPIO line that boots the GPU into
     * recovery mode (optional)
     */
    GpuResource(sdbusplus::bus::bus& bus, const std::string& objPath,
                const std::string& chassisObjPath,
                const std::string& forceRecoveryChassisObjPath,
                const uint64_t i2cBus, const uint64_t i2cAddress, uint8_t eid,
                uint8_t smaEid, const std::string& inforomObjPath,
                const std::string& disasterRecoveryGpioName = "") :
        MCTPDiscoveryResource(bus, objPath, eid), smaEid(smaEid),
        disasterRecoveryGpioName(disasterRecoveryGpioName)
    {
        if (!inforomObjPath.empty())
        {
            inforomResource =
                std::make_unique<BaseResource>(bus, inforomObjPath);
        }

        ocpRecoveryCommands = std::make_unique<
            recovery_tool::recovery_commands::OCPRecoveryCommands>(
            i2cBus, i2cAddress, false, false);

        bootStatus = std::make_unique<BootStatus>(bus, chassisObjPath);
        bootStatus->bootStatusType(
            BootStatusServer::BootStatusTypes::OCPDeviceStatus);

        createRecoveryModeInterface(bus, forceRecoveryChassisObjPath);
        driveDisasterRecoveryGpioLow();

        monitorSMAEndpoint();
    }

  private:
    std::unique_ptr<recovery_tool::recovery_commands::OCPRecoveryCommands>
        ocpRecoveryCommands;
    std::unique_ptr<BootStatus> bootStatus;
    std::unique_ptr<SetRecoveryModeInterface> recoveryModeInterface;
    std::unique_ptr<BaseResource> inforomResource;
    std::unique_ptr<sdbusplus::bus::match_t> smaEndpointAddedMatch;
    std::string smaMctpObjectPath;
    std::unique_ptr<sdbusplus::bus::match_t> smaEndpointRemovedMatch;
    uint8_t smaEid{0};
    std::string disasterRecoveryGpioName;
    // Held from SetRecoveryMode (chassis off) until OCP recovery is done.
    gpiod::line disasterRecoveryGpioLine{};
    // Polls the health while the GPIO is held.
    std::unique_ptr<sdbusplus::Timer> disasterRecoveryGpioPollTimer;
    static constexpr std::chrono::seconds disasterRecoveryGpioPollInterval{30};
    // Released once the chassis has been off this long, counted from the
    // request or from the last poll that saw it on.
    static constexpr std::chrono::minutes disasterRecoveryGpioMaxHoldOff{30};
    std::chrono::steady_clock::time_point disasterRecoveryGpioDeadline{};

    /**@brief Creates the SetRecoveryMode D-Bus interface on the chassis path
     *
     * @param bus - SystemD bus to publish the object
     * @param forceRecoveryChassisObjPath - Chassis D-Bus object path for the
     * SetRecoveryMode interface. If empty, the interface is not created.
     */
    void createRecoveryModeInterface(
        sdbusplus::bus::bus& bus,
        const std::string& forceRecoveryChassisObjPath)
    {
        if (forceRecoveryChassisObjPath.empty())
        {
            return;
        }

        lg2::info("Creating SetRecoveryMode interface on {PATH}", "PATH",
                  forceRecoveryChassisObjPath);

        recoveryModeInterface = std::make_unique<SetRecoveryModeInterface>(
            bus, forceRecoveryChassisObjPath,
            [this, forceRecoveryChassisObjPath]() {
                using sdbusplus::xyz::openbmc_project::Common::Error::
                    ResourceNotFound;

                // Chassis off: OCP cannot reach the GPU, so assert the GPIO.
                // The GPU enters recovery mode at the next power-on.
                if (!disasterRecoveryGpioName.empty() && isChassisPoweredOff())
                {
                    try
                    {
                        assertDisasterRecoveryGpio();
                    }
                    catch (const std::exception& e)
                    {
                        lg2::error("Failed to assert {GPIO} for {PATH}: {ERR}",
                                   "GPIO", disasterRecoveryGpioName, "PATH",
                                   forceRecoveryChassisObjPath, "ERR",
                                   e.what());
                        throw;
                    }
                    lg2::info(
                        "Asserted {GPIO}; {PATH} enters recovery mode at the next power-on",
                        "GPIO", disasterRecoveryGpioName, "PATH",
                        forceRecoveryChassisObjPath);
                    return;
                }

                lg2::info("Performing OCP force recovery for {PATH}", "PATH",
                          forceRecoveryChassisObjPath);

                bool success = false;
                std::string error;
                try
                {
                    std::tie(success, error) =
                        ocpRecoveryCommands->setForceRecoveryMode();
                }
                catch (const std::exception& e)
                {
                    // A missing I2C adapter throws before the command's own
                    // error handling: the controller did not answer either.
                    error = e.what();
                }
                if (!success)
                {
                    lg2::error("OCP force recovery failed for {PATH}: {ERR}",
                               "PATH", forceRecoveryChassisObjPath, "ERR",
                               error);
                    // The recovery controller did not answer. With a recovery
                    // GPIO and the chassis on, ResourceNotFound asks the
                    // caller to power off and retry.
                    if (!disasterRecoveryGpioName.empty() &&
                        isChassisPoweredOn())
                    {
                        throw ResourceNotFound();
                    }
                    throw std::runtime_error(error);
                }

                lg2::info("OCP force recovery successful for {PATH}", "PATH",
                          forceRecoveryChassisObjPath);
            });
    }

    /**@brief Drives the recovery GPIO low at startup: an earlier fw-status
     * may have exited while holding it high
     */
    void driveDisasterRecoveryGpioLow()
    {
        if (disasterRecoveryGpioName.empty())
        {
            return;
        }
        auto line = gpiod::find_line(disasterRecoveryGpioName);
        if (!line)
        {
            return;
        }
        try
        {
            line.request({"gpu_force_recovery",
                          gpiod::line_request::DIRECTION_OUTPUT, 0},
                         0);
            line.release();
        }
        catch (const std::system_error& e)
        {
            lg2::error("Failed to drive {GPIO} low for {PATH}: {ERR}", "GPIO",
                       disasterRecoveryGpioName, "PATH", path.c_str(), "ERR",
                       e.what());
        }
    }

    /**@brief Drives the recovery GPIO high, holds it, and (re)arms the health
     * poll until OCP recovery is done, as no MCTP event may follow it
     */
    void assertDisasterRecoveryGpio()
    {
        if (!disasterRecoveryGpioPollTimer)
        {
            disasterRecoveryGpioPollTimer =
                std::make_unique<sdbusplus::Timer>([this]() {
                    try
                    {
                        pollDisasterRecoveryGpio();
                    }
                    // D-Bus and GPIO errors; the OCP read handles its own.
                    catch (const sdbusplus::exception_t& e)
                    {
                        lg2::error("Failed to update health of {PATH}: {ERR}",
                                   "PATH", path.c_str(), "ERR", e.what());
                    }
                    catch (const std::system_error& e)
                    {
                        lg2::error("Failed to update health of {PATH}: {ERR}",
                                   "PATH", path.c_str(), "ERR", e.what());
                    }
                });
        }
        if (!disasterRecoveryGpioLine)
        {
            auto line = gpiod::find_line(disasterRecoveryGpioName);
            if (!line)
            {
                throw std::runtime_error("GPIO line not found: " +
                                         disasterRecoveryGpioName);
            }
            line.request({"gpu_force_recovery",
                          gpiod::line_request::DIRECTION_OUTPUT, 0},
                         1);
            disasterRecoveryGpioLine = line;
        }
        disasterRecoveryGpioDeadline =
            std::chrono::steady_clock::now() + disasterRecoveryGpioMaxHoldOff;
        try
        {
            disasterRecoveryGpioPollTimer->start(
                disasterRecoveryGpioPollInterval, true);
        }
        catch (...)
        {
            // Without the poll nothing would release it.
            releaseDisasterRecoveryGpio("as its poll timer failed to start");
            throw;
        }
    }

    /**@brief Poll tick while the GPIO is held: releases it if the chassis
     * stayed off past the deadline, else refreshes the health, which releases
     * it once OCP recovery is done
     */
    void pollDisasterRecoveryGpio()
    {
        const auto now = std::chrono::steady_clock::now();
        if (!isChassisPoweredOff())
        {
            // A later power-off must again boot the GPU into recovery.
            disasterRecoveryGpioDeadline = now + disasterRecoveryGpioMaxHoldOff;
        }
        else if (now >= disasterRecoveryGpioDeadline)
        {
            releaseDisasterRecoveryGpio(
                "as the chassis stayed off; request force recovery again");
            return;
        }
        updateHealth();
    }

    /**@brief Drives the recovery GPIO low and releases it */
    void releaseDisasterRecoveryGpio(const char* reason)
    {
        disasterRecoveryGpioLine.set_value(0);
        disasterRecoveryGpioLine.release();
        disasterRecoveryGpioLine = {};
        // Stopped, not destroyed: this may run inside the poll callback.
        disasterRecoveryGpioPollTimer->stop();
        lg2::info("Released {GPIO} for {PATH} {REASON}", "GPIO",
                  disasterRecoveryGpioName, "PATH", path.c_str(), "REASON",
                  reason);
    }

    /* @brief Override function for updating Health and Status of D-Bus object
     * based on Device Status and MCTP enumeration
     * Uses OCP Recovery Protocol to fetch device status only when the MCTP
     * EID is not enumerated. When the EID is enumerated, bootStatus is
     * reported as DeviceHealthy without issuing the OCP command.
     *
     * @return void
     */
    void updateHealth() override
    {
        HealthServer::HealthType healthValue;
        OperationalStatusServer::StateType stateValue;
        // While the GPIO is held, ignore the MCTP endpoint: it may be stale
        // from before the power-off. Only the OCP status releases the GPIO.
        const bool mctpEnumerated =
            MCTPDiscoveryResource::isDeviceEnumerated() &&
            !disasterRecoveryGpioLine;

        if (mctpEnumerated)
        {
            lg2::info("MCTP EID for {PATH} is enumerated", "PATH",
                      path.c_str());

            bootStatus->bootStatus(std::vector<uint8_t>{static_cast<uint8_t>(
                recovery_tool::DeviceStatus::DeviceHealthy)});

            healthValue = HealthServer::HealthType::OK;
            stateValue = OperationalStatusServer::StateType::Enabled;

            health(healthValue);
            state(stateValue);

            if (inforomResource)
            {
                inforomResource->health(healthValue);
                inforomResource->state(stateValue);
            }
            return;
        }

        if (isChassisPoweredOff())
        {
            healthValue = HealthServer::HealthType::Warning;
            stateValue = OperationalStatusServer::StateType::UnavailableOffline;
            health(healthValue);
            state(stateValue);

            if (inforomResource)
            {
                inforomResource->health(healthValue);
                inforomResource->state(stateValue);
            }
            return;
        }

        // The MCTP EID is not enumerated yet. During the power-on settle
        // window the device may still be booting and report a transitional
        // OCP DeviceStatus, so defer the fallback evaluation to the settle
        // timer rather than treating that value as a recovery condition.
        if (isPowerOnSettling())
        {
            lg2::info("Deferring health update for {PATH} to settle timer",
                      "PATH", path.c_str());
            return;
        }

        bool ret = false;
        std::vector<uint8_t> output;
        std::string errorMsg;
        try
        {
            std::tie(ret, output, errorMsg) =
                ocpRecoveryCommands->getDeviceStatusCommand();
        }
        catch (const std::exception& e)
        {
            // The I2C adapter is opened before the command's own error
            // handling, so a missing adapter throws. That is the normal case
            // for a GPU behind an I2C-over-USB bridge (SMA) that is in
            // recovery or disconnected. Report the device as not accessible
            // instead of keeping the previous Health/State.
            errorMsg = e.what();
        }

        if (!ret)
        {
            lg2::error(
                "Device associated with {PATH} is not accessible: {ERROR}",
                "PATH", path.c_str(), "ERROR", errorMsg);

            bootStatus->bootStatus({0});
            healthValue = HealthServer::HealthType::Critical;
            if (MCTPDiscoveryResource::wasDeviceEnumeratedBefore())
            {
                stateValue =
                    OperationalStatusServer::StateType::UnavailableOffline;
            }
            else
            {
                stateValue = OperationalStatusServer::StateType::Absent;
            }

            health(healthValue);
            state(stateValue);

            if (inforomResource)
            {
                inforomResource->health(healthValue);
                inforomResource->state(stateValue);
            }
            return;
        }

        const auto status = static_cast<recovery_tool::DeviceStatus>(output[1]);
        if (disasterRecoveryGpioLine &&
            (status == recovery_tool::DeviceStatus::DeviceHealthy or
             status == recovery_tool::DeviceStatus::RecoveryImgRunning))
        {
            releaseDisasterRecoveryGpio("after OCP recovery");
            // The MCTP endpoint counts again: if it came up while the GPIO
            // was held, report from it now, as polling stops here.
            if (MCTPDiscoveryResource::isDeviceEnumerated())
            {
                updateHealth();
                return;
            }
        }
        bootStatus->bootStatus(
            std::vector<uint8_t>(output.begin() + 1, output.end()));

        if (status != recovery_tool::DeviceStatus::DeviceHealthy and
            status != recovery_tool::DeviceStatus::RecoveryImgRunning)
        {
            lg2::info("Device associated with {PATH} is in recovery", "PATH",
                      path.c_str());
            // Once per entry into recovery: the GPIO poll repeats this.
            if (!hasState(OperationalStatusServer::StateType::StandbyOffline))
            {
                commitRecoveryModeError(fetchEid());
            }
            healthValue = HealthServer::HealthType::Critical;
            stateValue = OperationalStatusServer::StateType::StandbyOffline;
        }
        else
        {
            lg2::warning("Device associated with {PATH} is healthy but MCTP "
                         "connectivity is not available",
                         "PATH", path.c_str());
            healthValue = HealthServer::HealthType::Critical;
            stateValue = OperationalStatusServer::StateType::Degraded;
        }

        health(healthValue);
        state(stateValue);

        if (inforomResource)
        {
            inforomResource->health(healthValue);
            inforomResource->state(stateValue);
        }
    }

    /**@brief Fetches the MCTP object path for the SMA EID
     *
     * @return string - MCTP object path, empty if not found
     *
     */
    std::string getSMAMCTPObjectPath()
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

            if (mctpEID && (*mctpEID == smaEid))
            {
                return objectPath;
            }
        }
        return {};
    }

    /**@brief Monitor SMA MCTP endpoint for add/remove events
     */
    void monitorSMAEndpoint()
    {
        smaMctpObjectPath = getSMAMCTPObjectPath();

        if (!smaEndpointAddedMatch)
        {
            smaEndpointAddedMatch = std::make_unique<sdbusplus::bus::match_t>(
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
                        if (mctpEID && (*mctpEID == smaEid))
                        {
                            smaMctpObjectPath = addedPath.str;
                            updateHealth();
                        }
                    }
                    catch (const std::exception& e)
                    {
                        lg2::error(
                            "Failed to process SMA MCTP interfacesAdded signal: {ERROR}",
                            "ERROR", e);
                    }
                });
        }

        if (!smaEndpointRemovedMatch)
        {
            smaEndpointRemovedMatch = std::make_unique<sdbusplus::bus::match_t>(
                bus,
                MatchRules::interfacesRemoved(mctpObjMgrPath.data()) +
                    MatchRules::sender(mctpService),
                [this](sdbusplus::message::message& msg) {
                    try
                    {
                        sdbusplus::message::object_path removedPath;
                        msg.read(removedPath);

                        if (removedPath.str == smaMctpObjectPath)
                        {
                            smaMctpObjectPath.clear();
                            updateHealth();
                        }
                    }
                    catch (const std::exception& e)
                    {
                        lg2::error(
                            "Failed to process SMA MCTP interfacesRemoved signal: {ERROR}",
                            "ERROR", e);
                    }
                });
        }
    }
};
