// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.
// All rights reserved.

/**
 * Unit tests for UsbDfuRecovery.
 *
 * Pattern follows test_mcu_recovery.cpp:
 *   - usbdfu_fakes/gpiod.hpp shadows the real <gpiod.hpp> via include path
 *   - #define private public exposes internals for white-box testing
 *   - Linker wraps intercept fork/waitpid (executeProcess) and nanosleep
 *     (std::this_thread::sleep_for) so tests run instantly without hardware
 *   - USB DFU enumeration is checked against a fake sysfs tree in a temp dir
 *   - Package layout tests build a fake <UUID>/<component id>/<file> tree
 */

#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <vector>

// Must come before the production header so that the fake gpiod is picked up
// (usbdfu_fakes/ is first in the compiler include path for this target).
// The fake is header-only and provides gpiod::find_line / gpiod::line.
#include "gpiod.hpp" // fake, resolved via usbdfu_fakes/

// Pull in the shared headers before gtest (the generated phosphor-logging
// error types have a member named FAIL that collides with gtest's FAIL()
// macro) and before redefining `private` so that only the class under test
// is affected.
#include "message_registry.hpp"
#include "usb_sysfs.hpp"
#include "usbdfu_status.hpp"

#include "gtest/gtest.h"

#define private public
#include "perform_dfu_recovery.hpp"
#undef private

// ============================================================================
// Linker-wrap state
// ============================================================================

namespace
{

/// Value returned by __wrap_fork.
///   < 0  -> fork fails (parent gets error)
///   > 0  -> fake child pid (parent path runs; child branch skipped)
///   = 0  -> child path -- NEVER set in tests (would run execvp in test
///   process)
pid_t g_forkRet = 1;

/// Status word written through the waitpid `status` pointer.
///   0         -> WIFEXITED=true, WEXITSTATUS=0  (success)
///   (1 << 8)  -> WIFEXITED=true, WEXITSTATUS=1  (failure)
int g_waitpidStatus = 0;

/// Value returned by __wrap_waitpid.
///   Use a valid pid (>0) for normal completion; -1 to simulate waitpid error.
pid_t g_waitpidRet = 1;

/// Number of __wrap_waitpid calls so far (i.e. dfu-util invocations).
std::size_t g_waitpidCallCount = 0;

/// When > 0, the Nth waitpid call reports exit status 1 regardless of
/// g_waitpidStatus -- lets a test fail exactly one dfu-util invocation.
std::size_t g_waitpidFailOnCall = 0;

/// Hook run on every intercepted sleep (lets a test change state "while"
/// production code waits, e.g. make the USB device appear on a later poll).
std::function<void()> g_onSleep;

/// Requested duration, in seconds, of every intercepted sleep, in order.
/// Lets a test assert how long production code *asked* to wait even though
/// the sleep itself is a no-op.
std::vector<long> g_sleepSecs;

} // namespace

extern "C" pid_t __wrap_fork()
{
    return g_forkRet;
}

extern "C" pid_t __wrap_waitpid(pid_t /*pid*/, int* status, int /*options*/)
{
    ++g_waitpidCallCount;
    if (status)
    {
        *status = (g_waitpidFailOnCall > 0 &&
                   g_waitpidCallCount == g_waitpidFailOnCall)
                      ? (1 << 8)
                      : g_waitpidStatus;
    }
    return g_waitpidRet;
}

// Make std::this_thread::sleep_for a no-op so tests don't actually sleep.
// Both nanosleep and clock_nanosleep are intercepted because which one glibc
// routes sleep_for through is implementation-defined.
extern "C" int __wrap_nanosleep(const struct timespec* req,
                                struct timespec* /*rem*/)
{
    if (req)
        g_sleepSecs.push_back(req->tv_sec);
    if (g_onSleep)
        g_onSleep();
    return 0;
}

extern "C" int __wrap_clock_nanosleep(clockid_t /*clock*/, int /*flags*/,
                                      const struct timespec* req,
                                      struct timespec* /*rem*/)
{
    if (req)
        g_sleepSecs.push_back(req->tv_sec);
    if (g_onSleep)
        g_onSleep();
    return 0;
}

// ============================================================================
// Test helpers
// ============================================================================

namespace
{

/// GPIO names used across all tests
constexpr const char* kRecovery = "RECOVERY_GPIO";
constexpr const char* kReset = "RESET_GPIO";
constexpr const char* kSpiMux = "SPIMUX_GPIO";

/// Fake sysfs identity of the BootROM DFU device
constexpr const char* kVid = "2245";
constexpr const char* kPid = "2700";

/// Error codes as the tool reports them in out["ErrorCode"]
constexpr uint8_t ec(USBDFURecoveryErrorCode c)
{
    return static_cast<uint8_t>(c);
}
constexpr uint8_t kGpioAssertFailed =
    ec(USBDFURecoveryErrorCode::GPIOAssertFailed);
constexpr uint8_t kBundleSendFailed =
    ec(USBDFURecoveryErrorCode::BundleSendFailed);
constexpr uint8_t kFirmwareFlashFailed =
    ec(USBDFURecoveryErrorCode::FirmwareFlashFailed);
constexpr uint8_t kGpioDeassertFailed =
    ec(USBDFURecoveryErrorCode::GPIODeassertFailed);
constexpr uint8_t kDfuEnumerationFailed =
    ec(USBDFURecoveryErrorCode::DfuEnumerationFailed);
constexpr uint8_t kInvalidConfiguration =
    ec(USBDFURecoveryErrorCode::InvalidConfiguration);
constexpr uint8_t kPackageIncomplete =
    ec(USBDFURecoveryErrorCode::PackageIncomplete);
constexpr uint8_t kRecoveryUBootDfuTimeout =
    ec(USBDFURecoveryErrorCode::RecoveryUBootDfuTimeout);
constexpr uint8_t kRecoveryVerificationFailed =
    ec(USBDFURecoveryErrorCode::RecoveryVerificationFailed);

/// Functional (normally booted HMC) identity used by status tests
constexpr const char* kFuncVid = "0b05";
constexpr const char* kFuncPid = "1234";

/// dfu-util -l output of recovery U-Boot exposing the SPI targets
constexpr const char* kUBootDfuList =
    "dfu-util 0.11\n\nFound DFU: [2245:2700] ver=0100, devnum=12, cfg=1, "
    "intf=0, path=\"1-1\", alt=2, name=\"recovery_both\", serial=\"UNKNOWN\"\n"
    "Found DFU: [2245:2700] ver=0100, devnum=12, cfg=1, intf=0, path=\"1-1\", "
    "alt=1, name=\"recovery_cs1\", serial=\"UNKNOWN\"\n"
    "Found DFU: [2245:2700] ver=0100, devnum=12, cfg=1, intf=0, path=\"1-1\", "
    "alt=0, name=\"recovery_cs0\", serial=\"UNKNOWN\"\n";

/// Register all three standard GPIO lines as present in the fake.
void registerAllLines()
{
    test::usbdfu_fake_gpio::lines[kRecovery] = {};
    test::usbdfu_fake_gpio::lines[kReset] = {};
    test::usbdfu_fake_gpio::lines[kSpiMux] = {};
}

/// Create a dummy file of `size` bytes at the given path (parents must exist).
void writeBytes(const std::filesystem::path& p, std::size_t size)
{
    std::ofstream f(p, std::ios::trunc | std::ios::binary);
    f.exceptions(std::ios::failbit | std::ios::badbit);
    std::string data(size, '\xA5');
    f.write(data.data(), static_cast<std::streamsize>(data.size()));
}

/// Create an empty dummy file at the given path (parents must exist).
void touchFile(const std::filesystem::path& p)
{
    writeBytes(p, 1);
}

/// Write text content to a file.
void writeFile(const std::filesystem::path& p, std::string_view content)
{
    std::ofstream f(p, std::ios::trunc);
    f.exceptions(std::ios::failbit | std::ios::badbit);
    f << content;
}

// ============================================================================
// Fixture
// ============================================================================

class UsbDfuRecoveryTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        test::usbdfu_fake_gpio::reset();
        g_forkRet = 1;
        g_waitpidStatus = 0;
        g_waitpidRet = 1;
        g_waitpidCallCount = 0;
        g_waitpidFailOnCall = 0;
        g_onSleep = nullptr;
        g_sleepSecs.clear();

        tmpDir_ = std::filesystem::temp_directory_path() /
                  ("usbdfu_recovery_test_" + std::to_string(::getpid()));
        std::filesystem::remove_all(tmpDir_);
        std::filesystem::create_directories(tmpDir_);
        sysfsRoot_ = tmpDir_ / "sys";
        std::filesystem::create_directories(sysfsRoot_);
    }

    void TearDown() override
    {
        g_onSleep = nullptr;
        std::filesystem::remove_all(tmpDir_);
    }

    /// Build a Config with all delays set to 0, a dummy dfu-util path, the
    /// fake sysfs root and no image truncation (tests opt in explicitly).
    UsbDfuRecovery::Config makeConfig() const
    {
        UsbDfuRecovery::Config cfg;
        cfg.recoveryGpioName = kRecovery;
        cfg.resetGpioName = kReset;
        cfg.spiMuxGpioName = kSpiMux;
        cfg.dfuUtilPath = "/fake/dfu-util";
        cfg.usbSysfsRoot = sysfsRoot_.string();
        cfg.flashLengthBytes = 0;
        cfg.bundleStepDelaySecs = 0;
        // Do not wait for recovery U-Boot's DFU targets unless a test asks
        cfg.uBootDfuTimeoutSecs = 0;
        cfg.uBootDfuPollSecs = 1;
        // 1 s / 500 ms -> polls at 0, 0.5 and 1 s (three attempts)
        cfg.dfuEnumerationTimeoutSecs = 1;
        cfg.dfuEnumerationPollMs = 500;
        // Most tests exercise the forced sequence; status-driven behavior
        // and post-recovery verification have dedicated tests.
        cfg.forceRecovery = true;
        cfg.verifyAfterRecovery = false;
        cfg.postRecoveryVerifyTimeoutSecs = 2;
        cfg.postRecoveryVerifyPollMs = 1000;
        // No dfu-util -l process: canned empty listing (tests override).
        cfg.dfuListCapture = cannedDfuList("");
        return cfg;
    }

    /// Capture function returning canned dfu-util -l output.
    static usbdfu::CaptureFn cannedDfuList(std::string text)
    {
        return [text](const std::vector<std::string>&, int) {
            return std::optional<std::string>(text);
        };
    }

    /// Add a USB device entry to the fake sysfs tree.
    void fakeUsbDevice(const std::string& name, const std::string& vid,
                       const std::string& pid) const
    {
        auto dev = sysfsRoot_ / name;
        std::filesystem::create_directories(dev);
        writeFile(dev / "idVendor", vid + "\n");
        writeFile(dev / "idProduct", pid + "\n");
    }

    /// GPIO lines present and the BootROM DFU device already enumerated.
    void makeRecoveryReady() const
    {
        registerAllLines();
        fakeUsbDevice("1-1", kVid, kPid);
    }

    std::filesystem::path tmpDir_;
    std::filesystem::path sysfsRoot_;
};

} // namespace

// ============================================================================
// requestOutputLine tests
// ============================================================================

TEST_F(UsbDfuRecoveryTest, RequestOutputLine_LineNotFound)
{
    // No line registered -> find_line returns invalid -> errorMsg set
    std::string errorMsg;
    auto line = UsbDfuRecovery::requestOutputLine("MISSING_GPIO", 1, errorMsg);

    EXPECT_FALSE(static_cast<bool>(line));
    EXPECT_NE(errorMsg.find("MISSING_GPIO"), std::string::npos);
}

TEST_F(UsbDfuRecoveryTest, RequestOutputLine_FindLineThrows)
{
    // libgpiod's find_line() opens every chip and can throw; the noexcept
    // helper must report that instead of terminating the process.
    test::usbdfu_fake_gpio::throwOnFindLine = true;

    std::string errorMsg;
    auto line = UsbDfuRecovery::requestOutputLine(kRecovery, 1, errorMsg);

    EXPECT_FALSE(static_cast<bool>(line));
    EXPECT_NE(errorMsg.find("GPIO lookup failed"), std::string::npos);
}

TEST_F(UsbDfuRecoveryTest, RequestOutputLine_RequestThrows)
{
    test::usbdfu_fake_gpio::lines[kRecovery] = {};
    test::usbdfu_fake_gpio::lines[kRecovery].throwOnRequest = true;

    std::string errorMsg;
    auto line = UsbDfuRecovery::requestOutputLine(kRecovery, 1, errorMsg);

    EXPECT_FALSE(static_cast<bool>(line));
    EXPECT_NE(errorMsg.find("Failed to drive GPIO"), std::string::npos);
}

