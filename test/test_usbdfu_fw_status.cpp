// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.

// fw-status HMC force recovery manager, its config and USBDfuResource

// Before gmock: generated error types collide with its FAIL() macro
#include "../fw-status/force_recovery/usbdfu_recovery_manager.hpp"
#include "../fw-status/usb_dfu_resource.hpp"
#include "gpiod.hpp" // fake, resolved via usbdfu_fakes/

#include <systemd/sd-event.h>
#include <unistd.h>

#include <sdbusplus/test/sdbus_mock.hpp>

#include <cerrno>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

#include "gtest/gtest.h"

namespace test::fw_status_fake_base
{
extern std::vector<std::string> committedEvents;
} // namespace test::fw_status_fake_base

namespace
{

using nvidia::recovery::UsbDfuFwStatusConfig;
using ::testing::_;
using ::testing::NiceMock;
using ::testing::Return;
using Health = HealthServer::HealthType;
using State = OperationalStatusServer::StateType;

namespace fakeEvents = test::fw_status_fake_base;
namespace fakeGpio = test::usbdfu_fake_gpio;

std::map<std::string, std::string> fullRecord()
{
    return {
        {"RecoveryGpioName", "HMC_RECOVERY_R-O"},
        {"RecoveryGpioPolarity", "ActiveHigh"},
        {"ResetGpioName", "HMC_RST_R_L-O"},
        {"ResetGpioPolarity", "ActiveLow"},
        {"SpiMuxGpioName", "HMC_SPI_MUX_R_SEL-O"},
        {"FunctionalUsbId", "0525:A4A2"},
        {"UsbPort", "1-1"},
        {"Name", "FW_HMC_0"},
    };
}

TEST(UsbDfuFwStatusConfigTest, ValidRecord)
{
    UsbDfuFwStatusConfig cfg;
    EXPECT_FALSE(
        nvidia::recovery::parseUsbDfuFwStatusConfig(fullRecord(), cfg));
    EXPECT_EQ(cfg.forceRecoveryChassisObject, "Chassis_0");
    EXPECT_EQ(cfg.recoverySoftwareId, "FW_RECOVERY_HGX_FW_BMC_0");
    EXPECT_EQ(cfg.recovery.recoveryGpioName, "HMC_RECOVERY_R-O");
    EXPECT_FALSE(cfg.recovery.recoveryActiveLow);
    EXPECT_TRUE(cfg.recovery.resetActiveLow);
    ASSERT_TRUE(cfg.recovery.functionalUsbId.has_value());
    EXPECT_EQ(cfg.recovery.functionalUsbId->str(), "0525:a4a2");
    EXPECT_EQ(cfg.recovery.usbPortFilter, "1-1");

    // FunctionalUsbId may be absent; only FW_HMC_0 gets the Chassis_0 action
    auto props = fullRecord();
    props.erase("FunctionalUsbId");
    props["Name"] = "FW_HMC_1";
    UsbDfuFwStatusConfig opt;
    EXPECT_FALSE(nvidia::recovery::parseUsbDfuFwStatusConfig(props, opt));
    EXPECT_TRUE(opt.forceRecoveryChassisObject.empty());
    EXPECT_EQ(opt.recoverySoftwareId, "FW_RECOVERY_HGX_FW_BMC_1");
    EXPECT_FALSE(opt.recovery.functionalUsbId.has_value());
}

TEST(UsbDfuFwStatusConfigTest, InvalidValuesRejectEntry)
{
    const std::vector<std::pair<std::string, std::string>> bad = {
        {"RecoveryGpioPolarity", "High"},
        {"ResetGpioPolarity", "activelow"},
        {"FunctionalUsbId", "0525"},
        {"Name", "HMC_0"},
        {"Name", "FW_HMC_"},
        {"Name", "FW_HMC_0/1"},
    };
    for (const auto& [key, value] : bad)
    {
        auto props = fullRecord();
        props[key] = value;
        UsbDfuFwStatusConfig cfg;
        auto err = nvidia::recovery::parseUsbDfuFwStatusConfig(props, cfg);
        ASSERT_TRUE(err.has_value()) << key;
        EXPECT_NE(err->find(key), std::string::npos) << *err;
    }
}

/** Fake sysfs tree for usb_sysfs::findDevice. */
class SysfsTest : public ::testing::Test
{
  protected:
    NiceMock<sdbusplus::SdBusMock> mock;
    sdbusplus::bus_t bus = sdbusplus::get_mocked_new(&mock);
    std::filesystem::path root = std::filesystem::temp_directory_path() /
                                 ("usbdfu_fw_" + std::to_string(::getpid()));

