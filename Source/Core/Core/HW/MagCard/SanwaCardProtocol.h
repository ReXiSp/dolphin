// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <span>
#include <string>
#include <vector>

#include "Common/CommonTypes.h"
#include "Core/HW/MagCard/SanwaSerialPort.h"

namespace MagCard
{

constexpr u8 SANWA_STX = 0x02;
constexpr u8 SANWA_ETX = 0x03;
constexpr u8 SANWA_ENQ = 0x05;
constexpr u8 SANWA_ACK = 0x06;
constexpr u8 SANWA_NAK = 0x15;
constexpr std::size_t SANWA_MAX_PAYLOAD_SIZE = 249;
constexpr std::size_t SANWA_PRINT_IMAGE_HEADER_SIZE = 12;
constexpr std::size_t SANWA_PRINT_IMAGE_CHUNK_SIZE = 237;

enum class SanwaProtocolError : s32
{
  None = 0,
  InvalidRequest = -2000,
  SerialOpenFailed = -2001,
  Timeout = -2002,
  Nak = -2003,
  ChecksumMismatch = -2004,
  UnexpectedCommand = -2005,
  IoError = -2006,
  InvalidPacket = -2007,
};

struct SanwaResponse
{
  u8 command = 0;
  u8 r = 0x30;
  u8 p = 0x30;
  u8 s = 0x30;
  std::vector<u8> payload;
  std::vector<u8> raw;
};

struct SanwaProtocolResult
{
  SanwaProtocolError error = SanwaProtocolError::None;
  SanwaResponse response;

  bool Succeeded() const { return error == SanwaProtocolError::None; }
};

u8 SanwaXorChecksum(std::span<const u8> data);
std::vector<u8> BuildSanwaCommandPacket(u8 command, std::span<const u8> payload = {});
bool ParseSanwaResponsePacket(std::span<const u8> packet, SanwaResponse* response,
                              SanwaProtocolError* error, std::string* error_message);
std::vector<std::vector<u8>> BuildSanwaPrintImagePayloads(
    std::span<const u8> image, u16 width, u16 height, u16 x = 0, u16 y = 0, u8 mode = 0x30,
    u8 clear_buffer = 0x30);

class SanwaCardProtocol
{
public:
  bool Open(const std::string& device, u32 baud_rate, u32 timeout_ms);
  void Close();
  bool IsOpen() const;

  SanwaProtocolResult SendCommand(u8 command, std::span<const u8> payload = {},
                                  bool return_while_waiting_for_card = false,
                                  u32 operation_timeout_ms = 0);
  SanwaProtocolResult SendCommandChunks(u8 command,
                                        std::span<const std::vector<u8>> payloads,
                                        u32 operation_timeout_ms);
  SanwaProtocolError SendCommandOnly(u8 command, std::span<const u8> payload = {});
  SanwaProtocolResult Enquire(u8 expected_command);

  SanwaProtocolError GetLastError() const;
  const std::string& GetLastErrorMessage() const;

private:
  SanwaProtocolResult PollUntilComplete(u8 expected_command, bool return_while_waiting_for_card,
                                        u32 operation_timeout_ms);
  SanwaProtocolResult ReadPacket();
  SanwaProtocolError ExpectAck();
  SanwaProtocolError SetSerialError();
  SanwaProtocolError SetError(SanwaProtocolError error, std::string message);

  SanwaSerialPort m_port;
  u32 m_timeout_ms = 10000;
  SanwaProtocolError m_last_error = SanwaProtocolError::None;
  std::string m_last_error_message;
};

}  // namespace MagCard
