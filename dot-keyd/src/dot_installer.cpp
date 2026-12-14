/*
 * SPDX-FileCopyrightText: Copyright (c) 2021-2024 NVIDIA CORPORATION &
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

#include "dot_installer.hpp"

#include "cak.hpp"
#include "dbus_installer.hpp"
#include "hmc_installer.hpp"

#include <boost/asio/error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/system/error_code.hpp>
#include <phosphor-logging/lg2.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace
{
// Interval between two DOTCAKInitialization reads while polling.
constexpr std::chrono::milliseconds kCakInitPollInterval{200};
// Settle time between the pre-install check and the CAK install.
constexpr std::chrono::seconds kPreInstallSettleTime{1};
} // namespace

// ---------------------------------------------------------------------------
// DotInstaller::run  (template method skeleton)
// ---------------------------------------------------------------------------

asio::awaitable<bool> DotInstaller::shouldSkip()
{
    try
    {
        std::string state = co_await getCakInitState();
        if (state == "Complete")
        {
            lg2::info("DOTCAKInitialization=Complete — CAK already installed, "
                      "skipping");
            co_return true;
        }
        lg2::info("DOTCAKInitialization={STATE} — proceeding with installation",
                  "STATE", state.empty() ? "<unavailable>" : state);
    }
    catch (const boost::system::system_error& ex)
    {
        if (ex.code() == asio::error::operation_aborted)
            throw;
        lg2::info("Could not read DOTCAKInitialization ({ERROR}), proceeding "
                  "with installation",
                  "ERROR", ex.what());
    }
    co_return false;
}

asio::awaitable<void> DotInstaller::doPreInstallCheck()
{
    lg2::info("Pre-install check: waiting for DOTCAKInitialization=Waiting "
              "(timeout {TIMEOUT}ms)",
              "TIMEOUT", config_.timeouts.dotCakInitMs);
    try
    {
        co_await waitForCakInit("Waiting", config_.timeouts.dotCakInitMs);
        lg2::info("Pre-install check passed");
    }
    catch (const CakInitTimeoutException& ex)
    {
        // Device not ready yet. Cancellation, a declined install and any
        // unexpected failure propagate to the caller instead.
        lg2::warning("Pre-install check timed out: {ERROR}. Proceeding anyway.",
                     "ERROR", ex.what());
    }

    asio::steady_timer timer(co_await asio::this_coro::executor);
    timer.expires_after(kPreInstallSettleTime);
    co_await timer.async_wait(asio::use_awaitable);
}

asio::awaitable<void> DotInstaller::waitForCakInit(const std::string& expected,
                                                   int timeoutMs)
{
    bool isPreInstall = (expected == "Waiting");
    auto executor = co_await asio::this_coro::executor;
    auto startTime = std::chrono::steady_clock::now();
    auto deadline = startTime + std::chrono::milliseconds(timeoutMs);
    asio::steady_timer timer(executor);
    size_t unavailableCount = 0;

    while (true)
    {
        // A failed read is an unavailable sample: the state may become
        // readable again within the window (for example right after an L1
        // reset), so keep polling. Cancellation still propagates.
        std::string state;
        try
        {
            state = co_await getCakInitState();
        }
        catch (const boost::system::system_error& ex)
        {
            if (ex.code() == asio::error::operation_aborted)
                throw;
            lg2::info("Could not read DOTCAKInitialization ({ERROR})", "ERROR",
                      ex.what());
        }

        auto now = std::chrono::steady_clock::now();
        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                           now - startTime)
                           .count();

        // Checked before the state is looked at, so a reply that arrives
        // after the deadline cannot change the outcome.
        if (now >= deadline)
        {
            throw CakInitTimeoutException(
                "DOTCAKInitialization did not reach " + expected +
                " within timeout. Current state: " +
                (state.empty() ? "<unavailable>" : state));
        }

        if (!state.empty())
        {
            unavailableCount = 0;
            lg2::info("DOTCAKInitialization={STATE} (elapsed={ELAPSED}ms, "
                      "expecting={EXPECTED})",
                      "STATE", state, "ELAPSED", elapsed, "EXPECTED", expected);

            if (state == expected)
            {
                lg2::info("DOTCAKInitialization={STATE} reached in {ELAPSED}ms",
                          "STATE", state, "ELAPSED", elapsed);
                co_return;
            }

            if (isPreInstall && state == "Complete")
            {
                throw CakInstallDeclinedException(
                    "DOTCAKInitialization=Complete before install — "
                    "CAK already installed");
            }
        }
        else
        {
            ++unavailableCount;
            lg2::info("DOTCAKInitialization unavailable, will retry "
                      "(attempt={COUNT}, elapsed={ELAPSED}ms)",
                      "COUNT", unavailableCount, "ELAPSED", elapsed);
        }

        // Never sleep past the deadline.
        timer.expires_after(std::min<std::chrono::steady_clock::duration>(
            kCakInitPollInterval, deadline - now));
        co_await timer.async_wait(asio::use_awaitable);
    }
}

asio::awaitable<void> DotInstaller::run()
{
    if (co_await shouldSkip())
    {
        lg2::info("CAK already installed, skipping installation");
        co_return;
    }

    lg2::info("Starting CAK provisioning");
    fs::path payloadFile = payloadPath(config_.keyStorePath);

    json payload;
    if (fs::exists(payloadFile))
    {
        // An installed key always takes precedence over a baked-in key.
        lg2::info("Using installed CAK from key store");
        try
        {
            payload = json::parse(readFile(payloadFile));
            validateDotPayload(payload);
        }
        catch (const json::parse_error& ex)
        {
            throw std::runtime_error("Invalid JSON in CAK payload file: " +
                                     std::string(ex.what()));
        }
        catch (const std::exception& ex)
        {
            throw std::runtime_error(
                "Invalid or unreadable CAK payload file: " +
                std::string(ex.what()));
        }
    }
    else if (auto baked = bakedCakPayload(config_))
    {
        // No installed key, but one was baked into the binary at build time.
        lg2::info("Using compiled-in (baked) CAK; no installed key present");
        payload = std::move(*baked);
        validateDotPayload(payload);
    }
    else
    {
        throw std::runtime_error("No CAK payload found");
    }

    co_await doPreInstallCheck();
    co_await doInstall(payload);

    lg2::info("Performing L1 reset");
    co_await doL1Reset();

    co_await doVerify();
    lg2::info("CAK provisioning completed");
}

// ---------------------------------------------------------------------------
// DotInstaller::doL1Reset (default — no-op)
// ---------------------------------------------------------------------------

/** Default L1 reset: no-op.  HmcInstaller and DbusInstaller override it. */
asio::awaitable<void> DotInstaller::doL1Reset()
{
    lg2::warning("L1 reset not implemented for this installer, skipping");
    co_return;
}

