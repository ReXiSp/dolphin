// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/HW/MagCard/FileCardBackend.h"

#include <algorithm>
#include <utility>

#include "Common/DirectIOFile.h"
#include "Common/Logging/Log.h"
#include "Common/StringUtil.h"

namespace MagCard
{

FileCardBackend::FileCardBackend(std::string filename) : m_filename{std::move(filename)}
{
}

bool FileCardBackend::IsPhysical() const
{
  return false;
}

bool FileCardBackend::IsWriteEnabled() const
{
  return true;
}

bool FileCardBackend::IsPrintEnabled() const
{
  return false;
}

bool FileCardBackend::SupportsPhysicalDispenser() const
{
  return false;
}

BackendResult FileCardBackend::Initialize(BackendResponse*)
{
  return BackendResult::Success;
}

BackendResult FileCardBackend::GetStatus(BackendResponse*)
{
  return BackendResult::Success;
}

BackendResult FileCardBackend::GetVersion(BackendResponse*)
{
  return BackendResult::Success;
}

void FileCardBackend::SetAutoResumeOnCapture(bool)
{
}

BackendResult FileCardBackend::Capture(BackendResponse*)
{
  NOTICE_LOG_FMT(SERIALINTERFACE_CARD, "Reading card data from: {}", m_filename);
  m_tracks.fill(std::nullopt);

  File::DirectIOFile file{m_filename, File::AccessMode::Read};
  const u64 file_size = file.GetSize();
  const u64 complete_track_count = file_size / CARD_TRACK_SIZE;
  const u64 excess_byte_count = file_size % CARD_TRACK_SIZE;

  if (file_size == 0 || excess_byte_count != 0 || complete_track_count > CARD_TRACK_COUNT)
  {
    ERROR_LOG_FMT(SERIALINTERFACE_CARD, "ReadCardFile: Incorrect card file size: {}", file_size);
  }

  const u64 tracks_to_read = std::min<u64>(complete_track_count, CARD_TRACK_COUNT);
  for (u64 track = 0; track != tracks_to_read; ++track)
  {
    m_tracks[track].emplace();
    if (!file.Read(*m_tracks[track]))
    {
      ERROR_LOG_FMT(SERIALINTERFACE_CARD, "File read failed.");
      m_tracks[track].reset();
      break;
    }
    DEBUG_LOG_FMT(SERIALINTERFACE_CARD, "ReadCardFile: track:{} data:{}", track,
                  HexDump(*m_tracks[track]));
  }

  return BackendResult::Success;
}

BackendResult FileCardBackend::ReadTrack(std::size_t track, BackendResponse* response)
{
  if (track >= m_tracks.size() || !m_tracks[track])
    return BackendResult::Error;

  response->payload.assign(m_tracks[track]->begin(), m_tracks[track]->end());
  return BackendResult::Success;
}

void FileCardBackend::BeginWrite()
{
  m_truncate_on_next_write = true;
}

BackendResult FileCardBackend::WriteTrack(std::size_t track, std::span<const u8> data,
                                          BackendResponse*)
{
  if (track >= m_tracks.size() || data.size() != CARD_TRACK_SIZE)
    return BackendResult::Error;

  m_tracks[track].emplace();
  std::ranges::copy(data, m_tracks[track]->begin());

  NOTICE_LOG_FMT(SERIALINTERFACE_CARD, "Writing card data to: {}", m_filename);
  DEBUG_LOG_FMT(SERIALINTERFACE_CARD, "WriteCardFile: track:{} data:{}", track, HexDump(data));

  const File::OpenMode open_mode =
      std::exchange(m_truncate_on_next_write, false) ? File::OpenMode::Truncate :
                                                      File::OpenMode::Always;
  File::DirectIOFile file{m_filename, File::AccessMode::Write, open_mode};
  if (!file.OffsetWrite(track * CARD_TRACK_SIZE, data))
  {
    ERROR_LOG_FMT(SERIALINTERFACE_CARD, "File write failed.");
    return BackendResult::Error;
  }

  return BackendResult::Success;
}

BackendResult FileCardBackend::Eject(BackendResponse*)
{
  m_tracks.fill(std::nullopt);
  return BackendResult::Success;
}

BackendResult FileCardBackend::Clean(BackendResponse*)
{
  return BackendResult::Success;
}

bool FileCardBackend::StagePrintCommand(PrintCommand, std::span<const u8>)
{
  return true;
}

BackendResult FileCardBackend::ExecutePrintCommand(PrintCommand, std::span<const u8>,
                                                   BackendResponse*)
{
  return BackendResult::Success;
}

void FileCardBackend::Cancel()
{
}

}  // namespace MagCard
