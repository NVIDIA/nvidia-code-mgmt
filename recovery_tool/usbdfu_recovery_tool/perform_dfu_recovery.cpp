// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.
// All rights reserved.

#include "perform_dfu_recovery.hpp"

#include "process_utils.hpp"
#include "usb_sysfs.hpp"

#include <phosphor-logging/lg2.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace
{

constexpr auto gpioConsumer = "usbdfu-recovery";

inline std::uint8_t code(USBDFURecoveryErrorCode c)
{
    return static_cast<std::uint8_t>(c);
}

} // namespace

// static
bool UsbDfuRecovery::setFailure(nlohmann::json& out, const std::string& error,
                                USBDFURecoveryErrorCode errorCode)
{
    out["Status"] = "Failed";
    out["Error"] = error;
    out["ErrorCode"] = code(errorCode);
    return false;
}

// static
bool UsbDfuRecovery::setFailure(nlohmann::json& out, const std::string& error)
{
    out["Status"] = "Failed";
    out["Error"] = error;
    return false;
}

// static
bool UsbDfuRecovery::failStep(nlohmann::json& out, const char* step,
                              const nlohmann::json& stepResult,
                              const std::string& fallback,
                              USBDFURecoveryErrorCode fallbackCode)
{
    out["Steps"][step] = "Failed";
    return setFailure(out, stepResult.value("Error", fallback),
                      static_cast<USBDFURecoveryErrorCode>(
                          stepResult.value("ErrorCode", code(fallbackCode))));
}

// static
bool UsbDfuRecovery::pollUntil(int timeoutMs, int intervalMs,
                               const std::function<bool()>& ready)
{
    using namespace std::chrono;
    const int timeout = std::max(0, timeoutMs);
    const int interval = std::max(1, intervalMs);
    // Two clocks: `elapsed` sums the naps (deterministic under the test
    // sleep wrapper); the steady_clock deadline also charges the time
    // `ready()` itself spends, e.g. a slow `dfu-util -l`.
    const auto deadline = steady_clock::now() + milliseconds(timeout);
    for (int elapsed = 0;;)
    {
        if (ready())
        {
            return true;
        }
        if (elapsed >= timeout || steady_clock::now() >= deadline)
        {
            return false;
        }
        const int nap = std::min(interval, timeout - elapsed);
        std::this_thread::sleep_for(milliseconds(nap));
        elapsed += nap;
    }
}

UsbDfuRecovery::UsbDfuRecovery(const Config& config) :
    config_(config),
    captureFn_(config.dfuListCapture
                   ? config.dfuListCapture
                   : usbdfu::CaptureFn(
                         [](const std::vector<std::string>& argv, int timeout) {
                             return usbdfu::process::capture(argv, timeout);
                         }))
{}

// static
gpiod::line UsbDfuRecovery::requestOutputLine(const std::string& pinName,
                                              int value,
                                              std::string& errorMsg) noexcept
{
    gpiod::line line;
    try
    {
        // find_line() opens every gpiochip and may throw (e.g. EACCES).
        line = gpiod::find_line(pinName);
    }
    catch (const std::exception& e)
    {
        errorMsg = "GPIO lookup failed for " + pinName + ": " + e.what();
        return {};
    }
    if (!line)
    {
        errorMsg = "GPIO line not found: " + pinName;
        return {};
    }
    try
    {
        line.request({gpioConsumer, gpiod::line_request::DIRECTION_OUTPUT, 0});
        line.set_value(value);
    }
    catch (const std::exception& e)
    {
        errorMsg = "Failed to drive GPIO " + pinName + "=" +
                   std::to_string(value) + ": " + e.what();
        return {};
    }
    return line;
}

bool UsbDfuRecovery::pulseReset() noexcept
{
    const int asserted = usbdfu::gpioActive(config_.resetActiveLow);
    const int released = usbdfu::gpioInactive(config_.resetActiveLow);
    lg2::debug("Pulsing reset GPIO {GPIO}: {ON} -> {PULSE}s -> {OFF}", "GPIO",
               config_.resetGpioName, "ON", asserted, "PULSE",
               usbdfu::timing::resetPulseSecs, "OFF", released);
    std::string err;
    gpiod::line line = requestOutputLine(config_.resetGpioName, asserted, err);
    if (!line)
    {
        lg2::error("Pulse reset failed: {ERR}", "ERR", err);
        return false;
    }
    std::this_thread::sleep_for(
        std::chrono::seconds(usbdfu::timing::resetPulseSecs));
    try
    {
        line.set_value(released);
    }
    catch (const std::exception& e)
    {
        lg2::error("Failed to release reset GPIO: {ERR}", "ERR", e.what());
        return false;
    }
    return true;
}