// ---------------------------------------------------------------------------
// Factory
// ---------------------------------------------------------------------------

namespace
{

constexpr const char* kSatelliteIntf =
    "xyz.openbmc_project.Configuration.SatelliteController";
constexpr const char* kDotObjectRoot = "/xyz/openbmc_project/DOT";
constexpr auto kTargetPoll = std::chrono::seconds(2);
constexpr auto kTargetWait = std::chrono::seconds(300);
// nsmd adds one DOT object per CPU as each one is discovered.
constexpr auto kDotSettle = std::chrono::seconds(10);

using SubTree = std::vector<
    std::pair<std::string,
              std::vector<std::pair<std::string, std::vector<std::string>>>>>;

// The mapper answers ResourceNotFound when nothing implements the interface;
// any failure other than cancellation means "not there yet".
asio::awaitable<SubTree> getSubTree(sdbusplus::asio::connection& bus,
                                    const std::string& root, const char* intf)
{
    try
    {
        co_return co_await asio::async_initiate<const asio::use_awaitable_t<>&,
                                                void(boost::system::error_code,
                                                     SubTree)>(
            [&bus, root, intf](auto&& handler) {
                auto sh = std::make_shared<std::decay_t<decltype(handler)>>(
                    std::forward<decltype(handler)>(handler));
                bus.async_method_call(
                    [sh](boost::system::error_code ec, SubTree result) {
                        (*sh)(ec, std::move(result));
                    },
                    "xyz.openbmc_project.ObjectMapper",
                    "/xyz/openbmc_project/object_mapper",
                    "xyz.openbmc_project.ObjectMapper", "GetSubTree", root, 0,
                    std::vector<std::string>{intf});
            },
            asio::use_awaitable);
    }
    catch (const boost::system::system_error& ex)
    {
        if (ex.code() == asio::error::operation_aborted)
        {
            throw;
        }
        co_return SubTree{};
    }
}

using SatelliteValue = std::variant<std::string, uint64_t>;

asio::awaitable<SatelliteValue>
    getSatelliteProperty(sdbusplus::asio::connection& bus,
                         const std::string& service, const std::string& path,
                         const char* property)
{
    co_return co_await asio::async_initiate<const asio::use_awaitable_t<>&,
                                            void(boost::system::error_code,
                                                 SatelliteValue)>(
        [&bus, service, path, property](auto&& handler) {
            auto sh = std::make_shared<std::decay_t<decltype(handler)>>(
                std::forward<decltype(handler)>(handler));
            bus.async_method_call(
                [sh](boost::system::error_code ec, SatelliteValue value) {
                    (*sh)(ec, std::move(value));
                },
                service, path, "org.freedesktop.DBus.Properties", "Get",
                kSatelliteIntf, property);
        },
        asio::use_awaitable);
}

// Returns "host:port" from one SatelliteController record, or nothing while
// it cannot be read.
asio::awaitable<std::optional<std::string>>
    readHmc(sdbusplus::asio::connection& bus, const std::string& service,
            const std::string& path)
{
    try
    {
        auto hostValue =
            co_await getSatelliteProperty(bus, service, path, "Hostname");
        const auto* host = std::get_if<std::string>(&hostValue);
        if (host == nullptr || host->empty())
        {
            co_return std::nullopt;
        }
        uint64_t port = 80;
        auto portValue =
            co_await getSatelliteProperty(bus, service, path, "Port");
        if (const auto* p = std::get_if<uint64_t>(&portValue))
        {
            port = *p;
        }
        std::string addr =
            host->find(':') != std::string::npos ? "[" + *host + "]" : *host;
        lg2::info("DOT target: HMC {HOST}:{PORT} from {PATH}", "HOST", *host,
                  "PORT", port, "PATH", path);
        co_return addr + ":" + std::to_string(port);
    }
    catch (const boost::system::system_error& ex)
    {
        if (ex.code() == asio::error::operation_aborted)
        {
            throw;
        }
        lg2::warning("SatelliteController {PATH} not readable yet: {ERROR}",
                     "PATH", path, "ERROR", ex.what());
        co_return std::nullopt;
    }
}

// Returns "host:port" of the HMC from the first readable SatelliteController
// record (any path, any service), or nothing while none can be read.
asio::awaitable<std::optional<std::string>>
    findHmc(sdbusplus::asio::connection& bus)
{
    for (const auto& [path, services] :
         co_await getSubTree(bus, "/", kSatelliteIntf))
    {
        for (const auto& service : services)
        {
            if (auto hmc = co_await readHmc(bus, service.first, path))
            {
                co_return hmc;
            }
        }
    }
    co_return std::nullopt;
}

// The nsmd DOT objects, sorted.
asio::awaitable<std::vector<std::string>>
    findDotObjects(sdbusplus::asio::connection& bus)
{
    std::vector<std::string> paths;
    for (const auto& [path, services] :
         co_await getSubTree(bus, kDotObjectRoot, kDotActionIntf))
    {
        if (std::ranges::any_of(services, [](const auto& svc) {
                return svc.first == kNsmService;
            }))
        {
            paths.push_back(path);
        }
    }
    std::ranges::sort(paths);
    co_return paths;
}

// HMC boards carry an Entity Manager SatelliteController record for the HMC;
// boards without an HMC expose their CPU IRoTs through nsmd DOT objects.
asio::awaitable<Config> resolveTarget(Config config,
                                      sdbusplus::asio::connection& bus)
{
    using Clock = std::chrono::steady_clock;
    const auto deadline = Clock::now() + kTargetWait;
    std::vector<std::string> dotPaths;
    auto dotSince = Clock::now();
    asio::steady_timer timer(co_await asio::this_coro::executor);
    while (Clock::now() < deadline)
    {
        if (auto hmc = co_await findHmc(bus))
        {
            config.hmc = HmcConfig{};
            config.hmc->host = std::move(*hmc);
            config.useDefaultDbus = false;
            co_return config;
        }

        auto found = co_await findDotObjects(bus);
        if (found != dotPaths)
        {
            dotPaths = std::move(found);
            dotSince = Clock::now();
        }
        else if (!dotPaths.empty() && Clock::now() - dotSince >= kDotSettle)
        {
            for (const auto& path : dotPaths)
            {
                lg2::info("DOT target: {PATH}", "PATH", path);
            }
            config.useDefaultDbus = true;
            config.dbusDotPaths = std::move(dotPaths);
            config.hmc.reset();
            co_return config;
        }

        timer.expires_after(kTargetPoll);
        co_await timer.async_wait(asio::use_awaitable);
    }
    throw std::runtime_error(
        "No HMC SatelliteController and no DOT objects found");
}

} // namespace

asio::awaitable<std::unique_ptr<DotInstaller>>
    createInstaller(const Config& config,
                    std::shared_ptr<sdbusplus::asio::connection> bus)
{
    Config target = co_await resolveTarget(config, *bus);
    if (target.useDefaultDbus)
    {
        co_return std::make_unique<DbusInstaller>(target, bus);
    }
    co_return std::make_unique<HmcInstaller>(target, bus);
}
