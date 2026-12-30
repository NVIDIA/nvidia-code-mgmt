/*
 * SPDX-FileCopyrightText: Copyright (c) 2022-2024 NVIDIA CORPORATION &
 * AFFILIATES. All rights reserved. SPDX-License-Identifier: Apache-2.0
 */

#include "config.h"

#include <sdbusplus/test/sdbus_mock.hpp>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#undef FAIL

#include "../src/base_item_updater.hpp"
#include "../src/debug_token_erase.hpp"
#include "../src/debug_token_install.hpp"

#include <unistd.h>

#include <array>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

using ::testing::_;
using ::testing::AnyNumber;
using ::testing::NiceMock;
using ::testing::Sequence;
using ::testing::StrEq;
using namespace nvidia::software::updater;

namespace
{

using DbusVariant = std::variant<std::string, bool, uint8_t, uint16_t, int16_t,
                                 uint32_t, int32_t, uint64_t, int64_t, double>;

class ScopedTempDir
{
  public:
    ScopedTempDir()
    {
        std::array<char, 64> templ{};
        std::snprintf(templ.data(), templ.size(), "/tmp/updaterXXXXXX");
        char* created = mkdtemp(templ.data());
        if (created == nullptr)
        {
            throw std::runtime_error("Failed to create temporary directory");
        }
        dir = created;
    }

    ~ScopedTempDir()
    {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    std::filesystem::path path() const
    {
        return dir;
    }

  private:
    std::filesystem::path dir;
};

void writeFile(const std::filesystem::path& path, const std::string& content)
{
    std::filesystem::create_directories(path.parent_path());
    std::ofstream output(path);
    output << content;
}

struct OwnedMessage
{
    sdbusplus::message::message msg;
};

template <typename... Args>
OwnedMessage makeSignalMessage(sdbusplus::bus_t& bus, const char* path,
                               Args&&... args)
{
    OwnedMessage owned;
    auto raw = bus.new_signal(path, "a.b", "TestSignal");
    auto* rawMsg = raw.release();
    owned.msg = sdbusplus::message::message(rawMsg, std::false_type{});
    owned.msg.append(std::forward<Args>(args)...);
    sd_bus_message_seal(rawMsg, 0, 0);
    sd_bus_message_rewind(rawMsg, true);
    return owned;
}

class ProcessCaptureUpdater : public BaseItemUpdater
{
  public:
    ProcessCaptureUpdater(sdbusplus::bus_t& bus,
                          const std::string& supportedDevices =
                              "NVIDIA:Model-A:uuid-1|NVIDIA:Model-B:uuid-2") :
        BaseItemUpdater(bus, supportedDevices, ITEM_IFACE, "Updater", "bus",
                        "svc@.service", false, "inventory.bus")
    {}

    using BaseItemUpdater::readExistingFirmWare;

    std::vector<std::string> inventoryPaths;
    std::vector<std::string> readDeviceCalls;

    std::vector<std::string> getItemUpdaterInventoryPaths() override
    {
        return inventoryPaths;
    }

    std::string getVersion(const std::string&) const override
    {
        return "Version123";
    }

    std::string getManufacturer(const std::string&) const override
    {
        return "NVIDIA";
    }

    std::string getModel(const std::string&) const override
    {
        return "Model-A";
    }

    std::string getServiceArgs(const std::string&, const std::string&,
                               const std::string&,
                               const TargetFilter&) const override
    {
        return "args";
    }

    void readDeviceDetails(std::string& path) override
    {
        readDeviceCalls.push_back(path);
    }
};

class TestableItemUpdater : public BaseItemUpdater
{
  public:
    TestableItemUpdater(sdbusplus::bus_t& bus) :
        BaseItemUpdater(bus, "NVIDIA:Model-A:uuid-1", ITEM_IFACE, "Updater",
                        "bus", "svc@.service", false, "inventory.bus")
    {}

