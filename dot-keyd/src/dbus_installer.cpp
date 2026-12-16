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

#include "dbus_installer.hpp"

#include "cak.hpp"

#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <phosphor-logging/lg2.hpp>
#include <sdbusplus/asio/property.hpp>
#include <sdbusplus/message/native_types.hpp>
#include <sdbusplus/message/types.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>

using json = nlohmann::json;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

namespace
{

// Wraps sdbusplus::asio::getProperty as a coroutine.
// getProperty takes std::function (requires copy-constructible), so wrap the
// move-only awaitable_handler in a shared_ptr to satisfy that requirement.
template <typename T>
asio::awaitable<T> getPropertyAwaitable(sdbusplus::asio::connection& bus,
                                        const std::string& service,
                                        const std::string& path,
                                        const std::string& interface,
                                        const std::string& property)
{
    return asio::async_initiate<const asio::use_awaitable_t<>&,
                                void(boost::system::error_code, T)>(
        [&bus, service, path, interface, property](auto handler) {
            auto sh = std::make_shared<std::decay_t<decltype(handler)>>(
                std::move(handler));
            sdbusplus::asio::getProperty<T>(
                bus, service, path, interface, property,
                [sh](boost::system::error_code ec, T value) {
                    (*sh)(ec, std::move(value));
                });
        },
        asio::use_awaitable);
}

constexpr auto readinessCallTimeout = std::chrono::seconds(2);

// Keep discovery and state reads within the same readiness deadline.
template <typename Reply, typename... Args>
static asio::awaitable<Reply>
    readUntil(sdbusplus::asio::connection& bus, dot::Clock::time_point deadline,
              const std::string& service, const std::string& path,
              const char* interface, const char* method, const Args&... args)
{
    const auto now = dot::Clock::now();
    const auto remaining =
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::min(deadline, now + readinessCallTimeout) - now);
    // A zero timeout selects the sd-bus default.
    if (remaining.count() <= 0)
    {
        co_return Reply{};
    }
    co_return co_await asio::async_initiate<const asio::use_awaitable_t<>&,
                                            void(Reply)>(
        [&](auto handler) {
            bus.async_method_call_timed(
                [handler = std::move(handler)](boost::system::error_code ec,
                                               Reply reply) mutable {
                    handler(ec ? Reply{} : std::move(reply));
                },
                service, path, interface, method,
                static_cast<uint64_t>(remaining.count()), args...);
        },
        asio::use_awaitable);
}

using Paths = std::vector<std::string>;

static asio::awaitable<Paths> readDotTargets(sdbusplus::asio::connection& bus,
                                             dot::Clock::time_point deadline)
{
    constexpr auto mapper = "xyz.openbmc_project.ObjectMapper";
    constexpr auto targets = "xyz.openbmc_project.Configuration.DOTTargets";
    const Paths interfaces{targets};
    asio::steady_timer timer(co_await asio::this_coro::executor);
    while (dot::Clock::now() < deadline)
    {
        auto records = co_await readUntil<Paths>(
            bus, deadline, mapper, "/xyz/openbmc_project/object_mapper", mapper,
            "GetSubTreePaths", "/xyz/openbmc_project/inventory", 0, interfaces);
        if (records.size() > 1)
        {
            throw CakInstallFailedException("Multiple DOTTargets records");
        }
        if (!records.empty())
        {
            auto value =
                co_await readUntil<std::variant<std::monostate, Paths>>(
                    bus, deadline, "xyz.openbmc_project.EntityManager",
                    records.front(), "org.freedesktop.DBus.Properties", "Get",
                    targets, "Paths");
            if (auto* paths = std::get_if<Paths>(&value))
            {
                dot::validateTargets(*paths);
                co_return std::move(*paths);
            }
        }
        timer.expires_at(
            std::min(deadline, dot::Clock::now() + std::chrono::seconds(1)));
        co_await timer.async_wait(asio::use_awaitable);
    }
    throw CakInstallFailedException(
        "Timed out waiting for Entity Manager DOTTargets");
}

} // namespace

// ---------------------------------------------------------------------------
// Virtual override methods — small, delegate to private helpers
// ---------------------------------------------------------------------------

