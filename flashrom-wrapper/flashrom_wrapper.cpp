#include "config.h"

#include "dbusutils.hpp"
#include "em_recovery_config.hpp"
#include "native_spi.hpp"
#include "spi.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#include <boost/asio/readable_pipe.hpp>
#include <boost/asio/signal_set.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/process/v2/process.hpp>
#include <boost/process/v2/stdio.hpp>
#include <sdbusplus/exception.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <format>
#include <map>
#include <memory>
#include <mutex>
#include <regex>
#include <sstream>
#include <thread>
#include <unordered_set>

using namespace phosphor::logging;
using namespace nvidia::software::updater;

namespace MatchRules = sdbusplus::bus::match::rules;

// Mapping table for chip types and their expected operation times
const std::vector<ChipTiming> Spi::chipTimingMap = {
    // ChipType, Erase Time, Read Time
    // The current expected erase time is measured with --noverify flag
    // It needs to be updated if the flashrom memory issue is fixed
    {"W25Q64BV/W25Q64CV/W25Q64FV", 30, 30, 60},
    {"MX66U1G45G", 150, 300, 2000}};

// vector of all spi devices
std::vector<std::unique_ptr<Spi>> spiDevices;
std::unordered_set<std::string> spiDevicePaths;
std::unique_ptr<sdbusplus::bus::match_t> inventoryObjectMatch;
bool shuttingDown = false;

// Map to track USB port usage (usbPort -> bool)
std::map<std::string, bool> usbPortInUse;
std::mutex usbPortMutex;

std::atomic<uint32_t> objIndex{0};

[[noreturn]] static void throwSpiFailure(SpiFailureReason reason)
{
    if (reason == SpiFailureReason::HostPowerNotOff)
    {
        throw sdbusplus::error::xyz::openbmc_project::common::NotAllowed{};
    }

    throw sdbusplus::error::xyz::openbmc_project::common::Unavailable{};
}

/**
 * @brief function to get the singleton ASIO connection
 *
 * @return boost::asio::io_context& Reference to the ASIO I/O context
 */
static auto& getAsioConnection()
{
    static boost::asio::io_context io;
    static auto conn = std::make_shared<sdbusplus::asio::connection>(io);
    return conn;
}

/**
 * @brief function to get the singleton D-Bus connection
 *
 * @return sdbusplus::bus_t& Reference to the D-Bus connection
 */
static auto& getBus()
{
    static auto bus = sdbusplus::bus::new_default();
    return bus;
}

/**
 * @brief function to check if the host is powered off
 *
 * @return bool True if the host is powered off, false otherwise
 */
bool isHostPowerOff()
{
    auto dbusUtil = nvidia::software::updater::DBUSUtils(getBus());
    auto hostState = dbusUtil.getProperty<std::string>(
        "xyz.openbmc_project.State.Host", "/xyz/openbmc_project/state/host0",
        "xyz.openbmc_project.State.Host", "CurrentHostState");
    return hostState == "xyz.openbmc_project.State.Host.HostState.Off";
}

/**
 * @brief function to check if a USB port is currently in use
 *
 * @param usbPort The USB port string to check
 * @return bool True if the USB port is in use, false otherwise
 */
bool isUsbInUse(const std::string& usbPort)
{
    std::lock_guard<std::mutex> lock(usbPortMutex);
    auto it = usbPortInUse.find(usbPort);
    return (it != usbPortInUse.end()) && it->second;
}

/**
 * @brief function to mark a USB port as in use
 *
 * @param usbPort The USB port string to mark as in use
 * @return bool True if successfully marked as in use, false if already in use
 */
bool markUsbInUse(const std::string& usbPort)
{
    std::lock_guard<std::mutex> lock(usbPortMutex);
    if (usbPortInUse[usbPort])
    {
        return false; // Already in use
    }
    usbPortInUse[usbPort] = true;
    return true;
}

/**
 * @brief function to release a USB port
 *
 * @param usbPort The USB port string to release
 * @return void
 */
void releaseUsb(const std::string& usbPort)
{
    std::lock_guard<std::mutex> lock(usbPortMutex);
    usbPortInUse[usbPort] = false;
}

void Spi::executeFlashrom(std::vector<std::string> args, Operation ops)
{
    try
    {
        auto proc = std::make_shared<boost::process::v2::process>(
            getAsioConnection()->get_io_context(), "/usr/sbin/flashrom", args,
            boost::process::v2::process_stdio{});

        // Store process reference for timeout handling
        currentProcess = proc;

        proc->async_wait([this, proc, ops](const boost::system::error_code& ec,
                                           int exit_code) {
            if (currentProcess != proc)
            {
                return;
            }
            if (ec)
            {
                if (ec == boost::system::errc::operation_canceled)
                {
                    lg2::info("flashrom process was canceled");
                }
                else
                {
                    lg2::error("Process wait failed: {ERR}", "ERR",
                               ec.message());
                }
                finishSpiOperation(SpiProgress::OperationStatus::Failed);
                return;
            }

            currentProcess.reset();
            if (exit_code == 0 && !abortRequested)
            {
                if (ops == Operation::Read)
                {
                    lg2::info("Current dump file name: {FILE}", "FILE",
                              dumpFile);
                    int fd = open(dumpFile.c_str(), O_RDONLY);
                    if (fd < 0)
                    {
                        lg2::error("Failed to open flashrom output file: {ERR}",
                                   "ERR", strerror(errno));
                        finishSpiOperation(
                            SpiProgress::OperationStatus::Failed);
                        return;
                    }
                    dumpFiles.push_back(std::make_pair(dumpFile, fd));
                    dumpFile.clear();

                    if (auto currentProgressObj = getCurrentProgressObj())
                    {
                        currentProgressObj->readFd = fd;
                    }
                }
                finishSpiOperation(SpiProgress::OperationStatus::Completed);
                lg2::info("flashrom completed successfully");
            }
            else
            {
                finishSpiOperation(SpiProgress::OperationStatus::Failed);
                lg2::error("flashrom failed with exit code: {CODE}", "CODE",
                           exit_code);
            }
        });
    }
    catch (const std::exception& e)
    {
        lg2::error("Failed to start flashrom process: {ERR}", "ERR", e.what());
        finishSpiOperation(SpiProgress::OperationStatus::Failed);
    }
}

