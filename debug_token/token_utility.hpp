/*
 * SPDX-FileCopyrightText: Copyright (c) 2022-2024 NVIDIA CORPORATION &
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

#pragma once
#include "config.h"

#include "tlv/tlv.h"
#include "tlv/types.h"

#include <endian.h>

#include <boost/algorithm/string.hpp>
#include <boost/algorithm/string/split.hpp>
#include <phosphor-logging/elog-errors.hpp>
#include <phosphor-logging/log.hpp>

#include <fstream>
#include <iomanip>
#include <map>
#include <sstream>

using Level = sdbusplus::xyz::openbmc_project::Logging::server::Entry::Level;
using namespace phosphor::logging;

// File type for debug token is 2 and file type for token request is 1
constexpr uint8_t FileTypeDebugToken = 2;

constexpr size_t tokenIdentifierSize = 4;
constexpr size_t tokenVersionSize = 4;
constexpr size_t tokenNonceSize = 16;
constexpr size_t tokenSerialNumberSizeDefault = 8;
constexpr size_t tokenSerialNumberSizeMCU = 16;
constexpr std::string_view tokenIdentifierMCU = "MCDT";
/**
 * @brief structure for debug token header
 *
 */
struct DebugTokenHeader
{
    uint8_t version;
    uint8_t type;
    uint16_t numberOfRecords;
    uint16_t offsetToListOfStructs;
    uint32_t fileSize;
    uint8_t reserved[6];
} __attribute__((packed));

struct TokenHeader
{
    char identifier[4];
    uint16_t versionMinor;
    uint16_t versionMajor;
    uint16_t structSize;
    uint16_t tokenAttributes;
    uint32_t tokenType;
    uint32_t ecFWVersion;
    uint8_t nonce[16];
} __attribute__((packed));

// Type aliases for token handling
using SerialNumber = std::string;
using Token = std::vector<uint8_t>;
using TokenMap = std::multimap<SerialNumber, Token>;

struct TokenUtility
{
    /**
     * @brief Get the Debug Token Header from debug token file
     *
     * @param[in] headerData
     * @param[in] debugTokenPackage
     *
     * @return DebugTokenHeader
     */
    auto getDebugTokenHeader(std::vector<uint8_t>& headerData,
                             std::ifstream& debugTokenPackage)
    {
        const DebugTokenHeader* headerInfo = nullptr;
        debugTokenPackage.seekg(0);
        debugTokenPackage.read(reinterpret_cast<char*>(headerData.data()),
                               sizeof(DebugTokenHeader));
        headerInfo =
            reinterpret_cast<const DebugTokenHeader*>(headerData.data());
        if (headerInfo->type != FileTypeDebugToken)
        {
            headerInfo = nullptr;
        }
        return headerInfo;
    }

    /**
     * @brief get next debug token from debug token file
     *
     * @param[in] debugTokenPackage
     * @param[in] tokenOffset
     * @param[out] tokenData
     * @param[out] serialNumber
     * @return TokenHeader
     */
    const TokenHeader* getNextDebugToken(std::ifstream& debugTokenPackage,
                                         const uint32_t tokenOffset,
                                         std::vector<uint8_t>& tokenData,
                                         std::vector<uint8_t>& serialNumber)
    {
        const TokenHeader* header = nullptr;
        uint16_t tokenSize = 0;

        // Read tokenSize from the token
        tokenData.resize(sizeof(TokenHeader));
        debugTokenPackage.seekg(tokenOffset);
        debugTokenPackage.read(reinterpret_cast<char*>(tokenData.data()),
                               sizeof(TokenHeader));
        if (debugTokenPackage.gcount() != sizeof(TokenHeader))
        {
            log<level::ERR>(
                "Token offset out of range - unable to read token header.");
            tokenData.clear();
            return nullptr;
        }
        header = reinterpret_cast<const TokenHeader*>(tokenData.data());
        std::string identifier{header->identifier, sizeof(header->identifier)};
        if (identifier == tokenIdentifierMCU)
        {
            serialNumber.resize(tokenSerialNumberSizeMCU);
        }
        else
        {
            serialNumber.resize(tokenSerialNumberSizeDefault);
        }
        debugTokenPackage.read(reinterpret_cast<char*>(serialNumber.data()),
                               serialNumber.size());

        // Read tokenSize bytes from offset to fetch the entire token
        tokenSize = header->structSize;
        if (tokenSize < sizeof(TokenHeader))
        {
            log<level::ERR>("Token structSize is too small to be valid");
            tokenData.clear();
            return nullptr;
        }
        tokenData.resize(tokenSize);
        debugTokenPackage.seekg(tokenOffset);
        debugTokenPackage.read(reinterpret_cast<char*>(tokenData.data()),
                               tokenSize);
        if (debugTokenPackage.gcount() != tokenSize)
        {
            log<level::ERR>(
                "Token offset out of range - unable to read token bytes.");
            tokenData.clear();
            return nullptr;
        }
        header = reinterpret_cast<const TokenHeader*>(tokenData.data());
        return header;
    }