bool UsbDfuRecovery::runDfuUtil(const std::vector<std::string>& dfuUtilArgs,
                                int timeoutSecs, nlohmann::json& out) noexcept
{
    std::vector<std::string> argv = {config_.dfuUtilPath};
    argv.insert(argv.end(), dfuUtilArgs.begin(), dfuUtilArgs.end());

    std::string cmdLog = config_.dfuUtilPath;
    for (const auto& a : dfuUtilArgs)
    {
        cmdLog += " " + a;
    }
    lg2::info("Running: {CMD} (timeout {T}s)", "CMD", cmdLog, "T", timeoutSecs);
    lastCommand_ = cmdLog;

    // dfu-util puts every useful diagnostic ("No DFU capable USB device",
    // "Cannot set alternate interface: LIBUSB_ERROR_OTHER") on stderr, so
    // capture it and keep the tail for the journal and the JSON result.
    int exitCode = -1;
    auto output = usbdfu::process::capture(argv, timeoutSecs, &exitCode);
    // dfu-util can exit zero after printing dfuERROR, so the status alone is
    // not a result: a failed manifestation would be reported as success.
    // Only the final state counts -- dfu-util prints one "DFU state(...)"
    // line per poll, and an earlier dfuERROR it then cleared is not a
    // failure.
    const auto lastState =
        output ? output->rfind("DFU state(") : std::string::npos;
    const bool reportedDfuError =
        lastState != std::string::npos &&
        output->find("dfuERROR", lastState) != std::string::npos;
    if (output && exitCode == 0 && !reportedDfuError)
    {
        return true;
    }
    if (reportedDfuError)
    {
        lg2::error("dfu-util reported dfuERROR despite exit code {E}", "E",
                   exitCode);
    }

    std::string tail;
    if (output)
    {
        std::vector<std::string> lines;
        std::istringstream in(*output);
        for (std::string line; std::getline(in, line);)
        {
            if (!line.empty())
            {
                lines.push_back(line);
            }
        }
        constexpr size_t maxLines = 5;
        size_t first = lines.size() > maxLines ? lines.size() - maxLines : 0;
        for (size_t i = first; i < lines.size(); ++i)
        {
            tail += (tail.empty() ? "" : " | ") + lines[i];
        }
    }
    lg2::error("dfu-util failed (exit {CODE}): {CMD}; output: {OUT}", "CODE",
               exitCode, "CMD", cmdLog, "OUT",
               tail.empty() ? std::string("<none>") : tail);
    out["Error"] = "dfu-util failed: " + cmdLog;
    out["DfuUtilExitCode"] = exitCode;
    out["DfuUtilOutput"] = tail;
    return false;
}

UsbDfuRecovery::DfuTransferParams
    UsbDfuRecovery::transferParams(DfuTransfer transfer) const
{
    switch (transfer)
    {
        case DfuTransfer::FirmwareImage:
        {
            std::vector<std::string> args = {"-a", config_.dfuAltSetting};
            // recovery_both writes each chip in turn, so it needs twice the
            // ceiling.
            const int chipSelects =
                config_.dfuAltSetting == usbdfu::bothChipSelectsAlt ? 2 : 1;
            return {"Firmware image", std::move(args),
                    config_.flashTimeoutSecs * chipSelects};
        }
        case DfuTransfer::BundleStage:
        default:
            return {"Bundle binary", {}, config_.bundleStepTimeoutSecs};
    }
}

bool UsbDfuRecovery::runDfuDownload(DfuTransfer transfer,
                                    const std::string& filePath,
                                    nlohmann::json& out)
{
    const DfuTransferParams params = transferParams(transfer);

    // File existence is a precondition established by preflightChecks().
    std::vector<std::string> args(params.dfuUtilArgs);
    args.push_back("-D");
    args.push_back(filePath);

    nlohmann::json dfuOut;
    if (!runDfuUtil(args, params.timeoutSecs, dfuOut))
    {
        out["Status"] = "Failed";
        out["Error"] = dfuOut.value("Error", "dfu-util download failed for " +
                                                 params.label);
        if (dfuOut.contains("DfuUtilOutput"))
        {
            out["DfuUtilOutput"] = dfuOut["DfuUtilOutput"];
            out["DfuUtilExitCode"] = dfuOut["DfuUtilExitCode"];
        }
        return false;
    }
    return true;
}

