/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION &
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

// Tests for the CAK skip, pre-install and polling logic that DotInstaller
// shares between the transports. The transport is replaced by a scripted
// DOTCAKInitialization accessor.

#include "dot_installer.hpp"

#include <boost/asio/awaitable.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/error.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/system/errc.hpp>
#include <boost/system/error_code.hpp>
#include <boost/system/system_error.hpp>

#include <chrono>
#include <cstddef>
#include <exception>
#include <functional>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include <gtest/gtest.h>

namespace
{

// A read that fails the way a D-Bus property read does.
struct ReadError
{
    boost::system::error_code ec;
};

// A read that fails with something that is not a transport error.
struct Unexpected
{};

// A read that answers only after a delay.
struct Delayed
{
    std::chrono::milliseconds delay;
    std::string state;
};

using Step = std::variant<std::string, ReadError, Unexpected, Delayed>;

ReadError unreachable()
{
    return {boost::system::errc::make_error_code(
        boost::system::errc::host_unreachable)};
}

ReadError aborted()
{
    return {asio::error::operation_aborted};
}

class ScriptedInstaller : public DotInstaller
{
  public:
    ScriptedInstaller(const Config& config, std::vector<Step> steps) :
        DotInstaller(config, nullptr), steps_(std::move(steps))
    {}

    using DotInstaller::doPreInstallCheck;
    using DotInstaller::shouldSkip;
    using DotInstaller::waitForCakInit;

    size_t reads() const
    {
        return reads_;
    }

  protected:
    // Plays the script one step per read; the last step repeats.
    asio::awaitable<std::string> getCakInitState() override
    {
        const Step step =
            steps_.at(reads_ < steps_.size() ? reads_ : steps_.size() - 1);
        ++reads_;

        if (const auto* error = std::get_if<ReadError>(&step))
        {
            throw boost::system::system_error(error->ec);
        }
        if (std::holds_alternative<Unexpected>(step))
        {
            throw std::logic_error("unexpected failure");
        }
        if (const auto* delayed = std::get_if<Delayed>(&step))
        {
            asio::steady_timer timer(co_await asio::this_coro::executor);
            timer.expires_after(delayed->delay);
            co_await timer.async_wait(asio::use_awaitable);
            co_return delayed->state;
        }
        co_return std::get<std::string>(step);
    }

    asio::awaitable<void> doInstall(const json& /*payload*/) override
    {
        co_return;
    }

  private:
    std::vector<Step> steps_;
    size_t reads_ = 0;
};

Config makeConfig(int dotCakInitMs)
{
    Config config;
    config.timeouts.dotCakInitMs = dotCakInitMs;
    return config;
}

// Runs one coroutine to completion and rethrows what it threw.
template <typename T>
T runAwaitable(const std::function<asio::awaitable<T>()>& makeAwaitable)
{
    asio::io_context io;
    std::exception_ptr error;
    T result{};
    asio::co_spawn(
        io,
        [&]() -> asio::awaitable<void> { result = co_await makeAwaitable(); },
        [&](std::exception_ptr e) { error = std::move(e); });
    io.run();
    if (error)
    {
        std::rethrow_exception(error);
    }
    return result;
}

void runVoid(const std::function<asio::awaitable<void>()>& makeAwaitable)
{
    runAwaitable<bool>([&]() -> asio::awaitable<bool> {
        co_await makeAwaitable();
        co_return true;
    });
}

void expectAborted(const std::function<void()>& call)
{
    try
    {
        call();
        FAIL() << "expected operation_aborted";
    }
    catch (const boost::system::system_error& ex)
    {
        EXPECT_EQ(ex.code(), asio::error::operation_aborted);
    }
}

// Takes the expected state by value so that it lives in the coroutine frame.
asio::awaitable<void> wait(ScriptedInstaller& installer, std::string expected,
                           int timeoutMs)
{
    co_await installer.waitForCakInit(expected, timeoutMs);
}

constexpr int kLongTimeoutMs = 60000;
constexpr int kShortTimeoutMs = 300;

} // namespace

// ---------------------------------------------------------------------------
// waitForCakInit
// ---------------------------------------------------------------------------

TEST(DotInstallerWait, ReturnsWhenExpectedStateIsReached)
{
    ScriptedInstaller installer(makeConfig(kLongTimeoutMs),
                                {"", "EarlyBoot", "Waiting"});
    EXPECT_NO_THROW(
        runVoid([&] { return wait(installer, "Waiting", kLongTimeoutMs); }));
    EXPECT_EQ(installer.reads(), 3U);
}

TEST(DotInstallerWait, TimesOutWhenStateIsNeverReached)
{
    ScriptedInstaller installer(makeConfig(kShortTimeoutMs), {"EarlyBoot"});
    EXPECT_THROW(
        runVoid([&] { return wait(installer, "Waiting", kShortTimeoutMs); }),
        CakInitTimeoutException);
}

TEST(DotInstallerWait, DeclinesWhenCompleteComesBeforeWaiting)
{
    ScriptedInstaller installer(makeConfig(kLongTimeoutMs),
                                {"EarlyBoot", "Complete"});
    EXPECT_THROW(
        runVoid([&] { return wait(installer, "Waiting", kLongTimeoutMs); }),
        CakInstallDeclinedException);
}