    void SetUp() override
    {
        fakeEvents::committedEvents.clear();
        fakeGpio::reset();
        std::filesystem::remove_all(root);
        std::filesystem::create_directories(root);
    }

    void TearDown() override
    {
        std::filesystem::remove_all(root);
    }

    void plug(const std::string& port, const std::string& vid,
              const std::string& pid)
    {
        std::filesystem::remove_all(root / port);
        std::filesystem::create_directories(root / port);
        std::ofstream(root / port / "idVendor") << vid << "\n";
        std::ofstream(root / port / "idProduct") << pid << "\n";
    }

    void unplug(const std::string& port)
    {
        std::filesystem::remove_all(root / port);
    }

    UsbDfuRecovery::Config config(const std::string& port = "1-1")
    {
        UsbDfuFwStatusConfig cfg;
        EXPECT_FALSE(
            nvidia::recovery::parseUsbDfuFwStatusConfig(fullRecord(), cfg));
        cfg.recovery.usbSysfsRoot = root.string();
        cfg.recovery.usbPortFilter = port;
        return cfg.recovery;
    }
};

class UsbDfuManagerTest : public SysfsTest
{
  protected:
    int refreshes = 0;

    std::unique_ptr<nvidia::recovery::USBDFURecoveryManager> make()
    {
        auto mgr = std::make_unique<nvidia::recovery::USBDFURecoveryManager>(
            bus, "Chassis_0", "/xyz/openbmc_project/recovery/hmc/Chassis_0",
            config());
        mgr->setRecoveryCompleteCallback([this]() { ++refreshes; });
        return mgr;
    }

    // ListUnitsByPatterns returns no worker units
    void noWorker()
    {
        EXPECT_CALL(mock, sd_bus_call(_, _, _, _, _)).WillOnce(Return(0));
        ON_CALL(mock, sd_bus_message_at_end(_, _)).WillByDefault(Return(1));
    }
};

TEST_F(UsbDfuManagerTest, UnknownWorkerStateIsRejectedWithoutGpio)
{
    auto mgr = make();
    EXPECT_CALL(mock, sd_bus_call(_, _, _, _, _)).WillOnce(Return(-EIO));
    EXPECT_THROW(mgr->setRecoveryMode(), sdbusplus::exception_t);
    EXPECT_TRUE(fakeGpio::lines.empty());
    EXPECT_EQ(refreshes, 0);
}

TEST_F(UsbDfuManagerTest, RunningWorkerIsRejectedWithoutGpio)
{
    auto mgr = make();
    // ListUnitsByPatterns returns one unit with empty fields
    EXPECT_CALL(mock, sd_bus_call(_, _, _, _, _)).WillOnce(Return(0));
    EXPECT_CALL(mock, sd_bus_message_at_end(_, _))
        .WillOnce(Return(0))
        .WillRepeatedly(Return(1));
    ON_CALL(mock, sd_bus_message_read_basic(_, _, _))
        .WillByDefault([](sd_bus_message*, char type, void* p) {
            if (type == 'u')
            {
                *static_cast<uint32_t*>(p) = 0;
            }
            else
            {
                *static_cast<const char**>(p) = "";
            }
            return 0;
        });
    EXPECT_THROW(
        mgr->setRecoveryMode(),
        sdbusplus::xyz::openbmc_project::Common::Error::InternalFailure);
    EXPECT_TRUE(fakeGpio::lines.empty());
    EXPECT_EQ(refreshes, 0);
}

TEST_F(UsbDfuManagerTest, AlreadyInDfuSucceedsWithoutGpio)
{
    plug("1-1", "2245", "2700");
    auto mgr = make();
    noWorker();
    EXPECT_NO_THROW(mgr->setRecoveryMode());
    EXPECT_TRUE(fakeGpio::lines.empty());
    EXPECT_EQ(refreshes, 1);
}

TEST_F(UsbDfuManagerTest, SequenceFailureIsInternalFailure)
{
    fakeGpio::lines["HMC_RECOVERY_R-O"].present = false;
    auto mgr = make();
    noWorker();
    EXPECT_THROW(mgr->setRecoveryMode(), sdbusplus::exception_t);
    EXPECT_EQ(refreshes, 0);
}

class UsbDfuResourceTest : public SysfsTest
{
  protected:
    std::optional<bool> recoveryActive = false;