    using BaseItemUpdater::applyTargetFilters;
    using BaseItemUpdater::cleanupImageUploadDir;
    using BaseItemUpdater::clearStagedImages;
    using BaseItemUpdater::createSoftwareObject;
    using BaseItemUpdater::getBusName;
    using BaseItemUpdater::getDbusService;
    using BaseItemUpdater::getIdProperty;
    using BaseItemUpdater::getServiceName;
    using BaseItemUpdater::getTimeout;
    using BaseItemUpdater::getUpdateServiceWithArgs;
    using BaseItemUpdater::getUUID;
    using BaseItemUpdater::insertToUUIDMap;
    using BaseItemUpdater::inventoryObjectStatusMap;
    using BaseItemUpdater::needVerify;
    using BaseItemUpdater::newDeviceAdded;
    using BaseItemUpdater::onInventoryChanged;
    using BaseItemUpdater::onInventoryChangedMsg;
    using BaseItemUpdater::pathIsValidDevice;
    using BaseItemUpdater::updateAllTogether;
    using BaseItemUpdater::updaterTypes;
    using BaseItemUpdater::validateTarget;
    using BaseItemUpdater::versions;

    std::string versionForPath{"Version123"};
    std::string manufacturerForPath{"NVIDIA"};
    std::string modelForPath{"Model-A"};
    std::string idToReturn{"Version123"};
    std::vector<std::string> inventoryPaths;
    std::vector<std::string> readDeviceCalls;
    bool inventorySupportedValue = true;
    bool pathValidValue = true;
    bool forceEmptyValidatedTarget = false;

    std::vector<std::string> getItemUpdaterInventoryPaths() override
    {
        return inventoryPaths;
    }

    std::string getVersion(const std::string&) const override
    {
        return versionForPath;
    }

    std::string getManufacturer(const std::string&) const override
    {
        return manufacturerForPath;
    }

    std::string getModel(const std::string&) const override
    {
        return modelForPath;
    }

    std::string getServiceArgs(const std::string&, const std::string&,
                               const std::string&,
                               const TargetFilter&) const override
    {
        return "args";
    }

    std::string getIdProperty(const std::string&) override
    {
        return idToReturn;
    }

    bool inventorySupported() override
    {
        return inventorySupportedValue;
    }

    bool pathIsValidDevice(std::string& p) override
    {
        readDeviceCalls.push_back("validate:" + p);
        return pathValidValue;
    }

    std::string validateTarget(const sdbusplus::object_path& target) override
    {
        if (forceEmptyValidatedTarget)
        {
            return {};
        }
        return BaseItemUpdater::validateTarget(target);
    }

    void readDeviceDetails(std::string& path) override
    {
        readDeviceCalls.push_back(path);
    }

    std::size_t versionCount() const
    {
        return versions.size();
    }
};

class RecoveryTestableItemUpdater : public TestableItemUpdater
{
  public:
    using TestableItemUpdater::TestableItemUpdater;

    bool isRecovery() const override
    {
        return true;
    }
};

class FilteringItemUpdater : public BaseItemUpdater
{
  public:
    FilteringItemUpdater(sdbusplus::bus_t& bus,
                         const std::string& service = "svc@.service") :
        BaseItemUpdater(bus, "NVIDIA:Model-A:uuid-1", ITEM_IFACE, "Updater",
                        "bus", service, false, "inventory.bus")
    {}

    using BaseItemUpdater::getItemUpdaterInventoryPaths;
    using BaseItemUpdater::getUpdateServiceWithArgs;

    bool pathValidValue = true;

    std::string getVersion(const std::string&) const override
    {
        return "Version123";
    }

    std::string getManufacturer(const std::string&) const override
    {
        return "NVIDIA";
    }

    std::string getModel(const std::string&) const override
    {
        return "Model-A";
    }

    std::string getServiceArgs(const std::string&, const std::string&,
                               const std::string&,
                               const TargetFilter&) const override
    {
        return "args";
    }

    bool pathIsValidDevice(std::string& path) override
    {
        (void)path;
        return pathValidValue;
    }
};

class NoUuidUpdater : public BaseItemUpdater
{
  public:
    NoUuidUpdater(sdbusplus::bus_t& bus) :
        BaseItemUpdater(bus, "", ITEM_IFACE, "Updater", "bus", "svc@.service",
                        false, "inventory.bus")
    {}