void Spi::onHostPowerStateChanged(sdbusplus::message_t& msg)
{
    // Check if operation is still in progress
    if (!isUsbInUse(usbPort))
    {
        return;
    }

    try
    {
        std::string interface;
        std::map<std::string, std::variant<std::string>> changedProperties;
        msg.read(interface, changedProperties);

        // Check if CurrentHostState property changed
        auto it = changedProperties.find("CurrentHostState");
        if (it == changedProperties.end())
        {
            return;
        }

        auto hostState = std::get<std::string>(it->second);
        lg2::info("[SPI: {NAME}] Host state changed to: {STATE}", "NAME", name,
                  "STATE", hostState);

        // Check if host powered state not Off
        if (hostState != "xyz.openbmc_project.State.Host.HostState.Off")
        {
            lg2::error(
                "[SPI: {NAME}] SPI operation failed due to the host power not remaining off.",
                "NAME", name);

            finishSpiOperation(SpiProgress::OperationStatus::Failed);
        }
    }
    catch (const std::exception& e)
    {
        lg2::warning(
            "[SPI: {NAME}] Failed to parse host power state change: {ERR}",
            "NAME", name, "ERR", e.what());
    }
}

void Spi::updateProgress()
{
    // Check if USB port is still in use (operation in progress) and progress
    // not complete
    if (abortRequested || !isUsbInUse(usbPort) || currentProgress >= 100)
    {
        return;
    }

    // Update progress by 10%
    currentProgress += 10;

    if (auto currentProgressObj = getCurrentProgressObj())
    {
        currentProgressObj->progress(currentProgress);
        lg2::info("[SPI: {NAME}] Progress updated to: {PROGRESS}%", "NAME",
                  name, "PROGRESS", currentProgress);
    }

    // If not at 100%, schedule next update
    if (currentProgress < 100)
    {
        // Calculate interval: 1/10 of expected time
        int intervalMs = (expectedOpTimeSec * 1000) / 10;

        progressTimer->expires_after(std::chrono::milliseconds(intervalMs));
        progressTimer->async_wait(
            [this, timer = progressTimer](const boost::system::error_code& ec) {
                if (!ec && timer == progressTimer)
                {
                    updateProgress();
                }
            });
    }
}

int Spi::getExpectedTime(Operation ops) const
{
    // Find matching chip timing in the mapping table
    for (const auto& chipTiming : chipTimingMap)
    {
        if (chipTiming.chipName == chip)
        {
            switch (ops)
            {
                case Operation::Erase:
                    return chipTiming.eraseTimeSeconds;
                case Operation::Read:
                    return chipTiming.readTimeSeconds;
                case Operation::Write:
                    return chipTiming.writeTimeSeconds;
            }
        }
    }
    // Fallback to default timing if chip not found
    switch (ops)
    {
        case Operation::Erase:
            return 450;
        case Operation::Read:
            return 300;
        case Operation::Write:
            return 2000;
        default:
            return 2000;
    }
}