TEST_F(UsbDfuRecoveryTest, RequestOutputLine_SetValueThrows)
{
    test::usbdfu_fake_gpio::lines[kRecovery] = {};
    test::usbdfu_fake_gpio::lines[kRecovery].throwOnSet = true;

    std::string errorMsg;
    auto line = UsbDfuRecovery::requestOutputLine(kRecovery, 1, errorMsg);

    EXPECT_FALSE(static_cast<bool>(line));
    EXPECT_FALSE(errorMsg.empty());
}

TEST_F(UsbDfuRecoveryTest, RequestOutputLine_Success)
{
    test::usbdfu_fake_gpio::lines[kRecovery] = {};

    std::string errorMsg;
    auto line = UsbDfuRecovery::requestOutputLine(kRecovery, 1, errorMsg);

    EXPECT_TRUE(static_cast<bool>(line));
    EXPECT_TRUE(errorMsg.empty());
    EXPECT_TRUE(test::usbdfu_fake_gpio::lines[kRecovery].requested);
    ASSERT_EQ(test::usbdfu_fake_gpio::lines[kRecovery].setValues.size(), 1u);
    EXPECT_EQ(test::usbdfu_fake_gpio::lines[kRecovery].setValues[0], 1);
}

// ============================================================================
// pulseReset tests
// ============================================================================

TEST_F(UsbDfuRecoveryTest, PulseReset_ResetLineNotFound)
{
    // No reset GPIO registered
    UsbDfuRecovery dut(makeConfig());
    EXPECT_FALSE(dut.pulseReset());
}

TEST_F(UsbDfuRecoveryTest, PulseReset_SetHighThrows)
{
    // first set_value (low=0) succeeds; second (high=1) throws
    test::usbdfu_fake_gpio::lines[kReset] = {};
    test::usbdfu_fake_gpio::lines[kReset].throwOnSet = true;
    test::usbdfu_fake_gpio::lines[kReset].throwOnSetAfter = 1;

    UsbDfuRecovery dut(makeConfig());
    EXPECT_FALSE(dut.pulseReset());
}

TEST_F(UsbDfuRecoveryTest, PulseReset_Success)
{
    test::usbdfu_fake_gpio::lines[kReset] = {};

    UsbDfuRecovery dut(makeConfig());
    EXPECT_TRUE(dut.pulseReset());

    const auto& vals = test::usbdfu_fake_gpio::lines[kReset].setValues;
    ASSERT_EQ(vals.size(), 2u); // driven low then high
    EXPECT_EQ(vals[0], 0);
    EXPECT_EQ(vals[1], 1);
}

// ============================================================================
// setRecoveryStrap tests
// ============================================================================

TEST_F(UsbDfuRecoveryTest, SetRecoveryStrap_SpiMuxNotFound)
{
    // SPI MUX GPIO missing; only recovery and reset present
    test::usbdfu_fake_gpio::lines[kRecovery] = {};
    test::usbdfu_fake_gpio::lines[kReset] = {};

    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    EXPECT_FALSE(dut.setRecoveryStrap(1, out));
    EXPECT_EQ(out["Status"].get<std::string>(), "Failed");
    EXPECT_NE(out["Error"].get<std::string>().find("SPI MUX"),
              std::string::npos);
}

TEST_F(UsbDfuRecoveryTest, SetRecoveryStrap_RecoveryGpioNotFound)
{
    // SPI MUX present, recovery GPIO missing
    test::usbdfu_fake_gpio::lines[kSpiMux] = {};
    test::usbdfu_fake_gpio::lines[kReset] = {};

    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    EXPECT_FALSE(dut.setRecoveryStrap(1, out));
    EXPECT_EQ(out["Status"].get<std::string>(), "Failed");

    // SPI MUX must have been released on the error path
    EXPECT_TRUE(test::usbdfu_fake_gpio::lines[kSpiMux].released);
}

TEST_F(UsbDfuRecoveryTest, SetRecoveryStrap_PulseResetFails)
{
    // All GPIOs present but reset GPIO missing -> pulseReset fails
    test::usbdfu_fake_gpio::lines[kRecovery] = {};
    test::usbdfu_fake_gpio::lines[kSpiMux] = {};
    // kReset intentionally NOT registered

    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    EXPECT_FALSE(dut.setRecoveryStrap(1, out));
    EXPECT_EQ(out["Status"].get<std::string>(), "Failed");

    // Session must be released on failure
    EXPECT_TRUE(test::usbdfu_fake_gpio::lines[kSpiMux].released);
    EXPECT_TRUE(test::usbdfu_fake_gpio::lines[kRecovery].released);
}

TEST_F(UsbDfuRecoveryTest, SetRecoveryStrap_AssertSuccess)
{
    registerAllLines();

    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    EXPECT_TRUE(dut.setRecoveryStrap(1, out));
    EXPECT_EQ(out["Status"].get<std::string>(), "Successful");

    // Recovery GPIO driven to 1
    ASSERT_FALSE(test::usbdfu_fake_gpio::lines[kRecovery].setValues.empty());
    EXPECT_EQ(test::usbdfu_fake_gpio::lines[kRecovery].setValues[0], 1);
    // SPI MUX driven to 0
    ASSERT_FALSE(test::usbdfu_fake_gpio::lines[kSpiMux].setValues.empty());
    EXPECT_EQ(test::usbdfu_fake_gpio::lines[kSpiMux].setValues[0], 0);
}

TEST_F(UsbDfuRecoveryTest, SetRecoveryStrap_DeassertSuccess)
{
    registerAllLines();

    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    EXPECT_TRUE(dut.setRecoveryStrap(0, out));
    EXPECT_EQ(out["Status"].get<std::string>(), "Successful");

    // Recovery GPIO driven to 0
    ASSERT_FALSE(test::usbdfu_fake_gpio::lines[kRecovery].setValues.empty());
    EXPECT_EQ(test::usbdfu_fake_gpio::lines[kRecovery].setValues[0], 0);
}

// ============================================================================
// pollUntil: deadline-inclusive polling shared by the wait helpers
// ============================================================================

TEST_F(UsbDfuRecoveryTest, PollUntil_PollsAtZeroAndEveryIntervalToDeadline)
{
    std::size_t polls = 0;
    std::size_t sleeps = 0;
    g_onSleep = [&sleeps]() { ++sleeps; };
    EXPECT_FALSE(UsbDfuRecovery::pollUntil(2000, 1000, [&polls]() {
        ++polls;
        return false;
    }));
    EXPECT_EQ(polls, 3u); // t = 0, 1 and 2 s
    EXPECT_EQ(sleeps, 2u);
}

TEST_F(UsbDfuRecoveryTest, PollUntil_ZeroTimeoutPollsOnceWithoutSleeping)
{
    std::size_t polls = 0;
    std::size_t sleeps = 0;
    g_onSleep = [&sleeps]() { ++sleeps; };
    EXPECT_FALSE(UsbDfuRecovery::pollUntil(0, 1000, [&polls]() {
        ++polls;
        return false;
    }));
    EXPECT_EQ(polls, 1u);
    EXPECT_EQ(sleeps, 0u);
    EXPECT_TRUE(UsbDfuRecovery::pollUntil(0, 1000, []() { return true; }));
}

TEST_F(UsbDfuRecoveryTest, PollUntil_TimeoutBelowIntervalStillPollsAtDeadline)
{
    std::size_t polls = 0;
    std::size_t sleeps = 0;
    g_onSleep = [&sleeps]() { ++sleeps; };
    // 1 s deadline, 5 s interval: one clamped nap, then the deadline poll.
    EXPECT_FALSE(UsbDfuRecovery::pollUntil(1000, 5000, [&polls]() {
        ++polls;
        return false;
    }));
    EXPECT_EQ(polls, 2u);
    EXPECT_EQ(sleeps, 1u);
}

TEST_F(UsbDfuRecoveryTest, PollUntil_ChargesTimeSpentInReady)
{
    // ready() burns more real time than the whole budget (busy wait; the
    // sleep wrapper makes sleep_for a no-op here): no second poll, no nap.
    std::size_t polls = 0;
    std::size_t sleeps = 0;
    g_onSleep = [&sleeps]() { ++sleeps; };
    EXPECT_FALSE(UsbDfuRecovery::pollUntil(20, 5, [&polls]() {
        ++polls;
        const auto until =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(30);
        while (std::chrono::steady_clock::now() < until)
        {
        }
        return false;
    }));
    EXPECT_EQ(polls, 1u);
    EXPECT_EQ(sleeps, 0u);
}

TEST_F(UsbDfuRecoveryTest, PollUntil_ReturnsAsSoonAsReady)
{
    std::size_t polls = 0;
    std::size_t sleeps = 0;
    g_onSleep = [&sleeps]() { ++sleeps; };
    EXPECT_TRUE(UsbDfuRecovery::pollUntil(10000, 1000,
                                          [&polls]() { return ++polls == 2; }));
    EXPECT_EQ(polls, 2u);
    EXPECT_EQ(sleeps, 1u);
}

// ============================================================================
// waitForDfuEnumeration tests (fake sysfs tree)
// ============================================================================

TEST_F(UsbDfuRecoveryTest, WaitForDfuEnumeration_DevicePresent)
{
    fakeUsbDevice("1-1", kVid, kPid);

    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    EXPECT_TRUE(dut.waitForDfuEnumeration(out));
    EXPECT_FALSE(out.contains("ErrorCode"));
}

TEST_F(UsbDfuRecoveryTest, WaitForDfuEnumeration_WrongPid)
{
    fakeUsbDevice("1-1", kVid, "beef");

    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    EXPECT_FALSE(dut.waitForDfuEnumeration(out));
    EXPECT_EQ(out["Status"].get<std::string>(), "Failed");
    EXPECT_EQ(out["ErrorCode"].get<uint8_t>(), kDfuEnumerationFailed);
}

TEST_F(UsbDfuRecoveryTest, WaitForDfuEnumeration_IgnoresEntriesWithoutIds)
{
    // Hub / interface entries have no idVendor; a matching device elsewhere
    // must still be found.
    std::filesystem::create_directories(sysfsRoot_ / "usb1");
    std::filesystem::create_directories(sysfsRoot_ / "1-1:1.0");
    fakeUsbDevice("1-1.3", kVid, kPid);

    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    EXPECT_TRUE(dut.waitForDfuEnumeration(out));
}

TEST_F(UsbDfuRecoveryTest, WaitForDfuEnumeration_MatchesCaseInsensitively)
{
    // sysfs reports lower-case hex; be tolerant of upper-case attributes.
    auto cfg = makeConfig();
    cfg.dfuProductId = "ab12";
    fakeUsbDevice("1-1", kVid, "AB12");

    UsbDfuRecovery dut(cfg);
    nlohmann::json out;
    EXPECT_TRUE(dut.waitForDfuEnumeration(out));
}

TEST_F(UsbDfuRecoveryTest, WaitForDfuEnumeration_SysfsRootMissing)
{
    auto cfg = makeConfig();
    cfg.usbSysfsRoot = (tmpDir_ / "does-not-exist").string();

    UsbDfuRecovery dut(cfg);
    nlohmann::json out;
    EXPECT_FALSE(dut.waitForDfuEnumeration(out)); // must not throw
    EXPECT_EQ(out["ErrorCode"].get<uint8_t>(), kDfuEnumerationFailed);
}

TEST_F(UsbDfuRecoveryTest, WaitForDfuEnumeration_TimesOut)
{
    // Empty sysfs tree -> every attempt fails
    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    EXPECT_FALSE(dut.waitForDfuEnumeration(out));
    EXPECT_NE(out["Error"].get<std::string>().find("did not enumerate"),
              std::string::npos);
    EXPECT_EQ(out["ErrorCode"].get<uint8_t>(), kDfuEnumerationFailed);
}

TEST_F(UsbDfuRecoveryTest, WaitForDfuEnumeration_AppearsOnSecondPoll)
{
    // Device shows up "while" the tool sleeps between attempts.
    g_onSleep = [this]() { fakeUsbDevice("1-1", kVid, kPid); };

    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    EXPECT_TRUE(dut.waitForDfuEnumeration(out));
}

TEST_F(UsbDfuRecoveryTest, WaitForDfuEnumeration_ZeroTimeoutChecksOnce)
{
    auto cfg = makeConfig();
    cfg.dfuEnumerationTimeoutSecs = 0;
    fakeUsbDevice("1-1", kVid, kPid);

    UsbDfuRecovery dut(cfg);
    nlohmann::json out;
    EXPECT_TRUE(dut.waitForDfuEnumeration(out));
}

// ============================================================================
// assertRecoveryMode / deassertRecoveryMode tests
// ============================================================================