    std::vector<std::string> getItemUpdaterInventoryPaths() override
    {
        return {};
    }

    std::string getVersion(const std::string&) const override
    {
        return "Version123";
    }

    std::string getManufacturer(const std::string&) const override
    {
        return "NVIDIA";
    }

    std::string getModel(const std::string&) const override
    {
        return "Model-A";
    }

    std::string getServiceArgs(const std::string&, const std::string&,
                               const std::string&,
                               const TargetFilter&) const override
    {
        return "args";
    }
};

class BaseUpdaterControllerTest : public testing::Test
{
  protected:
    NiceMock<sdbusplus::SdBusMock> sdbusMock;
    sdbusplus::bus_t bus = sdbusplus::get_mocked_new(&sdbusMock);

    // UpdaterType is exported and announced at objPath before the Version.
    void expectUpdaterTypeExported(const std::string& objPath)
    {
        EXPECT_CALL(sdbusMock, sd_bus_add_object_vtable(_, _, _, _, _, _))
            .Times(AnyNumber());
        EXPECT_CALL(sdbusMock, sd_bus_emit_object_added(_, _))
            .Times(AnyNumber());
        Sequence seq;
        EXPECT_CALL(sdbusMock,
                    sd_bus_add_object_vtable(_, _, StrEq(objPath),
                                             StrEq("com.nvidia.Software."
                                                   "UpdaterType"),
                                             _, _))
            .InSequence(seq)
            .RetiresOnSaturation();
        EXPECT_CALL(sdbusMock, sd_bus_emit_object_added(_, StrEq(objPath)))
            .InSequence(seq)
            .RetiresOnSaturation();
        EXPECT_CALL(sdbusMock,
                    sd_bus_add_object_vtable(
                        _, _, StrEq(objPath),
                        StrEq("xyz.openbmc_project.Common.UUID"), _, _))
            .InSequence(seq)
            .RetiresOnSaturation();
    }
};

} // namespace

TEST_F(BaseUpdaterControllerTest, BaseItemUpdaterAccessorHelpersExposeDefaults)
{
    TestableItemUpdater updater(bus);

    EXPECT_EQ(updater.getName(), "Updater");
    EXPECT_EQ(updater.getImageUploadDir(),
              std::string(IMG_UPLOAD_DIR_BASE) + "Updater/");
    EXPECT_EQ(updater.getBusName(), "bus");
    EXPECT_EQ(updater.getServiceName(), "svc@.service");
    EXPECT_FALSE(updater.updateAllTogether());
    EXPECT_EQ(updater.getTimeout(), NON_PLDM_DEFAULT_TIMEOUT);
    EXPECT_TRUE(updater.inventorySupported());
    EXPECT_FALSE(updater.needVerify());
    std::string devicePath = "/xyz/device";
    EXPECT_TRUE(updater.pathIsValidDevice(devicePath));
    EXPECT_EQ(updater.validateTarget(sdbusplus::object_path(
                  "/xyz/openbmc_project/inventory/gpu0")),
              "gpu0");
    EXPECT_EQ(updater.getIdProperty("ignored"), "Version123");
    EXPECT_EQ(updater.getUpdateServiceWithArgs(
                  "/xyz/openbmc_project/inventory/gpu0", "/tmp/image.bin",
                  "1.2.3", {TargetFilterType::UpdateAll, {}}),
              "svc@args.service");
    EXPECT_EQ(updater.getUUID("Model-A", "NVIDIA"), "uuid-1");
    EXPECT_EQ(updater.getUUID("Model-A", "Other"), "uuid-1");
    EXPECT_EQ(updater.getUUID("Missing", "Missing"), "uuid-1");

    updater.insertToUUIDMap("uuid-9", "Model-Z", "ACME");
    EXPECT_EQ(updater.getUUID("Model-Z", "ACME"), "uuid-9");
}

TEST_F(BaseUpdaterControllerTest, ReadExistingFirmwareVisitsKnownInventoryPaths)
{
    ProcessCaptureUpdater updater(bus);
    updater.inventoryPaths = {"/xyz/openbmc_project/inventory/gpu0",
                              "/xyz/openbmc_project/inventory/gpu1"};

    updater.readExistingFirmWare();
    ASSERT_EQ(updater.readDeviceCalls.size(), 2u);
    EXPECT_EQ(updater.readDeviceCalls[0],
              "/xyz/openbmc_project/inventory/gpu0");
    EXPECT_EQ(updater.readDeviceCalls[1],
              "/xyz/openbmc_project/inventory/gpu1");
}

TEST_F(BaseUpdaterControllerTest, CreateSoftwareObjectAddsVersion)
{
    TestableItemUpdater updater(bus);

    updater.createSoftwareObject("/xyz/openbmc_project/inventory/gpu0",
                                 "Version123");
    EXPECT_EQ(updater.versionCount(), 1u);
    ASSERT_TRUE(updater.versions.contains("Version123"));
    EXPECT_EQ(updater.versions.at("Version123")->timeout(),
              NON_PLDM_DEFAULT_TIMEOUT);
}

TEST_F(BaseUpdaterControllerTest, CreateSoftwareObjectPublishesUpdaterType)
{
    TestableItemUpdater updater(bus);
    const std::string objPath = std::string(SOFTWARE_OBJPATH) + "/Version123";
    expectUpdaterTypeExported(objPath);

    updater.createSoftwareObject("/xyz/openbmc_project/inventory/gpu0",
                                 "Version123");
    ASSERT_TRUE(updater.updaterTypes.contains(objPath));
    EXPECT_EQ(updater.updaterTypes.at(objPath)->type(),
              ItemUpdaterType::Types::Standard);
}

TEST_F(BaseUpdaterControllerTest, RecoveryUpdaterPublishesRecoveryType)
{
    RecoveryTestableItemUpdater updater(bus);
    const std::string objPath = std::string(SOFTWARE_OBJPATH) + "/Version123";
    expectUpdaterTypeExported(objPath);

    updater.createSoftwareObject("/xyz/openbmc_project/inventory/gpu0",
                                 "Version123");
    ASSERT_TRUE(updater.updaterTypes.contains(objPath));
    EXPECT_EQ(updater.updaterTypes.at(objPath)->type(),
              ItemUpdaterType::Types::Recovery);
}

TEST_F(BaseUpdaterControllerTest, UpdaterTypeOutlivesVersionReplacement)
{
    RecoveryTestableItemUpdater updater(bus);
    const std::string objPath = std::string(SOFTWARE_OBJPATH) + "/Version123";

    updater.createSoftwareObject("/xyz/openbmc_project/inventory/gpu0",
                                 "Version123");
    const auto* published = updater.updaterTypes.at(objPath).get();

    // SMCU erases its Version and creates it again at the same path.
    updater.versions.erase("Version123");
    updater.createSoftwareObject("/xyz/openbmc_project/inventory/gpu0",
                                 "Version123");
    EXPECT_EQ(updater.versionCount(), 1u);
    EXPECT_EQ(updater.updaterTypes.size(), 1u);
    EXPECT_EQ(updater.updaterTypes.at(objPath).get(), published);
    EXPECT_EQ(published->type(), ItemUpdaterType::Types::Recovery);
}

TEST_F(BaseUpdaterControllerTest, CreateSoftwareObjectFallsBackToDefaultUuid)
{
    TestableItemUpdater updater(bus);
    updater.modelForPath = "OtherModel";

    updater.createSoftwareObject("/xyz/openbmc_project/inventory/gpu0",
                                 "Version123");
    EXPECT_EQ(updater.versionCount(), 1u);
}

TEST_F(BaseUpdaterControllerTest, CreateSoftwareObjectSkipsWhenUuidIsMissing)
{
    NoUuidUpdater updater(bus);

    updater.createSoftwareObject("/xyz/openbmc_project/inventory/gpu0",
                                 "Version123");
}

TEST_F(BaseUpdaterControllerTest, CreateSoftwareObjectDoesNotDuplicateVersion)
{
    TestableItemUpdater updater(bus);

    updater.createSoftwareObject("/xyz/openbmc_project/inventory/gpu0",
                                 "Version123");
    updater.createSoftwareObject("/xyz/openbmc_project/inventory/gpu0",
                                 "Version123");
    EXPECT_EQ(updater.versionCount(), 1u);
}

TEST_F(BaseUpdaterControllerTest, OnInventoryChangedCreatesSoftwareObject)
{
    TestableItemUpdater updater(bus);
    Properties properties{{PRESENT, true},
                          {MODEL, std::string("Model-A")},
                          {MANUFACTURER, std::string("NVIDIA")}};

    updater.onInventoryChanged("/xyz/openbmc_project/inventory/gpu0",
                               properties);
    EXPECT_EQ(updater.versionCount(), 1u);
}

TEST_F(BaseUpdaterControllerTest, NewDeviceAddedIgnoresMalformedMessages)
{
    TestableItemUpdater updater(bus);
    auto message = makeSignalMessage(bus, "/xyz/openbmc_project/inventory",
                                     std::string("bad"));

    EXPECT_NO_THROW(updater.newDeviceAdded(message.msg));
    EXPECT_TRUE(updater.readDeviceCalls.empty());
}

TEST_F(BaseUpdaterControllerTest, OnInventoryChangedWaitsForMissingFields)
{
    TestableItemUpdater updater(bus);
    Properties properties{{PRESENT, true}};

    updater.onInventoryChanged("/xyz/openbmc_project/inventory/gpu0",
                               properties);
    EXPECT_EQ(updater.versionCount(), 0u);
}

TEST_F(BaseUpdaterControllerTest, OnInventoryChangedIgnoresUnrelatedProperties)
{
    TestableItemUpdater updater(bus);

    updater.onInventoryChanged("/xyz/openbmc_project/inventory/gpu0", {});
    EXPECT_EQ(updater.versionCount(), 0u);
}

TEST_F(BaseUpdaterControllerTest, OnInventoryChangedWaitsForManufacturer)
{
    TestableItemUpdater updater(bus);
    Properties properties{{PRESENT, true}, {MODEL, std::string("Model-A")}};

    updater.onInventoryChanged("/xyz/openbmc_project/inventory/gpu0",
                               properties);
    EXPECT_EQ(updater.versionCount(), 0u);
}

TEST_F(BaseUpdaterControllerTest, OnInventoryChangedReturnsWhenDeviceNotPresent)
{
    TestableItemUpdater updater(bus);
    Properties properties{{PRESENT, false}};

    updater.onInventoryChanged("/xyz/openbmc_project/inventory/gpu0",
                               properties);
    EXPECT_EQ(updater.versionCount(), 0u);
}

TEST_F(BaseUpdaterControllerTest, OnInventoryChangedLogsWhenVersionIsEmpty)
{
    TestableItemUpdater updater(bus);
    updater.versionForPath.clear();
    Properties properties{{PRESENT, true},
                          {MODEL, std::string("Model-A")},
                          {MANUFACTURER, std::string("NVIDIA")}};

    updater.onInventoryChanged("/xyz/openbmc_project/inventory/gpu0",
                               properties);
    EXPECT_EQ(updater.versionCount(), 0u);
}

TEST_F(BaseUpdaterControllerTest,
       ApplyTargetFiltersHandlesEmptyAndSelectedTargets)
{
    TestableItemUpdater updater(bus);

    auto allTargets = updater.applyTargetFilters({});
    EXPECT_EQ(allTargets.type, TargetFilterType::UpdateAll);
    EXPECT_TRUE(allTargets.targets.empty());

    std::vector<sdbusplus::object_path> targets{
        sdbusplus::object_path("/xyz/openbmc_project/inventory/gpu0"),
        sdbusplus::object_path("/xyz/openbmc_project/inventory/gpu1")};
    auto selected = updater.applyTargetFilters(targets);
    EXPECT_EQ(selected.type, TargetFilterType::UpdateSelected);
    ASSERT_EQ(selected.targets.size(), 2u);
    EXPECT_EQ(selected.targets[0], "gpu0");
    EXPECT_EQ(selected.targets[1], "gpu1");
}

TEST_F(BaseUpdaterControllerTest,
       ApplyTargetFiltersReturnsUpdateNoneWhenTargetsDoNotValidate)
{
    TestableItemUpdater updater(bus);
    updater.forceEmptyValidatedTarget = true;

    std::vector<sdbusplus::object_path> targets{
        sdbusplus::object_path("/xyz/openbmc_project/inventory/gpu0")};
    auto filtered = updater.applyTargetFilters(targets);

    EXPECT_EQ(filtered.type, TargetFilterType::UpdateNone);
    EXPECT_TRUE(filtered.targets.empty());
}

TEST_F(BaseUpdaterControllerTest, CleanupImageUploadDirRemovesTheStagedTree)
{
    TestableItemUpdater updater(bus);
    ScopedTempDir tempDir;
    auto dirPath = tempDir.path() / "uuid-1";
    writeFile(dirPath / "10" / "image", "data");
    writeFile(dirPath / "20" / "image", "data");

    updater.cleanupImageUploadDir(dirPath);
    EXPECT_FALSE(std::filesystem::exists(dirPath));
    EXPECT_NO_THROW(updater.cleanupImageUploadDir(dirPath));
}

/* An item updater that stages under the test's own directory */
class StagingItemUpdater : public TestableItemUpdater
{
  public:
    StagingItemUpdater(sdbusplus::bus_t& bus, std::filesystem::path dir) :
        TestableItemUpdater(bus), uploadDir(std::move(dir))
    {}