sdbusplus::object_path Spi::startUpdate(
    sdbusplus::message::unix_fd image,
    ApplyTimeIntf::RequestedApplyTimes applyTime [[maybe_unused]],
    bool forceUpdate [[maybe_unused]],
    std::vector<sdbusplus::object_path> targets [[maybe_unused]],
    bool preUpdateValidation [[maybe_unused]])
{
    // Extract file descriptor from unix_fd
    int imageFd = image;

    // Create temporary file path as flashrom only supports file path
    std::string tempFilePath =
        "/tmp/spi_image_" + name + "_" + std::to_string(objIndex) + ".bin";

    // Open temporary file for writing
    int outputFd =
        open(tempFilePath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (outputFd < 0)
    {
        lg2::error("[SPI: {NAME}] Failed to create temp file {FILE}: {ERR}",
                   "NAME", name, "FILE", tempFilePath, "ERR", strerror(errno));
        throw sdbusplus::error::xyz::openbmc_project::common::InternalFailure{};
    }

    // Reset file pointer to the beginning
    lseek(imageFd, 0, SEEK_SET);

    // Copy data in chunks using buffer
    char buffer[4096];
    ssize_t bytesRead;
    ssize_t totalBytes = 0;

    while ((bytesRead = read(imageFd, buffer, sizeof(buffer))) > 0)
    {
        ssize_t bytesWritten = write(outputFd, buffer, bytesRead);
        if (bytesWritten != bytesRead)
        {
            lg2::error("[SPI: {NAME}] Failed to write to temp file: {ERR}",
                       "NAME", name, "ERR", strerror(errno));
            close(outputFd);
            unlink(tempFilePath.c_str()); // Delete incomplete file
            throw sdbusplus::error::xyz::openbmc_project::common::
                InternalFailure{};
        }
        totalBytes += bytesWritten;
    }

    close(outputFd);

    if (bytesRead < 0)
    {
        lg2::error("[SPI: {NAME}] Failed to read from image fd: {ERR}", "NAME",
                   name, "ERR", strerror(errno));
        unlink(tempFilePath.c_str()); // Delete incomplete file
        throw sdbusplus::error::xyz::openbmc_project::common::InternalFailure{};
    }

    lg2::info(
        "[SPI: {NAME}] Successfully wrote {SIZE} bytes to temp file {FILE}",
        "NAME", name, "SIZE", totalBytes, "FILE", tempFilePath);

    // Check if operation can be started
    SpiFailureReason startFailure = startSpiOperation(Operation::Write);
    if (startFailure != SpiFailureReason::None)
    {
        lg2::error("[SPI: {NAME}] Cannot start write operation.", "NAME", name);
        unlink(tempFilePath.c_str()); // Delete temporary file
        throw sdbusplus::error::xyz::openbmc_project::common::Unavailable{};
    }

    // Set file path and execute flashrom
    this->filePath = tempFilePath;
    std::vector<std::string> args = prepareArgs(Operation::Write);
    executeFlashrom(args, Operation::Write);

    // Return the path to the progress object
    return sdbusplus::object_path(std::string(spiStatusPath) + "_" +
                                  std::to_string(objIndex - 1));
}

sdbusplus::object_path Spi::eraseSpi()
{
    SpiFailureReason startFailure = startSpiOperation(Operation::Erase);
    if (startFailure != SpiFailureReason::None)
    {
        lg2::error("[SPI: {NAME}] Cannot start erase operation.", "NAME", name);
        throwSpiFailure(startFailure);
    }

    std::vector<std::string> args = prepareArgs(Operation::Erase);
    executeFlashrom(args, Operation::Erase);
    // Return the path to the progress object
    return sdbusplus::object_path(std::string(spiStatusPath) + "_" +
                                  std::to_string(objIndex - 1));
}

sdbusplus::object_path Spi::readSpi()
{
    SpiFailureReason startFailure = startSpiOperation(Operation::Read);
    if (startFailure != SpiFailureReason::None)
    {
        lg2::error("[SPI: {NAME}] Cannot start read operation.", "NAME", name);
        throwSpiFailure(startFailure);
    }

    std::vector<std::string> args = prepareArgs(Operation::Read);
    executeFlashrom(args, Operation::Read);
    // Return the path to the progress object
    return sdbusplus::object_path(std::string(spiStatusPath) + "_" +
                                  std::to_string(objIndex - 1));
}

std::vector<std::string> Spi::prepareArgs(Operation ops)
{
    std::vector<std::string> args;
    if (programmer != "linux_spi")
    {
        lg2::info("[SPI: {NAME}] USB Bus: {BUS}, Device: {DEV}", "NAME", name,
                  "BUS", usbBusNum, "DEV", usbDevNum);
    }

    const auto programmerWithDevInfo = getFlashromProgrammer();
    switch (ops)
    {
        case Operation::Erase:
        {
            // Add --noverify to skip verification of the erase operation due to
            // the flashrom memory issue
            args = {"-p",      programmerWithDevInfo, "-c", chip,
                    "--erase", "--noverify"};
            break;
        }
        case Operation::Read:
        {
            dumpFile = std::string(spiDumpDir) + "/spi_dump_" +
                       std::to_string(objIndex - 1) + ".bin";
            args = {"-p",    programmerWithDevInfo, "-c", chip, "--read",
                    dumpFile};
            break;
        }
        case Operation::Write:
        {
            args = {
                "-p",
                programmerWithDevInfo,
                "-c",
                chip,
                "--write",
                "-l",
                "/var/emmc/user-logs/logging/spi_dumps/sbios_boot_flash.layout",
                "-i",
                "slot0:" + filePath};
            lg2::info("[SPI: {NAME}] Writing to SPI flash memory: {FILE}",
                      "NAME", name, "FILE", filePath);
#ifdef FLASHROM_WRITE_USE_REF_FILE
            std::cout << "[SPI: " << name
                      << "] Using reference file: " << FLASHROM_WRITE_REF_FILE
                      << std::endl;
            args.push_back("--flash-contents");
            args.push_back(FLASHROM_WRITE_REF_FILE);
#endif
#ifdef FLASHROM_WRITE_SKIP_VERIFY
            lg2::info("[SPI: {NAME}] Skipping write verify", "NAME", name);
            args.push_back("--noverify");
#endif
            break;
        }
        default:
            throw std::invalid_argument("Invalid operation");
    }
    return args;
}

std::string Spi::getFlashromProgrammer() const
{
    if (programmer == "linux_spi")
    {
        return programmer + ":dev=" + spiDevicePath;
    }
    return programmer + ":cs=" + chipSelect + ",bus=" + usbBusNum +
           ",devnum=" + usbDevNum;
}

bool Spi::resolveSpiDevice()
{
    namespace fs = std::filesystem;
    spiDevicePath.clear();

    try
    {
        uint32_t chipSelectNum = 0;
        const auto end = chipSelect.data() + chipSelect.size();
        const auto [parsed, error] =
            std::from_chars(chipSelect.data(), end, chipSelectNum);
        if (usbRootHub.empty() || error != std::errc{} || parsed != end)
        {
            lg2::error("Invalid native SPI configuration for {NAME}", "NAME",
                       name);
            return false;
        }

        const auto hub = fs::canonical(usbRootHub);
        const auto sma =
            fs::canonical(fs::path("/sys/bus/usb/devices") / usbPort);
        const auto route = usbPort.substr(usbBusNum.size() + 1);
        const auto relative = sma.lexically_relative(hub);
        if (relative.empty() || relative == "." || *relative.begin() == ".." ||
            native_spi::readSysfsLine(sma / "devpath") != route ||
            native_spi::readSysfsLine(sma / "idVendor") !=
                std::format("{:04x}", em_recovery::mcuVendorId) ||
            native_spi::readSysfsLine(sma / "idProduct") !=
                std::format("{:04x}", em_recovery::mcuProductId))
        {
            lg2::error("USB port {PORT} is not the configured HPM SMA", "PORT",
                       usbPort);
            return false;
        }

        const auto match =
            native_spi::findSpidev("/sys/class/spidev", sma, chipSelectNum);
        if (match.ambiguous)
        {
            lg2::error("Multiple LSTP SPI devices for {PORT}, CS{CS}", "PORT",
                       usbPort, "CS", chipSelect);
            return false;
        }

        const auto selected = fs::path("/dev") / match.deviceName;
        if (match.deviceName.empty() || !fs::is_character_file(selected))
        {
            lg2::error("No LSTP SPI character device for {PORT}, CS{CS}",
                       "PORT", usbPort, "CS", chipSelect);
            return false;
        }
        spiDevicePath = selected.string();
        lg2::info("Native SPI target: {NAME}, {PORT}, LSTP channel {CHANNEL}, "
                  "CS{CS}, {DEVICE}",
                  "NAME", name, "PORT", usbPort, "CHANNEL",
                  match.channel ? std::to_string(*match.channel) : "unknown",
                  "CS", chipSelectNum, "DEVICE", spiDevicePath);
        return true;
    }
    catch (const fs::filesystem_error& error)
    {
        lg2::error("Cannot resolve native SPI for {PORT}: {ERROR}", "PORT",
                   usbPort, "ERROR", error.what());
        return false;
    }
}

bool Spi::getUsbBusNum()
{
    // Extract bus number (first number before '-')
    size_t dashPos = usbPort.find('-');
    if (dashPos == std::string::npos)
    {
        lg2::error("[SPI: {NAME}] No '-' found in USB port string: {PORT}",
                   "NAME", name, "PORT", usbPort);
        return false;
    }

    try
    {
        usbBusNum = usbPort.substr(0, dashPos);
    }
    catch (const std::exception& e)
    {
        lg2::error(
            "[SPI: {NAME}] Failed to convert bus number to integer: {ERR}",
            "NAME", name, "ERR", e.what());
        return false;
    }
    return true;
}

bool Spi::getUsbDevNum()
{
    // Read device number from sysfs
    std::string usbDevicePath = "/sys/bus/usb/devices/" + usbPort;
    std::string devnumPath = usbDevicePath + "/devnum";
    std::ifstream file(devnumPath);

    if (!file.is_open())
    {
        lg2::error("[SPI: {NAME}] Failed to open file: {PATH}", "NAME", name,
                   "PATH", devnumPath);
        return false;
    }

    std::string line;
    if (!std::getline(file, line))
    {
        lg2::error("[SPI: {NAME}] Failed to read line from file: {PATH}",
                   "NAME", name, "PATH", devnumPath);
        return false;
    }

    try
    {
        usbDevNum = line;
    }
    catch (const std::exception& e)
    {
        lg2::error(
            "[SPI: {NAME}] Failed to convert device number to integer: {ERR}",
            "NAME", name, "ERR", e.what());
        return false;
    }
    return true;
}

bool Spi::hasActiveOperation() const
{
    return currentProcess || timeoutTimer || !requestedMuxLines.empty();
}

void Spi::stopForShutdown()
{
    if (hasActiveOperation())
    {
        finishSpiOperation(SpiProgress::OperationStatus::Failed);
    }
}

SpiFailureReason Spi::startSpiOperation(Operation ops)
{
    if (shuttingDown)
    {
        return SpiFailureReason::Unavailable;
    }

    // Check if USB port is already in use by another SPI device
    if (isUsbInUse(usbPort))
    {
        lg2::error(
            "[SPI: {NAME}] USB port {PORT} is already in use by another SPI device.",
            "NAME", name, "PORT", usbPort);
        return SpiFailureReason::Unavailable;
    }

    if (!isHostPowerOff())
    {
        lg2::error("[SPI: {NAME}] Host is not powered off.", "NAME", name);
        return SpiFailureReason::HostPowerNotOff;
    }
    lg2::info("[SPI: {NAME}] Host is powered off.", "NAME", name);
    if (programmer == "linux_spi")
    {
        if (!resolveSpiDevice())
        {
            return SpiFailureReason::Unavailable;
        }
    }
    else if (!getUsbDevNum())
    {
        lg2::error("[SPI: {NAME}] Failed to get Device number", "NAME", name);
        return SpiFailureReason::Unavailable;
    }

    // Check and create /var/emmc/spi_dump directory if it doesn't exist
    if (ops == Operation::Read && !checkDumpFiles())
    {
        lg2::error("[SPI: {NAME}] Failed to create directory {DIR}", "NAME",
                   name, "DIR", spiDumpDir);
        return SpiFailureReason::Unavailable;
    }

    // Reserve the port before requesting any mux lines.
    if (!markUsbInUse(usbPort))
    {
        lg2::error("[SPI: {NAME}] Failed to mark USB port {PORT} as in use.",
                   "NAME", name, "PORT", usbPort);
        return SpiFailureReason::Unavailable;
    }
    if (!setSpiMux())
    {
        releaseUsb(usbPort);
        return SpiFailureReason::Unavailable;
    }
    try
    {
        const auto failure = prepareSpiOperation(ops);
        if (failure == SpiFailureReason::None)
        {
            return failure;
        }
    }
    catch (const std::exception& error)
    {
        lg2::error("Cannot prepare SPI operation for {NAME}: {ERROR}", "NAME",
                   name, "ERROR", error.what());
    }
    finishSpiOperation(SpiProgress::OperationStatus::Failed);
    return SpiFailureReason::Unavailable;
}

SpiFailureReason Spi::prepareSpiOperation(Operation ops)
{
    // The same timer also retries cleanup if probe cancellation needs to wait.
    timeoutTimer = std::make_shared<boost::asio::steady_timer>(
        getAsioConnection()->get_io_context());

    // Dynamically detect chip model
    std::string detectedChip = detectChipModel();
    if (detectedChip.empty())
    {
        lg2::error("[SPI: {NAME}] Failed to detect chip model", "NAME", name);
        return SpiFailureReason::Unavailable;
    }

    // Update chip member variable with detected model
    chip = detectedChip;
    lg2::info("[SPI: {NAME}] Using detected chip model: {CHIP}", "NAME", name,
              "CHIP", chip);

    // Remove oldest entry if we've reached max size
    if (progressHistory.size() >= maxProgressHistory)
    {
        progressHistory.pop_front();
    }

    std::string progressInterface =
        std::string(spiStatusPath) + "_" + std::to_string(objIndex++);
    auto newProgress =
        std::make_unique<SpiProgress>(getBus(), progressInterface.c_str());
    newProgress->startTime(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
    newProgress->status(SpiProgress::OperationStatus::InProgress);
    newProgress->progress(0);
    newProgress->readFd = -1;

    progressHistory.push_back(std::move(newProgress));

    // Set up progress timer
    expectedOpTimeSec = getExpectedTime(ops);
    currentProgress = 0;
    lg2::info("[SPI: {NAME}] Expected time: {TIME} seconds", "NAME", name,
              "TIME", expectedOpTimeSec);
    // Create timer to update progress every 1/10 of expected time as we don't
    // know the actual progress
    progressTimer = std::make_shared<boost::asio::steady_timer>(
        getAsioConnection()->get_io_context());

    // Use 1.5x the expected transfer time as the timeout.
    int timeoutSeconds = static_cast<int>(expectedOpTimeSec * 1.5);
    lg2::info("[SPI: {NAME}] Timeout set to: {TIMEOUT} seconds", "NAME", name,
              "TIMEOUT", timeoutSeconds);

    timeoutTimer->expires_after(std::chrono::seconds(timeoutSeconds));
    timeoutTimer->async_wait([this, timer = timeoutTimer](
                                 const boost::system::error_code& ec) {
        if (!ec && timer == timeoutTimer)
        {
            lg2::error(
                "[SPI: {NAME}] Operation timed out after 1.5x expected time",
                "NAME", name);
            finishSpiOperation(SpiProgress::OperationStatus::Failed);
        }
    });

    // Create a dbus match to monitor host power state changes
    hostPowerStateMatch = std::make_unique<sdbusplus::bus::match_t>(
        getBus(),
        MatchRules::propertiesChanged("/xyz/openbmc_project/state/host0",
                                      "xyz.openbmc_project.State.Host"),
        [this](sdbusplus::message_t& msg) { onHostPowerStateChanged(msg); });
    lg2::info("[SPI: {NAME}] Started monitoring host power state", "NAME",
              name);

    updateProgress();

    return SpiFailureReason::None;
}

void Spi::finishSpiOperation(SpiProgress::OperationStatus opStatus)
{
    if (currentProcess)
    {
        const bool firstStopAttempt = !abortRequested;
        abortRequested = true;
        boost::system::error_code ec;
        const bool running = currentProcess->running(ec);
        if (running && ::kill(currentProcess->id(), SIGKILL) == -1)
        {
            ec.assign(errno, boost::system::system_category());
        }
        // terminate() waits synchronously after signaling. Keep the event
        // loop responsive if the child is still blocked in the kernel.
        // ECHILD means our child has already been reaped.
        if (running || (ec && ec != boost::system::errc::no_child_process))
        {
            const auto now = std::chrono::steady_clock::now();
            if (firstStopAttempt || now >= nextStopRetryLog)
            {
                lg2::warning("Waiting for flashrom PID {PID} on {PORT} before "
                             "restoring the SPI mux: {REASON}",
                             "PID", currentProcess->id(), "PORT", usbPort,
                             "REASON",
                             ec ? ec.message() : "process still running");
                nextStopRetryLog = now + std::chrono::seconds(30);
            }
            if (firstStopAttempt)
            {
                if (auto* progress = getCurrentProgressObj();
                    progress && progress->status() ==
                                    SpiProgress::OperationStatus::InProgress)
                {
                    progress->status(SpiProgress::OperationStatus::Failed);
                }
            }
            // The async wait callback might already have returned with an
            // error, or probe might have timed out without a wait callback.
            timeoutTimer->expires_after(std::chrono::seconds(1));
            timeoutTimer->async_wait([this, proc = currentProcess](
                                         const boost::system::error_code& ec) {
                if (!ec && proc == currentProcess)
                {
                    finishSpiOperation(SpiProgress::OperationStatus::Failed);
                }
            });
            return;
        }
        currentProcess.reset();
    }
    if (!resetSpiMux())
    {
        opStatus = SpiProgress::OperationStatus::Failed;
    }
    if (auto* currentProgressObj = getCurrentProgressObj();
        currentProgressObj && ((abortRequested && progressTimer) ||
                               currentProgressObj->status() ==
                                   SpiProgress::OperationStatus::InProgress))
    {
        currentProgressObj->status(opStatus);
        currentProgressObj->progress(100);
        currentProgressObj->completedTime(
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::system_clock::now().time_since_epoch())
                .count());
    }

    abortRequested = false;

    // A dump stays pending until the successful read publishes its fd.
    if (!dumpFile.empty())
    {
        if (unlink(dumpFile.c_str()) != 0 && errno != ENOENT)
        {
            lg2::warning("Failed to remove unpublished SPI dump {FILE}: {ERR}",
                         "FILE", dumpFile, "ERR", strerror(errno));
            dumpFiles.emplace_back(dumpFile, -1);
        }
        dumpFile.clear();
    }

    // Clean up temporary file for Write operation
    if (!filePath.empty())
    {
        if (unlink(filePath.c_str()) == 0)
        {
            lg2::info("[SPI: {NAME}] Deleted temporary file {FILE}", "NAME",
                      name, "FILE", filePath);
        }
        else
        {
            lg2::warning(
                "[SPI: {NAME}] Failed to delete temporary file {FILE}: {ERR}",
                "NAME", name, "FILE", filePath, "ERR", strerror(errno));
        }
        filePath.clear();
    }

    // Release USB port
    releaseUsb(usbPort);
    lg2::info("[SPI: {NAME}] Released USB port {PORT}", "NAME", name, "PORT",
              usbPort);

    // Cancel the progress timer when operation finishes
    if (progressTimer)
    {
        progressTimer->cancel();
        progressTimer.reset();
    }

    // Cancel the timeout timer when operation finishes
    if (timeoutTimer)
    {
        timeoutTimer->cancel();
        timeoutTimer.reset();
    }

    // Remove the host power state dbus match when operation finish
    if (hostPowerStateMatch)
    {
        hostPowerStateMatch.reset();
    }
}

bool Spi::setSpiMux()
{
    try
    {
        struct ResolvedMuxLine
        {
            gpiod::line line;
            bool activeValue;
            bool inactiveValue;
        };

        // Resolve all lines before changing any output.
        std::vector<ResolvedMuxLine> lines;
        lines.reserve(muxGpios.size());
        requestedMuxLines.reserve(muxGpios.size());
        for (const auto& gpio : muxGpios)
        {
            auto line = gpiod::find_line(gpio.lineName);
            if (!line)
            {
                lg2::error("Failed to find the GPIO line: {GPIO}", "GPIO",
                           gpio.lineName);
                return false;
            }
            lines.push_back(
                {std::move(line), gpio.activeValue, gpio.inactiveValue});
        }

        for (auto& [line, activeValue, inactiveValue] : lines)
        {
            line.request(
                {"flashrom-wrapper", gpiod::line_request::DIRECTION_OUTPUT, {}},
                activeValue);
            requestedMuxLines.emplace_back(std::move(line), inactiveValue);
        }
        return true;
    }
    catch (const std::exception& error)
    {
        lg2::error("Failed to set SPI MUX for {NAME}: {ERROR}", "NAME", name,
                   "ERROR", error.what());
        resetSpiMux();
        return false;
    }
}

bool Spi::resetSpiMux()
{
    bool restored = true;
    for (auto& [line, value] : requestedMuxLines)
    {
        try
        {
            line.set_value(value);
        }
        catch (const std::exception& error)
        {
            lg2::error("Failed to restore SPI MUX for {NAME}: {ERROR}", "NAME",
                       name, "ERROR", error.what());
            restored = false;
        }
        line.release();
    }
    requestedMuxLines.clear();
    return restored;
}

bool Spi::checkDumpFiles()
{
    // Check if we need to clean up old dump files to avoid space issues
    if (dumpFiles.size() >= maxSpiDumps)
    {
        lg2::info(
            "[SPI: {NAME}] Cleaning up old dump file, current count: {COUNT}, max: {MAX}",
            "NAME", name, "COUNT", dumpFiles.size(), "MAX", maxSpiDumps);

        auto [oldFile, oldFd] = dumpFiles.front();

        // Close the file descriptor first to ensure disk space is released
        if (oldFd >= 0)
        {
            if (close(oldFd) == 0)
            {
                lg2::info("[SPI: {NAME}] Closed file descriptor for: {FILE}",
                          "NAME", name, "FILE", oldFile);
            }
            else
            {
                lg2::warning(
                    "[SPI: {NAME}] Failed to close file descriptor for: {FILE}, error: {ERR}",
                    "NAME", name, "FILE", oldFile, "ERR", strerror(errno));
            }
        }

        if (std::remove(oldFile.c_str()) == 0)
        {
            lg2::info("[SPI: {NAME}] Removed old dump file: {FILE}", "NAME",
                      name, "FILE", oldFile);
        }
        else
        {
            lg2::warning(
                "[SPI: {NAME}] Failed to remove old dump file: {FILE}, error: {ERR}",
                "NAME", name, "FILE", oldFile, "ERR", strerror(errno));
        }
        dumpFiles.pop_front();
    }

    return true;
}

std::string Spi::detectChipModel()
{
    lg2::info("[SPI: {NAME}] Detecting chip model...", "NAME", name);

    // Build flashrom command without -c parameter to auto-detect chip
    const auto programmerWithDevInfo = getFlashromProgrammer();

    std::vector<std::string> args = {"-p", programmerWithDevInfo};

    lg2::info("[SPI: {NAME}] Running detection with programmer: {PROG}", "NAME",
              name, "PROG", programmerWithDevInfo);

    try
    {
        // Create pipe for capturing stdout
        boost::asio::readable_pipe stdoutPipe(
            getAsioConnection()->get_io_context());

        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(10);
        currentProcess = std::make_shared<boost::process::v2::process>(
            getAsioConnection()->get_io_context(), "/usr/sbin/flashrom", args,
            boost::process::v2::process_stdio{
                .in = nullptr, .out = stdoutPipe, .err = nullptr});

        std::string output;
        std::array<char, 1024> buffer;
        while (std::chrono::steady_clock::now() < deadline)
        {
            if (!stdoutPipe.is_open())
            {
                // EOF can precede process exit. Check without blocking.
                boost::system::error_code ec;
                if (!currentProcess->running(ec) && !ec)
                {
                    currentProcess.reset();
                    break;
                }
                if (ec && ec != boost::system::errc::interrupted)
                {
                    lg2::error("[SPI: {NAME}] Error waiting for chip probe: "
                               "{ERR}",
                               "NAME", name, "ERR", ec.message());
                    return "";
                }
                std::this_thread::sleep_until(
                    std::min(deadline, std::chrono::steady_clock::now() +
                                           std::chrono::milliseconds(10)));
                continue;
            }

            const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now());
            if (remaining.count() <= 0)
            {
                break;
            }
            pollfd fd{stdoutPipe.native_handle(), POLLIN, 0};
            const int ready =
                ::poll(&fd, 1, static_cast<int>(remaining.count()));
            if (ready == 0)
            {
                break;
            }
            if (ready < 0 && errno == EINTR)
            {
                continue;
            }
            const auto count =
                ready < 0 ? -1 : ::read(fd.fd, buffer.data(), buffer.size());
            if (count < 0)
            {
                if (errno == EINTR || errno == EAGAIN)
                {
                    continue;
                }
                lg2::error("[SPI: {NAME}] Error reading chip probe: {ERR}",
                           "NAME", name, "ERR", strerror(errno));
                return "";
            }
            if (count == 0)
            {
                stdoutPipe.close();
            }
            else
            {
                output.append(buffer.data(), count);
            }
        }

        if (currentProcess)
        {
            lg2::error("[SPI: {NAME}] Chip detection timed out", "NAME", name);
            // The caller stops the child before releasing the mux and port.
            return "";
        }

        lg2::info("[SPI: {NAME}] Flashrom detection output: {OUTPUT}", "NAME",
                  name, "OUTPUT", output);

        // Parse output to find chip model
        // Looking for pattern: Found ... flash chip "CHIP_MODEL"
        std::regex chipPattern(R"(Found .* flash chip \"([^\"]+)\")");
        std::smatch matches;

        if (std::regex_search(output, matches, chipPattern))
        {
            std::string detectedChip = matches[1].str();
            lg2::info("[SPI: {NAME}] Detected chip model: {CHIP}", "NAME", name,
                      "CHIP", detectedChip);
            return detectedChip;
        }

        lg2::error(
            "[SPI: {NAME}] Failed to parse chip model from flashrom output",
            "NAME", name);
        return "";
    }
    catch (const std::exception& e)
    {
        lg2::error("[SPI: {NAME}] Exception during chip detection: {ERR}",
                   "NAME", name, "ERR", e.what());
        return "";
    }
}