bool UsbDfuRecovery::setRecoveryStrap(int recoveryValue, nlohmann::json& out,
                                      bool pulseResetAfter)
{
    // Release any lines held by a previous call before re-acquiring.
    session_.release();

    std::string err;
    session_.spiMuxLine = requestOutputLine(config_.spiMuxGpioName, 0, err);
    if (!session_.spiMuxLine)
    {
        return setFailure(out, "Failed to set SPI MUX GPIO: " + err);
    }

    const int recoveryLevel =
        recoveryValue ? usbdfu::gpioActive(config_.recoveryActiveLow)
                      : usbdfu::gpioInactive(config_.recoveryActiveLow);
    session_.recoveryLine =
        requestOutputLine(config_.recoveryGpioName, recoveryLevel, err);
    if (!session_.recoveryLine)
    {
        session_.release();
        return setFailure(out,
                          std::string(recoveryValue ? "Failed to assert"
                                                    : "Failed to deassert") +
                              " recovery GPIO: " + err);
    }

    std::this_thread::sleep_for(
        std::chrono::seconds(usbdfu::timing::strapSettleSecs));

    // The strap is a hardware strap sampled at reset: the pulse is what makes
    // the HMC take the new value.  Callers that only need the lines held
    // (HMC already in DFU) skip it.
    if (pulseResetAfter && !pulseReset())
    {
        session_.release();
        return setFailure(out, "Failed to pulse reset GPIO: " +
                                   config_.resetGpioName);
    }

    out["Status"] = "Successful";
    return true;
}

bool UsbDfuRecovery::waitForDfuEnumeration(nlohmann::json& out)
{
    lg2::info("Waiting up to {T}s for HMC to enumerate as USB DFU device "
              "{VID}:{PID}",
              "T", config_.dfuEnumerationTimeoutSecs, "VID",
              config_.dfuVendorId, "PID", config_.dfuProductId);

    const bool enumerated =
        pollUntil(config_.dfuEnumerationTimeoutSecs * 1000,
                  config_.dfuEnumerationPollMs, [this] {
                      return usb_sysfs::findDevice(
                                 config_.usbSysfsRoot, config_.dfuVendorId,
                                 config_.dfuProductId, config_.usbPortFilter)
                          .has_value();
                  });
    if (enumerated)
    {
        lg2::info("USB DFU device {VID}:{PID} enumerated", "VID",
                  config_.dfuVendorId, "PID", config_.dfuProductId);
        return true;
    }

    out["Status"] = "Failed";
    out["Error"] = "HMC did not enumerate as USB DFU device " +
                   config_.dfuVendorId + ":" + config_.dfuProductId +
                   " within " +
                   std::to_string(config_.dfuEnumerationTimeoutSecs) + "s";
    out["ErrorCode"] = code(USBDFURecoveryErrorCode::DfuEnumerationFailed);
    return false;
}

bool UsbDfuRecovery::assertRecoveryMode(nlohmann::json& out)
{
    out.clear();

    lg2::info("Asserting HMC recovery mode");

    if (!setRecoveryStrap(1, out))
    {
        out["ErrorCode"] = code(USBDFURecoveryErrorCode::GPIOAssertFailed);
        return false;
    }

    if (!waitForDfuEnumeration(out))
    {
        return false;
    }

    out["Status"] = "Successful";
    return true;
}

bool UsbDfuRecovery::deassertRecoveryMode(nlohmann::json& out)
{
    out.clear();

    lg2::info("Deasserting HMC recovery mode");

    // Re-acquire with recovery=0, then release immediately -- GPIOs are only
    // needed long enough to let the reset pulse observe the deasserted strap.
    if (!setRecoveryStrap(0, out))
    {
        out["ErrorCode"] = code(USBDFURecoveryErrorCode::GPIODeassertFailed);
        return false;
    }

    session_.release();

    out["Status"] = "Successful";
    return true;
}

bool UsbDfuRecovery::forceRecoveryMode(nlohmann::json& out)
{
    bool ok = assertRecoveryMode(out);
    // Reset only after a DFU timeout, so the HMC boots normally again
    const bool resetAfter =
        !ok && out.value("ErrorCode", std::uint8_t{0}) ==
                   code(USBDFURecoveryErrorCode::DfuEnumerationFailed);
    nlohmann::json release;
    if (!setRecoveryStrap(0, release, resetAfter))
    {
        lg2::warning("Releasing the HMC recovery strap failed: {ERR}", "ERR",
                     release.value("Error", "unknown error"));
        if (ok)
        {
            out = std::move(release);
            ok = false;
        }
    }
    session_.release();
    return ok;
}