    std::string getImageUploadDir() const override
    {
        return uploadDir;
    }

    std::filesystem::path uploadDir;
};

TEST_F(BaseUpdaterControllerTest, ClearStagedImagesRemovesEveryPackageUuidTree)
{
    ScopedTempDir tempDir;
    StagingItemUpdater updater(bus, tempDir.path());
    updater.insertToUUIDMap("uuid-9", "Model-Z", "ACME");
    writeFile(tempDir.path() / "uuid-1" / "image", "data");
    writeFile(tempDir.path() / "uuid-9" / "10" / "image", "data");
    writeFile(tempDir.path() / "uuid-9" / "20" / "image", "data");

    updater.clearStagedImages();

    EXPECT_FALSE(std::filesystem::exists(tempDir.path() / "uuid-1"));
    EXPECT_FALSE(std::filesystem::exists(tempDir.path() / "uuid-9"));
}

TEST_F(BaseUpdaterControllerTest, ClearStagedImagesKeepsWhatIsNotAPackageUuid)
{
    ScopedTempDir tempDir;
    StagingItemUpdater updater(bus, tempDir.path());
    writeFile(tempDir.path() / "active" / "image", "kept");
    writeFile(tempDir.path() / "slot.json", "kept");

    updater.clearStagedImages();

    EXPECT_TRUE(std::filesystem::exists(tempDir.path() / "active" / "image"));
    EXPECT_TRUE(std::filesystem::exists(tempDir.path() / "slot.json"));
}

TEST_F(BaseUpdaterControllerTest, ClearStagedImagesWithNothingStagedDoesNothing)
{
    ScopedTempDir tempDir;
    StagingItemUpdater updater(bus, tempDir.path() / "missing");

    EXPECT_NO_THROW(updater.clearStagedImages());
    EXPECT_FALSE(std::filesystem::exists(tempDir.path() / "missing"));
}

TEST_F(BaseUpdaterControllerTest,
       GetUpdateServiceWithArgsAssertsWithoutAtMarker)
{
#ifdef NDEBUG
    GTEST_SKIP() << "assertions are disabled";
#else
    FilteringItemUpdater updater(bus, "svc.service");

    EXPECT_DEATH(static_cast<void>(updater.getUpdateServiceWithArgs(
                     "/xyz/openbmc_project/inventory/gpu0", "/tmp/image.bin",
                     "1.2.3", {TargetFilterType::UpdateAll, {}})),
                 "");
#endif
}

TEST_F(BaseUpdaterControllerTest, DebugTokenHelpersFormatEscapedArguments)
{
    DebugTokenEraseItemUpdater eraseUpdater(bus);
    DebugTokenInstallItemUpdater installUpdater(bus);
    TargetFilter filter{TargetFilterType::UpdateAll, {}};

    EXPECT_EQ(eraseUpdater.getItemUpdaterInventoryPaths(),
              std::vector<std::string>{std::string(SOFTWARE_OBJPATH) + "/" +
                                       DEBUG_TOKEN_ERASE_NAME});
    EXPECT_EQ(installUpdater.getItemUpdaterInventoryPaths(),
              std::vector<std::string>{std::string(SOFTWARE_OBJPATH) + "/" +
                                       DEBUG_TOKEN_INSTALL_NAME});
    EXPECT_FALSE(eraseUpdater.inventorySupported());
    EXPECT_FALSE(installUpdater.inventorySupported());
    EXPECT_EQ(eraseUpdater.getServiceArgs("", "", "1/2", filter),
              "\\x200\\x200.0");
    EXPECT_EQ(
        installUpdater.getServiceArgs("", "/tmp/image.bin", "1/2", filter),
        "\\x201\\x201-2\\x20-tmp-image.bin\\x20");
}

TEST(RecoveryPackageModelTest, BuildsTheModelOfEachRecoveryUpdater)
{
    const std::string iface =
        "xyz.openbmc_project.Configuration.RecoveryPackages";
    ObjectValueTree objects{
        {sdbusplus::object_path("/xyz/openbmc_project/inventory/system/board/"
                                "B/Other"),
         {{"xyz.openbmc_project.Configuration.Other",
           {{"GlacierPackageUUID", std::string("0000")}}}}},
        {sdbusplus::object_path("/xyz/openbmc_project/inventory/system/board/"
                                "B/RecoveryPackages"),
         {{iface,
           {{"GlacierPackageUUID", std::string("G1")},
            {"ConnectXPackageUUID", std::string("C1")},
            {"NVSwitchPackageUUID", std::string("S1")},
            {"NVLinkManagementNICPackageUUID", std::string("N1")},
            {"USBDFUPackageUUID", std::string("U1")}}}}}};

    EXPECT_EQ(recoveryPackageModel("GlacierCrisisRecovery", objects),
              "Nvidia:GlacierRecovery:G1");
    EXPECT_EQ(recoveryPackageModel("ConnectXRecovery", objects),
              "Nvidia:ConnectXRecovery:C1");
    EXPECT_EQ(recoveryPackageModel("NVSwitchRecovery", objects),
              "Nvidia:NVSwitchRecovery:S1");
    EXPECT_EQ(recoveryPackageModel("NVLinkManagementNICRecovery", objects),
              "Nvidia:NVLinkManagementNICRecovery:N1");
    EXPECT_EQ(recoveryPackageModel("USBDFURecovery", objects),
              "Nvidia:USBDFURecovery:U1");
    EXPECT_EQ(recoveryPackageModel("MCURecovery", objects), "");
}

TEST(RecoveryPackageModelTest, IsEmptyWithoutThePackageUUID)
{
    ObjectValueTree objects{
        {sdbusplus::object_path("/xyz/openbmc_project/inventory/system/board/"
                                "B/RecoveryPackages"),
         {{"xyz.openbmc_project.Configuration.RecoveryPackages",
           {{"GlacierPackageUUID", std::string("")},
            {"ConnectXPackageUUID", uint64_t{1}}}}}}};

    EXPECT_EQ(recoveryPackageModel("GlacierCrisisRecovery", objects), "");
    EXPECT_EQ(recoveryPackageModel("ConnectXRecovery", objects), "");
    EXPECT_EQ(recoveryPackageModel("USBDFURecovery", objects), "");
    EXPECT_EQ(recoveryPackageModel("GlacierCrisisRecovery", {}), "");
}

namespace
{

class RecoveryUpdater : public ProcessCaptureUpdater
{
  public:
    RecoveryUpdater(sdbusplus::bus_t& bus, const std::string& name,
                    const std::string& supportedDevices) :
        ProcessCaptureUpdater(bus, supportedDevices), name(name)
    {}