/**
 * @brief function to initialize dump folder globally
 *
 * @return bool True if initialization successful, false otherwise
 */
bool initDumpFolder()
{
    struct stat st;

    if (stat(spiDumpDir, &st) != 0)
    {
        // Directory doesn't exist, create it
        if (mkdir(spiDumpDir, 0755) != 0)
        {
            lg2::error("Failed to create dump directory {DIR}: {ERR}", "DIR",
                       spiDumpDir, "ERR", strerror(errno));
            return false;
        }
        lg2::info("Created dump directory: {DIR}", "DIR", spiDumpDir);
    }
    else if (!S_ISDIR(st.st_mode))
    {
        lg2::error("{DIR} exists but is not a directory", "DIR", spiDumpDir);
        return false;
    }
    else
    {
        lg2::info("Dump directory already exists: {DIR}", "DIR", spiDumpDir);

        // Clean all files in the directory
        DIR* dir = opendir(spiDumpDir);
        if (dir == nullptr)
        {
            lg2::error("Failed to open directory {DIR}: {ERR}", "DIR",
                       spiDumpDir, "ERR", strerror(errno));
            return false;
        }

        struct dirent* entry;

        while ((entry = readdir(dir)) != nullptr)
        {
            // Skip . and .. entries
            if (strcmp(entry->d_name, ".") == 0 ||
                strcmp(entry->d_name, "..") == 0)
            {
                continue;
            }

            std::string filePath =
                std::string(spiDumpDir) + "/" + entry->d_name;
            if (std::remove(filePath.c_str()) == 0)
            {
                lg2::info("Removed existing file: {FILE}", "FILE", filePath);
            }
            else
            {
                lg2::warning("Failed to remove file: {FILE}, error: {ERR}",
                             "FILE", filePath, "ERR", strerror(errno));
            }
        }

        closedir(dir);
    }
    return true;
}