bool UsbDfuRecovery::runPreliminaryBundle(
    const std::vector<std::filesystem::path>& bundle, nlohmann::json& out)
{
    out.clear();

    lg2::info("Running preliminary DFU bundle ({COUNT} binaries)", "COUNT",
              bundle.size());

    for (size_t i = 0; i < bundle.size(); ++i)
    {
        lg2::info("[{SEQ}/{TOT}] dfu-util -D {FILE}", "SEQ", i + 1, "TOT",
                  bundle.size(), "FILE", bundle[i].filename().string());

        nlohmann::json s;
        if (!runDfuDownload(DfuTransfer::BundleStage, bundle[i].string(), s))
        {
            out["Status"] = "Failed";
            out["FailedStep"] = static_cast<int>(i + 1);
            out["FailedBinary"] = bundle[i].filename().string();
            out["Error"] = s.value("Error", "dfu-util download failed");
            out["ErrorCode"] = code(USBDFURecoveryErrorCode::BundleSendFailed);
            return false;
        }

        if (i + 1 < bundle.size())
        {
            lg2::debug("Sleeping {DELAY}s before next bundle step", "DELAY",
                       config_.bundleStepDelaySecs);
            std::this_thread::sleep_for(
                std::chrono::seconds(config_.bundleStepDelaySecs));
        }
    }

    out["Status"] = "Successful";
    return true;
}

// static
bool UsbDfuRecovery::prepareFlashImage(const std::string& imagePath,
                                       std::uintmax_t lengthBytes,
                                       StagedImage& staged, nlohmann::json& out)
{
    std::error_code ec;
    const std::filesystem::path src(imagePath);

    // Existence is a precondition checked by preflightChecks(); file_size()
    // reports a missing or unreadable image here anyway.
    const auto size = std::filesystem::file_size(src, ec);
    if (ec)
    {
        return setFailure(out, "Cannot stat firmware image " + imagePath +
                                   ": " + ec.message());
    }

    staged.path = src;
    staged.sizeBytes = size;
    staged.temporary = false;

    if (lengthBytes == 0 || size <= lengthBytes)
    {
        return true;
    }

    // dfu-util has no download-length option and the DFU target is exactly the
    // protected prefix.  Packages already ship at that size and return above,
    // so only a full-flash image gets here; write the prefix directly.
    std::filesystem::path tmp = src;
    tmp += ".dfu";
    {
        std::ifstream in(src, std::ios::binary);
        std::ofstream outFile(tmp, std::ios::binary | std::ios::trunc);
        if (!in || !outFile)
        {
            return setFailure(out, "Failed to stage truncated firmware image " +
                                       tmp.string());
        }
        std::vector<char> buf(1U << 20);
        std::uintmax_t remaining = lengthBytes;
        while (remaining > 0)
        {
            const std::streamsize chunk = static_cast<std::streamsize>(
                std::min<std::uintmax_t>(remaining, buf.size()));
            if (!in.read(buf.data(), chunk) ||
                !outFile.write(buf.data(), chunk))
            {
                return setFailure(out,
                                  "Failed to stage truncated firmware image " +
                                      tmp.string());
            }
            remaining -= static_cast<std::uintmax_t>(chunk);
        }
    }
    staged.path = tmp;
    staged.temporary = true;
    staged.sizeBytes = lengthBytes;

    lg2::info("Staged truncated firmware image {PATH}: sending {SENT} of "
              "{TOTAL} bytes (persistent tail excluded)",
              "PATH", tmp.string(), "SENT", lengthBytes, "TOTAL", size);
    return true;
}

bool UsbDfuRecovery::flashFirmware(const std::string& imagePath,
                                   nlohmann::json& out)
{
    out.clear();

    StagedImage staged;
    if (!prepareFlashImage(imagePath, config_.flashLengthBytes, staged, out))
    {
        out["ErrorCode"] = code(USBDFURecoveryErrorCode::FirmwareFlashFailed);
        return false;
    }

    lg2::info("Flashing firmware SPI image: dfu-util -a {ALT} -D {PATH} "
              "({BYTES} bytes)",
              "ALT", config_.dfuAltSetting, "PATH", staged.path.string(),
              "BYTES", staged.sizeBytes);

    nlohmann::json s;
    if (!runDfuDownload(DfuTransfer::FirmwareImage, staged.path.string(), s))
    {
        return setFailure(out,
                          s.value("Error", "dfu-util firmware flash failed"),
                          USBDFURecoveryErrorCode::FirmwareFlashFailed);
    }

    out["Status"] = "Successful";
    out["DfuAlt"] = config_.dfuAltSetting;
    out["FlashedBytes"] = staged.sizeBytes;

    // The transfer only streams the image into the HMC's DRAM.  Recovery
    // U-Boot begins authenticating and programming SPI when the DFU session
    // ends, so it must be told the transfer is finished.  A bare `-e` fails
    // with "More than one DFU capable USB device found" because recovery
    // U-Boot exposes recovery_cs0/cs1/both and fw_logs_cs0/cs1, so the alt
    // setting is always passed.
    if (config_.detachAfterFlash)
    {
        lg2::info("Closing the DFU session");
        nlohmann::json detach;
        if (!runDfuUtil({"-a", config_.dfuAltSetting, "-e"},
                        config_.dfuListTimeoutSecs, detach))
        {
            return setFailure(out,
                              detach.value("Error",
                                           "Failed to detach the DFU session; "
                                           "recovery U-Boot will not program "
                                           "SPI"),
                              USBDFURecoveryErrorCode::FirmwareFlashFailed);
        }
    }
    return true;
}