TEST_F(UsbDfuRecoveryTest, AssertRecoveryMode_GpioFails)
{
    // No GPIOs -> setRecoveryStrap fails -> assertRecoveryMode returns false
    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    EXPECT_FALSE(dut.assertRecoveryMode(out));
    EXPECT_EQ(out["Status"].get<std::string>(), "Failed");
    EXPECT_EQ(out["ErrorCode"].get<uint8_t>(), kGpioAssertFailed);
}

TEST_F(UsbDfuRecoveryTest, AssertRecoveryMode_EnumerationTimeout)
{
    registerAllLines();
    // No USB device in the fake sysfs tree

    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    EXPECT_FALSE(dut.assertRecoveryMode(out));
    EXPECT_EQ(out["Status"].get<std::string>(), "Failed");
    EXPECT_EQ(out["ErrorCode"].get<uint8_t>(), kDfuEnumerationFailed);

    // Straps were driven (recovery=1) and are intentionally left asserted so
    // a manual AssertRecovery can be debugged.
    ASSERT_FALSE(test::usbdfu_fake_gpio::lines[kRecovery].setValues.empty());
    EXPECT_EQ(test::usbdfu_fake_gpio::lines[kRecovery].setValues.back(), 1);
    EXPECT_TRUE(static_cast<bool>(dut.session_));
}

TEST_F(UsbDfuRecoveryTest, AssertRecoveryMode_Success)
{
    makeRecoveryReady();

    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    EXPECT_TRUE(dut.assertRecoveryMode(out));
    EXPECT_EQ(out["Status"].get<std::string>(), "Successful");
    EXPECT_FALSE(out.contains("ErrorCode"));
}

TEST_F(UsbDfuRecoveryTest, DeassertRecoveryMode_Fails)
{
    // No GPIOs -> fails
    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    EXPECT_FALSE(dut.deassertRecoveryMode(out));
    EXPECT_EQ(out["Status"].get<std::string>(), "Failed");
    EXPECT_EQ(out["ErrorCode"].get<uint8_t>(), kGpioDeassertFailed);
}

TEST_F(UsbDfuRecoveryTest, ReleaseSession_ThrowingReleaseStillFreesOtherLine)
{
    makeRecoveryReady();
    UsbDfuRecovery dut(makeConfig());
    nlohmann::json tmp;
    ASSERT_TRUE(dut.assertRecoveryMode(tmp));

    // A shared try/catch would skip the SPI mux and still drop its handle,
    // leaving the line requested and unreacquirable on the next attempt.
    test::usbdfu_fake_gpio::lines[kRecovery].throwOnRelease = true;

    nlohmann::json out;
    EXPECT_TRUE(dut.deassertRecoveryMode(out));
    EXPECT_GE(test::usbdfu_fake_gpio::lines[kSpiMux].releaseCount, 1u);
}

TEST_F(UsbDfuRecoveryTest, DeassertRecoveryMode_ReleasesSession)
{
    makeRecoveryReady();

    UsbDfuRecovery dut(makeConfig());
    // Assert first so the session holds lines
    {
        nlohmann::json tmp;
        ASSERT_TRUE(dut.assertRecoveryMode(tmp));
    }
    nlohmann::json out;
    EXPECT_TRUE(dut.deassertRecoveryMode(out));
    EXPECT_EQ(out["Status"].get<std::string>(), "Successful");

    // After deassert the session must have been released
    EXPECT_FALSE(static_cast<bool>(dut.session_));
}

// ============================================================================
// forceRecoveryMode tests (fw-status force recovery)
// ============================================================================

TEST_F(UsbDfuRecoveryTest, ForceRecoveryMode_SuccessReleasesStrapWithoutReset)
{
    makeRecoveryReady();

    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    EXPECT_TRUE(dut.forceRecoveryMode(out));
    EXPECT_EQ(out["Status"].get<std::string>(), "Successful");

    auto& rec = test::usbdfu_fake_gpio::lines[kRecovery];
    auto& rst = test::usbdfu_fake_gpio::lines[kReset];
    auto& mux = test::usbdfu_fake_gpio::lines[kSpiMux];
    // Strap asserted, then released; one reset pulse only
    EXPECT_EQ(rec.setValues, (std::vector<int>{1, 0}));
    EXPECT_EQ(rst.setValues, (std::vector<int>{0, 1}));
    // SPI mux stays at HMC ownership
    EXPECT_EQ(mux.setValues, (std::vector<int>{0, 0}));
    EXPECT_FALSE(static_cast<bool>(dut.session_));
}

TEST_F(UsbDfuRecoveryTest, ForceRecoveryMode_TimeoutDeassertsWithReset)
{
    registerAllLines();
    // No DFU device appears

    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    EXPECT_FALSE(dut.forceRecoveryMode(out));
    EXPECT_EQ(out["Status"].get<std::string>(), "Failed");
    EXPECT_EQ(out["ErrorCode"].get<uint8_t>(), kDfuEnumerationFailed);

    auto& rec = test::usbdfu_fake_gpio::lines[kRecovery];
    auto& rst = test::usbdfu_fake_gpio::lines[kReset];
    EXPECT_EQ(rec.setValues.back(), 0);
    // Second reset pulse boots the HMC normally
    EXPECT_EQ(rst.setValues, (std::vector<int>{0, 1, 0, 1}));
    EXPECT_FALSE(static_cast<bool>(dut.session_));
}

TEST_F(UsbDfuRecoveryTest, ForceRecoveryMode_GpioFailureNeverPulsesReset)
{
    registerAllLines();
    fakeUsbDevice("1-1", kVid, kPid);
    // SPI mux held elsewhere (e.g. by the worker)
    test::usbdfu_fake_gpio::lines[kSpiMux].throwOnRequest = true;

    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    EXPECT_FALSE(dut.forceRecoveryMode(out));
    EXPECT_EQ(out["ErrorCode"].get<uint8_t>(), kGpioAssertFailed);
    EXPECT_TRUE(test::usbdfu_fake_gpio::lines[kReset].setValues.empty());
    EXPECT_TRUE(test::usbdfu_fake_gpio::lines[kRecovery].setValues.empty());
}

TEST_F(UsbDfuRecoveryTest, ForceRecoveryMode_ResetFailureReleasesStrap)
{
    registerAllLines();
    test::usbdfu_fake_gpio::lines[kReset].throwOnRequest = true;

    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    EXPECT_FALSE(dut.forceRecoveryMode(out));
    EXPECT_EQ(out["ErrorCode"].get<uint8_t>(), kGpioAssertFailed);
    // Strap driven, then dropped again without a reset
    EXPECT_EQ(test::usbdfu_fake_gpio::lines[kRecovery].setValues,
              (std::vector<int>{1, 0}));
    EXPECT_FALSE(static_cast<bool>(dut.session_));
}

TEST_F(UsbDfuRecoveryTest, ForceRecoveryMode_StrapReleaseFailureFails)
{
    makeRecoveryReady();
    auto& rec = test::usbdfu_fake_gpio::lines[kRecovery];
    rec.throwOnSet = true;
    rec.throwOnSetAfter = 1; // assert works, release throws

    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    EXPECT_FALSE(dut.forceRecoveryMode(out));
    EXPECT_NE(out.value("Error", ""), "");
}

// ============================================================================
// runDfuDownload / runDfuUtil tests
// ============================================================================

TEST_F(UsbDfuRecoveryTest, RunDfuDownload_DfuUtilFails)
{
    auto fwPath = tmpDir_ / "fw.bin";
    touchFile(fwPath);

    // Simulate dfu-util returning non-zero exit code
    g_waitpidStatus = (1 << 8); // WEXITSTATUS = 1

    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    EXPECT_FALSE(dut.runDfuDownload(UsbDfuRecovery::DfuTransfer::FirmwareImage,
                                    fwPath.string(), out));
    EXPECT_EQ(out["Status"].get<std::string>(), "Failed");
}

TEST_F(UsbDfuRecoveryTest, RunDfuDownload_ForkFails)
{
    auto fwPath = tmpDir_ / "fw.bin";
    touchFile(fwPath);

    g_forkRet = -1; // fork() fails

    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    EXPECT_FALSE(dut.runDfuDownload(UsbDfuRecovery::DfuTransfer::FirmwareImage,
                                    fwPath.string(), out));
    EXPECT_EQ(out["Status"].get<std::string>(), "Failed");
}

TEST_F(UsbDfuRecoveryTest, RunDfuDownload_Success)
{
    auto fwPath = tmpDir_ / "fw.bin";
    touchFile(fwPath);
    // g_waitpidStatus = 0 -> WEXITSTATUS=0 (success, default)

    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    EXPECT_TRUE(dut.runDfuDownload(UsbDfuRecovery::DfuTransfer::FirmwareImage,
                                   fwPath.string(), out));
}

TEST_F(UsbDfuRecoveryTest, RunDfuDownload_BundleStageUsesDefaultAlt)
{
    auto blob = tmpDir_ / "blob.bin";
    touchFile(blob);

    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    EXPECT_TRUE(dut.runDfuDownload(UsbDfuRecovery::DfuTransfer::BundleStage,
                                   blob.string(), out));
    EXPECT_EQ(dut.lastCommand(), "/fake/dfu-util -D " + blob.string());
}

TEST_F(UsbDfuRecoveryTest, RunDfuDownload_FirmwareImageUsesAltOnly)
{
    auto fwPath = tmpDir_ / "fw.bin";
    touchFile(fwPath);

    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    EXPECT_TRUE(dut.runDfuDownload(UsbDfuRecovery::DfuTransfer::FirmwareImage,
                                   fwPath.string(), out));
    // -R would reset the HMC as soon as the image reached DRAM, i.e. before
    // recovery U-Boot has programmed any of it.  flashFirmware() detaches
    // explicitly instead.
    EXPECT_EQ(dut.lastCommand(),
              "/fake/dfu-util -a recovery_cs0 -D " + fwPath.string());
}

TEST_F(UsbDfuRecoveryTest, TransferParams_DeriveFromConfig)
{
    auto cfg = makeConfig();
    cfg.dfuAltSetting = "recovery_cs0";
    cfg.detachAfterFlash = false;
    cfg.bundleStepTimeoutSecs = 7;
    cfg.flashTimeoutSecs = 9;
    UsbDfuRecovery dut(cfg);

    auto bundle = dut.transferParams(UsbDfuRecovery::DfuTransfer::BundleStage);
    EXPECT_EQ(bundle.label, "Bundle binary");
    EXPECT_TRUE(bundle.dfuUtilArgs.empty());
    EXPECT_EQ(bundle.timeoutSecs, 7);

    auto fw = dut.transferParams(UsbDfuRecovery::DfuTransfer::FirmwareImage);
    EXPECT_EQ(fw.label, "Firmware image");
    EXPECT_EQ(fw.dfuUtilArgs, (std::vector<std::string>{"-a", "recovery_cs0"}));
    EXPECT_EQ(fw.timeoutSecs, 9);
}

TEST_F(UsbDfuRecoveryTest, RunDfuUtil_RecordsLastCommand)
{
    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    EXPECT_TRUE(
        dut.runDfuUtil({"-a", "recovery_cs0", "-D", "/x.bin"}, 30, out));
    EXPECT_EQ(dut.lastCommand(), "/fake/dfu-util -a recovery_cs0 -D /x.bin");
}

// ============================================================================
// runPreliminaryBundle tests
// ============================================================================

TEST_F(UsbDfuRecoveryTest, RunPreliminaryBundle_EmptyBundle)
{
    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    EXPECT_TRUE(dut.runPreliminaryBundle({}, out));
    EXPECT_EQ(out["Status"].get<std::string>(), "Successful");
}

TEST_F(UsbDfuRecoveryTest, RunPreliminaryBundle_SecondBinaryFails)
{
    touchFile(tmpDir_ / "step1.bin");
    touchFile(tmpDir_ / "step2.bin");
    g_waitpidFailOnCall = 2; // second dfu-util invocation fails

    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    EXPECT_FALSE(dut.runPreliminaryBundle(
        {tmpDir_ / "step1.bin", tmpDir_ / "step2.bin"}, out));
    EXPECT_EQ(out["FailedStep"].get<int>(), 2);
    EXPECT_EQ(out["FailedBinary"].get<std::string>(), "step2.bin");
    EXPECT_EQ(out["ErrorCode"].get<uint8_t>(), kBundleSendFailed);
}

TEST_F(UsbDfuRecoveryTest, RunPreliminaryBundle_Success)
{
    touchFile(tmpDir_ / "a.bin");
    touchFile(tmpDir_ / "b.bin");

    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    EXPECT_TRUE(
        dut.runPreliminaryBundle({tmpDir_ / "a.bin", tmpDir_ / "b.bin"}, out));
    EXPECT_EQ(out["Status"].get<std::string>(), "Successful");
    EXPECT_EQ(g_waitpidCallCount, 2u);
}