asio::awaitable<bool> DbusInstaller::shouldSkip()
{
    try
    {
        std::string state = co_await readCakInitState();
        if (state == "Complete")
        {
            lg2::info("DOTCAKInitialization=Complete — CAK already installed, "
                      "skipping");
            co_return true;
        }
        lg2::info("DOTCAKInitialization={STATE} — proceeding with installation",
                  "STATE", state);
    }
    catch (const boost::system::system_error& ex)
    {
        if (ex.code() == asio::error::operation_aborted)
            throw;
        lg2::info("Could not read DOTCAKInitialization ({ERROR}), proceeding "
                  "with installation",
                  "ERROR", ex.what());
    }
    catch (const std::exception& ex)
    {
        lg2::info("Could not read DOTCAKInitialization ({ERROR}), proceeding "
                  "with installation",
                  "ERROR", ex.what());
    }
    co_return false;
}

asio::awaitable<void> DbusInstaller::doPreInstallCheck()
{
    auto executor = co_await asio::this_coro::executor;
    int timeoutMs = config_.timeouts.dotCakInitMs;
    auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);

    lg2::info("Pre-install check: waiting for DOTCAKInitialization=Waiting "
              "(timeout {TIMEOUT}ms)",
              "TIMEOUT", timeoutMs);

    asio::steady_timer timer(executor);
    while (true)
    {
        try
        {
            std::string state = co_await readCakInitState();
            if (state != "EarlyBoot")
            {
                lg2::info(
                    "Pre-install check passed: DOTCAKInitialization={STATE}",
                    "STATE", state);
                co_return;
            }
            lg2::debug("DOTCAKInitialization=EarlyBoot, waiting...");
        }
        catch (const boost::system::system_error& ex)
        {
            if (ex.code() == asio::error::operation_aborted)
                throw;
            lg2::debug("Could not read DOTCAKInitialization: {ERROR}", "ERROR",
                       ex.what());
        }

        if (std::chrono::steady_clock::now() >= deadline)
        {
            lg2::warning("Pre-install check timed out after {TIMEOUT}ms, "
                         "proceeding anyway",
                         "TIMEOUT", timeoutMs);
            co_return;
        }

        timer.expires_after(
            std::chrono::milliseconds(kDbusAsyncPollIntervalMs));
        co_await timer.async_wait(asio::use_awaitable);
    }
}

asio::awaitable<void> DbusInstaller::waitForDotReady()
{
    lg2::info("Waiting up to {TIMEOUT}ms for local DOT interfaces", "TIMEOUT",
              config_.timeouts.dotReadyMs);
    const auto start = dot::Clock::now();
    const auto timeout = std::chrono::milliseconds(config_.timeouts.dotReadyMs);
    if (kUseEmDotTargets)
    {
        // Resolve afresh on every attempt. The install loop uses this same
        // list.
        config_.dbusDotPaths = co_await readDotTargets(*bus_, start + timeout);
    }
    co_await dot::waitForTargets(
        config_.dbusDotPaths, timeout,
        [this](const std::string& path,
               dot::Clock::time_point deadline) -> asio::awaitable<bool> {
            // Unknown is a valid DOTState. Only the property must be readable.
            auto value =
                co_await readUntil<std::variant<std::monostate, std::string>>(
                    *bus_, deadline, kNsmService, path,
                    "org.freedesktop.DBus.Properties", "Get", kDotActionIntf,
                    kDotStateProp);
            co_return std::holds_alternative<std::string>(value);
        },
        start);
}

asio::awaitable<void> DbusInstaller::doInstall(const json& payload)
{
    std::set<std::string> donePaths;
    co_await retryInstall("D-Bus", [&](int) -> asio::awaitable<void> {
        co_await install(payload, donePaths);
    });
}

asio::awaitable<void> DbusInstaller::doVerify()
{
    lg2::info("Verifying DOT state after L1 reset via D-Bus");
    co_await waitForCakComplete();
    lg2::info("DOT state verification succeeded");
}

// ---------------------------------------------------------------------------
// Installation
// ---------------------------------------------------------------------------