/**
 * @brief function to get string property from D-Bus interface map
 *
 * @param interfaces The interface map containing properties
 * @param interface The interface name to look up
 * @param property The property name to retrieve
 * @return std::string The property value, empty string if not found
 */
std::string getString(const InterfaceMap& interfaces,
                      const Interface& interface, const Property& property)
{
    try
    {
        return std::get<std::string>(interfaces.at(interface).at(property));
    }
    catch (std::exception& e)
    {
        lg2::error("Failed to get property {NAME}. {ERR}", "NAME", property,
                   "ERR", e.what());
        return {};
    }
}

/**
 * @brief function to get uint64_t property from D-Bus interface map
 *
 * @param interfaces The interface map containing properties
 * @param interface The interface name to look up
 * @param property The property name to retrieve
 * @return uint64_t The property value, 0 if not found
 */
std::uint64_t getUint64(const InterfaceMap& interfaces,
                        const Interface& interface, const Property& property)
{
    try
    {
        return std::get<uint64_t>(interfaces.at(interface).at(property));
    }
    catch (std::exception& e)
    {
        lg2::error("Failed to get property {NAME}. {ERR}", "NAME", property,
                   "ERR", e.what());
        return {};
    }
}

/**
 * @brief function to populate SPI objects from Entity Manager configuration
 *
 * @return void
 */