// ============================================================================
// prepareFlashImage tests
// ============================================================================

TEST_F(UsbDfuRecoveryTest, PrepareFlashImage_MissingImage)
{
    UsbDfuRecovery::StagedImage staged;
    nlohmann::json out;
    EXPECT_FALSE(UsbDfuRecovery::prepareFlashImage("/nonexistent/fw.bin", 16,
                                                   staged, out));
    EXPECT_EQ(out["Status"].get<std::string>(), "Failed");
    EXPECT_FALSE(staged.temporary);
}

TEST_F(UsbDfuRecoveryTest, PrepareFlashImage_LengthZeroSendsWholeFile)
{
    auto fwPath = tmpDir_ / "fw.bin";
    writeBytes(fwPath, 64);

    UsbDfuRecovery::StagedImage staged;
    nlohmann::json out;
    EXPECT_TRUE(
        UsbDfuRecovery::prepareFlashImage(fwPath.string(), 0, staged, out));
    EXPECT_EQ(staged.path, fwPath);
    EXPECT_EQ(staged.sizeBytes, 64u);
    EXPECT_FALSE(staged.temporary);
}

TEST_F(UsbDfuRecoveryTest, PrepareFlashImage_ShortImageUnchanged)
{
    auto fwPath = tmpDir_ / "fw.bin";
    writeBytes(fwPath, 16);

    UsbDfuRecovery::StagedImage staged;
    nlohmann::json out;
    EXPECT_TRUE(
        UsbDfuRecovery::prepareFlashImage(fwPath.string(), 64, staged, out));
    EXPECT_EQ(staged.path, fwPath);
    EXPECT_EQ(staged.sizeBytes, 16u);
    EXPECT_FALSE(staged.temporary);
    EXPECT_FALSE(std::filesystem::exists(tmpDir_ / "fw.bin.dfu"));
}

TEST_F(UsbDfuRecoveryTest, PrepareFlashImage_TruncatesLongImage)
{
    auto fwPath = tmpDir_ / "fw.bin";
    writeBytes(fwPath, 64);
    const auto stagedPath = tmpDir_ / "fw.bin.dfu";

    {
        UsbDfuRecovery::StagedImage staged;
        nlohmann::json out;
        EXPECT_TRUE(UsbDfuRecovery::prepareFlashImage(fwPath.string(), 16,
                                                      staged, out));
        EXPECT_EQ(staged.path, stagedPath);
        EXPECT_EQ(staged.sizeBytes, 16u);
        EXPECT_TRUE(staged.temporary);
        EXPECT_EQ(std::filesystem::file_size(stagedPath), 16u);
        // Original image untouched
        EXPECT_EQ(std::filesystem::file_size(fwPath), 64u);
    }
    // Staged copy removed when the StagedImage goes out of scope
    EXPECT_FALSE(std::filesystem::exists(stagedPath));
}

TEST_F(UsbDfuRecoveryTest, PrepareFlashImage_StagesThePrefixNotTheTail)
{
    // The staged file is written a chunk at a time rather than copied whole
    // and truncated back, so assert it really is the leading bytes: a tail
    // that reached the HMC would overwrite the persistent region.
    auto fwPath = tmpDir_ / "fw.bin";
    {
        std::ofstream f(fwPath, std::ios::trunc | std::ios::binary);
        std::string head(1000, '\x11');
        std::string tail(1000, '\x22');
        f.write(head.data(), static_cast<std::streamsize>(head.size()));
        f.write(tail.data(), static_cast<std::streamsize>(tail.size()));
    }

    UsbDfuRecovery::StagedImage staged;
    nlohmann::json out;
    ASSERT_TRUE(
        UsbDfuRecovery::prepareFlashImage(fwPath.string(), 1000, staged, out));
    ASSERT_EQ(staged.sizeBytes, 1000u);

    std::ifstream in(staged.path, std::ios::binary);
    std::string got((std::istreambuf_iterator<char>(in)),
                    std::istreambuf_iterator<char>());
    EXPECT_EQ(got, std::string(1000, '\x11'));
}

// ============================================================================
// flashFirmware tests
// ============================================================================

TEST_F(UsbDfuRecoveryTest, FlashFirmware_ImageNotFound)
{
    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    EXPECT_FALSE(dut.flashFirmware("/nonexistent/hmc_fw.bin", out));
    EXPECT_EQ(out["Status"].get<std::string>(), "Failed");
    EXPECT_EQ(out["ErrorCode"].get<uint8_t>(), kFirmwareFlashFailed);
}

TEST_F(UsbDfuRecoveryTest, FlashFirmware_DfuUtilFails)
{
    auto fwPath = tmpDir_ / "hmc_fw.bin";
    touchFile(fwPath);
    g_waitpidStatus = (1 << 8); // WEXITSTATUS=1

    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    EXPECT_FALSE(dut.flashFirmware(fwPath.string(), out));
    EXPECT_EQ(out["Status"].get<std::string>(), "Failed");
    EXPECT_EQ(out["ErrorCode"].get<uint8_t>(), kFirmwareFlashFailed);
}

TEST_F(UsbDfuRecoveryTest, FlashFirmware_Success)
{
    auto fwPath = tmpDir_ / "hmc_fw.bin";
    writeBytes(fwPath, 32);

    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    EXPECT_TRUE(dut.flashFirmware(fwPath.string(), out));
    EXPECT_EQ(out["Status"].get<std::string>(), "Successful");
    EXPECT_EQ(out["DfuAlt"].get<std::string>(), "recovery_cs0");
    EXPECT_EQ(out["FlashedBytes"].get<uint64_t>(), 32u);
}

TEST_F(UsbDfuRecoveryTest, FlashFirmware_UsesConfiguredAltAndDetaches)
{
    auto fwPath = tmpDir_ / "hmc_fw.bin";
    touchFile(fwPath);

    auto cfg = makeConfig();
    cfg.dfuAltSetting = "recovery_cs0";
    UsbDfuRecovery dut(cfg);
    nlohmann::json out;
    EXPECT_TRUE(dut.flashFirmware(fwPath.string(), out));
    // The transfer no longer carries -R; the detach that follows it is the
    // last command issued, and carries the same configured alt setting.
    EXPECT_EQ(dut.lastCommand(), "/fake/dfu-util -a recovery_cs0 -e");
    EXPECT_EQ(g_waitpidCallCount, 2u);
    EXPECT_EQ(out["DfuAlt"].get<std::string>(), "recovery_cs0");
}

TEST_F(UsbDfuRecoveryTest, FlashFirmware_NoDetachSkipsDetach)
{
    auto fwPath = tmpDir_ / "hmc_fw.bin";
    touchFile(fwPath);

    auto cfg = makeConfig();
    cfg.detachAfterFlash = false;
    UsbDfuRecovery dut(cfg);
    nlohmann::json out;
    EXPECT_TRUE(dut.flashFirmware(fwPath.string(), out));
    EXPECT_EQ(dut.lastCommand().find(" -R"), std::string::npos);
    // --no-detach leaves the DFU session open, so recovery U-Boot never starts
    // programming: the transfer is the last command issued.
    EXPECT_EQ(dut.lastCommand().find(" -e"), std::string::npos);
    EXPECT_EQ(g_waitpidCallCount, 1u);
}

TEST_F(UsbDfuRecoveryTest, FlashFirmware_DetachesAfterTransfer)
{
    auto fwPath = tmpDir_ / "hmc_fw.bin";
    touchFile(fwPath);

    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    EXPECT_TRUE(dut.flashFirmware(fwPath.string(), out));
    EXPECT_EQ(out["Status"].get<std::string>(), "Successful");
    // The alt setting must be repeated: recovery U-Boot exposes
    // recovery_cs0/cs1/both and fw_logs_cs0/cs1, so a bare -e fails with
    // "More than one DFU capable USB device found".
    EXPECT_EQ(dut.lastCommand(), "/fake/dfu-util -a recovery_cs0 -e");
    EXPECT_EQ(g_waitpidCallCount, 2u);
}

TEST_F(UsbDfuRecoveryTest, FlashFirmware_DetachFailureIsFlashFailure)
{
    auto fwPath = tmpDir_ / "hmc_fw.bin";
    touchFile(fwPath);
    g_waitpidFailOnCall = 2; // transfer (call 1) ok, detach (call 2) fails

    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    EXPECT_FALSE(dut.flashFirmware(fwPath.string(), out));
    EXPECT_EQ(out["Status"].get<std::string>(), "Failed");
    EXPECT_EQ(out["ErrorCode"].get<uint8_t>(), kFirmwareFlashFailed);
}

TEST_F(UsbDfuRecoveryTest, FlashFirmware_TruncatesAndCleansUp)
{
    auto fwPath = tmpDir_ / "hmc_fw.bin";
    writeBytes(fwPath, 64);
    const auto stagedPath = tmpDir_ / "hmc_fw.bin.dfu";

    auto cfg = makeConfig();
    cfg.flashLengthBytes = 16;
    // Suppress the detach so lastCommand() is the transfer under test rather
    // than the -e that follows it.
    cfg.detachAfterFlash = false;
    UsbDfuRecovery dut(cfg);
    nlohmann::json out;
    EXPECT_TRUE(dut.flashFirmware(fwPath.string(), out));
    EXPECT_EQ(out["FlashedBytes"].get<uint64_t>(), 16u);
    // dfu-util was pointed at the staged copy ...
    EXPECT_NE(dut.lastCommand().find(stagedPath.string()), std::string::npos);
    // ... which is removed afterwards; the original is untouched.
    EXPECT_FALSE(std::filesystem::exists(stagedPath));
    EXPECT_EQ(std::filesystem::file_size(fwPath), 64u);
}

// ============================================================================
// dfu-util output capture and recovery U-Boot DFU wait
// ============================================================================

TEST_F(UsbDfuRecoveryTest, RunDfuUtil_ReportsExitCodeAndOutputOnFailure)
{
    g_waitpidStatus = (3 << 8); // dfu-util exits 3
    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    EXPECT_FALSE(dut.runDfuUtil({"-l"}, 30, out));
    EXPECT_EQ(out["DfuUtilExitCode"].get<int>(), 3);
    EXPECT_TRUE(out.contains("DfuUtilOutput")); // empty under the fork wrap
    EXPECT_NE(out["Error"].get<std::string>().find("dfu-util failed"),
              std::string::npos);
}

TEST_F(UsbDfuRecoveryTest, WaitForRecoveryUBoot_TargetsPresent)
{
    auto cfg = makeConfig();
    cfg.uBootDfuTimeoutSecs = 2;
    cfg.dfuListCapture = cannedDfuList(kUBootDfuList);
    UsbDfuRecovery dut(cfg);
    nlohmann::json out;
    EXPECT_TRUE(dut.waitForRecoveryUBoot(out));
    EXPECT_EQ(out["DfuAltSettings"].size(), 3u);
}

TEST_F(UsbDfuRecoveryTest, WaitForRecoveryUBoot_TimesOut)
{
    auto cfg = makeConfig();
    cfg.uBootDfuTimeoutSecs = 2; // polls at 0, 1 and 2 s, canned empty listing
    UsbDfuRecovery dut(cfg);
    nlohmann::json out;
    EXPECT_FALSE(dut.waitForRecoveryUBoot(out));
    EXPECT_EQ(out["Status"].get<std::string>(), "Failed");
    EXPECT_EQ(out["ErrorCode"].get<uint8_t>(), kRecoveryUBootDfuTimeout);
}

TEST_F(UsbDfuRecoveryTest, WaitForRecoveryUBoot_DisabledReturnsImmediately)
{
    UsbDfuRecovery dut(makeConfig()); // uBootDfuTimeoutSecs = 0
    nlohmann::json out;
    EXPECT_TRUE(dut.waitForRecoveryUBoot(out));
    EXPECT_FALSE(out.contains("Error"));
}

TEST_F(UsbDfuRecoveryTest, PerformRecovery_UBootNeverAppears_Deasserts)
{
    makeRecoveryReady();
    touchFile(tmpDir_ / "bundle.bin");
    auto fwPath = tmpDir_ / "hmc_fw.bin";
    touchFile(fwPath);

    auto cfg = makeConfig(); // forced path, canned empty dfu-util -l
    cfg.uBootDfuTimeoutSecs = 2;
    UsbDfuRecovery dut(cfg);
    nlohmann::json out;
    EXPECT_EQ(
        dut.performRecovery(fwPath.string(), {tmpDir_ / "bundle.bin"}, out),
        UsbDfuRecovery::Outcome::Failed);
    EXPECT_EQ(out["Steps"]["PreliminaryBundle"].get<std::string>(),
              "Successful");
    EXPECT_EQ(out["Steps"]["RecoveryUBoot"].get<std::string>(), "Failed");
    EXPECT_EQ(out["ErrorCode"].get<uint8_t>(), kRecoveryUBootDfuTimeout);
    // The SPI image was never sent and the strap was released best-effort.
    EXPECT_EQ(g_waitpidCallCount, 1u); // the single bundle stage
    EXPECT_EQ(test::usbdfu_fake_gpio::lines[kRecovery].setValues.back(), 0);
}