    /**
     * @brief execute mctp vdm util command and return status code and command
     * output
     *
     * @param[in] command - vdm util command to execute
     *
     * @return std::pair<int, std::string> - status, command output
     */
    std::pair<int, std::string>
        runMctpVdmUtilCommand(const std::string& command)
    {
        std::array<char, 1024> buffer;
        std::stringstream commandOut;
        int retCode;
        FILE* pipe = popen(command.c_str(), "r");
        if (!pipe)
        {
            log<level::ERR>("popen() failed!");
            retCode = -1;
        }
        else
        {
            while (fgets(buffer.data(), buffer.size(), pipe) != nullptr)
            {
                commandOut << buffer.data();
            }
            retCode = pclose(pipe);
        }
        return {retCode, commandOut.str()};
    }

    /**
     * @brief parse mctp-vdm command output, it will extract RX bytes from the
             response
    *         Example:
    *          Test command = debug_token_erase
    *          teid = 24
    *          TX: 47 16 00 00 80 01 0C 01
    *          RX: 47 16 00 00 00 01 0C 01 00 00
    *
    * @param[in] output - command output to parse
    *
    * @return rxBytes - response bytes
    */
    std::vector<std::string> parseCommandOutput(const std::string& output)
    {
        std::vector<std::string> rxBytes;
        std::vector<std::string> lines;
        // A char predicate avoids boost::is_any_of's heap-allocated set
        const auto isNewline = [](char c) { return c == '\n'; };
        const auto isSpace = [](char c) { return c == ' '; };
        boost::split(lines, output, isNewline);
        for (std::string& line : lines)
        {
            if (line.find("RX: ") == 0)
            {
                boost::algorithm::trim(line);
                boost::replace_all(line, "RX: ", "");
                boost::split(rxBytes, line, isSpace);
            }
        }
        return rxBytes;
    }

    /**
     * @brief Format serial number bytes as hex string with 0x prefix
     *
     * @param[in] serialBytes Vector of bytes representing serial number
     *
     * @return std::string Serial number in format "0x1234ABCD..."
     */
    static std::string
        formatSerialNumber(const std::vector<uint8_t>& serialBytes)
    {
        std::stringstream serialNumberStream;
        serialNumberStream << "0x" << std::hex << std::uppercase;
        for (const auto& byte : serialBytes)
        {
            serialNumberStream << std::setw(2) << std::setfill('0')
                               << static_cast<int>(byte);
        }
        return serialNumberStream.str();
    }

    /**
     * @brief Extract serial number from TLV structure
     *
     * @param[in] tlvStructure Parsed TLV structure
     *
     * @return std::string Serial number in hex format (e.g., "0x1234ABCD"),
     *         empty string if not found
     */
    static std::string extractSerialNumberFromTlv(
        const debug_token::tlv_decoder::Structure& tlvStructure)
    {
        try
        {
            const auto& serialItem = tlvStructure.get(
                debug_token::types::Common::DeviceSerialNumber);
            auto serialBytes = serialItem.getValue<std::vector<uint8_t>>();
            return formatSerialNumber(serialBytes);
        }
        catch (const std::runtime_error&)
        {
            return "";
        }
    }