void populateSpiObjects()
{
    if (shuttingDown)
    {
        return;
    }

    auto dbusUtil = nvidia::software::updater::DBUSUtils(getBus());
    const auto managedObjects =
        dbusUtil.getManagedObjects(entityManagerService, inventoryRootPath);

    for (const auto& [emObjectPath, interfaces] : managedObjects)
    {
        if (interfaces.contains(spiObjectInterfaces))
        {
            const auto usbPort =
                getString(interfaces, spiObjectInterfaces, "USBPort");
            const auto name =
                getString(interfaces, spiObjectInterfaces, "Name");
            const auto programmer =
                getString(interfaces, spiObjectInterfaces, "Programmer");
            const auto type =
                getString(interfaces, spiObjectInterfaces, "Type");
            const auto inventoryObjPath =
                getString(interfaces, spiObjectInterfaces, "InventoryObjPath");

            const auto usbRootHub = nvidia::software::updater::em_recovery::str(
                nvidia::software::updater::em_recovery::prop(
                    interfaces, spiObjectInterfaces,
                    nvidia::software::updater::em_recovery::spiUsbRootHub));
            std::vector<MuxGpioConfig> muxGpios;
            for (auto i = 0; i < maxGpios; i++)
            {
                auto gpioCfgInterface = std::string(spiObjectInterfaces) +
                                        ".Gpio" + std::to_string(i);
                if (interfaces.contains(gpioCfgInterface))
                {
                    muxGpios.push_back({
                        getString(interfaces, gpioCfgInterface, "GpioLine"),
                        getString(interfaces, gpioCfgInterface,
                                  "ActiveValue") == "high",
                        getString(interfaces, gpioCfgInterface,
                                  "DeactiveValue") == "high",
                    });
                }
                else
                {
                    break;
                }
            }

            if (programmer == "linux_spi" &&
                (usbRootHub.empty() || muxGpios.empty() ||
                 !interfaces.at(spiObjectInterfaces).contains("ChipSelect")))
            {
                lg2::error("Incomplete native SPI configuration for {NAME}",
                           "NAME", name);
                continue;
            }

            const auto chipSelect = std::to_string(
                getUint64(interfaces, spiObjectInterfaces, "ChipSelect"));
            auto chassisName = emObjectPath.parent_path().filename();
            auto objPath = inventoryObjPath + "/" + chassisName + "/SPI";
            if (spiDevicePaths.contains(objPath))
            {
                continue;
            }

            lg2::info("[SPI: {NAME}] Creating SPI object: {OBJ_PATH}", "NAME",
                      chassisName, "OBJ_PATH", objPath);
            spiDevices.push_back(std::make_unique<Spi>(
                getBus(), objPath, usbPort, chassisName, programmer, type,
                chipSelect, usbRootHub, std::move(muxGpios)));
            spiDevicePaths.insert(objPath);
        }
    }
}

