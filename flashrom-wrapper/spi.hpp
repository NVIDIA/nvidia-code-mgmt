#pragma once

#include <boost/asio.hpp>
#include <boost/process/v2/process.hpp>
#include <boost/process/v2/stdio.hpp>
#include <com/nvidia/GraceSPI/server.hpp>
#include <com/nvidia/GraceSPIData/server.hpp>
#include <gpiod.hpp>
#include <sdbusplus/asio/connection.hpp>
#include <sdbusplus/asio/object_server.hpp>
#include <sdbusplus/bus.hpp>
#include <sdbusplus/bus/match.hpp>
#include <sdbusplus/server.hpp>
#include <xyz/openbmc_project/Common/Progress/server.hpp>
#include <xyz/openbmc_project/Common/error.hpp>
#include <xyz/openbmc_project/Software/ApplyTime/server.hpp>
#include <xyz/openbmc_project/Software/Update/server.hpp>

#include <chrono>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

using ApplyTimeIntf =
    sdbusplus::xyz::openbmc_project::Software::server::ApplyTime;
using SpiIntf = sdbusplus::server::object_t<
    sdbusplus::com::nvidia::server::GraceSPI,
    sdbusplus::xyz::openbmc_project::Software::server::Update>;
using UpdateIntf = sdbusplus::server::object_t<
    sdbusplus::xyz::openbmc_project::Software::server::Update>;

// Progress object for a single SPI operation. The read file descriptor is
// handed to callers through the GetReadFd method (the GraceSPIData interface
// exposes a unixfd, which cannot be a D-Bus property). readFd is non-owning;
// the descriptor's lifetime is managed by the dumpFiles cache.
using SpiProgressBase = sdbusplus::server::object_t<
    sdbusplus::server::xyz::openbmc_project::common::Progress,
    sdbusplus::com::nvidia::server::GraceSPIData>;

class SpiProgress : public SpiProgressBase
{
  public:
    using SpiProgressBase::SpiProgressBase;

    sdbusplus::message::unix_fd getReadFd() override
    {
        if (readFd < 0)
        {
            throw sdbusplus::error::xyz::openbmc_project::common::Unavailable{};
        }
        return sdbusplus::message::unix_fd(readFd);
    }

    int readFd{-1};
};

constexpr auto entityManagerService = "xyz.openbmc_project.EntityManager";
constexpr auto inventoryRootPath = "/xyz/openbmc_project/inventory";
constexpr auto spiObjectInterfaces = "xyz.openbmc_project.Configuration.SPI";
constexpr auto spiStatusPath = "/xyz/openbmc_project/status/SPI_Operation";
constexpr size_t maxProgressHistory = 3;
constexpr auto maxSpiDumps = 3;
constexpr auto maxGpios = 10;
constexpr auto spiDumpDir = "/var/emmc/user-logs/logging/spi_dumps";

// Forward declarations for USB port management functions
bool isUsbInUse(const std::string& usbPort);
bool markUsbInUse(const std::string& usbPort);
void releaseUsb(const std::string& usbPort);

// Mapping table structure for chip types and their expected operation times
struct ChipTiming
{
    std::string chipName;
    int eraseTimeSeconds;
    int readTimeSeconds;
    int writeTimeSeconds;
};

struct MuxGpioConfig
{
    std::string lineName;
    bool activeValue;
    bool inactiveValue;
};

enum class SpiFailureReason
{
    None,
    HostPowerNotOff,
    Unavailable,
};

class Spi : public SpiIntf
{
    enum class Operation
    {
        Erase,
        Read,
        Write
    };

  public:
    Spi(sdbusplus::bus_t& bus, const std::string& objPath,
        const std::string& usbPort, const std::string& name,
        const std::string& programmer, const std::string& type,
        const std::string& chipSelect, const std::string& usbRootHub,
        std::vector<MuxGpioConfig> muxGpios) :
        SpiIntf(bus, objPath.c_str(), action::emit_interface_added),
        usbPort(usbPort), name(name), programmer(programmer), chip(""),
        type(type), chipSelect(chipSelect), muxGpios(std::move(muxGpios)),
        usbRootHub(usbRootHub)
    {
        if (!getUsbBusNum())
        {
            std::cerr << "Failed to get USB Bus number" << std::endl;
        }
    }
    ~Spi() = default;

    // Shutdown drains only this object's active child and owned mux requests.
    bool hasActiveOperation() const;
    void stopForShutdown();

    /**
     * @brief D-Bus method to erase SPI flash memory
     *
     * @return sdbusplus::object_path The object path of the progress
     * tracking object
     */
    sdbusplus::object_path eraseSpi();

    /**
     * @brief D-Bus method to read SPI flash memory
     *
     * @return sdbusplus::object_path The object path of the progress
     * tracking object
     */
    sdbusplus::object_path readSpi();