// ============================================================================
// performFullRecovery tests
// ============================================================================

TEST_F(UsbDfuRecoveryTest, PerformFullRecovery_PreflightImageMissing)
{
    makeRecoveryReady();
    touchFile(tmpDir_ / "bundle.bin");

    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    EXPECT_FALSE(dut.performFullRecovery("/nonexistent/fw.bin",
                                         {tmpDir_ / "bundle.bin"}, out));
    EXPECT_EQ(out["Status"].get<std::string>(), "Failed");
    EXPECT_EQ(out["Steps"]["Preflight"].get<std::string>(), "Failed");
    EXPECT_EQ(out["ErrorCode"].get<uint8_t>(), kFirmwareFlashFailed);
    // No GPIO was touched
    EXPECT_FALSE(test::usbdfu_fake_gpio::lines[kRecovery].requested);
    EXPECT_FALSE(test::usbdfu_fake_gpio::lines[kSpiMux].requested);
}

TEST_F(UsbDfuRecoveryTest, PerformFullRecovery_PreflightBundleMissing)
{
    makeRecoveryReady();
    auto fwPath = tmpDir_ / "hmc_fw.bin";
    touchFile(fwPath);

    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    EXPECT_FALSE(dut.performFullRecovery(fwPath.string(),
                                         {tmpDir_ / "missing.bin"}, out));
    EXPECT_EQ(out["Steps"]["Preflight"].get<std::string>(), "Failed");
    EXPECT_EQ(out["ErrorCode"].get<uint8_t>(), kBundleSendFailed);
    EXPECT_FALSE(test::usbdfu_fake_gpio::lines[kRecovery].requested);
}

TEST_F(UsbDfuRecoveryTest, PerformFullRecovery_PreflightEmptyBundle)
{
    makeRecoveryReady();
    auto fwPath = tmpDir_ / "hmc_fw.bin";
    touchFile(fwPath);

    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    EXPECT_FALSE(dut.performFullRecovery(fwPath.string(), {}, out));
    EXPECT_EQ(out["ErrorCode"].get<uint8_t>(), kInvalidConfiguration);
}

TEST_F(UsbDfuRecoveryTest, PerformFullRecovery_AssertFails)
{
    // Files present but no GPIOs -> assertRecoveryMode fails
    touchFile(tmpDir_ / "bundle.bin");
    auto fwPath = tmpDir_ / "hmc_fw.bin";
    touchFile(fwPath);

    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    EXPECT_FALSE(dut.performFullRecovery(fwPath.string(),
                                         {tmpDir_ / "bundle.bin"}, out));
    EXPECT_EQ(out["Status"].get<std::string>(), "Failed");
    EXPECT_EQ(out["Steps"]["Preflight"].get<std::string>(), "Successful");
    EXPECT_EQ(out["Steps"]["AssertRecovery"].get<std::string>(), "Failed");
    EXPECT_EQ(out["ErrorCode"].get<uint8_t>(), kGpioAssertFailed);
}

TEST_F(UsbDfuRecoveryTest, PerformFullRecovery_EnumerationFails_Deasserts)
{
    registerAllLines(); // GPIOs present, but no USB device appears
    touchFile(tmpDir_ / "bundle.bin");
    auto fwPath = tmpDir_ / "hmc_fw.bin";
    touchFile(fwPath);

    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    EXPECT_FALSE(dut.performFullRecovery(fwPath.string(),
                                         {tmpDir_ / "bundle.bin"}, out));
    EXPECT_EQ(out["Steps"]["AssertRecovery"].get<std::string>(), "Failed");
    EXPECT_EQ(out["ErrorCode"].get<uint8_t>(), kDfuEnumerationFailed);

    // Best-effort cleanup: recovery strap driven 1 then back to 0, lines freed
    const auto& vals = test::usbdfu_fake_gpio::lines[kRecovery].setValues;
    ASSERT_EQ(vals.size(), 2u);
    EXPECT_EQ(vals[0], 1);
    EXPECT_EQ(vals[1], 0);
    EXPECT_FALSE(static_cast<bool>(dut.session_));
    // dfu-util never ran
    EXPECT_EQ(g_waitpidCallCount, 0u);
}

TEST_F(UsbDfuRecoveryTest, PerformFullRecovery_BundleFails)
{
    makeRecoveryReady();
    touchFile(tmpDir_ / "bundle.bin");
    auto fwPath = tmpDir_ / "hmc_fw.bin";
    touchFile(fwPath);
    g_waitpidFailOnCall = 1; // first dfu-util call (bundle) fails

    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    EXPECT_FALSE(dut.performFullRecovery(fwPath.string(),
                                         {tmpDir_ / "bundle.bin"}, out));
    EXPECT_EQ(out["Status"].get<std::string>(), "Failed");
    EXPECT_EQ(out["Steps"]["AssertRecovery"].get<std::string>(), "Successful");
    EXPECT_EQ(out["Steps"]["PreliminaryBundle"].get<std::string>(), "Failed");
    EXPECT_EQ(out["ErrorCode"].get<uint8_t>(), kBundleSendFailed);

    // Cleanup deassert happened: recovery strap 1 -> 0
    const auto& vals = test::usbdfu_fake_gpio::lines[kRecovery].setValues;
    ASSERT_EQ(vals.size(), 2u);
    EXPECT_EQ(vals.back(), 0);
}

TEST_F(UsbDfuRecoveryTest, PerformFullRecovery_FlashFails)
{
    makeRecoveryReady();
    touchFile(tmpDir_ / "bundle.bin");
    auto fwPath = tmpDir_ / "hmc_fw.bin";
    touchFile(fwPath);
    g_waitpidFailOnCall = 2; // bundle (call 1) ok, flash (call 2) fails

    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    EXPECT_FALSE(dut.performFullRecovery(fwPath.string(),
                                         {tmpDir_ / "bundle.bin"}, out));
    EXPECT_EQ(out["Status"].get<std::string>(), "Failed");
    EXPECT_EQ(out["Steps"]["PreliminaryBundle"].get<std::string>(),
              "Successful");
    EXPECT_EQ(out["Steps"]["FlashFirmware"].get<std::string>(), "Failed");
    EXPECT_EQ(out["ErrorCode"].get<uint8_t>(), kFirmwareFlashFailed);

    // Cleanup deassert happened
    EXPECT_EQ(test::usbdfu_fake_gpio::lines[kRecovery].setValues.back(), 0);
}

TEST_F(UsbDfuRecoveryTest, PerformFullRecovery_Success)
{
    makeRecoveryReady();
    touchFile(tmpDir_ / "bundle.bin");
    auto fwPath = tmpDir_ / "hmc_fw.bin";
    writeBytes(fwPath, 48);

    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    EXPECT_TRUE(dut.performFullRecovery(fwPath.string(),
                                        {tmpDir_ / "bundle.bin"}, out));
    EXPECT_EQ(out["Status"].get<std::string>(), "Successful");
    EXPECT_FALSE(out.contains("ErrorCode"));
    EXPECT_EQ(out["Steps"]["Preflight"].get<std::string>(), "Successful");
    EXPECT_EQ(out["Steps"]["AssertRecovery"].get<std::string>(), "Successful");
    EXPECT_EQ(out["Steps"]["DfuEnumeration"].get<std::string>(), "Successful");
    EXPECT_EQ(out["Steps"]["PreliminaryBundle"].get<std::string>(),
              "Successful");
    EXPECT_EQ(out["Steps"]["FlashFirmware"].get<std::string>(), "Successful");
    EXPECT_EQ(out["Steps"]["DeassertRecovery"].get<std::string>(),
              "Successful");
    EXPECT_EQ(out["DfuAlt"].get<std::string>(), "recovery_cs0");
    EXPECT_EQ(out["FlashedBytes"].get<uint64_t>(), 48u);
    // bundle + flash + detach
    EXPECT_EQ(g_waitpidCallCount, 3u);
    EXPECT_FALSE(static_cast<bool>(dut.session_));
}

TEST_F(UsbDfuRecoveryTest, PerformFullRecovery_NoDetachSkipsTheDetach)
{
    makeRecoveryReady();
    touchFile(tmpDir_ / "bundle.bin");
    auto fwPath = tmpDir_ / "hmc_fw.bin";
    writeBytes(fwPath, 48);

    auto cfg = makeConfig();
    cfg.detachAfterFlash = false;
    UsbDfuRecovery dut(cfg);
    nlohmann::json out;
    EXPECT_TRUE(dut.performFullRecovery(fwPath.string(),
                                        {tmpDir_ / "bundle.bin"}, out));

    // --no-detach leaves the DFU session open, so recovery U-Boot never starts
    // programming: bundle and flash run, and no detach follows.
    EXPECT_EQ(g_waitpidCallCount, 2u);
}

// ============================================================================
// GPIO polarity and recovery configuration
// ============================================================================

TEST_F(UsbDfuRecoveryTest, ParseActiveLowPolarity_CanonicalValuesOnly)
{
    auto low = usbdfu::parseActiveLowPolarity("ActiveLow");
    ASSERT_TRUE(low.has_value());
    EXPECT_TRUE(*low);

    auto high = usbdfu::parseActiveLowPolarity("ActiveHigh");
    ASSERT_TRUE(high.has_value());
    EXPECT_FALSE(*high);

    // Rejected rather than defaulted: guessing drives a strap the wrong way.
    EXPECT_FALSE(usbdfu::parseActiveLowPolarity("activelow"));
    EXPECT_FALSE(usbdfu::parseActiveLowPolarity("Low"));
    EXPECT_FALSE(usbdfu::parseActiveLowPolarity(""));
}

TEST_F(UsbDfuRecoveryTest, AssertRecoveryMode_DefaultPolarityIsActiveHigh)
{
    makeRecoveryReady();
    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    ASSERT_TRUE(dut.assertRecoveryMode(out));
    EXPECT_EQ(test::usbdfu_fake_gpio::lines[kRecovery].setValues.front(), 1);
}

TEST_F(UsbDfuRecoveryTest, AssertRecoveryMode_ActiveLowInvertsTheStrap)
{
    makeRecoveryReady();
    auto cfg = makeConfig();
    cfg.recoveryActiveLow = true;
    UsbDfuRecovery dut(cfg);
    nlohmann::json out;

    ASSERT_TRUE(dut.assertRecoveryMode(out));
    EXPECT_EQ(test::usbdfu_fake_gpio::lines[kRecovery].setValues.front(), 0);

    test::usbdfu_fake_gpio::lines[kRecovery].setValues.clear();
    ASSERT_TRUE(dut.deassertRecoveryMode(out));
    EXPECT_EQ(test::usbdfu_fake_gpio::lines[kRecovery].setValues.front(), 1);
}

TEST_F(UsbDfuRecoveryTest, AssertRecoveryMode_ActiveHighResetInvertsThePulse)
{
    makeRecoveryReady();
    auto cfg = makeConfig();
    cfg.resetActiveLow = false;
    UsbDfuRecovery dut(cfg);
    nlohmann::json out;

    ASSERT_TRUE(dut.assertRecoveryMode(out));
    const auto& values = test::usbdfu_fake_gpio::lines[kReset].setValues;
    ASSERT_GE(values.size(), 2u);
    EXPECT_EQ(values.front(), 1);
    EXPECT_EQ(values.back(), 0);
}

TEST_F(UsbDfuRecoveryTest, LoadRecoveryConfig_ReadsNamesAndPolarities)
{
    const auto cfgFile = tmpDir_ / "recovery.json";
    writeFile(cfgFile, R"({"Exposes": [{
        "Name": "FW_HMC_0", "Type": "USBDFURecovery",
        "RecoveryGpioName": "REC", "RecoveryGpioPolarity": "ActiveLow",
        "ResetGpioName": "RST", "ResetGpioPolarity": "ActiveHigh",
        "SpiMuxGpioName": "MUX"}]})");

    UsbDfuRecovery::Config cfg;
    nlohmann::json out;
    ASSERT_TRUE(loadRecoveryConfig(cfgFile.string(), "", cfg, out));
    EXPECT_EQ(cfg.recoveryGpioName, "REC");
    EXPECT_EQ(cfg.resetGpioName, "RST");
    EXPECT_EQ(cfg.spiMuxGpioName, "MUX");
    EXPECT_TRUE(cfg.recoveryActiveLow);
    EXPECT_FALSE(cfg.resetActiveLow);
}

