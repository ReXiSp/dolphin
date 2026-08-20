// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/HW/MagCard/SanwaCardProtocol.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <thread>

#include <fmt/format.h>

#include "Common/Logging/Log.h"
#include "Common/StringUtil.h"

namespace MagCard
{

u8 SanwaXorChecksum(std::span<const u8> data)
{
  u8 checksum = 0;
  for (const u8 byte : data)
    checksum ^= byte;
  return checksum;
}

std::vector<u8> BuildSanwaCommandPacket(u8 command, std::span<const u8> payload)
{
  if (payload.size() > SANWA_MAX_PAYLOAD_SIZE)
    return {};

  const u8 length = static_cast<u8>(payload.size() + 6);
  std::vector<u8> packet;
  packet.reserve(payload.size() + 8);
  packet.insert(packet.end(), {SANWA_STX, length, command, 0x00, 0x00, 0x00});
  packet.insert(packet.end(), payload.begin(), payload.end());
  packet.push_back(SANWA_ETX);
  packet.push_back(SanwaXorChecksum(std::span(packet).subspan(1)));
  return packet;
}

bool ParseSanwaResponsePacket(std::span<const u8> packet, SanwaResponse* response,
                              SanwaProtocolError* error, std::string* error_message)
{
  const auto fail = [&](SanwaProtocolError value, std::string message) {
    if (error)
      *error = value;
    if (error_message)
      *error_message = std::move(message);
    return false;
  };

  if (packet.size() < 8 || packet.front() != SANWA_STX)
    return fail(SanwaProtocolError::InvalidPacket, "Response is too short or missing STX");

  const std::size_t length = packet[1];
  if (length < 6 || packet.size() != length + 2)
  {
    return fail(SanwaProtocolError::InvalidPacket,
                fmt::format("Response length mismatch: LEN={}, bytes={}", length, packet.size()));
  }
  if (packet[packet.size() - 2] != SANWA_ETX)
    return fail(SanwaProtocolError::InvalidPacket, "Response is missing ETX");

  const u8 expected_checksum = SanwaXorChecksum(packet.subspan(1, packet.size() - 2));
  if (packet.back() != expected_checksum)
  {
    return fail(SanwaProtocolError::ChecksumMismatch,
                fmt::format("Checksum mismatch: received {:02X}, expected {:02X}", packet.back(),
                            expected_checksum));
  }

  response->command = packet[2];
  response->r = packet[3];
  response->p = packet[4];
  response->s = packet[5];
  response->payload.assign(packet.begin() + 6, packet.end() - 2);
  response->raw.assign(packet.begin(), packet.end());
  if (error)
    *error = SanwaProtocolError::None;
  if (error_message)
    error_message->clear();
  return true;
}

std::vector<std::vector<u8>> BuildSanwaPrintImagePayloads(std::span<const u8> image, u16 width,
                                                           u16 height, u16 x, u16 y, u8 mode,
                                                           u8 clear_buffer)
{
  if (image.empty())
    return {};

  const std::size_t chunk_count =
      (image.size() + SANWA_PRINT_IMAGE_CHUNK_SIZE - 1) / SANWA_PRINT_IMAGE_CHUNK_SIZE;
  if (chunk_count > 0xff)
    return {};

  const auto append_be16 = [](std::vector<u8>* payload, u16 value) {
    payload->push_back(static_cast<u8>(value >> 8));
    payload->push_back(static_cast<u8>(value));
  };

  std::vector<std::vector<u8>> payloads;
  payloads.reserve(chunk_count);
  for (std::size_t index = 0; index < chunk_count; ++index)
  {
    const std::size_t offset = index * SANWA_PRINT_IMAGE_CHUNK_SIZE;
    const std::size_t size = std::min(SANWA_PRINT_IMAGE_CHUNK_SIZE, image.size() - offset);
    std::vector<u8>& payload = payloads.emplace_back();
    payload.reserve(SANWA_PRINT_IMAGE_HEADER_SIZE + size);
    payload.push_back(mode);
    payload.push_back(clear_buffer);
    append_be16(&payload, width);
    append_be16(&payload, height);
    append_be16(&payload, x);
    append_be16(&payload, y);
    payload.push_back(static_cast<u8>(index + 1));
    payload.push_back(static_cast<u8>(chunk_count));
    payload.insert(payload.end(), image.begin() + offset, image.begin() + offset + size);
  }
  return payloads;
}

bool SanwaCardProtocol::Open(const std::string& device, u32 baud_rate, u32 timeout_ms)
{
  m_timeout_ms = std::max(timeout_ms, 1u);
  if (!m_port.Open(device, baud_rate, m_timeout_ms))
  {
    SetSerialError();
    return false;
  }
  SetError(SanwaProtocolError::None, {});
  return true;
}

void SanwaCardProtocol::Close()
{
  m_port.Close();
}

bool SanwaCardProtocol::IsOpen() const
{
  return m_port.IsOpen();
}

SanwaProtocolResult SanwaCardProtocol::SendCommand(u8 command, std::span<const u8> payload,
                                                    bool return_while_waiting_for_card,
                                                    u32 operation_timeout_ms)
{
  const SanwaProtocolError error = SendCommandOnly(command, payload);
  if (error != SanwaProtocolError::None)
    return {error, {}};
  return PollUntilComplete(command, return_while_waiting_for_card, operation_timeout_ms);
}

SanwaProtocolResult SanwaCardProtocol::SendCommandChunks(
    u8 command, std::span<const std::vector<u8>> payloads, u32 operation_timeout_ms)
{
  if (payloads.empty())
  {
    const auto error = SetError(SanwaProtocolError::InvalidRequest, "No command chunks supplied");
    return {error, {}};
  }

  for (const std::vector<u8>& payload : payloads)
  {
    const SanwaProtocolError error = SendCommandOnly(command, payload);
    if (error != SanwaProtocolError::None)
      return {error, {}};
  }
  return PollUntilComplete(command, false, operation_timeout_ms);
}

SanwaProtocolError SanwaCardProtocol::SendCommandOnly(u8 command, std::span<const u8> payload)
{
  const std::vector<u8> packet = BuildSanwaCommandPacket(command, payload);
  if (packet.empty())
    return SetError(SanwaProtocolError::InvalidRequest, "Command payload is too large");

  DEBUG_LOG_FMT(SERIALINTERFACE_CARD, "SANWA serial TX command {:02X}:{}", command,
                HexDump(packet));
  if (!m_port.WriteAll(packet))
    return SetSerialError();
  return ExpectAck();
}

SanwaProtocolResult SanwaCardProtocol::Enquire(u8 expected_command)
{
  const std::array<u8, 1> enquiry{SANWA_ENQ};
  DEBUG_LOG_FMT(SERIALINTERFACE_CARD, "SANWA serial TX ENQ");
  if (!m_port.WriteAll(enquiry))
    return {SetSerialError(), {}};

  SanwaProtocolResult result = ReadPacket();
  if (!result.Succeeded())
    return result;
  if (result.response.command != expected_command)
  {
    result.error = SetError(
        SanwaProtocolError::UnexpectedCommand,
        fmt::format("Unexpected response command {:02X}; expected {:02X}",
                    result.response.command, expected_command));
  }
  return result;
}

SanwaProtocolError SanwaCardProtocol::GetLastError() const
{
  return m_last_error;
}

const std::string& SanwaCardProtocol::GetLastErrorMessage() const
{
  return m_last_error_message;
}

SanwaProtocolResult SanwaCardProtocol::PollUntilComplete(u8 expected_command,
                                                          bool return_while_waiting_for_card,
                                                          u32 operation_timeout_ms)
{
  const u32 timeout = operation_timeout_ms == 0 ? m_timeout_ms : operation_timeout_ms;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout);
  while (true)
  {
    SanwaProtocolResult result = Enquire(expected_command);
    if (!result.Succeeded())
      return result;
    if (result.response.s == 0x34 && return_while_waiting_for_card)
      return result;
    if (result.response.s != 0x33)
      return result;
    if (std::chrono::steady_clock::now() >= deadline)
    {
      const auto error = SetError(SanwaProtocolError::Timeout,
                                  fmt::format("Command {:02X} completion timed out", expected_command));
      return {error, std::move(result.response)};
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
}

SanwaProtocolResult SanwaCardProtocol::ReadPacket()
{
  u8 byte = 0;
  for (int skipped = 0; skipped != 32; ++skipped)
  {
    if (!m_port.ReadExact(std::span(&byte, 1)))
      return {SetSerialError(), {}};
    if (byte == SANWA_STX)
      break;
    if (skipped == 31)
    {
      const auto error =
          SetError(SanwaProtocolError::InvalidPacket, "STX not found in serial response");
      return {error, {}};
    }
  }

  u8 length = 0;
  if (!m_port.ReadExact(std::span(&length, 1)))
    return {SetSerialError(), {}};
  if (length < 6)
  {
    const auto error = SetError(SanwaProtocolError::InvalidPacket,
                                fmt::format("Invalid response LEN {}", length));
    return {error, {}};
  }

  std::vector<u8> packet(length + 2);
  packet[0] = SANWA_STX;
  packet[1] = length;
  if (!m_port.ReadExact(std::span(packet).subspan(2)))
    return {SetSerialError(), {}};

  SanwaProtocolResult result;
  if (!ParseSanwaResponsePacket(packet, &result.response, &result.error, &m_last_error_message))
  {
    m_last_error = result.error;
    ERROR_LOG_FMT(SERIALINTERFACE_CARD, "SANWA serial response error: {}", m_last_error_message);
    return result;
  }

  SetError(SanwaProtocolError::None, {});
  DEBUG_LOG_FMT(SERIALINTERFACE_CARD, "SANWA serial RX command {:02X} R/P/S={:02X}/{:02X}/{:02X}:{}",
                result.response.command, result.response.r, result.response.p, result.response.s,
                HexDump(result.response.raw));
  return result;
}

SanwaProtocolError SanwaCardProtocol::ExpectAck()
{
  u8 response = 0;
  if (!m_port.ReadExact(std::span(&response, 1)))
    return SetSerialError();
  if (response == SANWA_NAK)
    return SetError(SanwaProtocolError::Nak, "Reader returned NAK");
  if (response != SANWA_ACK)
  {
    return SetError(SanwaProtocolError::InvalidPacket,
                    fmt::format("Expected ACK 06, received {:02X}", response));
  }
  DEBUG_LOG_FMT(SERIALINTERFACE_CARD, "SANWA serial RX ACK");
  return SetError(SanwaProtocolError::None, {});
}

SanwaProtocolError SanwaCardProtocol::SetSerialError()
{
  const SerialPortError serial_error = m_port.GetLastError();
  const SanwaProtocolError protocol_error = serial_error == SerialPortError::Timeout ?
                                                SanwaProtocolError::Timeout :
                                            serial_error == SerialPortError::OpenFailed ?
                                                SanwaProtocolError::SerialOpenFailed :
                                                SanwaProtocolError::IoError;
  return SetError(protocol_error, m_port.GetLastErrorMessage());
}

SanwaProtocolError SanwaCardProtocol::SetError(SanwaProtocolError error, std::string message)
{
  m_last_error = error;
  m_last_error_message = std::move(message);
  if (error != SanwaProtocolError::None)
    ERROR_LOG_FMT(SERIALINTERFACE_CARD, "SANWA serial: {}", m_last_error_message);
  return error;
}

}  // namespace MagCard