bool UsbDfuRecovery::preflightChecks(
    const std::string& fwspiImage,
    const std::vector<std::filesystem::path>& bundle, nlohmann::json& out) const
{
    std::error_code ec;
    if (!std::filesystem::is_regular_file(fwspiImage, ec))
    {
        return setFailure(out, "Firmware image not found: " + fwspiImage,
                          USBDFURecoveryErrorCode::FirmwareFlashFailed);
    }
    if (bundle.empty())
    {
        return setFailure(out, "Preliminary bundle is empty",
                          USBDFURecoveryErrorCode::InvalidConfiguration);
    }
    for (const auto& binPath : bundle)
    {
        if (!std::filesystem::is_regular_file(binPath, ec))
        {
            return setFailure(out,
                              "Bundle binary not found: " + binPath.string(),
                              USBDFURecoveryErrorCode::BundleSendFailed);
        }
    }
    return true;
}

usbdfu::RecoveryStatus UsbDfuRecovery::probeStatus() const
{
    usbdfu::StatusConfig sc;
    sc.usbSysfsRoot = config_.usbSysfsRoot;
    sc.bootRomId = usbdfu::UsbId{config_.dfuVendorId, config_.dfuProductId};
    sc.functionalId = config_.functionalUsbId;
    sc.usbPortFilter = config_.usbPortFilter;
    sc.dfuUtilPath = config_.dfuUtilPath;
    sc.dfuListTimeoutSecs = config_.dfuListTimeoutSecs;
    return usbdfu::getRecoveryStatus(sc, captureFn_);
}

bool UsbDfuRecovery::waitForRecoveryExit(nlohmann::json& out)
{
    lg2::info("Waiting up to {T}s for the HMC to leave USB DFU mode", "T",
              config_.postRecoveryVerifyTimeoutSecs);
    const bool gone =
        pollUntil(config_.postRecoveryVerifyTimeoutSecs * 1000,
                  config_.postRecoveryVerifyPollMs, [this] {
                      return !usb_sysfs::findDevice(
                          config_.usbSysfsRoot, config_.dfuVendorId,
                          config_.dfuProductId, config_.usbPortFilter);
                  });
    if (gone)
    {
        out["DfuDeviceGone"] = true;
        return true;
    }
    out["Status"] = "Failed";
    out["DfuDeviceGone"] = false;
    out["Error"] = "HMC still enumerates as USB DFU device " +
                   config_.dfuVendorId + ":" + config_.dfuProductId + " " +
                   std::to_string(config_.postRecoveryVerifyTimeoutSecs) +
                   "s after recovery";
    out["ErrorCode"] =
        code(USBDFURecoveryErrorCode::RecoveryVerificationFailed);
    return false;
}

bool UsbDfuRecovery::waitForRecoveryUBoot(nlohmann::json& out)
{
    if (config_.uBootDfuTimeoutSecs <= 0)
    {
        return true;
    }
    lg2::info("Waiting up to {T}s for recovery U-Boot to expose the DFU flash "
              "targets",
              "T", config_.uBootDfuTimeoutSecs);
    std::vector<std::string> argv = {config_.dfuUtilPath, "-l"};
    if (!config_.usbPortFilter.empty())
    {
        argv.push_back("-p");
        argv.push_back(config_.usbPortFilter);
    }
    std::vector<std::string> names;
    const bool ready =
        pollUntil(config_.uBootDfuTimeoutSecs * 1000,
                  config_.uBootDfuPollSecs * 1000, [&] {
                      if (!captureFn_)
                      {
                          return false;
                      }
                      auto listing =
                          captureFn_(argv, config_.dfuListTimeoutSecs);
                      if (!listing)
                      {
                          return false;
                      }
                      names.clear();
                      bool found = false;
                      for (const auto& alt : usbdfu::parseDfuUtilList(*listing))
                      {
                          names.push_back(alt.name);
                          found = found || usbdfu::isRecoveryAlt(alt.name);
                      }
                      return found;
                  });
    if (ready)
    {
        lg2::info("Recovery U-Boot DFU targets available");
        out["DfuAltSettings"] = names;
        return true;
    }
    return setFailure(
        out,
        "Recovery U-Boot did not expose the recovery_* DFU targets within " +
            std::to_string(config_.uBootDfuTimeoutSecs) + "s",
        USBDFURecoveryErrorCode::RecoveryUBootDfuTimeout);
}