asio::awaitable<void> DbusInstaller::install(const json& payload,
                                             std::set<std::string>& donePaths)
{
    // The payload passed validateDotPayload before reaching here, so CAKKey
    // is present and a Hybrid key carries its LMSKey.
    const json& cakKey = payload["CAKKey"];
    std::string cakAuthEnum = toDbusAuthScheme(
        dotAuthScheme(cakKey["AuthenticationScheme"].get<std::string>()));
    std::string cakEcdsaKey = cakKey["ECDSAKey"].get<std::string>();
    std::string cakLmsKey = cakKey.value("LMSKey", std::string{});
    std::string lakAuthEnum = kCakSchemeEcdsa;
    std::string lakEcdsaKey;
    std::string lakLmsKey;

    if (payload.contains("LAKKey") && payload["LAKKey"].is_object())
    {
        const json& lakKey = payload["LAKKey"];
        lakAuthEnum = toDbusAuthScheme(
            dotAuthScheme(lakKey["AuthenticationScheme"].get<std::string>()));
        lakEcdsaKey = lakKey["ECDSAKey"].get<std::string>();
        lakLmsKey = lakKey.value("LMSKey", std::string{});
    }

    bool lockDisable = payload.value("LockDisable", false);
    int rawOwnerSvn = payload.value("OwnerMinimumSecurityVersion", 0);
    int rawVendorSvn = payload.value("VendorMinimumSecurityVersion", 0);
    if (rawOwnerSvn < 0 || rawOwnerSvn > 255)
    {
        throw std::runtime_error("OwnerMinimumSecurityVersion out of range: " +
                                 std::to_string(rawOwnerSvn));
    }
    if (rawVendorSvn < 0 || rawVendorSvn > 255)
    {
        throw std::runtime_error("VendorMinimumSecurityVersion out of range: " +
                                 std::to_string(rawVendorSvn));
    }
    auto ownerMinSvn = static_cast<uint8_t>(rawOwnerSvn);
    auto vendorMinSvn = static_cast<uint8_t>(rawVendorSvn);

    if (config_.dbusDotPaths.empty())
    {
        throw std::runtime_error("dbusDotPaths not configured");
    }

    for (const auto& objPath : config_.dbusDotPaths)
    {
        if (donePaths.count(objPath))
        {
            lg2::info("Skipping already installed path {PATH}", "PATH",
                      objPath);
            continue;
        }

        lg2::info("Calling DotCAKInstall on {PATH}", "PATH", objPath);

        auto asyncObjPath = co_await asio::async_initiate<
            const asio::use_awaitable_t<>&,
            void(boost::system::error_code, sdbusplus::message::object_path)>(
            [this, &objPath, &cakAuthEnum, &cakEcdsaKey, &cakLmsKey,
             &lakAuthEnum, &lakEcdsaKey, &lakLmsKey, lockDisable, ownerMinSvn,
             vendorMinSvn](auto&& handler) {
                // async_method_call uses move_only_function internally, so the
                // handler can be move-only.  Wrap in a concrete lambda with an
                // explicit (error_code, object_path) signature so
                // callable_traits::args_t can introspect the return type.
                auto sh = std::make_shared<std::decay_t<decltype(handler)>>(
                    std::forward<decltype(handler)>(handler));
                bus_->async_method_call(
                    [sh](boost::system::error_code ec,
                         sdbusplus::message::object_path path) {
                        (*sh)(ec, std::move(path));
                    },
                    kNsmService, objPath, kDotActionIntf, "DotCAKInstall",
                    cakAuthEnum, cakEcdsaKey, cakLmsKey, lakAuthEnum,
                    lakEcdsaKey, lakLmsKey, lockDisable, ownerMinSvn,
                    vendorMinSvn);
            },
            asio::use_awaitable);

        std::string asyncPath = asyncObjPath;
        lg2::info("DotCAKInstall async operation at {ASYNC}", "ASYNC",
                  asyncPath);

        std::string status = co_await pollAsyncStatus(asyncPath);
        if (status != kAsyncStatusSuccess)
        {
            throw std::runtime_error("DotCAKInstall failed for " + objPath +
                                     " with status: " + status);
        }
        donePaths.insert(objPath);
        lg2::info("DotCAKInstall succeeded for {PATH}", "PATH", objPath);
    }
}