    /**
     * @brief Parse a single TLV record and add to token map
     *
     * @param[in] tokenData TLV payload data
     * @param[in] offset Current offset in tokenData
     * @param[out] tokens Map to store parsed token
     * @param[out] recordSize Size of parsed record (for offset advancement)
     *
     * @return int status code (0 on success, -1 on failure)
     */
    static int parseSingleTlvRecord(const std::vector<uint8_t>& tokenData,
                                    size_t offset, TokenMap& tokens,
                                    size_t& recordSize)
    {
        if (offset + sizeof(debug_token::StructureHeader) > tokenData.size())
        {
            log<level::ERR>(("Insufficient data for TLV header at offset " +
                             std::to_string(offset))
                                .c_str());
            return -1;
        }

        constexpr size_t headerSize = sizeof(debug_token::StructureHeader);
        const auto* tlvHeader =
            reinterpret_cast<const debug_token::StructureHeader*>(
                tokenData.data() + offset);

        uint32_t payloadSize = le32toh(tlvHeader->size);
        size_t totalStructSizeInFile = headerSize + payloadSize;
        recordSize = totalStructSizeInFile;

        if (offset + totalStructSizeInFile > tokenData.size())
        {
            log<level::ERR>(("Insufficient data for TLV structure at offset " +
                             std::to_string(offset))
                                .c_str());
            return -1;
        }

        std::vector<uint8_t> singleTlvData(tokenData.begin() + offset,
                                           tokenData.begin() + offset +
                                               totalStructSizeInFile);

        debug_token::tlv_decoder::Structure tlvStructure(singleTlvData);
        std::string serialNumber = extractSerialNumberFromTlv(tlvStructure);

        if (serialNumber.empty())
        {
            log<level::WARNING>("Token missing DeviceSerialNumber, skipping");
            return 0;
        }

        tokens.emplace(serialNumber, singleTlvData);
        return 0;
    }

    /**
     * @brief Parse TLV v2.0 token format from file data
     *
     * @param[in] fullFile Complete file data
     * @param[in] headerInfo Token header information
     * @param[out] tokens Map to store parsed tokens (serial number -> token
     * data)
     *
     * @return int status code (0 on success, -1 on failure)
     */
    static int parseTlvTokens(const std::vector<uint8_t>& fullFile,
                              const DebugTokenHeader* headerInfo,
                              TokenMap& tokens)
    {
        int status = 0;
        uint32_t tlvOffset = headerInfo->offsetToListOfStructs;
        std::vector<uint8_t> tokenData(fullFile.begin() + tlvOffset,
                                       fullFile.end());

        size_t offset = 0;
        for (uint16_t i = 0; i < headerInfo->numberOfRecords; i++)
        {
            if (offset >= tokenData.size())
            {
                log<level::ERR>(("Reached end of data at record " +
                                 std::to_string(i) + " of " +
                                 std::to_string(headerInfo->numberOfRecords))
                                    .c_str());
                status = -1;
                break;
            }

            size_t recordSize = 0;
            try
            {
                int result =
                    parseSingleTlvRecord(tokenData, offset, tokens, recordSize);
                if (result != 0)
                {
                    status = -1;
                    break;
                }
                offset += recordSize;
            }
            catch (const std::exception& e)
            {
                log<level::ERR>(
                    ("Failed to parse TLV token: " + std::string(e.what()))
                        .c_str());

                if (recordSize > 0)
                {
                    offset += recordSize;
                }
                else if (offset + sizeof(debug_token::StructureHeader) <=
                         tokenData.size())
                {
                    constexpr size_t headerSize =
                        sizeof(debug_token::StructureHeader);
                    const auto* tlvHeader =
                        reinterpret_cast<const debug_token::StructureHeader*>(
                            tokenData.data() + offset);
                    uint32_t payloadSize = le32toh(tlvHeader->size);
                    offset += headerSize + payloadSize;
                }
                else
                {
                    log<level::ERR>(
                        "Cannot determine record size, aborting parse");
                    status = -1;
                    break;
                }
                status = -1;
            }
        }

        if (tokens.empty())
        {
            log<level::ERR>("No valid tokens found in TLV file");
            return -1;
        }

        log<level::INFO>(("Successfully parsed " +
                          std::to_string(tokens.size()) + " TLV token(s)")
                             .c_str());
        return status;
    }
};