    std::string getName() const override
    {
        return name;
    }

    std::string name;
};

const std::string recoveryPackagesIface =
    "xyz.openbmc_project.Configuration.RecoveryPackages";

void sendInterfacesAdded(sd_bus_message_handler_t callback, void* userdata,
                         const InterfaceMap& interfaces)
{
    auto realBus = sdbusplus::bus::new_default();
    auto message = makeSignalMessage(
        realBus, "/xyz/openbmc_project/inventory",
        sdbusplus::object_path(
            "/xyz/openbmc_project/inventory/system/board/B/RecoveryPackages"),
        interfaces);
    ASSERT_NE(callback, nullptr);
    callback(message.msg.get(), userdata, nullptr);
}

} // namespace

TEST_F(BaseUpdaterControllerTest, RecoveryPackageWaitSkipsBuildTimeModel)
{
    RecoveryUpdater updater(bus, "ConnectXRecovery",
                            "Nvidia:ConnectXRecovery:build-uuid");
    EXPECT_CALL(sdbusMock, sd_bus_add_match(testing::_, testing::_, testing::_,
                                            testing::_, testing::_))
        .Times(0);

    updater.waitForRecoveryPackage();

    EXPECT_EQ(updater.getUUID("ConnectXRecovery", "Nvidia"), "build-uuid");
}

TEST_F(BaseUpdaterControllerTest, RecoveryPackageWaitSkipsOtherUpdaters)
{
    RecoveryUpdater updater(bus, "MCURecovery", "");
    EXPECT_CALL(sdbusMock, sd_bus_add_match(testing::_, testing::_, testing::_,
                                            testing::_, testing::_))
        .Times(0);

    updater.waitForRecoveryPackage();

    EXPECT_EQ(updater.getUUID("MCURecovery", "Nvidia"), "");
}

TEST_F(BaseUpdaterControllerTest, RecoveryPackageWaitTakesTheFirstRecord)
{
    RecoveryUpdater updater(bus, "ConnectXRecovery", "");
    sd_bus_message_handler_t callback = nullptr;
    void* userdata = nullptr;
    EXPECT_CALL(sdbusMock, sd_bus_add_match(testing::_, testing::_, testing::_,
                                            testing::_, testing::_))
        .WillOnce([&](sd_bus*, sd_bus_slot** slot, const char*,
                      sd_bus_message_handler_t cb, void* data) {
            callback = cb;
            userdata = data;
            *slot = reinterpret_cast<sd_bus_slot*>(0xfeed);
            return 0;
        });
    EXPECT_CALL(sdbusMock, sd_bus_wait(testing::_, testing::_))
        .WillOnce([&](sd_bus*, uint64_t) {
            // A malformed signal and an unrelated record leave it waiting
            auto realBus = sdbusplus::bus::new_default();
            auto bad = makeSignalMessage(realBus, "/", std::string("bad"));
            callback(bad.msg.get(), userdata, nullptr);
            sendInterfacesAdded(
                callback, userdata,
                {{"xyz.openbmc_project.Configuration.Other",
                  {{"ConnectXPackageUUID", std::string("other")}}}});
            return 0;
        })
        .WillOnce([&](sd_bus*, uint64_t) {
            sendInterfacesAdded(
                callback, userdata,
                {{recoveryPackagesIface,
                  {{"ConnectXPackageUUID", std::string("C1")}}}});
            sendInterfacesAdded(
                callback, userdata,
                {{recoveryPackagesIface,
                  {{"ConnectXPackageUUID", std::string("C2")}}}});
            return 0;
        });

    updater.waitForRecoveryPackage();

    EXPECT_EQ(updater.getUUID("ConnectXRecovery", "Nvidia"), "C1");
}