asio::awaitable<std::string>
    DbusInstaller::pollAsyncStatus(const std::string& asyncPath)
{
    auto executor = co_await asio::this_coro::executor;
    auto deadline = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds(config_.timeouts.installMs);
    asio::steady_timer timer(executor);

    while (true)
    {
        std::string status = co_await getPropertyAwaitable<std::string>(
            *bus_, kNsmService, asyncPath, kAsyncStatusIntf, kAsyncStatusProp);
        if (status != kAsyncStatusInProgress)
        {
            co_return status;
        }
        if (std::chrono::steady_clock::now() >= deadline)
        {
            throw std::runtime_error("D-Bus async operation timed out at " +
                                     asyncPath);
        }
        timer.expires_after(
            std::chrono::milliseconds(kDbusAsyncPollIntervalMs));
        co_await timer.async_wait(asio::use_awaitable);
    }
}

// ---------------------------------------------------------------------------
// Post-install verification
// ---------------------------------------------------------------------------

asio::awaitable<void> DbusInstaller::waitForCakComplete()
{
    auto executor = co_await asio::this_coro::executor;
    int timeoutMs = config_.timeouts.installMs;
    auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);

    lg2::info("Waiting for DOTCAKInitialization=Complete (timeout {TIMEOUT}ms)",
              "TIMEOUT", timeoutMs);

    asio::steady_timer timer(executor);
    while (true)
    {
        std::optional<std::string> pendingError;
        try
        {
            std::string state = co_await readCakInitState();
            lg2::debug("DOTCAKInitialization state: {STATE}", "STATE", state);

            if (state == "Complete")
            {
                lg2::info(
                    "DOTCAKInitialization=Complete — CAK installation verified");
                co_return;
            }
            if (std::chrono::steady_clock::now() >= deadline)
            {
                if (co_await logSbiosFmcRecoveryStatus())
                    throw CpuInRecoveryException(
                        "CPUs are in firmware recovery — the installed CAK "
                        "does not match the key used to sign SBIOS");
                throw std::runtime_error(
                    "CAK verification failed: DOTCAKInitialization did not "
                    "reach Complete within " +
                    std::to_string(timeoutMs / 1000) +
                    " seconds after L1 reset. Current state: " + state +
                    ". Make sure the correct CAK is being used.");
            }
            lg2::info("DOTCAKInitialization not yet Complete (state={STATE}), "
                      "retrying...",
                      "STATE", state);
        }
        catch (const boost::system::system_error& ex)
        {
            // Must come before std::runtime_error: system_error derives from it
            if (ex.code() == asio::error::operation_aborted)
                throw;
            if (std::chrono::steady_clock::now() >= deadline)
            {
                pendingError = "CAK verification failed: could not read "
                               "DOTCAKInitialization within " +
                               std::to_string(timeoutMs / 1000) +
                               " seconds: " + ex.what();
            }
            else
            {
                lg2::debug("Failed to read DOTCAKInitialization: {ERROR}",
                           "ERROR", ex.what());
            }
        }
        catch (const std::runtime_error&)
        {
            throw;
        }
        if (pendingError)
        {
            if (co_await logSbiosFmcRecoveryStatus())
                throw CpuInRecoveryException(
                    "CPUs are in firmware recovery — the installed CAK "
                    "does not match the key used to sign SBIOS");
            throw std::runtime_error(*pendingError);
        }
        timer.expires_after(std::chrono::seconds(1));
        co_await timer.async_wait(asio::use_awaitable);
    }
}

asio::awaitable<std::string> DbusInstaller::readCakInitState()
{
    co_return co_await getPropertyAwaitable<std::string>(
        *bus_, kBootRawService, kBootCakPath, kBootProgressIntf,
        kBootProgressOemProp);
}

// ---------------------------------------------------------------------------
// SBIOS FMC recovery status check
// ---------------------------------------------------------------------------

/** Reads Health and State from each SBIOS_FMC_N software object published by
 *  com.Nvidia.FWStatus and logs an error if the CPU is in firmware recovery
 *  (Health=Critical, State=StandbyOffline), indicating a mismatched CAK.
 *  Returns true if any CPU is in recovery. */
