// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <span>
#include <vector>

#include "Common/CommonTypes.h"

namespace MagCard
{

constexpr std::size_t CARD_TRACK_SIZE = 69;
constexpr std::size_t CARD_TRACK_COUNT = 3;

enum class BackendResult
{
  Success,
  Pending,
  Error,
};

enum class PrintCommand
{
  Settings,
  RegisterFont,
  Image,
  Line,
  Erase,
  Barcode,
};

struct BackendResponse
{
  bool has_status = false;
  s32 result = 0;
  u8 r = 0x30;
  u8 p = 0x30;
  u8 s = 0x30;
  std::vector<u8> payload;
};

class CardBackend
{
public:
  virtual ~CardBackend() = default;

  virtual bool IsPhysical() const = 0;
  virtual bool IsWriteEnabled() const = 0;
  virtual bool IsPrintEnabled() const = 0;
  virtual bool SupportsPhysicalDispenser() const = 0;

  virtual BackendResult Initialize(BackendResponse* response) = 0;
  virtual BackendResult GetStatus(BackendResponse* response) = 0;
  virtual BackendResult GetVersion(BackendResponse* response) = 0;
  virtual void SetAutoResumeOnCapture(bool enabled) = 0;
  virtual BackendResult Capture(BackendResponse* response) = 0;
  virtual BackendResult ReadTrack(std::size_t track, BackendResponse* response) = 0;
  virtual void BeginWrite() = 0;
  virtual BackendResult WriteTrack(std::size_t track, std::span<const u8> data,
                                   BackendResponse* response) = 0;
  virtual BackendResult Eject(BackendResponse* response) = 0;
  virtual BackendResult Clean(BackendResponse* response) = 0;
  virtual bool StagePrintCommand(PrintCommand command, std::span<const u8> payload) = 0;
  virtual BackendResult ExecutePrintCommand(PrintCommand command, std::span<const u8> payload,
                                            BackendResponse* response) = 0;
  virtual void Cancel() = 0;
};

}  // namespace MagCard