std::unique_ptr<boost::asio::steady_timer> spiRetryTimer;
size_t spiRetries = 0;
bool spiRetryPending = false;

/**
 * @brief Poll for the USB bus number of an SPI device that was withheld
 *
 * Nothing signals usb<N>/busnum appearing after the transport interface, so
 * populate again every few seconds while a record is withheld for that reason.
 */
void scheduleSpiRetry()
{
    namespace rec = nvidia::software::updater::em_recovery;
    if (!spiRetryTimer)
    {
        return;
    }
    // A fully populated snapshot ends the episode even while a timer is
    // pending, so the next withheld record starts with a fresh budget.
    if (rec::withheldRecords() == 0)
    {
        spiRetries = 0;
    }
    // At most one timer is armed, and it is not armed for an attempt that
    // cannot be made.
    if (spiRetryPending || !rec::busRetryDue(spiRetries))
    {
        return;
    }
    spiRetryPending = true;
    spiRetryTimer->expires_after(
        std::chrono::seconds(rec::busRetryIntervalSeconds));
    spiRetryTimer->async_wait([](const boost::system::error_code& ec) {
        spiRetryPending = false;
        if (ec)
        {
            return;
        }
        populateSpiObjects();
        scheduleSpiRetry();
    });
}

/**
 * @brief Populate existing SPI objects and monitor for newly added objects
 *
 * @return void
 */