asio::awaitable<bool> DbusInstaller::logSbiosFmcRecoveryStatus()
{
    static constexpr std::array<std::string_view, 2> kSwIds = {"SBIOS_FMC_0",
                                                               "SBIOS_FMC_1"};

    auto lastSegment = [](const std::string& s) -> std::string {
        size_t pos = s.rfind('.');
        return pos != std::string::npos ? s.substr(pos + 1) : s;
    };

    bool inRecovery = false;
    for (const auto& swId : kSwIds)
    {
        const std::string path =
            std::string(kSoftwareBasePath) + std::string(swId);
        try
        {
            std::string health = co_await getPropertyAwaitable<std::string>(
                *bus_, kFwStatusService, path, kDecoratorHealthIntf, "Health");
            std::string state = co_await getPropertyAwaitable<std::string>(
                *bus_, kFwStatusService, path, kDecoratorOperationalStatusIntf,
                "State");

            std::string healthStr = lastSegment(health);
            std::string stateStr = lastSegment(state);

            lg2::info(
                "SBIOS FMC {ID} post-reset status: Health={HEALTH} State={STATE}",
                "ID", swId, "HEALTH", healthStr, "STATE", stateStr);

            if (healthStr == "Critical" && stateStr == "StandbyOffline")
            {
                lg2::error(
                    "{ID} is in firmware recovery (Health={HEALTH} "
                    "State={STATE}). The CPUs are in recovery — the installed "
                    "CAK likely does not match the key used to sign SBIOS. "
                    "Verify the correct CAK is being provisioned.",
                    "ID", swId, "HEALTH", healthStr, "STATE", stateStr);
                inRecovery = true;
            }
        }
        catch (const std::exception& ex)
        {
            lg2::warning(
                "Could not read SBIOS FMC recovery status for {ID}: {ERROR}",
                "ID", swId, "ERROR", ex.what());
        }
    }
    co_return inRecovery;
}

// ---------------------------------------------------------------------------
// L1 reset via lpc-snooper D-Bus interface
// ---------------------------------------------------------------------------

/** Triggers an L1 SW main reset by calling com.nvidia.L1Reset.Reset() on
 *  whichever D-Bus service implements that interface, discovered via
 *  ObjectMapper GetSubTree.  Retries up to 5 times with 2-second delays. */
