// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include <string>

#include "Core/HW/MagCard/CardBackend.h"

namespace MagCard
{

class SanwaSerialBackend final : public CardBackend
{
public:
  SanwaSerialBackend(std::string serial_port, u32 baud_rate, u32 timeout_ms, bool allow_write,
                     bool allow_print);
  ~SanwaSerialBackend() override;

  bool IsPhysical() const override;
  bool IsWriteEnabled() const override;
  bool IsPrintEnabled() const override;
  bool SupportsPhysicalDispenser() const override;

  BackendResult Initialize(BackendResponse* response) override;
  BackendResult GetStatus(BackendResponse* response) override;
  BackendResult GetVersion(BackendResponse* response) override;
  void SetAutoResumeOnCapture(bool enabled) override;
  BackendResult Capture(BackendResponse* response) override;
  BackendResult ReadTrack(std::size_t track, BackendResponse* response) override;
  void BeginWrite() override;
  BackendResult WriteTrack(std::size_t track, std::span<const u8> data,
                           BackendResponse* response) override;
  BackendResult Eject(BackendResponse* response) override;
  BackendResult Clean(BackendResponse* response) override;
  bool StagePrintCommand(PrintCommand command, std::span<const u8> payload) override;
  BackendResult ExecutePrintCommand(PrintCommand command, std::span<const u8> payload,
                                    BackendResponse* response) override;
  void Cancel() override;

private:
  class Impl;
  std::unique_ptr<Impl> m_impl;
  const bool m_allow_write;
  const bool m_allow_print;
};

}  // namespace MagCard
