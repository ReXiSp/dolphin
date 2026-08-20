// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <optional>
#include <string>

#include "Core/HW/MagCard/CardBackend.h"

namespace MagCard
{

class FileCardBackend final : public CardBackend
{
public:
  explicit FileCardBackend(std::string filename);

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
  using TrackData = std::optional<std::array<u8, CARD_TRACK_SIZE>>;

  std::string m_filename;
  std::array<TrackData, CARD_TRACK_COUNT> m_tracks;
  bool m_truncate_on_next_write = false;
};

}  // namespace MagCard