UsbDfuRecovery::Outcome UsbDfuRecovery::performRecovery(
    const std::string& fwspiImage,
    const std::vector<std::filesystem::path>& bundle, nlohmann::json& out,
    std::optional<usbdfu::RecoveryStatus> probed)
{
    out.clear();
    auto& steps = out["Steps"];
    auto fail = [&](const char* step, const nlohmann::json& s,
                    const char* fallback,
                    USBDFURecoveryErrorCode fallbackCode) {
        failStep(out, step, s, fallback, fallbackCode);
        out["Outcome"] = "Failed";
        return Outcome::Failed;
    };

    // Fail before touching any GPIO if the inputs are not all present.
    if (!preflightChecks(fwspiImage, bundle, out))
    {
        steps["Preflight"] = "Failed";
        out["Outcome"] = "Failed";
        return Outcome::Failed;
    }
    steps["Preflight"] = "Successful";

    // Status probe (USB descriptors only, no GPIO); callers that already
    // probed (the worker) pass their result in so the bus is read once.
    const auto status = probed ? std::move(*probed) : probeStatus();
    out["StatusCheck"] = status.toJson();
    // The probe always yields a state, but dfu-util -l may have been
    // unavailable, in which case the stage can only be "BootROM" at best.
    steps["StatusCheck"] = status.error.empty() ? "Successful" : "Inconclusive";

    if (!config_.forceRecovery &&
        status.state == usbdfu::RecoveryState::NotInRecovery)
    {
        lg2::info("HMC is healthy ({ID} on {PORT}); skipping recovery", "ID",
                  status.usbId, "PORT", status.usbPortPath);
        out["Status"] = "Skipped";
        out["Outcome"] = "Skipped";
        return Outcome::Skipped;
    }

    const bool alreadyInRecovery =
        !config_.forceRecovery &&
        status.state == usbdfu::RecoveryState::InRecovery;
    const bool uBootReady =
        alreadyInRecovery &&
        status.stage == usbdfu::RecoveryStage::RecoveryUBoot;

    if (alreadyInRecovery)
    {
        // The HMC is in DFU already: the strap was sampled at its last reset,
        // so no reset pulse (BootROM would restart; recovery U-Boot would
        // fall back to BootROM and lose the bundle) and nothing to wait for.
        // The SPI mux and the strap are still driven and held: recovery
        // U-Boot needs the HMC to own its flash, and the strap must read
        // asserted until the final deassert/reset returns the HMC to normal
        // boot.
        lg2::info("HMC already in USB DFU recovery ({STAGE}); holding the "
                  "straps without a reset pulse",
                  "STAGE", usbdfu::toString(status.stage));
        nlohmann::json s;
        if (!setRecoveryStrap(1, s, /*pulseResetAfter=*/false))
        {
            return fail("AssertRecovery", s, "setRecoveryStrap failed",
                        USBDFURecoveryErrorCode::GPIOAssertFailed);
        }
        steps["AssertRecovery"] = "Successful";
        steps["ResetPulse1"] = "Skipped";
        steps["DfuEnumeration"] = "Skipped";
    }
    else
    {
        if (config_.forceRecovery)
        {
            lg2::info("Force recovery requested; driving the recovery strap");
        }
        else
        {
            lg2::warning("HMC recovery status unknown ({ERR}); forcing "
                         "recovery via the strap",
                         "ERR", status.error);
        }
        nlohmann::json s;
        if (!assertRecoveryMode(s))
        {
            auto outcome =
                fail("AssertRecovery", s, "assertRecoveryMode failed",
                     USBDFURecoveryErrorCode::GPIOAssertFailed);
            if (s.value("ErrorCode", std::uint8_t{0}) ==
                code(USBDFURecoveryErrorCode::DfuEnumerationFailed))
            {
                // Straps were driven but the HMC never showed up: best-effort
                // return to normal boot so it is not left in recovery.
                nlohmann::json cleanup;
                deassertRecoveryMode(cleanup);
            }
            return outcome;
        }
        steps["AssertRecovery"] = "Successful";
        steps["ResetPulse1"] = "Successful";
        steps["DfuEnumeration"] = "Successful";
    }

    if (uBootReady)
    {
        lg2::info("Recovery U-Boot already exposes the DFU targets; skipping "
                  "the preliminary bundle");
        steps["PreliminaryBundle"] = "Skipped";
    }
    else
    {
        nlohmann::json s;
        if (!runPreliminaryBundle(bundle, s))
        {
            auto outcome =
                fail("PreliminaryBundle", s, "Preliminary bundle failed",
                     USBDFURecoveryErrorCode::BundleSendFailed);
            nlohmann::json cleanup;
            deassertRecoveryMode(cleanup);
            return outcome;
        }
        steps["PreliminaryBundle"] = "Successful";

        nlohmann::json w;
        if (!waitForRecoveryUBoot(w))
        {
            auto outcome = fail(
                "RecoveryUBoot", w, "recovery U-Boot DFU targets not found",
                USBDFURecoveryErrorCode::RecoveryUBootDfuTimeout);
            nlohmann::json cleanup;
            deassertRecoveryMode(cleanup);
            return outcome;
        }
        steps["RecoveryUBoot"] = "Successful";
    }

    {
        nlohmann::json s;
        if (!flashFirmware(fwspiImage, s))
        {
            auto outcome = fail("FlashFirmware", s, "Firmware flash failed",
                                USBDFURecoveryErrorCode::FirmwareFlashFailed);
            // Best-effort: deassert recovery before returning.
            nlohmann::json cleanup;
            deassertRecoveryMode(cleanup);
            return outcome;
        }
        steps["FlashFirmware"] = "Successful";
        out["DfuAlt"] = s.value("DfuAlt", config_.dfuAltSetting);
        out["FlashedBytes"] = s.value("FlashedBytes", std::uintmax_t{0});
    }

    // Programming finished inside the transfer, so reset straight away.
    {
        nlohmann::json s;
        if (!deassertRecoveryMode(s))
        {
            return fail("DeassertRecovery", s, "deassertRecoveryMode failed",
                        USBDFURecoveryErrorCode::GPIODeassertFailed);
        }
        steps["DeassertRecovery"] = "Successful";
        steps["ResetPulse2"] = "Successful";
    }

    if (config_.verifyAfterRecovery)
    {
        nlohmann::json s;
        if (!waitForRecoveryExit(s))
        {
            return fail("Verify", s, "HMC did not leave DFU mode",
                        USBDFURecoveryErrorCode::RecoveryVerificationFailed);
        }
        steps["Verify"] = "Successful";
    }

    out["Status"] = "Successful";
    out["Outcome"] = "Recovered";
    return Outcome::Recovered;
}