    std::unique_ptr<USBDfuResource> make(const std::string& port = "1-1")
    {
        return std::make_unique<USBDfuResource>(
            bus, "FW_RECOVERY_HGX_FW_BMC_0", config(port),
            [this]() { return recoveryActive; });
    }

    static void expect(USBDfuResource& r, Health health, State state)
    {
        EXPECT_EQ(r.health(), health);
        EXPECT_EQ(r.state(), state);
    }

    static void expectRemoved(USBDfuResource& r)
    {
        EXPECT_THROW(r.health(), std::runtime_error);
    }
};

TEST_F(UsbDfuResourceTest, Lifecycle)
{
    plug("1-2", "2245", "2700"); // other port: ignored
    auto r = make("1-1");
    EXPECT_EQ(r->getObjectPath(),
              "/xyz/openbmc_project/software/FW_RECOVERY_HGX_FW_BMC_0");
    r->updateHealth();
    expect(*r, Health::Critical, State::UnavailableOffline);

    // A worker with no device is in recovery, then unavailable again
    recoveryActive = true;
    r->updateHealth();
    expect(*r, Health::Critical, State::StandbyOffline);
    recoveryActive = false;
    r->updateHealth();
    expect(*r, Health::Critical, State::UnavailableOffline);

    plug("1-1", "0525", "a4a2");
    r->updateHealth();
    expectRemoved(*r);

    // A functional HMC stays healthy whatever the worker state: a worker
    // skips it, so a running one is for another HMC
    recoveryActive = true;
    r->updateHealth();
    expectRemoved(*r);
    recoveryActive = std::nullopt;
    r->updateHealth();
    expectRemoved(*r);

    // Unknown worker state keeps the last result
    recoveryActive = true;
    unplug("1-1");
    r->updateHealth();
    expect(*r, Health::Critical, State::StandbyOffline);
    recoveryActive = std::nullopt;
    r->updateHealth();
    expect(*r, Health::Critical, State::StandbyOffline);
    recoveryActive = false;

    unplug("1-1");
    r->updateHealth();
    expect(*r, Health::Critical, State::UnavailableOffline);

    plug("1-1", "2245", "2700");
    r->updateHealth();
    r->updateHealth();
    expect(*r, Health::Critical, State::StandbyOffline);
    // Worker runs log nothing; the DFU entry logs once
    ASSERT_EQ(fakeEvents::committedEvents.size(), 1u);
    EXPECT_EQ(fakeEvents::committedEvents[0], "FW_RECOVERY_HGX_FW_BMC_0");
}

TEST_F(UsbDfuResourceTest, WorkerUnitStateChangeRefreshesHealth)
{
    sd_bus_message_handler_t onSignal = nullptr;
    void* userdata = nullptr;
    EXPECT_CALL(mock, sd_bus_add_match(_, _, _, _, _))
        .WillOnce([&](sd_bus*, sd_bus_slot**, const char*,
                      sd_bus_message_handler_t cb, void* data) {
            onSignal = cb;
            userdata = data;
            return 0;
        });
    auto r = make();
    r->updateHealth();
    expect(*r, Health::Critical, State::UnavailableOffline);
    ASSERT_NE(onSignal, nullptr);

    auto signalBus = sdbusplus::bus::new_default();
    auto send = [&](const char* path) {
        auto msg = signalBus.new_signal(path, "org.freedesktop.DBus.Properties",
                                        "PropertiesChanged");
        auto* raw = msg.release();
        ASSERT_GE(sd_bus_message_seal(raw, 0, 0), 0);
        onSignal(raw, userdata, nullptr);
        sd_bus_message_unref(raw);
    };

    // Worker turns activating: other units are ignored, the worker's refreshes
    recoveryActive = true;
    send("/org/freedesktop/systemd1/unit/nsmd_2eservice");
    expect(*r, Health::Critical, State::UnavailableOffline);
    send("/org/freedesktop/systemd1/unit/"
         "usb_2ddfu_2drecovery_40HGX_5fFW_5fBMC_5f0_2eservice");
    expect(*r, Health::Critical, State::StandbyOffline);
}

TEST_F(UsbDfuResourceTest, EventDeferredWhileWorkerRuns)
{
    plug("1-1", "2245", "2700");
    recoveryActive = true;
    auto r = make();
    r->updateHealth();
    expect(*r, Health::Critical, State::StandbyOffline);
    EXPECT_TRUE(fakeEvents::committedEvents.empty());

    // Worker gone, HMC still in DFU
    recoveryActive = false;
    r->updateHealth();
    r->updateHealth();
    ASSERT_EQ(fakeEvents::committedEvents.size(), 1u);
}

TEST_F(UsbDfuResourceTest, UnknownWorkerStateLogsNoEvent)
{
    plug("1-1", "2245", "2700");
    recoveryActive = std::nullopt;
    auto r = make();
    r->updateHealth();
    expect(*r, Health::Critical, State::StandbyOffline);
    EXPECT_TRUE(fakeEvents::committedEvents.empty());

    recoveryActive = false;
    r->updateHealth();
    ASSERT_EQ(fakeEvents::committedEvents.size(), 1u);

    // Losing the worker state again does not log a second event
    recoveryActive = std::nullopt;
    r->updateHealth();
    recoveryActive = false;
    r->updateHealth();
    EXPECT_EQ(fakeEvents::committedEvents.size(), 1u);
}

TEST_F(UsbDfuResourceTest, MissingFunctionalUsbIdIsRejected)
{
    auto cfg = config();
    cfg.functionalUsbId.reset();
    EXPECT_THROW(USBDfuResource(bus, "FW_RECOVERY_HGX_FW_BMC_0", cfg,
                                []() { return std::optional<bool>(false); }),
                 std::invalid_argument);
}

TEST_F(UsbDfuResourceTest, ChassisOffIsWarningWhenPowerGated)
{
    auto r = make();
    r->setConnectedToChassis(true);
    r->setChassisPowerState("xyz.openbmc_project.State.Chassis.PowerState.Off");
    r->updateHealth();
    expect(*r, Health::Warning, State::UnavailableOffline);
}

TEST_F(UsbDfuResourceTest, PowerOnSettlingDefersUpdate)
{
    auto r = make();
    r->setConnectedToChassis(true);
    r->setChassisPowerState("xyz.openbmc_project.State.Chassis.PowerState.On");
    r->setPowerOnSettling(true);
    plug("1-1", "2245", "2700");
    r->updateHealth();
    EXPECT_TRUE(fakeEvents::committedEvents.empty());

    r->setPowerOnSettling(false);
    r->updateHealth();
    expect(*r, Health::Critical, State::StandbyOffline);
}

// Runs the default event loop, where the lookup retry timer lives
void runEvents(std::chrono::milliseconds duration)
{
    sd_event* event = nullptr;
    ASSERT_GE(sd_event_default(&event), 0);
    const auto end = std::chrono::steady_clock::now() + duration;
    while (std::chrono::steady_clock::now() < end)
    {
        sd_event_run(event, 100'000);
    }
    sd_event_unref(event);
}

TEST_F(UsbDfuResourceTest, FailedLookupAfterRemovalIsRetried)
{
    plug("1-1", "0525", "a4a2");
    auto r = make();
    r->updateHealth();
    expectRemoved(*r);

    // Lookup fails on removal; systemd recovers with no further signal
    unplug("1-1");
    recoveryActive = std::nullopt;
    r->updateHealth();
    expectRemoved(*r);
    recoveryActive = false;
    runEvents(std::chrono::milliseconds(2500));
    expect(*r, Health::Critical, State::UnavailableOffline);
}

TEST_F(UsbDfuResourceTest, LookupRetriesAreBounded)
{
    int lookups = 0;
    auto r = std::make_unique<USBDfuResource>(bus, "FW_RECOVERY_HGX_FW_BMC_0",
                                              config("1-1"), [&lookups]() {
                                                  ++lookups;
                                                  return std::optional<bool>();
                                              });
    r->updateHealth();
    runEvents(std::chrono::milliseconds(12500));
    EXPECT_EQ(lookups, 6); // first lookup plus five retries
}

} // namespace
