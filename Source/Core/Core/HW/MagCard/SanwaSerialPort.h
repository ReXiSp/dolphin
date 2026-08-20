// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include <span>
#include <string>

#include "Common/CommonTypes.h"

namespace MagCard
{

enum class SerialPortError
{
  None,
  OpenFailed,
  ConfigurationFailed,
  Timeout,
  IoError,
  UnsupportedBaudRate,
};

class SanwaSerialPort
{
public:
  SanwaSerialPort();
  ~SanwaSerialPort();

  SanwaSerialPort(const SanwaSerialPort&) = delete;
  SanwaSerialPort& operator=(const SanwaSerialPort&) = delete;

  bool Open(const std::string& device, u32 baud_rate, u32 timeout_ms);
  void Close();
  bool IsOpen() const;

  bool WriteAll(std::span<const u8> data);
  bool ReadExact(std::span<u8> data);

  SerialPortError GetLastError() const;
  const std::string& GetLastErrorMessage() const;

private:
  class Impl;
  std::unique_ptr<Impl> m_impl;
};

}  // namespace MagCard