TEST_F(UsbDfuRecoveryTest, LoadRecoveryConfig_PolaritiesAreOptional)
{
    const auto cfgFile = tmpDir_ / "recovery.json";
    writeFile(cfgFile, R"({"Exposes": [{
        "Name": "FW_HMC_0", "Type": "USBDFURecovery",
        "RecoveryGpioName": "REC", "ResetGpioName": "RST",
        "SpiMuxGpioName": "MUX"}]})");

    UsbDfuRecovery::Config cfg;
    nlohmann::json out;
    ASSERT_TRUE(loadRecoveryConfig(cfgFile.string(), "", cfg, out));
    EXPECT_FALSE(cfg.recoveryActiveLow); // ActiveHigh
    EXPECT_TRUE(cfg.resetActiveLow);     // ActiveLow
}

TEST_F(UsbDfuRecoveryTest, LoadRecoveryConfig_ReadsStatusProperties)
{
    const auto cfgFile = tmpDir_ / "recovery.json";
    writeFile(cfgFile, R"({"Exposes": [{
        "Name": "FW_HMC_0", "Type": "USBDFURecovery",
        "RecoveryGpioName": "REC", "ResetGpioName": "RST",
        "SpiMuxGpioName": "MUX",
        "FunctionalUsbId": "0525:A4A2", "UsbPort": "2-1.1"}]})");

    UsbDfuRecovery::Config cfg;
    nlohmann::json out;
    ASSERT_TRUE(loadRecoveryConfig(cfgFile.string(), "", cfg, out));
    ASSERT_TRUE(cfg.functionalUsbId.has_value());
    EXPECT_EQ(cfg.functionalUsbId->str(), "0525:a4a2"); // sysfs case
    EXPECT_EQ(cfg.usbPortFilter, "2-1.1");
}

TEST_F(UsbDfuRecoveryTest, LoadRecoveryConfig_StatusPropertiesAreOptional)
{
    const auto cfgFile = tmpDir_ / "recovery.json";
    writeFile(cfgFile, R"({"Exposes": [{
        "Name": "FW_HMC_0", "Type": "USBDFURecovery",
        "RecoveryGpioName": "REC", "ResetGpioName": "RST",
        "SpiMuxGpioName": "MUX"}]})");

    UsbDfuRecovery::Config cfg;
    nlohmann::json out;
    ASSERT_TRUE(loadRecoveryConfig(cfgFile.string(), "", cfg, out));
    EXPECT_FALSE(cfg.functionalUsbId.has_value());
    EXPECT_TRUE(cfg.usbPortFilter.empty());
}

TEST_F(UsbDfuRecoveryTest, LoadRecoveryConfig_BadFunctionalUsbIdRejected)
{
    const auto cfgFile = tmpDir_ / "recovery.json";
    writeFile(cfgFile, R"({"Exposes": [{
        "Name": "FW_HMC_0", "Type": "USBDFURecovery",
        "RecoveryGpioName": "REC", "ResetGpioName": "RST",
        "SpiMuxGpioName": "MUX", "FunctionalUsbId": "0525-a4a2"}]})");

    UsbDfuRecovery::Config cfg;
    nlohmann::json out;
    EXPECT_FALSE(loadRecoveryConfig(cfgFile.string(), "", cfg, out));
    EXPECT_EQ(out["ErrorCode"].get<uint8_t>(), kInvalidConfiguration);
    EXPECT_NE(out["Error"].get<std::string>().find("FunctionalUsbId"),
              std::string::npos);
}

TEST_F(UsbDfuRecoveryTest, LoadRecoveryConfig_BadPolarityRejected)
{
    const auto cfgFile = tmpDir_ / "recovery.json";
    writeFile(cfgFile, R"({"Exposes": [{
        "Name": "FW_HMC_0", "Type": "USBDFURecovery",
        "RecoveryGpioName": "REC", "ResetGpioName": "RST",
        "ResetGpioPolarity": "Low", "SpiMuxGpioName": "MUX"}]})");

    UsbDfuRecovery::Config cfg;
    nlohmann::json out;
    EXPECT_FALSE(loadRecoveryConfig(cfgFile.string(), "", cfg, out));
    EXPECT_EQ(out["ErrorCode"].get<uint8_t>(), kInvalidConfiguration);
}

TEST_F(UsbDfuRecoveryTest, LoadRecoveryConfig_SelectsNamedDevice)
{
    const auto cfgFile = tmpDir_ / "recovery.json";
    writeFile(cfgFile, R"({"Exposes": [
      {"Name": "FW_HMC_0", "Type": "USBDFURecovery",
       "RecoveryGpioName": "A", "ResetGpioName": "A", "SpiMuxGpioName": "A"},
      {"Name": "FW_HMC_1", "Type": "USBDFURecovery",
       "RecoveryGpioName": "B", "ResetGpioName": "B",
       "SpiMuxGpioName": "B"}]})");

    UsbDfuRecovery::Config cfg;
    nlohmann::json out;
    ASSERT_TRUE(loadRecoveryConfig(cfgFile.string(), "FW_HMC_1", cfg, out));
    EXPECT_EQ(cfg.recoveryGpioName, "B");
}

TEST_F(UsbDfuRecoveryTest, LoadRecoveryConfig_MissingFileRejected)
{
    UsbDfuRecovery::Config cfg;
    nlohmann::json out;
    EXPECT_FALSE(
        loadRecoveryConfig("/nonexistent/recovery.json", "", cfg, out));
    EXPECT_EQ(out["ErrorCode"].get<uint8_t>(), kInvalidConfiguration);
}

TEST_F(UsbDfuRecoveryTest, LoadRecoveryConfig_NoMatchingEntryRejected)
{
    const auto cfgFile = tmpDir_ / "recovery.json";
    writeFile(cfgFile,
              R"({"Exposes": [{"Name": "X", "Type": "MCURecovery"}]})");

    UsbDfuRecovery::Config cfg;
    nlohmann::json out;
    EXPECT_FALSE(loadRecoveryConfig(cfgFile.string(), "", cfg, out));
    EXPECT_EQ(out["ErrorCode"].get<uint8_t>(), kInvalidConfiguration);
}

// ============================================================================
// resolvePackageComponents tests (PLDM-extracted package layout)
// ============================================================================

namespace
{
/// Create <root>/<id decimal>/<name> for every component in the table.
std::filesystem::path makePackage(const std::filesystem::path& root)
{
    for (const auto& c : usbdfu::componentMap)
    {
        auto dir = root / std::to_string(c.id);
        std::filesystem::create_directories(dir);
        writeBytes(dir / (std::string(c.name) + ".bin"), 4);
    }
    return root;
}
} // namespace

TEST_F(UsbDfuRecoveryTest, ResolvePackageComponents_Complete)
{
    auto pkg = makePackage(tmpDir_ / "pkg");

    PackageContents contents;
    nlohmann::json out;
    ASSERT_TRUE(resolvePackageComponents(pkg, contents, out));
    EXPECT_FALSE(out.contains("ErrorCode"));

    // Eleven bundle stages in table order (incl. optional Zephyr SSP/TSP),
    // then the SPI image.
    ASSERT_EQ(contents.bundle.size(), usbdfu::componentMap.size() - 1);
    EXPECT_EQ(contents.bundle.front(), pkg / "1" / "Caliptra_FW.bin");
    EXPECT_EQ(contents.bundle[8], pkg / "9" / "U-Boot.bin");
    EXPECT_EQ(contents.bundle.back(), pkg / "11" / "Zephyr_TSP.bin");
    EXPECT_EQ(contents.firmwareImage, pkg / "16" / "HMC_SPI_Image.bin");
}

TEST_F(UsbDfuRecoveryTest, ResolvePackageComponents_OptionalZephyrAbsent)
{
    // A 9-stage package (no SSP/TSP components) is complete as well.
    auto pkg = makePackage(tmpDir_ / "pkg");
    std::filesystem::remove_all(pkg / "10");
    std::filesystem::remove_all(pkg / "11");

    PackageContents contents;
    nlohmann::json out;
    ASSERT_TRUE(resolvePackageComponents(pkg, contents, out));
    EXPECT_FALSE(out.contains("ErrorCode"));
    ASSERT_EQ(contents.bundle.size(), 9u);
    EXPECT_EQ(contents.bundle.back(), pkg / "9" / "U-Boot.bin");
    EXPECT_EQ(contents.firmwareImage, pkg / "16" / "HMC_SPI_Image.bin");
}

TEST_F(UsbDfuRecoveryTest, ResolvePackageComponents_MultipleFilesRejected)
{
    auto pkg = makePackage(tmpDir_ / "pkg");
    // directory_iterator order is unspecified, so a stale second file would
    // otherwise make the chosen blob non-deterministic.
    writeBytes(pkg / "9" / "stale.bin", 4);

    PackageContents contents;
    nlohmann::json out;
    EXPECT_FALSE(resolvePackageComponents(pkg, contents, out));
    EXPECT_EQ(out["ErrorCode"].get<uint8_t>(), kPackageIncomplete);
}

TEST_F(UsbDfuRecoveryTest, ResolvePackageComponents_MissingComponent)
{
    auto pkg = makePackage(tmpDir_ / "pkg");
    std::filesystem::remove_all(pkg / "7"); // BL31 absent

    PackageContents contents;
    nlohmann::json out;
    EXPECT_FALSE(resolvePackageComponents(pkg, contents, out));
    EXPECT_EQ(out["Status"].get<std::string>(), "Failed");
    EXPECT_EQ(out["ErrorCode"].get<uint8_t>(), kPackageIncomplete);
    EXPECT_NE(out["Error"].get<std::string>().find("0x7 (BL31)"),
              std::string::npos);
}

TEST_F(UsbDfuRecoveryTest, ResolvePackageComponents_EmptyComponentDir)
{
    auto pkg = makePackage(tmpDir_ / "pkg");
    std::filesystem::remove(pkg / "16" / "HMC_SPI_Image.bin"); // dir stays

    PackageContents contents;
    nlohmann::json out;
    EXPECT_FALSE(resolvePackageComponents(pkg, contents, out));
    EXPECT_EQ(out["ErrorCode"].get<uint8_t>(), kPackageIncomplete);
    EXPECT_NE(out["Error"].get<std::string>().find("HMC_SPI_Image"),
              std::string::npos);
}

TEST_F(UsbDfuRecoveryTest, ResolvePackageComponents_IgnoresSubdirectories)
{
    auto pkg = makePackage(tmpDir_ / "pkg");
    // A stray directory inside a component dir must not be taken as the file.
    std::filesystem::create_directories(pkg / "1" / "junk");

    PackageContents contents;
    nlohmann::json out;
    ASSERT_TRUE(resolvePackageComponents(pkg, contents, out));
    EXPECT_EQ(contents.bundle.front(), pkg / "1" / "Caliptra_FW.bin");
}

TEST_F(UsbDfuRecoveryTest, ResolvePackageComponents_PackageDirMissing)
{
    PackageContents contents;
    nlohmann::json out;
    EXPECT_FALSE(
        resolvePackageComponents(tmpDir_ / "nonexistent", contents, out));
    EXPECT_EQ(out["ErrorCode"].get<uint8_t>(), kPackageIncomplete);
}

TEST_F(UsbDfuRecoveryTest, PerformFullRecovery_FromPackage_Success)
{
    makeRecoveryReady();
    auto pkg = makePackage(tmpDir_ / "pkg");
    PackageContents contents;
    nlohmann::json err;
    ASSERT_TRUE(resolvePackageComponents(pkg, contents, err));

    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    EXPECT_TRUE(dut.performFullRecovery(contents.firmwareImage.string(),
                                        contents.bundle, out));
    EXPECT_EQ(out["Status"].get<std::string>(), "Successful");
    // bundle stages + flash + detach
    EXPECT_EQ(g_waitpidCallCount, usbdfu::componentMap.size() + 1);
    // The detach is now the last command; that the SPI image was the one
    // transferred is covered by ResolvePackageComponents_Complete.
    EXPECT_EQ(dut.lastCommand(), "/fake/dfu-util -a recovery_cs0 -e");
    EXPECT_EQ(out["FlashedBytes"].get<uint64_t>(), 4u);
}

// ============================================================================
// usbdfu_status: UsbId / dfu-util -l parsing / status derivation
// ============================================================================

