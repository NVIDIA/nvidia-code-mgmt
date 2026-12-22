// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.

// fw-status HMC force recovery manager and its config

// Before gmock: generated error types collide with its FAIL() macro
#include "../fw-status/force_recovery/usbdfu_recovery_manager.hpp"
#include "gpiod.hpp" // fake, resolved via usbdfu_fakes/

#include <unistd.h>

#include <sdbusplus/test/sdbus_mock.hpp>

#include <cerrno>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#include "gtest/gtest.h"

namespace
{

using nvidia::recovery::UsbDfuFwStatusConfig;
using ::testing::_;
using ::testing::NiceMock;
using ::testing::Return;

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

} // namespace