void tryPopulateSpiObjects()
{
    spiRetryTimer = std::make_unique<boost::asio::steady_timer>(
        getAsioConnection()->get_io_context());

    // Install the match before enumerating existing objects to avoid missing an
    // SPI configuration that Entity Manager adds during initial discovery.
    inventoryObjectMatch = std::make_unique<sdbusplus::bus::match_t>(
        getBus(), MatchRules::interfacesAdded(inventoryRootPath),
        []([[maybe_unused]] sdbusplus::message::message& msg) {
            sdbusplus::object_path objPath;
            std::map<std::string, std::map<std::string, Value>> interfaces;
            msg.read(objPath, interfaces);

            // The SPI record can arrive before its transport or first GPIO.
            // Re-read the snapshot when either dependent interface appears.
            if (interfaces.contains(spiObjectInterfaces) ||
                interfaces.contains(std::string(spiObjectInterfaces) +
                                    ".Gpio0") ||
                nvidia::software::updater::em_recovery::completesSpi(
                    interfaces))
            {
                populateSpiObjects();
                scheduleSpiRetry();
            }
        });

    populateSpiObjects();
    scheduleSpiRetry();
}

// Keep the event loop alive until child exit callbacks and cleanup retries
// have restored every requested mux. Stopping io_context earlier skips them.
static void waitForSpiShutdown(boost::asio::steady_timer& timer)
{
    if (std::ranges::none_of(spiDevices, [](const auto& spi) {
            return spi->hasActiveOperation();
        }))
    {
        lg2::info("SPI shutdown cleanup complete");
        getAsioConnection()->get_io_context().stop();
        return;
    }
    timer.expires_after(std::chrono::milliseconds(100));
    timer.async_wait([&timer](const boost::system::error_code& ec) {
        if (!ec)
        {
            waitForSpiShutdown(timer);
        }
    });
}

static void beginSpiShutdown(boost::asio::steady_timer& timer)
{
    if (shuttingDown)
    {
        return;
    }
    shuttingDown = true;
    inventoryObjectMatch.reset();
    lg2::info("Stopping flashrom-wrapper; waiting for active SPI cleanup");
    for (const auto& spi : spiDevices)
    {
        spi->stopForShutdown();
    }
    waitForSpiShutdown(timer);
}

/**
 * @brief main function to start the flashrom-wrapper service
 *
 * @return int Exit code (0 for success, EXIT_FAILURE for error)
 */
int main()
{
    lg2::info("Starting flashrom-wrapper service...");

    try
    {
        auto& conn = getAsioConnection();
        sdbusplus::asio::object_server objServer(conn);

        auto& bus = getBus();
        bus.request_name("com.Nvidia.FlashromWrapper");

        if (!initDumpFolder())
        {
            lg2::error("Failed to initialize dump folder");
            return EXIT_FAILURE;
        }

        boost::asio::steady_timer shutdownTimer(conn->get_io_context());
        boost::asio::signal_set signals(conn->get_io_context(), SIGTERM,
                                        SIGINT);
        signals.async_wait(
            [&shutdownTimer](const boost::system::error_code& ec, int signal) {
                if (!ec)
                {
                    lg2::info("Received signal {SIGNAL}; starting SPI shutdown",
                              "SIGNAL", signal);
                    beginSpiShutdown(shutdownTimer);
                }
            });

        tryPopulateSpiObjects();
        conn->get_io_context().run();

        return 0;
    }
    catch (const std::exception& e)
    {
        lg2::error("Exception: {ERR}", "ERR", e.what());
        return EXIT_FAILURE;
    }
}
