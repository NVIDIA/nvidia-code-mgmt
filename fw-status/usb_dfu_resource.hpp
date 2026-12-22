// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.

#pragma once

#include "base_resource.hpp"
#include "perform_dfu_recovery.hpp"

#include <sdbusplus/bus.hpp>
#include <sdbusplus/bus/match.hpp>
#include <sdbusplus/timer.hpp>

#include <functional>
#include <memory>
#include <optional>
#include <string>

/** FW_RECOVERY_ item for the HMC, present only while it is not healthy. */
class USBDfuResource : public BaseResource
{
  public:
    /** @param recoveryActive - true while a usb-dfu-recovery worker runs,
     *                         nullopt when unknown */
    USBDfuResource(sdbusplus::bus_t& bus, const std::string& softwareId,
                   UsbDfuRecovery::Config cfg,
                   std::function<std::optional<bool>()> recoveryActive);

    void updateHealth() override;

  private:
    enum class Status
    {
        Initializing,
        Healthy,
        Recovering, // worker running, or DFU with the worker state unknown
        InRecovery, // DFU and no worker
        Unavailable,
        PowerOff,
    };

    static const char* toString(Status status);
    Status evaluate();

    std::string softwareId;
    UsbDfuRecovery::Config cfg;
    std::function<std::optional<bool>()> recoveryActive;
    Status current = Status::Initializing;
    std::unique_ptr<sdbusplus::bus::match_t> workerStateMatch;
    // Retries a failed worker lookup, as no signal may follow it
    std::unique_ptr<sdbusplus::Timer> lookupRetryTimer;
    unsigned lookupRetries = 0;
    bool lookupFailed = false;
    void retryLookup();
};
