// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.

#include "usb_dfu_resource.hpp"

#include "usb_sysfs.hpp"

#include <phosphor-logging/lg2.hpp>
#include <sdbusplus/message.hpp>

#include <chrono>
#include <stdexcept>
#include <string_view>
#include <utility>

USBDfuResource::USBDfuResource(
    sdbusplus::bus_t& bus, const std::string& softwareId,
    UsbDfuRecovery::Config cfg,
    std::function<std::optional<bool>()> recoveryActive) :
    BaseResource(bus, "/xyz/openbmc_project/software/" + softwareId),
    softwareId(softwareId), cfg(std::move(cfg)),
    recoveryActive(std::move(recoveryActive))
{
    if (!this->cfg.functionalUsbId)
    {
        throw std::invalid_argument("HMC health needs FunctionalUsbId");
    }
    // systemd emits unit signals only to subscribed clients
    try
    {
        auto method = bus.new_method_call(
            "org.freedesktop.systemd1", "/org/freedesktop/systemd1",
            "org.freedesktop.systemd1.Manager", "Subscribe");
        bus.call_noreply(method);
    }
    catch (const std::exception& e)
    {
        lg2::warning("systemd Subscribe failed: {ERR}", "ERR", e.what());
    }
    // ActiveState changes cover both activating and the worker's end
    workerStateMatch = std::make_unique<sdbusplus::bus::match_t>(
        bus,
        "type='signal',sender='org.freedesktop.systemd1',"
        "interface='org.freedesktop.DBus.Properties',"
        "member='PropertiesChanged',"
        "path_namespace='/org/freedesktop/systemd1/unit',"
        "arg0='org.freedesktop.systemd1.Unit'",
        [this](sdbusplus::message_t& msg) {
            // systemd's bus-escaped usbdfu::workerUnitPrefix
            constexpr std::string_view workerPath =
                "/org/freedesktop/systemd1/unit/usb_2ddfu_2drecovery_40";
            if (std::string_view(msg.get_path()).starts_with(workerPath))
            {
                updateHealth();
            }
        });
}

const char* USBDfuResource::toString(Status status)
{
    switch (status)
    {
        case Status::Initializing:
            return "Initializing";
        case Status::Healthy:
            return "Healthy";
        case Status::Recovering:
            return "Recovering";
        case Status::InRecovery:
            return "InRecovery";
        case Status::Unavailable:
            return "Unavailable";
        case Status::PowerOff:
            return "PowerOff";
    }
    return "Unknown";
}

USBDfuResource::Status USBDfuResource::evaluate()
{
    auto present = [this](const std::string& vid, const std::string& pid) {
        return usb_sysfs::findDevice(cfg.usbSysfsRoot, vid, pid,
                                     cfg.usbPortFilter)
            .has_value();
    };
    lookupFailed = false;
    const bool inDfu = present(cfg.dfuVendorId, cfg.dfuProductId);
    // A worker skips a functional HMC, so it must be for another one
    if (!inDfu && present(cfg.functionalUsbId->vid, cfg.functionalUsbId->pid))
    {
        return Status::Healthy;
    }
    const auto active = recoveryActive();
    lookupFailed = !active;
    if (!active)
    {
        // Worker state unknown: no event, else keep the last result
        return inDfu && current != Status::InRecovery ? Status::Recovering
                                                      : current;
    }
    if (*active)
    {
        return Status::Recovering;
    }
    if (inDfu)
    {
        return Status::InRecovery;
    }
    if (isChassisPoweredOff())
    {
        return Status::PowerOff;
    }
    return Status::Unavailable;
}

void USBDfuResource::updateHealth()
{
    // The power-on settle timer refreshes later
    if (isPowerOnSettling())
    {
        return;
    }

    const Status previous = std::exchange(current, evaluate());
    retryLookup();
    if (current != previous)
    {
        lg2::info("HMC health {PATH}: {OLD} -> {NEW}", "PATH", path, "OLD",
                  toString(previous), "NEW", toString(current));
    }

    switch (current)
    {
        case Status::Healthy:
            deleteDbusObject();
            break;
        case Status::Recovering:
        case Status::InRecovery:
            health(HealthServer::HealthType::Critical);
            state(OperationalStatusServer::StateType::StandbyOffline);
            // A worker's recovery is expected; log only DFU without one
            if (current == Status::InRecovery && previous != current)
            {
                commitRecoveryModeEvent(softwareId);
            }
            break;
        case Status::Unavailable:
            health(HealthServer::HealthType::Critical);
            state(OperationalStatusServer::StateType::UnavailableOffline);
            break;
        case Status::PowerOff:
            health(HealthServer::HealthType::Warning);
            state(OperationalStatusServer::StateType::UnavailableOffline);
            break;
        case Status::Initializing:
            break;
    }
}

void USBDfuResource::retryLookup()
{
    constexpr unsigned maxLookupRetries = 5;
    if (!lookupFailed)
    {
        if (lookupRetryTimer)
        {
            lookupRetryTimer->stop();
        }
        return;
    }
    // A retry must not restart a running timer
    if (lookupRetryTimer && lookupRetryTimer->isRunning())
    {
        return;
    }
    if (!lookupRetryTimer)
    {
        // Periodic: a one-shot re-armed from its own callback is stopped
        lookupRetryTimer = std::make_unique<sdbusplus::Timer>([this]() {
            ++lookupRetries;
            updateHealth();
            if (lookupRetries >= maxLookupRetries)
            {
                lookupRetryTimer->stop();
            }
        });
    }
    lookupRetries = 0;
    lookupRetryTimer->start(std::chrono::seconds(2), true);
}