asio::awaitable<void> DbusInstaller::doL1Reset()
{
    // Discover service + path via ObjectMapper rather than hardcoding them.
    using SubTree = std::vector<std::pair<
        std::string,
        std::vector<std::pair<std::string, std::vector<std::string>>>>>;

    SubTree subtree =
        co_await asio::async_initiate<const asio::use_awaitable_t<>&,
                                      void(boost::system::error_code, SubTree)>(
            [this](auto&& handler) {
                auto sh = std::make_shared<std::decay_t<decltype(handler)>>(
                    std::forward<decltype(handler)>(handler));
                bus_->async_method_call(
                    [sh](boost::system::error_code ec, SubTree result) {
                        (*sh)(ec, std::move(result));
                    },
                    "xyz.openbmc_project.ObjectMapper",
                    "/xyz/openbmc_project/object_mapper",
                    "xyz.openbmc_project.ObjectMapper", "GetSubTree", "/", 0,
                    std::vector<std::string>{kL1ResetIntf});
            },
            asio::use_awaitable);

    if (subtree.empty() || subtree.front().second.empty())
    {
        throw std::runtime_error("L1 reset: no D-Bus object implements " +
                                 std::string(kL1ResetIntf));
    }

    std::string service = subtree.front().second.front().first;
    std::string path = subtree.front().first;

    lg2::info("L1 reset: calling {SVC} {PATH} {INTF}.Reset()", "SVC", service,
              "PATH", path, "INTF", kL1ResetIntf);

    // DOTCAKInitialization is "Waiting" between the CAK install and the
    // reset; the CPU re-publishes EarlyBoot and then Complete once it has
    // been reset. Remember the pre-reset state so a failed call can be
    // checked against what the CPU actually did.
    std::string before = "Waiting";
    try
    {
        std::string state = co_await readCakInitState();
        if (!state.empty())
        {
            before = state;
        }
    }
    catch (const std::exception& ex)
    {
        lg2::warning("L1 reset: could not read DOTCAKInitialization before "
                     "the reset ({ERROR}), assuming Waiting",
                     "ERROR", ex.what());
    }

    std::string lastError;
    for (int attempt = 1; attempt <= 5; ++attempt)
    {
        lg2::info("L1 reset D-Bus attempt {ATTEMPT}/5", "ATTEMPT", attempt);

        try
        {
            co_await asio::async_initiate<const asio::use_awaitable_t<>&,
                                          void(boost::system::error_code)>(
                [this, &service, &path](auto&& handler) {
                    auto sh = std::make_shared<std::decay_t<decltype(handler)>>(
                        std::forward<decltype(handler)>(handler));
                    bus_->async_method_call(
                        [sh](boost::system::error_code callEc) {
                            (*sh)(callEc);
                        },
                        service, path, kL1ResetIntf, "Reset");
                },
                asio::use_awaitable);

            lg2::info("L1 reset D-Bus call succeeded on attempt {ATTEMPT}",
                      "ATTEMPT", attempt);
            co_return;
        }
        catch (const boost::system::system_error& ex)
        {
            if (ex.code() == asio::error::operation_aborted)
                throw;
            lastError = ex.what();
        }
        catch (const std::exception& ex)
        {
            lastError = ex.what();
        }

        lg2::warning("L1 reset D-Bus attempt {ATTEMPT}/5 failed: {ERROR}",
                     "ATTEMPT", attempt, "ERROR", lastError);

        // A failed call does not mean the reset did not happen. snoopd does
        // its boot-progress polling with blocking USB transfers on the same
        // loop that serves this method; if it is slow to pick the call up
        // the D-Bus call times out while the reset still goes through a
        // moment later. Calling again then resets the CPU a second time.
        // Only retry once the DOT state shows the CPU did not move.
        if (co_await l1ResetTookEffect(before))
        {
            lg2::info("L1 reset D-Bus attempt {ATTEMPT}/5 failed but the CPU "
                      "left DOTCAKInitialization={BEFORE}; treating the "
                      "reset as done",
                      "ATTEMPT", attempt, "BEFORE", before);
            co_return;
        }

        if (attempt < 5)
        {
            auto executor = co_await asio::this_coro::executor;
            asio::steady_timer timer(executor);
            timer.expires_after(std::chrono::seconds(2));
            co_await timer.async_wait(asio::use_awaitable);
        }
    }

    throw L1ResetFailedException(
        "L1 reset D-Bus call failed after 5 attempts: " + lastError);
}

/** After a failed L1 reset call, polls DOTCAKInitialization for up to
 *  kL1ResetConfirmMs. Returns true as soon as the state differs from
 *  @before (the CPU rebooted and re-published EarlyBoot or Complete), false
 *  if it is still @before when the window closes. An unreadable state is
 *  inconclusive and keeps polling. */
asio::awaitable<bool>
    DbusInstaller::l1ResetTookEffect(const std::string& before)
{
    constexpr int kL1ResetConfirmMs = 10000;
    constexpr int kPollMs = 1000;

    auto executor = co_await asio::this_coro::executor;
    auto deadline = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds(kL1ResetConfirmMs);
    asio::steady_timer timer(executor);

    while (true)
    {
        std::string state;
        try
        {
            state = co_await readCakInitState();
        }
        catch (const std::exception& ex)
        {
            lg2::debug(
                "L1 reset check: DOTCAKInitialization unreadable: {ERROR}",
                "ERROR", ex.what());
        }
        lg2::info(
            "L1 reset check: DOTCAKInitialization={STATE} (before={BEFORE})",
            "STATE", state.empty() ? "<unavailable>" : state, "BEFORE", before);
        if (!state.empty() && state != before)
        {
            co_return true;
        }
        if (std::chrono::steady_clock::now() >= deadline)
        {
            co_return false;
        }
        timer.expires_after(std::chrono::milliseconds(kPollMs));
        co_await timer.async_wait(asio::use_awaitable);
    }
}

// ---------------------------------------------------------------------------
// Utility
// ---------------------------------------------------------------------------

std::string DbusInstaller::toDbusAuthScheme(const std::string& scheme)
{
    if (scheme == "Ecdsa")
        return kCakSchemeEcdsa;
    if (scheme == "Hybrid")
        return std::string(kDotActionIntf) + ".KeyAuthScheme.Hybrid";
    throw std::runtime_error("Unknown auth scheme: " + scheme);
}