TEST(DotInstallerWait, CompleteIsNotADeclineAfterInstall)
{
    ScriptedInstaller installer(makeConfig(kLongTimeoutMs),
                                {"Waiting", "Complete"});
    EXPECT_NO_THROW(
        runVoid([&] { return wait(installer, "Complete", kLongTimeoutMs); }));
}

TEST(DotInstallerWait, RetriesAfterAReadError)
{
    ScriptedInstaller installer(makeConfig(kLongTimeoutMs),
                                {unreachable(), unreachable(), "Waiting"});
    EXPECT_NO_THROW(
        runVoid([&] { return wait(installer, "Waiting", kLongTimeoutMs); }));
    EXPECT_EQ(installer.reads(), 3U);
}

TEST(DotInstallerWait, ReadErrorsUntilTheDeadlineAreATimeout)
{
    ScriptedInstaller installer(makeConfig(kShortTimeoutMs), {unreachable()});
    EXPECT_THROW(
        runVoid([&] { return wait(installer, "Complete", kShortTimeoutMs); }),
        CakInitTimeoutException);
}

TEST(DotInstallerWait, PropagatesCancellation)
{
    ScriptedInstaller installer(makeConfig(kLongTimeoutMs),
                                {"EarlyBoot", aborted()});
    expectAborted([&] {
        runVoid([&] { return wait(installer, "Waiting", kLongTimeoutMs); });
    });
}

TEST(DotInstallerWait, PropagatesUnexpectedExceptions)
{
    ScriptedInstaller installer(makeConfig(kLongTimeoutMs), {Unexpected{}});
    EXPECT_THROW(
        runVoid([&] { return wait(installer, "Waiting", kLongTimeoutMs); }),
        std::logic_error);
}

TEST(DotInstallerWait, ReplyAfterTheDeadlineDoesNotCount)
{
    ScriptedInstaller installer(
        makeConfig(kShortTimeoutMs),
        {Delayed{std::chrono::milliseconds(3 * kShortTimeoutMs), "Waiting"}});
    EXPECT_THROW(
        runVoid([&] { return wait(installer, "Waiting", kShortTimeoutMs); }),
        CakInitTimeoutException);
    EXPECT_EQ(installer.reads(), 1U);
}

// ---------------------------------------------------------------------------
// doPreInstallCheck
// ---------------------------------------------------------------------------

TEST(DotInstallerPreInstall, PassesOnceWaitingIsSeen)
{
    ScriptedInstaller installer(makeConfig(kLongTimeoutMs),
                                {"EarlyBoot", "Waiting"});
    EXPECT_NO_THROW(runVoid([&] { return installer.doPreInstallCheck(); }));
}

TEST(DotInstallerPreInstall, ProceedsOnTimeout)
{
    ScriptedInstaller installer(makeConfig(kShortTimeoutMs), {"EarlyBoot"});
    EXPECT_NO_THROW(runVoid([&] { return installer.doPreInstallCheck(); }));
}

TEST(DotInstallerPreInstall, DeclinesWhenCompleteComesBeforeWaiting)
{
    ScriptedInstaller installer(makeConfig(kLongTimeoutMs), {"Complete"});
    EXPECT_THROW(runVoid([&] { return installer.doPreInstallCheck(); }),
                 CakInstallDeclinedException);
}

TEST(DotInstallerPreInstall, PropagatesCancellation)
{
    ScriptedInstaller installer(makeConfig(kLongTimeoutMs), {aborted()});
    expectAborted(
        [&] { runVoid([&] { return installer.doPreInstallCheck(); }); });
}

TEST(DotInstallerPreInstall, PropagatesUnexpectedExceptions)
{
    ScriptedInstaller installer(makeConfig(kLongTimeoutMs), {Unexpected{}});
    EXPECT_THROW(runVoid([&] { return installer.doPreInstallCheck(); }),
                 std::logic_error);
}

// ---------------------------------------------------------------------------
// shouldSkip
// ---------------------------------------------------------------------------

TEST(DotInstallerSkip, SkipsWhenAlreadyComplete)
{
    ScriptedInstaller installer(makeConfig(kLongTimeoutMs), {"Complete"});
    EXPECT_TRUE(runAwaitable<bool>([&] { return installer.shouldSkip(); }));
}

TEST(DotInstallerSkip, InstallsWhenNotComplete)
{
    for (const char* state : {"", "EarlyBoot", "Waiting"})
    {
        ScriptedInstaller installer(makeConfig(kLongTimeoutMs),
                                    {std::string(state)});
        EXPECT_FALSE(runAwaitable<bool>([&] { return installer.shouldSkip(); }))
            << "state=" << state;
    }
}

TEST(DotInstallerSkip, InstallsWhenTheStateCannotBeRead)
{
    ScriptedInstaller installer(makeConfig(kLongTimeoutMs), {unreachable()});
    EXPECT_FALSE(runAwaitable<bool>([&] { return installer.shouldSkip(); }));
}

TEST(DotInstallerSkip, PropagatesCancellation)
{
    ScriptedInstaller installer(makeConfig(kLongTimeoutMs), {aborted()});
    expectAborted(
        [&] { runAwaitable<bool>([&] { return installer.shouldSkip(); }); });
}

TEST(DotInstallerSkip, PropagatesUnexpectedExceptions)
{
    ScriptedInstaller installer(makeConfig(kLongTimeoutMs), {Unexpected{}});
    EXPECT_THROW(runAwaitable<bool>([&] { return installer.shouldSkip(); }),
                 std::logic_error);
}