bool UsbDfuRecovery::performFullRecovery(
    const std::string& fwspiImage,
    const std::vector<std::filesystem::path>& bundle, nlohmann::json& out)
{
    return performRecovery(fwspiImage, bundle, out) != Outcome::Failed;
}

namespace
{

/// Read an optional polarity property; returns false if present but invalid.
bool applyPolarity(const nlohmann::json& entry, const char* property,
                   bool& dest, nlohmann::json& out)
{
    if (!entry.contains(property))
    {
        return true;
    }
    if (!entry[property].is_string())
    {
        return UsbDfuRecovery::setFailure(
            out, std::format("{} is not a string", property),
            USBDFURecoveryErrorCode::InvalidConfiguration);
    }
    auto activeLow =
        usbdfu::parseActiveLowPolarity(entry[property].get<std::string>());
    if (!activeLow)
    {
        return UsbDfuRecovery::setFailure(
            out, std::format("{} must be ActiveHigh or ActiveLow", property),
            USBDFURecoveryErrorCode::InvalidConfiguration);
    }
    dest = *activeLow;
    return true;
}

} // namespace

bool loadRecoveryConfig(const std::string& configPath,
                        const std::string& deviceName,
                        UsbDfuRecovery::Config& cfg, nlohmann::json& out)
{
    std::ifstream in(configPath);
    if (!in)
    {
        return UsbDfuRecovery::setFailure(
            out, "Recovery configuration not readable: " + configPath,
            USBDFURecoveryErrorCode::InvalidConfiguration);
    }

    nlohmann::json config = nlohmann::json::parse(in, nullptr, false);
    if (config.is_discarded() || !config.contains("Exposes") ||
        !config["Exposes"].is_array())
    {
        return UsbDfuRecovery::setFailure(
            out, "Recovery configuration has no Exposes array: " + configPath,
            USBDFURecoveryErrorCode::InvalidConfiguration);
    }

    for (const auto& entry : config["Exposes"])
    {
        if (!entry.is_object() || entry.value("Type", "") != "USBDFURecovery")
        {
            continue;
        }
        if (!deviceName.empty() && entry.value("Name", "") != deviceName)
        {
            continue;
        }

        const std::pair<const char*, std::string&> names[] = {
            {"RecoveryGpioName", cfg.recoveryGpioName},
            {"ResetGpioName", cfg.resetGpioName},
            {"SpiMuxGpioName", cfg.spiMuxGpioName},
        };
        for (const auto& [property, dest] : names)
        {
            if (!entry.contains(property) || !entry[property].is_string())
            {
                return UsbDfuRecovery::setFailure(
                    out,
                    std::format("{} missing from {} in {}", property,
                                entry.value("Name", "<unnamed>"), configPath),
                    USBDFURecoveryErrorCode::InvalidConfiguration);
            }
            dest = entry[property].get<std::string>();
        }

        if (!applyPolarity(entry, "RecoveryGpioPolarity", cfg.recoveryActiveLow,
                           out) ||
            !applyPolarity(entry, "ResetGpioPolarity", cfg.resetActiveLow, out))
        {
            return false;
        }

        // Optional status-probe properties, same names as the worker reads
        // over D-Bus.  Without FunctionalUsbId a healthy HMC cannot be told
        // from a dead one and the probe reports Unknown.
        if (entry.contains("FunctionalUsbId") &&
            entry["FunctionalUsbId"].is_string())
        {
            const auto id = entry["FunctionalUsbId"].get<std::string>();
            cfg.functionalUsbId = usbdfu::UsbId::parse(id);
            if (!cfg.functionalUsbId)
            {
                return UsbDfuRecovery::setFailure(
                    out,
                    std::format("FunctionalUsbId must be vvvv:pppp, got '{}' "
                                "in {}",
                                id, configPath),
                    USBDFURecoveryErrorCode::InvalidConfiguration);
            }
        }
        if (entry.contains("UsbPort") && entry["UsbPort"].is_string())
        {
            cfg.usbPortFilter = entry["UsbPort"].get<std::string>();
        }
        return true;
    }

    return UsbDfuRecovery::setFailure(
        out,
        std::format("No USBDFURecovery entry{} in {}",
                    deviceName.empty() ? "" : " named " + deviceName,
                    configPath),
        USBDFURecoveryErrorCode::InvalidConfiguration);
}