TEST_F(UsbDfuRecoveryTest, UsbId_Parse)
{
    auto id = usbdfu::UsbId::parse("2245:2700");
    ASSERT_TRUE(id.has_value());
    EXPECT_EQ(id->vid, "2245");
    EXPECT_EQ(id->pid, "2700");
    EXPECT_EQ(id->str(), "2245:2700");

    auto upper = usbdfu::UsbId::parse("0B05:ABCD");
    ASSERT_TRUE(upper.has_value());
    EXPECT_EQ(upper->str(), "0b05:abcd"); // normalized to sysfs case

    EXPECT_FALSE(usbdfu::UsbId::parse("2245-2700").has_value());
    EXPECT_FALSE(usbdfu::UsbId::parse("22452700").has_value());
    EXPECT_FALSE(usbdfu::UsbId::parse("0x2245:0x2700").has_value());
    EXPECT_FALSE(usbdfu::UsbId::parse("").has_value());
}

TEST_F(UsbDfuRecoveryTest, ParseDfuUtilList_RecoveryUBoot)
{
    auto alts = usbdfu::parseDfuUtilList(kUBootDfuList);
    ASSERT_EQ(alts.size(), 3u);
    EXPECT_EQ(alts[0].usbId, "2245:2700");
    EXPECT_EQ(alts[0].path, "1-1");
    EXPECT_EQ(alts[0].name, "recovery_both");
    EXPECT_EQ(alts[2].name, "recovery_cs0");
}

TEST_F(UsbDfuRecoveryTest, ParseDfuUtilList_EmptyOrGarbage)
{
    EXPECT_TRUE(usbdfu::parseDfuUtilList("").empty());
    EXPECT_TRUE(usbdfu::parseDfuUtilList("dfu-util 0.11\nNo DFU capable USB "
                                         "device available\n")
                    .empty());
}

TEST_F(UsbDfuRecoveryTest, DeriveRecoveryStatus_UsesRecoveryAltIdentity)
{
    // Recovery U-Boot also exposes fw_logs_* alts; when dfu-util lists one of
    // those first the reported identity must still come from the recovery_*
    // entry.
    std::vector<usbdfu::DfuAlt> alts(2);
    alts[0].name = "fw_logs_cs0";
    alts[0].path = "1-3";
    alts[0].usbId = "2245:2701";
    alts[1].name = "recovery_cs0";
    alts[1].path = "1-1";
    alts[1].usbId = "2245:2700";

    auto s =
        usbdfu::deriveRecoveryStatus(std::nullopt, alts, std::nullopt, false);
    EXPECT_EQ(s.state, usbdfu::RecoveryState::InRecovery);
    EXPECT_EQ(s.stage, usbdfu::RecoveryStage::RecoveryUBoot);
    EXPECT_EQ(s.usbPortPath, "1-1");
    EXPECT_EQ(s.usbId, "2245:2700");
    ASSERT_EQ(s.dfuAltSettings.size(), 2u);
}

TEST_F(UsbDfuRecoveryTest, DeriveRecoveryStatus_IgnoresRecoveryAltOnOtherPort)
{
    // Another HMC's recovery U-Boot on port 1-3 must not mark the device
    // on port 1-1 as recovered.
    std::vector<usbdfu::DfuAlt> alts(1);
    alts[0].name = "recovery_cs0";
    alts[0].path = "1-3";
    alts[0].usbId = "2245:2700";
    usb_sysfs::Device bootRom{"1-1", "2245", "2700"};

    auto s =
        usbdfu::deriveRecoveryStatus(bootRom, alts, std::nullopt, false, "1-1");
    EXPECT_EQ(s.state, usbdfu::RecoveryState::InRecovery);
    EXPECT_EQ(s.stage, usbdfu::RecoveryStage::BootRom); // not RecoveryUBoot
    EXPECT_EQ(s.usbPortPath, "1-1");

    // Nothing of ours on the bus: the foreign alt is ignored too.
    s = usbdfu::deriveRecoveryStatus(std::nullopt, alts, std::nullopt, false,
                                     "1-1");
    EXPECT_EQ(s.state, usbdfu::RecoveryState::Unknown);

    // Without an expected port (no filter, nothing probed) the alt counts.
    s = usbdfu::deriveRecoveryStatus(std::nullopt, alts, std::nullopt, false);
    EXPECT_EQ(s.stage, usbdfu::RecoveryStage::RecoveryUBoot);
}

TEST_F(UsbDfuRecoveryTest, ProbeStatus_RecoveryUBootOnOtherPortIsBootRom)
{
    fakeUsbDevice("1-2", kVid, kPid); // our HMC's BootROM is on port 1-2
    UsbDfuRecovery dut(makeConfig());
    dut.captureFn_ = cannedDfuList(kUBootDfuList); // its alts say path 1-1

    auto s = dut.probeStatus();
    EXPECT_EQ(s.state, usbdfu::RecoveryState::InRecovery);
    EXPECT_EQ(s.stage, usbdfu::RecoveryStage::BootRom);
    EXPECT_EQ(s.usbPortPath, "1-2");
}

TEST_F(UsbDfuRecoveryTest, DeriveRecoveryStatus_TruthTable)
{
    using usbdfu::RecoveryStage;
    using usbdfu::RecoveryState;
    usb_sysfs::Device bootRom{"1-1", "2245", "2700"};
    usb_sysfs::Device func{"1-1", kFuncVid, kFuncPid};
    auto uboot = usbdfu::parseDfuUtilList(kUBootDfuList);

    // BootROM only
    auto s = usbdfu::deriveRecoveryStatus(bootRom, {}, std::nullopt, false);
    EXPECT_EQ(s.state, RecoveryState::InRecovery);
    EXPECT_EQ(s.stage, RecoveryStage::BootRom);
    EXPECT_EQ(s.usbPortPath, "1-1");
    EXPECT_EQ(s.usbId, "2245:2700");

    // Recovery U-Boot (alts present, BootROM device may or may not be listed)
    s = usbdfu::deriveRecoveryStatus(std::nullopt, uboot, std::nullopt, false);
    EXPECT_EQ(s.state, RecoveryState::InRecovery);
    EXPECT_EQ(s.stage, RecoveryStage::RecoveryUBoot);
    EXPECT_EQ(s.dfuAltSettings.size(), 3u);
    EXPECT_EQ(s.usbId, "2245:2700");

    // Healthy HMC: functional identity present, no DFU device
    s = usbdfu::deriveRecoveryStatus(std::nullopt, {}, func, true);
    EXPECT_EQ(s.state, RecoveryState::NotInRecovery);
    EXPECT_EQ(s.usbId, std::string(kFuncVid) + ":" + kFuncPid);

    // Nothing on the bus, identity configured -> Unknown (dead or unplugged)
    s = usbdfu::deriveRecoveryStatus(std::nullopt, {}, std::nullopt, true);
    EXPECT_EQ(s.state, RecoveryState::Unknown);
    EXPECT_FALSE(s.usbDevicePresent);
    EXPECT_NE(s.error.find("not found"), std::string::npos);

    // Nothing on the bus, no identity configured -> Unknown, different reason
    s = usbdfu::deriveRecoveryStatus(std::nullopt, {}, std::nullopt, false);
    EXPECT_EQ(s.state, RecoveryState::Unknown);
    EXPECT_NE(s.error.find("no functional USB identity"), std::string::npos);

    // JSON shape (usbrcm style)
    auto j = s.toJson();
    EXPECT_EQ(j["Recovery Status"].get<std::string>(), "Unknown");
    EXPECT_TRUE(j.contains("USB Port Path"));
    EXPECT_TRUE(j.contains("DFU Alt Settings"));
    EXPECT_TRUE(j.contains("Error"));
}

TEST_F(UsbDfuRecoveryTest, ProbeStatus_BootRomPresent)
{
    fakeUsbDevice("1-1", kVid, kPid);
    UsbDfuRecovery dut(makeConfig());
    dut.captureFn_ = cannedDfuList("");

    auto s = dut.probeStatus();
    EXPECT_EQ(s.state, usbdfu::RecoveryState::InRecovery);
    EXPECT_EQ(s.stage, usbdfu::RecoveryStage::BootRom);
}

TEST_F(UsbDfuRecoveryTest, ProbeStatus_RecoveryUBoot)
{
    fakeUsbDevice("1-1", kVid, kPid);
    UsbDfuRecovery dut(makeConfig());
    dut.captureFn_ = cannedDfuList(kUBootDfuList);

    auto s = dut.probeStatus();
    EXPECT_EQ(s.state, usbdfu::RecoveryState::InRecovery);
    EXPECT_EQ(s.stage, usbdfu::RecoveryStage::RecoveryUBoot);
}

TEST_F(UsbDfuRecoveryTest, ProbeStatus_FunctionalIdentity)
{
    fakeUsbDevice("1-1", kFuncVid, kFuncPid);
    auto cfg = makeConfig();
    cfg.functionalUsbId = usbdfu::UsbId{kFuncVid, kFuncPid};
    UsbDfuRecovery dut(cfg);
    dut.captureFn_ = cannedDfuList("");

    EXPECT_EQ(dut.probeStatus().state, usbdfu::RecoveryState::NotInRecovery);
}

TEST_F(UsbDfuRecoveryTest, ProbeStatus_PortFilterIgnoresOtherPorts)
{
    fakeUsbDevice("1-1.3", kVid, kPid); // HMC configured on 1-1.4
    auto cfg = makeConfig();
    cfg.usbPortFilter = "1-1.4";
    UsbDfuRecovery dut(cfg);
    dut.captureFn_ = cannedDfuList("");

    EXPECT_EQ(dut.probeStatus().state, usbdfu::RecoveryState::Unknown);

    cfg.usbPortFilter = "1-1.3";
    UsbDfuRecovery dut2(cfg);
    dut2.captureFn_ = cannedDfuList("");
    EXPECT_EQ(dut2.probeStatus().state, usbdfu::RecoveryState::InRecovery);
}

TEST_F(UsbDfuRecoveryTest, ProbeStatus_DfuUtilUnavailableStillDerives)
{
    fakeUsbDevice("1-1", kVid, kPid);
    UsbDfuRecovery dut(makeConfig());
    dut.captureFn_ = [](const std::vector<std::string>&, int) {
        return std::optional<std::string>(); // could not run dfu-util
    };

    auto s = dut.probeStatus();
    EXPECT_EQ(s.state, usbdfu::RecoveryState::InRecovery); // from sysfs
    EXPECT_NE(s.error.find("dfu-util"), std::string::npos);
}

// ============================================================================
// performRecovery: status-driven policy and post-recovery verification
// ============================================================================

TEST_F(UsbDfuRecoveryTest, PerformRecovery_SkipsHealthyHmc)
{
    registerAllLines();
    fakeUsbDevice("1-1", kFuncVid, kFuncPid); // healthy HMC, no DFU device
    touchFile(tmpDir_ / "bundle.bin");
    auto fwPath = tmpDir_ / "hmc_fw.bin";
    touchFile(fwPath);

    auto cfg = makeConfig();
    cfg.forceRecovery = false;
    cfg.functionalUsbId = usbdfu::UsbId{kFuncVid, kFuncPid};
    UsbDfuRecovery dut(cfg);
    dut.captureFn_ = cannedDfuList("");
    nlohmann::json out;
    EXPECT_EQ(
        dut.performRecovery(fwPath.string(), {tmpDir_ / "bundle.bin"}, out),
        UsbDfuRecovery::Outcome::Skipped);
    EXPECT_EQ(out["Outcome"].get<std::string>(), "Skipped");
    EXPECT_EQ(out["StatusCheck"]["Recovery Status"].get<std::string>(),
              "Not in Recovery");
    // Nothing was touched
    EXPECT_FALSE(test::usbdfu_fake_gpio::lines[kRecovery].requested);
    EXPECT_FALSE(test::usbdfu_fake_gpio::lines[kSpiMux].requested);
    EXPECT_EQ(g_waitpidCallCount, 0u);
}

TEST_F(UsbDfuRecoveryTest, PerformRecovery_ForceReflashesHealthyHmc)
{
    registerAllLines();
    fakeUsbDevice("1-1", kFuncVid, kFuncPid);
    // The forced strap sequence makes the BootROM appear during the poll.
    g_onSleep = [this]() { fakeUsbDevice("1-2", kVid, kPid); };
    touchFile(tmpDir_ / "bundle.bin");
    auto fwPath = tmpDir_ / "hmc_fw.bin";
    touchFile(fwPath);

    auto cfg = makeConfig(); // forceRecovery = true
    cfg.functionalUsbId = usbdfu::UsbId{kFuncVid, kFuncPid};
    UsbDfuRecovery dut(cfg);
    dut.captureFn_ = cannedDfuList("");
    nlohmann::json out;
    EXPECT_EQ(
        dut.performRecovery(fwPath.string(), {tmpDir_ / "bundle.bin"}, out),
        UsbDfuRecovery::Outcome::Recovered);
    EXPECT_EQ(out["Steps"]["AssertRecovery"].get<std::string>(), "Successful");
}