    /**
     * @brief D-Bus method to write/update SPI flash memory with new firmware
     * image
     *
     * @param image File descriptor of the firmware image to be written to SPI
     * flash
     * @param applyTime Requested time to apply the update (currently unused)
     * @param forceUpdate Flag to force update even if version check fails
     * (currently unused)
     * @param targets List of target object paths for the update (currently
     * unused)
     * @param preUpdateValidation Flag requesting an all-or-nothing update
     * (currently unused by this item-updater; the pre-update validation
     * readiness gate lives in the PLDM Update Agent). Present to match the
     * xyz.openbmc_project.Software.Update contract.
     * @return sdbusplus::object_path The object path of the progress
     * tracking object
     */
    sdbusplus::object_path startUpdate(
        sdbusplus::message::unix_fd image,
        ApplyTimeIntf::RequestedApplyTimes applyTime [[maybe_unused]],
        bool forceUpdate [[maybe_unused]],
        std::vector<sdbusplus::object_path> targets [[maybe_unused]],
        bool preUpdateValidation [[maybe_unused]]);

    /**
     * @brief function to prepare command line arguments for flashrom operation
     *
     * @param ops The operation type (Erase, Read, or Write)
     * @return std::vector<std::string> Vector of command line arguments
     */
    std::vector<std::string> prepareArgs(Operation ops);

    /**
     * @brief function to start SPI operation
     *
     * @param ops The operation type (Erase or Read)
     * @return SpiFailureReason::None if operation started successfully,
     *         otherwise the reason the operation could not start
     */
    SpiFailureReason startSpiOperation(Operation ops);

    /**
     * @brief function to execute flashrom command with given arguments
     *
     * @param args Vector of command line arguments for flashrom
     * @param ops The operation type (Erase, Read, or Write)
     * @return void
     */
    void executeFlashrom(std::vector<std::string> args, Operation ops);

    /**
     * @brief function to finish SPI operation and update status
     *
     * @param opStatus The final operation status
     * @return void
     */
    void finishSpiOperation(SpiProgress::OperationStatus opStatus);

    /**
     * @brief function to get the current progress object
     *
     * @return SpiProgress* Pointer to current progress object, nullptr if no
     * progress
     */
    SpiProgress* getCurrentProgressObj()
    {
        return progressHistory.empty() ? nullptr : progressHistory.back().get();
    }

    /**
     * @brief function to set SPI multiplexer according to the GPIO
     * configuration
     *
     * @return bool True if all configured lines were set
     */
    bool setSpiMux();

    /**
     * @brief function to reset SPI multiplexer according to the GPIO
     * configuration
     *
     * @return bool True if all configured lines were set
     */
    bool resetSpiMux();

    SpiFailureReason prepareSpiOperation(Operation ops);

    /**
     * @brief function to get USB bus number from the USB port string
     *
     * @return bool True if successful, false if failed
     */
    bool getUsbBusNum();

    bool resolveSpiDevice();
    std::string getFlashromProgrammer() const;

    /**
     * @brief function to get USB device number from the
     * /sys/bus/usb/devices/USB_PORT/devnum
     *
     * @return bool True if successful, false if failed
     */
    bool getUsbDevNum();

    /**
     * @brief function to check and clean up old dump files if exceeding max
     * limit
     *
     * @return bool True if cleanup successful, false otherwise
     */
    bool checkDumpFiles();

    /**
     * @brief function to dynamically detect the SPI chip model by running
     * flashrom without -c parameter
     *
     * @return std::string The detected chip model name, empty string if
     * detection failed
     */
    std::string detectChipModel();

  private:
    std::deque<std::unique_ptr<SpiProgress>> progressHistory;
    std::deque<std::pair<std::string, int>> dumpFiles;
    std::string dumpFile;
    std::string filePath;
    std::string usbPort;
    std::string name;
    std::string programmer;
    std::string chip;
    std::string type;
    std::string chipSelect;
    std::vector<MuxGpioConfig> muxGpios;
    std::vector<std::pair<gpiod::line, bool>> requestedMuxLines;
    std::string usbBusNum;
    std::string usbDevNum;
    std::string usbRootHub;
    std::string spiDevicePath;

    // Timer for progress updates
    std::shared_ptr<boost::asio::steady_timer> progressTimer;
    // Timer for operation timeout
    std::shared_ptr<boost::asio::steady_timer> timeoutTimer;
    // dbus match for monitoring host power state changes
    std::unique_ptr<sdbusplus::bus::match_t> hostPowerStateMatch;
    // Reference to current flashrom process for timeout handling
    std::shared_ptr<boost::process::v2::process> currentProcess;
    bool abortRequested = false;
    std::chrono::steady_clock::time_point nextStopRetryLog{};
    int expectedOpTimeSec = 0;
    int currentProgress = 0;

    // Mapping table for chip types and their expected operation times
    static const std::vector<ChipTiming> chipTimingMap;

    /**
     * @brief function to update progress status during operation
     *
     * @return void
     */

    void updateProgress();
    /**
     * @brief function to handle host power state changes via dbus signal
     *
     * @param msg The dbus message containing property changes
     * @return void
     */
    void onHostPowerStateChanged(sdbusplus::message_t& msg);
    /**
     * @brief function to get expected operation time based on chip type
     *
     * @param ops The operation type (Erase or Read)
     * @return int Expected time in seconds
     */
    int getExpectedTime(Operation ops) const;
};