bool resolvePackageComponents(const std::filesystem::path& packageDir,
                              PackageContents& contents, nlohmann::json& out)
{
    contents = PackageContents{};
    std::error_code ec;

    if (!std::filesystem::is_directory(packageDir, ec))
    {
        return UsbDfuRecovery::setFailure(
            out, "Recovery package directory not found: " + packageDir.string(),
            USBDFURecoveryErrorCode::PackageIncomplete);
    }

    for (const auto& component : usbdfu::componentMap)
    {
        // Component 0x10 is staged in ".../16/<file>" (decimal id).
        const auto componentDir = packageDir / std::to_string(component.id);
        std::filesystem::path file;
        std::size_t regularFiles = 0;
        for (auto it = std::filesystem::directory_iterator(componentDir, ec),
                  end = std::filesystem::directory_iterator();
             !ec && it != end; it.increment(ec))
        {
            if (it->is_regular_file(ec))
            {
                file = it->path();
                ++regularFiles;
            }
        }
        // directory_iterator order is unspecified, so taking the first of
        // several files would pick a different blob run to run.
        if (regularFiles > 1)
        {
            return UsbDfuRecovery::setFailure(
                out,
                std::format("Recovery package component 0x{:X} ({}) has {} "
                            "files under {}; expected exactly one",
                            component.id, component.name, regularFiles,
                            componentDir.string()),
                USBDFURecoveryErrorCode::PackageIncomplete);
        }
        if (file.empty() && component.optional)
        {
            lg2::info("Optional package component {ID} {NAME} not "
                      "present; stage skipped",
                      "ID", lg2::hex, component.id, "NAME", component.name);
            continue;
        }
        if (file.empty())
        {
            return UsbDfuRecovery::setFailure(
                out,
                std::format("Recovery package component 0x{:X} ({}) missing: "
                            "no file under {}",
                            component.id, component.name,
                            componentDir.string()),
                USBDFURecoveryErrorCode::PackageIncomplete);
        }
        lg2::debug("Package component {ID} {NAME}: {FILE}", "ID", lg2::hex,
                   component.id, "NAME", component.name, "FILE", file.string());
        if (component.role == usbdfu::ComponentRole::FirmwareImage)
        {
            contents.firmwareImage = file;
        }
        else
        {
            contents.bundle.push_back(file);
        }
    }
    return true;
}