TEST_F(UsbDfuRecoveryTest, PerformRecovery_AlreadyInBootRom_SkipsStrap)
{
    registerAllLines();
    fakeUsbDevice("1-1", kVid, kPid); // BootROM DFU already enumerated
    touchFile(tmpDir_ / "bundle.bin");
    auto fwPath = tmpDir_ / "hmc_fw.bin";
    touchFile(fwPath);

    auto cfg = makeConfig();
    cfg.forceRecovery = false;
    UsbDfuRecovery dut(cfg);
    dut.captureFn_ = cannedDfuList("");
    nlohmann::json out;
    EXPECT_EQ(
        dut.performRecovery(fwPath.string(), {tmpDir_ / "bundle.bin"}, out),
        UsbDfuRecovery::Outcome::Recovered);
    // Straps held (mux + strap driven) but no reset pulse and no wait: the
    // HMC is already in DFU and a reset would boot it out of BootROM.
    EXPECT_EQ(out["Steps"]["AssertRecovery"].get<std::string>(), "Successful");
    EXPECT_EQ(out["Steps"]["ResetPulse1"].get<std::string>(), "Skipped");
    EXPECT_EQ(out["Steps"]["DfuEnumeration"].get<std::string>(), "Skipped");
    EXPECT_EQ(out["Steps"]["PreliminaryBundle"].get<std::string>(),
              "Successful");
    // Strap asserted (held) and then released by the final deassert
    const auto& vals = test::usbdfu_fake_gpio::lines[kRecovery].setValues;
    ASSERT_EQ(vals.size(), 2u);
    EXPECT_EQ(vals[0], 1);
    EXPECT_EQ(vals[1], 0);
    EXPECT_EQ(test::usbdfu_fake_gpio::lines[kSpiMux].setValues.front(), 0);
    // Reset pulsed once only (assert -> release), by the final deassert.
    const auto& reset = test::usbdfu_fake_gpio::lines[kReset];
    EXPECT_EQ(reset.requestCount, 1u);
    EXPECT_EQ(reset.setValues.size(), 2u);
    EXPECT_EQ(g_waitpidCallCount, 3u); // bundle + flash + detach
}

TEST_F(UsbDfuRecoveryTest, PerformRecovery_RecoveryUBootReady_SkipsBundle)
{
    registerAllLines();
    fakeUsbDevice("1-1", kVid, kPid);
    touchFile(tmpDir_ / "bundle.bin");
    auto fwPath = tmpDir_ / "hmc_fw.bin";
    touchFile(fwPath);

    auto cfg = makeConfig();
    cfg.forceRecovery = false;
    UsbDfuRecovery dut(cfg);
    dut.captureFn_ = cannedDfuList(kUBootDfuList);
    nlohmann::json out;
    EXPECT_EQ(
        dut.performRecovery(fwPath.string(), {tmpDir_ / "bundle.bin"}, out),
        UsbDfuRecovery::Outcome::Recovered);
    EXPECT_EQ(out["Steps"]["AssertRecovery"].get<std::string>(), "Successful");
    EXPECT_EQ(out["Steps"]["ResetPulse1"].get<std::string>(), "Skipped");
    EXPECT_EQ(out["Steps"]["PreliminaryBundle"].get<std::string>(), "Skipped");
    EXPECT_EQ(out["Steps"]["FlashFirmware"].get<std::string>(), "Successful");
    EXPECT_EQ(g_waitpidCallCount, 2u); // flash + detach only
    // A reset here would drop recovery U-Boot back to BootROM: only the
    // final deassert may pulse it.
    EXPECT_EQ(test::usbdfu_fake_gpio::lines[kReset].requestCount, 1u);
    EXPECT_EQ(test::usbdfu_fake_gpio::lines[kReset].setValues.size(), 2u);
}

TEST_F(UsbDfuRecoveryTest, PerformRecovery_UnknownStatus_PulsesResetTwice)
{
    registerAllLines();
    touchFile(tmpDir_ / "bundle.bin");
    auto fwPath = tmpDir_ / "hmc_fw.bin";
    touchFile(fwPath);

    auto cfg = makeConfig();
    cfg.forceRecovery = false;
    UsbDfuRecovery dut(cfg);
    // Nothing on the bus at probe time (empty dfu-util -l, no sysfs device);
    // the HMC appears once the strap and reset have been driven, and
    // recovery U-Boot's alts show up from then on.
    auto calls = std::make_shared<int>(0);
    dut.captureFn_ = [calls](const std::vector<std::string>&, int) {
        return std::optional<std::string>((*calls)++ == 0 ? "" : kUBootDfuList);
    };
    g_onSleep = [this] { fakeUsbDevice("1-1", kVid, kPid); };
    nlohmann::json out;
    EXPECT_EQ(
        dut.performRecovery(fwPath.string(), {tmpDir_ / "bundle.bin"}, out),
        UsbDfuRecovery::Outcome::Recovered);
    EXPECT_EQ(out["Steps"]["ResetPulse1"].get<std::string>(), "Successful");
    EXPECT_EQ(out["Steps"]["ResetPulse2"].get<std::string>(), "Successful");
    // One pulse to enter recovery, one to boot the programmed image.
    EXPECT_EQ(test::usbdfu_fake_gpio::lines[kReset].requestCount, 2u);
    EXPECT_EQ(test::usbdfu_fake_gpio::lines[kReset].setValues.size(), 4u);
}

TEST_F(UsbDfuRecoveryTest, PerformRecovery_ReusesCallerProbe)
{
    registerAllLines();
    fakeUsbDevice("1-1", kFuncVid, kFuncPid); // healthy right now
    touchFile(tmpDir_ / "bundle.bin");
    auto fwPath = tmpDir_ / "hmc_fw.bin";
    touchFile(fwPath);

    auto cfg = makeConfig();
    cfg.forceRecovery = false;
    cfg.functionalUsbId = usbdfu::UsbId{kFuncVid, kFuncPid};
    UsbDfuRecovery dut(cfg);
    std::size_t probes = 0;
    dut.captureFn_ = [&probes](const std::vector<std::string>&, int) {
        ++probes;
        return std::optional<std::string>("");
    };
    // The caller probed earlier and saw Unknown; the sequence must trust
    // that result rather than probe again (and see a healthy HMC).
    usbdfu::RecoveryStatus earlier;
    earlier.state = usbdfu::RecoveryState::Unknown;
    g_onSleep = [this]() { fakeUsbDevice("1-2", kVid, kPid); };
    nlohmann::json out;
    EXPECT_EQ(dut.performRecovery(fwPath.string(), {tmpDir_ / "bundle.bin"},
                                  out, earlier),
              UsbDfuRecovery::Outcome::Recovered);
    EXPECT_EQ(out["StatusCheck"]["Recovery Status"].get<std::string>(),
              "Unknown");
    EXPECT_EQ(probes, 0u); // no second dfu-util -l from the status probe
}

TEST_F(UsbDfuRecoveryTest, PerformRecovery_ProbeWithoutDfuUtilIsInconclusive)
{
    registerAllLines();
    fakeUsbDevice("1-1", kVid, kPid);
    touchFile(tmpDir_ / "bundle.bin");
    auto fwPath = tmpDir_ / "hmc_fw.bin";
    touchFile(fwPath);

    auto cfg = makeConfig();
    cfg.forceRecovery = false;
    UsbDfuRecovery dut(cfg);
    dut.captureFn_ = [](const std::vector<std::string>&, int) {
        return std::optional<std::string>(); // dfu-util -l not runnable
    };
    nlohmann::json out;
    EXPECT_EQ(
        dut.performRecovery(fwPath.string(), {tmpDir_ / "bundle.bin"}, out),
        UsbDfuRecovery::Outcome::Recovered);
    EXPECT_EQ(out["Steps"]["StatusCheck"].get<std::string>(), "Inconclusive");
    EXPECT_NE(out["StatusCheck"]["Error"].get<std::string>().find("dfu-util"),
              std::string::npos);
}

TEST_F(UsbDfuRecoveryTest, WaitForDfuEnumeration_HonorsPortFilter)
{
    fakeUsbDevice("1-1.3", kVid, kPid); // a DFU device, but on another port
    auto cfg = makeConfig();
    cfg.usbPortFilter = "1-1.4";
    UsbDfuRecovery dut(cfg);
    nlohmann::json out;
    EXPECT_FALSE(dut.waitForDfuEnumeration(out));
    EXPECT_EQ(out["ErrorCode"].get<uint8_t>(), kDfuEnumerationFailed);

    cfg.usbPortFilter = "1-1.3";
    UsbDfuRecovery dut2(cfg);
    EXPECT_TRUE(dut2.waitForDfuEnumeration(out));
}

TEST_F(UsbDfuRecoveryTest, PerformRecovery_UnknownStatus_Forces)
{
    registerAllLines();
    // Nothing on the bus at probe time; the BootROM appears once the strap
    // sequence runs (hook fires on the strap-settle sleep).
    g_onSleep = [this]() { fakeUsbDevice("1-1", kVid, kPid); };
    touchFile(tmpDir_ / "bundle.bin");
    auto fwPath = tmpDir_ / "hmc_fw.bin";
    touchFile(fwPath);

    auto cfg = makeConfig();
    cfg.forceRecovery = false;
    UsbDfuRecovery dut(cfg);
    dut.captureFn_ = cannedDfuList("");
    nlohmann::json out;
    EXPECT_EQ(
        dut.performRecovery(fwPath.string(), {tmpDir_ / "bundle.bin"}, out),
        UsbDfuRecovery::Outcome::Recovered);
    EXPECT_EQ(out["StatusCheck"]["Recovery Status"].get<std::string>(),
              "Unknown");
    EXPECT_EQ(out["Steps"]["AssertRecovery"].get<std::string>(), "Successful");
    EXPECT_EQ(test::usbdfu_fake_gpio::lines[kRecovery].setValues.front(), 1);
}

TEST_F(UsbDfuRecoveryTest, PerformRecovery_VerifyFailsWhenDfuDeviceStays)
{
    registerAllLines();
    fakeUsbDevice("1-1", kVid, kPid);
    touchFile(tmpDir_ / "bundle.bin");
    auto fwPath = tmpDir_ / "hmc_fw.bin";
    touchFile(fwPath);

    auto cfg = makeConfig();
    cfg.forceRecovery = false;
    cfg.verifyAfterRecovery = true;
    UsbDfuRecovery dut(cfg);
    dut.captureFn_ = cannedDfuList("");
    nlohmann::json out;
    EXPECT_EQ(
        dut.performRecovery(fwPath.string(), {tmpDir_ / "bundle.bin"}, out),
        UsbDfuRecovery::Outcome::Failed);
    EXPECT_EQ(out["Steps"]["DeassertRecovery"].get<std::string>(),
              "Successful");
    EXPECT_EQ(out["Steps"]["Verify"].get<std::string>(), "Failed");
    EXPECT_EQ(out["ErrorCode"].get<uint8_t>(), kRecoveryVerificationFailed);
}

TEST_F(UsbDfuRecoveryTest, PerformRecovery_VerifyPassesWhenDfuDeviceLeaves)
{
    registerAllLines();
    fakeUsbDevice("1-1", kVid, kPid);
    // The device disappears "while" the tool waits (first intercepted sleep
    // is the strap-settle of the final deassert, after the flash).
    g_onSleep = [this]() { std::filesystem::remove_all(sysfsRoot_ / "1-1"); };
    touchFile(tmpDir_ / "bundle.bin");
    auto fwPath = tmpDir_ / "hmc_fw.bin";
    touchFile(fwPath);

    auto cfg = makeConfig();
    cfg.forceRecovery = false;
    cfg.verifyAfterRecovery = true;
    UsbDfuRecovery dut(cfg);
    dut.captureFn_ = cannedDfuList("");
    nlohmann::json out;
    EXPECT_EQ(
        dut.performRecovery(fwPath.string(), {tmpDir_ / "bundle.bin"}, out),
        UsbDfuRecovery::Outcome::Recovered);
    EXPECT_EQ(out["Steps"]["Verify"].get<std::string>(), "Successful");
    EXPECT_EQ(out["Outcome"].get<std::string>(), "Recovered");
}

TEST_F(UsbDfuRecoveryTest, WaitForRecoveryExit_TimesOut)
{
    fakeUsbDevice("1-1", kVid, kPid);
    UsbDfuRecovery dut(makeConfig());
    nlohmann::json out;
    EXPECT_FALSE(dut.waitForRecoveryExit(out));
    EXPECT_FALSE(out["DfuDeviceGone"].get<bool>());
    EXPECT_EQ(out["ErrorCode"].get<uint8_t>(), kRecoveryVerificationFailed);
}
