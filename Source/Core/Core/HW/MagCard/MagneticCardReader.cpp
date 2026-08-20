// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Based on: https://github.com/GXTX/YACardEmu
// Copyright (C) 2020-2023 wutno (https://github.com/GXTX)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/HW/MagCard/MagneticCardReader.h"

#include <algorithm>
#include <numeric>

#include <fmt/format.h>

#include "Common/FileUtil.h"
#include "Common/IOFile.h"
#include "Common/Lazy.h"
#include "Common/Logging/Log.h"
#include "Common/SmallVector.h"
#include "Common/StringUtil.h"
#include "Core/Core.h"
#include "Core/HW/MagCard/FileCardBackend.h"
#include "Core/HW/MagCard/SanwaSerialBackend.h"

namespace
{

void AppendRange(auto* container, const auto& range)
{
  const auto prev_size = container->size();
  container->resize(prev_size + range.size());
  std::ranges::copy(range, container->data() + prev_size);
}

}  // namespace

namespace MagCard
{

constexpr std::string_view VERSION_STRING = "AP:S1234-5678,OS:S9012-3456,0000";

constexpr u8 START_OF_TEXT = 0x02;
constexpr u8 END_OF_TEXT = 0x03;
constexpr u8 ENQUIRY = 0x05;
constexpr u8 ACK = 0x06;
constexpr u8 NACK = 0x15;

enum class BitMode : u8
{
  SevenBitParity = 0x30,
  EightBitNoParity = 0x31,
};

enum class Track : u8
{
  Track_1 = 0x30,
  Track_2 = 0x31,
  Track_3 = 0x32,
  Track_1_And_2 = 0x33,
  Track_1_And_3 = 0x34,
  Track_2_And_3 = 0x35,
  Track_1_2_And_3 = 0x36,
};

static auto GetTrackIndicesForTrackType(Track track)
{
  Common::SmallVector<std::size_t, MagneticCardReader::NUM_TRACKS> result;

  switch (track)
  {
  case Track::Track_1:
  case Track::Track_2:
  case Track::Track_3:
    result.emplace_back(std::size_t(track) - 0x30);
    break;

  case Track::Track_1_And_2:
  case Track::Track_1_And_3:
  case Track::Track_2_And_3:
    result.emplace_back((track == Track::Track_2_And_3) ? 1 : 0);
    result.emplace_back((track == Track::Track_1_And_2) ? 1 : 2);
    break;

  case Track::Track_1_2_And_3:
    result.emplace_back(0);
    result.emplace_back(1);
    result.emplace_back(2);
    break;

  default:
    break;
  }

  return result;
}

MagneticCardReader::MagneticCardReader(MagneticCardReader::Settings* settings)
    : m_card_settings{settings}
{
  if (settings->use_sanwa_serial)
  {
    m_card_backend = std::make_unique<SanwaSerialBackend>(
        settings->sanwa_serial_port, settings->sanwa_baud_rate, settings->sanwa_timeout_ms,
        settings->sanwa_allow_write, settings->sanwa_allow_print);
  }
  else
  {
    m_card_backend =
        std::make_unique<FileCardBackend>(settings->card_path + settings->card_name);
    m_backend_init_state = BackendInitState::Ready;
  }
}

MagneticCardReader::~MagneticCardReader()
{
  if (IsCardLoaded())
  {
    // Games do seem to write the entire save data in a single command.
    // But the printed messages are another story.
    // I suppose there's potential for data loss here.
    WARN_LOG_FMT(SERIALINTERFACE_CARD, "Shutdown before ejecting card!");
  }
}

bool MagneticCardReader::EnsureBackendReady()
{
  if (m_backend_init_state == BackendInitState::Ready)
    return true;
  if (m_backend_init_state == BackendInitState::Failed)
  {
    SetPError(P::SYSTEM_ERR);
    return false;
  }

  BackendResponse response;
  const BackendResult result = m_card_backend->Initialize(&response);
  if (result == BackendResult::Pending)
  {
    ApplyBackendStatus(response);
    return false;
  }
  if (result == BackendResult::Error ||
      (response.has_status && (response.p != u8(P::NO_ERR) || response.s != u8(S::NO_JOB))))
  {
    ERROR_LOG_FMT(SERIALINTERFACE_CARD, "SANWA: Unable to open serial port or initialize reader");
    Core::DisplayMessage("SANWA communication error", 5000);
    m_backend_init_state = BackendInitState::Failed;
    SetPError(P::SYSTEM_ERR);
    return false;
  }

  ApplyBackendStatus(response);
  m_backend_init_state = BackendInitState::Ready;
  INFO_LOG_FMT(SERIALINTERFACE_CARD, "SANWA: Reader initialized");
  Core::DisplayMessage("SANWA connected", 4000);
  return true;
}

bool MagneticCardReader::HandleBackendResult(BackendResult result,
                                             const BackendResponse& response, P error)
{
  if (result == BackendResult::Pending)
  {
    ApplyBackendStatus(response);
    return false;
  }
  if (result == BackendResult::Success)
  {
    ApplyBackendStatus(response);
    return true;
  }

  ERROR_LOG_FMT(SERIALINTERFACE_CARD, "SANWA: Communication error ({})", response.result);
  Core::DisplayMessage("SANWA communication error", 5000);
  SetPError(error);
  return false;
}

void MagneticCardReader::ApplyBackendStatus(const BackendResponse& response)
{
  if (!response.has_status)
    return;

  switch (response.r)
  {
  case 0x30:
    m_status.r = R::NO_CARD;
    break;
  case 0x31:
    m_status.r = R::READ_WRITE_HEAD;
    break;
  case 0x32:
    m_status.r = R::THERMAL_HEAD;
    break;
  case 0x33:
    m_status.r = R::DISPENSER_THERMAL;
    break;
  case 0x34:
    m_status.r = R::ENTRY_SLOT;
    break;
  default:
    WARN_LOG_FMT(SERIALINTERFACE_CARD, "SANWA: Unknown card position {:02x}", response.r);
    break;
  }
  switch (response.p)
  {
  case u8(P::NO_ERR):
  case u8(P::READ_ERR):
  case u8(P::WRITE_ERR):
  case u8(P::CARD_JAM):
  case u8(P::MOTOR_ERR):
  case u8(P::PRINT_ERR):
  case u8(P::ILLEGAL_ERR):
  case u8(P::BATTERY_ERR):
  case u8(P::SYSTEM_ERR):
  case u8(P::TRACK_1_READ_ERR):
  case u8(P::TRACK_2_READ_ERR):
  case u8(P::TRACK_3_READ_ERR):
  case u8(P::TRACK_1_AND_2_READ_ERR):
  case u8(P::TRACK_1_AND_3_READ_ERR):
  case u8(P::TRACK_2_AND_3_READ_ERR):
    m_status.p = static_cast<P>(response.p);
    break;
  default:
    ERROR_LOG_FMT(SERIALINTERFACE_CARD, "SANWA: Unknown P status {:02x}", response.p);
    m_status.p = P::SYSTEM_ERR;
    break;
  }

  switch (response.s)
  {
  case u8(S::NO_JOB):
  case u8(S::ILLEGAL_COMMAND):
  case u8(S::RUNNING_COMMAND):
  case u8(S::WAITING_FOR_CARD):
  case u8(S::DISPENSER_EMPTY):
  case u8(S::NO_DISPENSER):
  case u8(S::CARD_FULL):
    m_status.s = static_cast<S>(response.s);
    break;
  default:
    ERROR_LOG_FMT(SERIALINTERFACE_CARD, "SANWA: Unknown S status {:02x}", response.s);
    m_status.p = P::SYSTEM_ERR;
    m_status.s = S::NO_JOB;
    break;
  }
}

bool MagneticCardReader::StoreBackendTrack(std::size_t track, const BackendResponse& response)
{
  if (track >= m_card_data.size() || response.payload.size() != TRACK_SIZE)
  {
    ERROR_LOG_FMT(SERIALINTERFACE_CARD, "Card backend: Read returned {} bytes",
                  response.payload.size());
    return false;
  }

  m_card_data[track].emplace();
  std::ranges::copy(response.payload, m_card_data[track]->begin());
  DEBUG_LOG_FMT(SERIALINTERFACE_CARD, "Card backend: Track {} data:{}", track + 1,
                HexDump(response.payload));
  return true;
}

void MagneticCardReader::LogAndDumpPrintPacket(u8 command)
{
  if (!m_card_backend->IsPhysical())
    return;

  const char* name = "Unknown";
  switch (command)
  {
  case 0x78:
    name = "PrintSettings";
    break;
  case 0x7A:
    name = "RegisterFont";
    break;
  case 0x7B:
    name = "PrintImage";
    break;
  case 0x7C:
    name = "PrintLine";
    break;
  case 0x7D:
    name = "Erase";
    break;
  case 0x7E:
    name = "PrintBarcode";
    break;
  default:
    break;
  }

  INFO_LOG_FMT(SERIALINTERFACE_CARD, "SANWA: {} (command {:02X})", name, command);
  INFO_LOG_FMT(SERIALINTERFACE_CARD, "SANWA: {} payload size = {}", name,
               m_current_packet.size());
  DEBUG_LOG_FMT(SERIALINTERFACE_CARD, "SANWA: {} payload ={}", name,
                HexDump(m_current_packet));

  static u64 dump_sequence = 0;
  const std::string dump_directory = m_card_settings->card_path + "CardPrintDumps/";
  if (!File::CreateFullPath(dump_directory))
  {
    ERROR_LOG_FMT(SERIALINTERFACE_CARD, "SANWA: Unable to create print dump directory: {}",
                  dump_directory);
    return;
  }

  std::string dump_path;
  do
  {
    dump_path = fmt::format("{}cmd_{:02X}_{:06}.bin", dump_directory, command, dump_sequence++);
  } while (File::Exists(dump_path));

  File::IOFile dump_file(dump_path, "wb");
  if (!dump_file.WriteBytes(m_current_packet.data(), m_current_packet.size()))
  {
    ERROR_LOG_FMT(SERIALINTERFACE_CARD, "SANWA: Unable to save print payload: {}", dump_path);
    return;
  }
  INFO_LOG_FMT(SERIALINTERFACE_CARD, "SANWA: Saved raw print payload: {}", dump_path);
}

bool MagneticCardReader::HandlePhysicalPrintCommand(PrintCommand command, std::string_view name,
                                                    bool modifies_card)
{
  if (!m_card_backend->IsPhysical())
    return false;

  if (!m_card_backend->IsPrintEnabled())
  {
    INFO_LOG_FMT(SERIALINTERFACE_CARD, "SANWA: Physical card printing disabled");
    INFO_LOG_FMT(SERIALINTERFACE_CARD, "SANWA: {} command skipped", name);
    Core::DisplayMessage(m_physical_new_card ?
                             "Magnetic data was written, but physical card printing is disabled." :
                             "Physical card printing is disabled",
                         5000);
    m_status.SoftReset();
    FinishCommand();
    return true;
  }

  if (modifies_card && !IsCardPresent())
  {
    ERROR_LOG_FMT(SERIALINTERFACE_CARD, "SANWA: {} failed: no card present", name);
    Core::DisplayMessage("Card printing failed", 4000);
    SetPError(P::PRINT_ERR);
    return true;
  }

  if (!m_backend_command_prepared)
  {
    INFO_LOG_FMT(SERIALINTERFACE_CARD, "SANWA: {}", name);
    if (modifies_card)
    {
      // MoveCard(R::THERMAL_HEAD);
      Core::DisplayMessage(command == PrintCommand::Erase ?
                               "Erasing magnetic card" :
                               (m_physical_new_card ? "Printing new card" :
                                                      "Printing magnetic card"),
                           4000);
    }
    m_backend_command_prepared = true;
  }

  BackendResponse response;
  const BackendResult result =
      m_card_backend->ExecutePrintCommand(command, m_current_packet, &response);
  m_backend_result_pending = result == BackendResult::Pending;
  if (m_backend_result_pending && !m_async_print_completion_armed)
  {
    INFO_LOG_FMT(SERIALINTERFACE_CARD,
                 "SANWA: Command {:02X} is still running; asynchronous completion armed",
                 m_current_command);
  }
  m_async_print_completion_armed = m_backend_result_pending;
  if (!HandleBackendResult(result, response, P::PRINT_ERR))
  {
    if (!IsRunningCommand())
      Core::DisplayMessage("Card printing failed", 4000);
    return true;
  }

  if (m_status.p != P::NO_ERR || m_status.s != S::NO_JOB)
  {
    ERROR_LOG_FMT(SERIALINTERFACE_CARD,
                  "SANWA: {} failed with R/P/S={:02X}/{:02X}/{:02X}", name,
                  GetPositionValue(), u8(m_status.p), u8(m_status.s));
    Core::DisplayMessage("Card printing failed", 4000);
    FinishCommand();
    return true;
  }

  if (modifies_card)
  {
    // MoveCard(R::READ_WRITE_HEAD);
    Core::DisplayMessage("Card printing completed", 3000);
  }
  INFO_LOG_FMT(SERIALINTERFACE_CARD, "SANWA: Print completed");
  FinishCommand();
  return true;
}

void MagneticCardReader::Command_10_Initialize()
{
  if (m_card_backend->IsPhysical())
  {
    m_status.SoftReset();
    FinishCommand();
    return;
  }
  EjectCard();
  m_status.SoftReset();
  FinishCommand();
}

void MagneticCardReader::Command_20_ReadStatus()
{
  if (m_card_backend->IsPhysical())
  {
    BackendResponse response;
    if (!HandleBackendResult(m_card_backend->GetStatus(&response), response))
      return;

    FinishCommand();
    return;
  }
  m_status.SoftReset();
  FinishCommand();
}

void MagneticCardReader::Command_33_ReadData()
{
  enum class Mode : u8
  {
    Standard = 0x30,      // read 69-bytes
    ReadVariable = 0x31,  // variable length read
    CardCapture = 0x32,   // pull in card
  };

  if (m_current_packet.size() < 3)
  {
    SetPError(P::SYSTEM_ERR);
    return;
  }

  const auto mode = Mode(m_current_packet[0]);
  // const auto bit_mode = BitMode(m_current_packet[1]);
  const auto track = Track(m_current_packet[2]);

  if (m_card_backend->IsPhysical())
  {
    if (mode == Mode::CardCapture)
      INFO_LOG_FMT(SERIALINTERFACE_CARD, "Command_33_ReadData: SANWA CardCapture");
    // return;

    if (mode == Mode::CardCapture)
    {
      BackendResponse response;
      const BackendResult result = m_card_backend->Capture(&response);
      if (result == BackendResult::Pending)
      {
        ApplyBackendStatus(response);
        m_status.s = S::WAITING_FOR_CARD;
        INFO_LOG_FMT(SERIALINTERFACE_CARD, "SANWA: Waiting for card");
        if (!m_waiting_message_shown)
        {
          Core::DisplayMessage("Insert magnetic card", 4000);
          m_waiting_message_shown = true;
        }
        return;
      }
      if (!HandleBackendResult(result, response, P::READ_ERR))
        return;
      if (m_status.p != P::NO_ERR)
      {
        SetPError(P::READ_ERR);
        return;
      }

      // MoveCard(R::READ_WRITE_HEAD);
      m_physical_new_card = false;
      INFO_LOG_FMT(SERIALINTERFACE_CARD, "SANWA: Card captured");
      INFO_LOG_FMT(SERIALINTERFACE_CARD, "SANWA: Read 69 bytes");
      Core::DisplayMessage("Reading magnetic card", 3000);
      FinishCommand();
      return;
    }

    const auto track_indices = GetTrackIndicesForTrackType(track);
    if (!IsCardLoaded() || track_indices.empty())
    {
      SetPError(P::ILLEGAL_ERR);
      return;
    }
    if (m_backend_track_cursor >= track_indices.size())
    {
      FinishCommand();
      return;
    }

    const std::size_t track_index = track_indices[m_backend_track_cursor];
    INFO_LOG_FMT(SERIALINTERFACE_CARD, "SANWA: Reading track {}", track_index + 1);
    BackendResponse response;
    if (!HandleBackendResult(m_card_backend->ReadTrack(track_index, &response), response,
                             P::READ_ERR))
    {
      return;
    }
    if (m_status.p != P::NO_ERR || !StoreBackendTrack(track_index, response))
    {
      SetPError(P::READ_ERR);
      return;
    }

    AppendRange(&m_command_payload, *m_card_data[track_index]);
    ++m_backend_track_cursor;
    INFO_LOG_FMT(SERIALINTERFACE_CARD, "SANWA: Read 69 bytes");
    if (m_backend_track_cursor >= track_indices.size())
      FinishCommand();
    return;
  }

  switch (m_current_step)
  {
  case 1:
    if (mode == Mode::CardCapture)
      INFO_LOG_FMT(SERIALINTERFACE_CARD, "Command_33_ReadData: CardCapture");
    break;
  case 2:
  {
    // Doesn't return card data.
    if (mode == Mode::CardCapture)
    {
      if (!IsCardPresent())
      {
        m_status.s = S::WAITING_FOR_CARD;
        --m_current_step;
        break;
      }

      // How does hardware behave when the card is already elsewhere in the machine ?
      if (m_status.r != R::READ_WRITE_HEAD)
      {
        NOTICE_LOG_FMT(SERIALINTERFACE_CARD, "Capturing Card.");

        MoveCard(R::READ_WRITE_HEAD);
        ReadCardFile();

        Core::DisplayMessage("Inserted Magnetic Card", 4000);
      }
      break;
    }

    DEBUG_LOG_FMT(SERIALINTERFACE_CARD, "Command_33_ReadData: mode {:02x} track {:02x}", u8(mode),
                  u8(track));

    const auto track_indices = GetTrackIndicesForTrackType(track);

    if (!IsCardLoaded() || track_indices.size() == 0)
    {
      SetPError(P::ILLEGAL_ERR);
      return;
    }

    for (auto track_index : track_indices)
    {
      auto& track_data = m_card_data[track_index];
      if (!track_data.has_value())
      {
        SetPError(P::READ_ERR);
        WARN_LOG_FMT(SERIALINTERFACE_CARD, "Command_33_ReadData: Empty track {:02x}", track_index);
        // TODO: Are we supposed to return partial data ?
        return;
      }

      AppendRange(&m_command_payload, *track_data);
    }
    break;
  }
  default:
    break;
  }

  if (m_current_step >= 2)
    FinishCommand();
}

void MagneticCardReader::Command_35_GetData()
{
  if (m_card_backend->IsPhysical())
  {
    if (!IsCardLoaded())
    {
      SetPError(P::ILLEGAL_ERR);
      return;
    }
    if (m_backend_track_cursor >= NUM_TRACKS)
    {
      FinishCommand();
      return;
    }

    BackendResponse response;
    if (!HandleBackendResult(m_card_backend->ReadTrack(m_backend_track_cursor, &response), response,
                             P::READ_ERR))
    {
      return;
    }
    if (m_status.p != P::NO_ERR || !StoreBackendTrack(m_backend_track_cursor, response))
    {
      SetPError(P::READ_ERR);
      return;
    }
    AppendRange(&m_command_payload, *m_card_data[m_backend_track_cursor]);
    ++m_backend_track_cursor;
    if (m_backend_track_cursor == NUM_TRACKS)
      FinishCommand();
    return;
  }

  switch (m_current_step)
  {
  case 2:
    if (!IsCardLoaded())
    {
      // TODO: Is this correct ?
      SetPError(P::ILLEGAL_ERR);
      return;
    }

    for (auto& track_data : m_card_data)
    {
      if (!track_data.has_value())
      {
        SetPError(P::READ_ERR);
        // TODO: Are we supposed to return partial data ?
        return;
      }

      AppendRange(&m_command_payload, *track_data);
    }
    break;
  default:
    break;
  }

  if (m_current_step >= 2)
    FinishCommand();
}

void MagneticCardReader::Command_40_Cancel()
{
  m_waiting_for_physical_blank_card = false;
  m_card_backend->Cancel();
  m_status.SoftReset();
  FinishCommand();
}

void MagneticCardReader::Command_53_WriteData()
{
  enum class Mode : u8
  {
    Standard = 0x30,  // 69-bytes
  };

  if (m_current_packet.size() < 3)
  {
    SetPError(P::SYSTEM_ERR);
    return;
  }

  if (!m_card_backend->IsPhysical() && m_current_step < 2)
    return;

  const auto mode = Mode(m_current_packet[0]);
  // const auto bit_mode = BitMode(m_current_packet[1]);
  auto track = Track(m_current_packet[2]);

  const auto track_indices = GetTrackIndicesForTrackType(track);
  const auto proper_payload_size = track_indices.size() * TRACK_SIZE;
  const auto payload = std::span{m_current_packet}.subspan(3);

  if (mode != Mode::Standard || !IsCardLoaded() || track_indices.size() == 0 ||
      payload.size() != proper_payload_size)
  {
    WARN_LOG_FMT(SERIALINTERFACE_CARD, "Command_53_WriteData: Failed.");
    SetPError(P::ILLEGAL_ERR);
    return;
  }

  if (!m_backend_command_prepared)
  {
    INFO_LOG_FMT(SERIALINTERFACE_CARD, "Command_53_WriteData: Writing {} track(s) to memory.",
                 track_indices.size());
    for (std::size_t index = 0; index < track_indices.size(); ++index)
    {
      auto& track_data = m_card_data[track_indices[index]];
      track_data.emplace();
      std::ranges::copy(payload.subspan(index * TRACK_SIZE, TRACK_SIZE), track_data->data());
    }
    m_backend_command_prepared = true;
  }

  if (m_card_backend->IsPhysical())
  {
    if (!m_card_backend->IsWriteEnabled())
    {
      INFO_LOG_FMT(SERIALINTERFACE_CARD,
                   "SANWA: Physical card write skipped because writing is disabled");
      Core::DisplayMessage("Physical card is write-protected", 4000);
      FinishCommand();
      return;
    }

    if (!m_waiting_message_shown)
    {
      Core::DisplayMessage(m_physical_new_card ? "Writing new card" : "Writing magnetic card",
                           4000);
      m_waiting_message_shown = true;
    }

    const std::size_t track_index = track_indices[m_backend_track_cursor];
    BackendResponse response;
    if (!m_backend_verifying_write)
    {
      INFO_LOG_FMT(SERIALINTERFACE_CARD, "SANWA: Writing track {}", track_index + 1);
      if (!HandleBackendResult(
              m_card_backend->WriteTrack(track_index, *m_card_data[track_index], &response),
              response, P::WRITE_ERR))
      {
        return;
      }
      if (m_status.p != P::NO_ERR)
      {
        ERROR_LOG_FMT(SERIALINTERFACE_CARD, "SANWA: Write failed");
        SetPError(P::WRITE_ERR);
        return;
      }
      m_backend_verifying_write = true;
      return;
    }

    if (!HandleBackendResult(m_card_backend->ReadTrack(track_index, &response), response,
                             P::WRITE_ERR))
    {
      return;
    }
    if (m_status.p != P::NO_ERR || response.payload.size() != TRACK_SIZE ||
        !std::ranges::equal(response.payload, *m_card_data[track_index]))
    {
      ERROR_LOG_FMT(SERIALINTERFACE_CARD, "SANWA: Write verification failed");
      SetPError(P::WRITE_ERR);
      return;
    }

    INFO_LOG_FMT(SERIALINTERFACE_CARD, "SANWA: Write verified");
    ++m_backend_track_cursor;
    m_backend_verifying_write = false;
    if (m_backend_track_cursor == track_indices.size())
    {
      if (m_physical_new_card && !m_card_backend->IsPrintEnabled())
      {
        Core::DisplayMessage(
            "Magnetic data was written, but physical card printing is disabled.", 6000);
      }
      FinishCommand();
    }
    return;
  }

  Core::DisplayMessage("Writing Magnetic Card", 4000);
  WriteCardFile();
  FinishCommand();
}

void MagneticCardReader::Command_78_PrintSettings()
{
  if (HandlePhysicalPrintCommand(PrintCommand::Settings, "Print settings", false))
    return;

  m_status.SoftReset();
  FinishCommand();
}

void MagneticCardReader::Command_7A_RegisterFont()
{
  if (HandlePhysicalPrintCommand(PrintCommand::RegisterFont, "Registering font", false))
    return;

  m_status.SoftReset();
  FinishCommand();
}

void MagneticCardReader::Command_7B_PrintImage()
{
  if (HandlePhysicalPrintCommand(PrintCommand::Image, "Printing image", true))
    return;

  // TODO: Are these print functions supposed to succeed before the card is actually grabbed ?
  if (!IsCardPresent())
  {
    SetPError(P::PRINT_ERR);
    return;
  }
  m_status.SoftReset();
  FinishCommand();
}

void MagneticCardReader::Command_7C_PrintLine()
{
  if (m_current_packet.size() < 3)
  {
    SetPError(P::SYSTEM_ERR);
    return;
  }

  if (HandlePhysicalPrintCommand(PrintCommand::Line, "Printing line", true))
    return;

  switch (m_current_step)
  {
  case 1:
  {
    if (!IsCardPresent())
    {
      SetPError(P::PRINT_ERR);
      return;
    }

    // FIXME: Should we only move the head when we're actually about to print?
    MoveCard(R::THERMAL_HEAD);
    break;
  }
  case 2:
    MoveCard(R::READ_WRITE_HEAD);
    break;
  default:
    break;
  }

  if (m_current_step >= 2)
    FinishCommand();
}

void MagneticCardReader::Command_7D_Erase()
{
  if (m_card_backend->IsPhysical())
  {
    INFO_LOG_FMT(SERIALINTERFACE_CARD,
                 "SANWA: Physical erase is not supported; command skipped");
    m_status.SoftReset();
    FinishCommand();
    return;
  }

  if (HandlePhysicalPrintCommand(PrintCommand::Erase, "Erasing card", true))
    return;

  switch (m_current_step)
  {
  case 1:
    if (!IsCardPresent())
    {
      SetPError(P::PRINT_ERR);
      return;
    }
    MoveCard(R::THERMAL_HEAD);
    break;
  case 2:
    MoveCard(R::READ_WRITE_HEAD);
    break;
  default:
    break;
  }

  if (m_current_step >= 2)
    FinishCommand();
}

void MagneticCardReader::Command_7E_PrintBarcode()
{
  if (HandlePhysicalPrintCommand(PrintCommand::Barcode, "Printing barcode", true))
    return;

  switch (m_current_step)
  {
  case 2:
    if (!IsCardPresent())
    {
      SetPError(P::ILLEGAL_ERR);
      return;
    }
    break;
  default:
    break;
  }

  if (m_current_step >= 2)
    FinishCommand();
}

void MagneticCardReader::Command_80_EjectCard()
{
  if (m_card_backend->IsPhysical())
  {
    if (!m_backend_command_prepared)
    {
      INFO_LOG_FMT(SERIALINTERFACE_CARD, "SANWA: Ejecting card");

      if (!m_waiting_message_shown)
      {
        Core::DisplayMessage("Ejecting magnetic card", 3000);
        m_waiting_message_shown = true;
      }

      m_backend_command_prepared = true;
    }

    BackendResponse response;
    if (!HandleBackendResult(m_card_backend->Eject(&response), response))
      return;

    if (m_physical_new_card)
      Core::DisplayMessage("New card completed", 4000);

    m_physical_new_card = false;
    ClearCardInMemory();
    MoveCard(R::ENTRY_SLOT);
    FinishCommand();
    return;
  }

  // File/emulation backend keeps the old timing.
  if (m_current_step >= 3)
  {
    EjectCard();
    FinishCommand();
  }
}

void MagneticCardReader::Command_A0_Clean()
{
  if (m_card_backend->IsPhysical())
  {
    BackendResponse response;
    const BackendResult result = m_card_backend->Clean(&response);

    if (result == BackendResult::Pending)
    {
      ApplyBackendStatus(response);

      if (response.has_status &&
          response.s == u8(S::WAITING_FOR_CARD))
      {
        if (!m_waiting_message_shown)
        {
          INFO_LOG_FMT(SERIALINTERFACE_CARD,
                       "SANWA: Waiting for cleaning card");
          Core::DisplayMessage("Insert cleaning card", 4000);
          m_waiting_message_shown = true;
        }
      }
      else if (response.has_status &&
               response.s == u8(S::RUNNING_COMMAND))
      {
        if (!m_backend_command_prepared)
        {
          INFO_LOG_FMT(SERIALINTERFACE_CARD,
                       "SANWA: Cleaning magnetic and thermal heads");
          Core::DisplayMessage("Cleaning card reader", 4000);
          m_backend_command_prepared = true;
        }
      }

      return;
    }

    if (!HandleBackendResult(result, response, P::MOTOR_ERR))
      return;

    if (m_status.p != P::NO_ERR || m_status.s != S::NO_JOB)
    {
      SetPError(P::MOTOR_ERR);
      return;
    }

    ClearCardInMemory();

    INFO_LOG_FMT(SERIALINTERFACE_CARD,
                 "SANWA: Cleaning completed");

    Core::DisplayMessage(
        "Cleaning completed. Remove cleaning card.", 5000);

    FinishCommand();
    return;
  }


  switch (m_current_step)
  {
  case 2:
    if (!IsCardPresent())
    {
      m_status.s = S::WAITING_FOR_CARD;
      --m_current_step;
    }
    break;
  case 3:
    NOTICE_LOG_FMT(SERIALINTERFACE_CARD, "Cleaning magnetic and thermal heads.");
    Core::DisplayMessage("Cleaning card reader", 4000);
    MoveCard(R::THERMAL_HEAD);
    break;
  case 4:
    EjectCard();
    break;
  default:
    break;
  }

  if (m_current_step >= 4)
    FinishCommand();
}

void MagneticCardReader::Command_B0_DispenseCard()
{
  enum class Mode : u8
  {
    Dispense = 0x31,
    CheckOnly = 0x32,
  };

  // MarioKart GP1 issues this command without options.
  auto mode = Mode::Dispense;
  if (!m_current_packet.empty())
  {
    mode = Mode(m_current_packet[0]);
  }

  if (m_card_backend->IsPhysical())
  {
    if (m_current_step < 2)
      return;

    if (m_card_settings->sanwa_use_physical_dispenser &&
        !m_card_backend->SupportsPhysicalDispenser() && !m_physical_dispenser_warning_shown)
    {
      WARN_LOG_FMT(SERIALINTERFACE_CARD,
                   "SANWA: Physical dispenser was requested, but no verified dispenser wire "
                   "protocol is available; using manual blank-card insertion");
      m_physical_dispenser_warning_shown = true;
    }

    if (mode == Mode::CheckOnly)
    {
      if (m_current_step == 2)
      {
        INFO_LOG_FMT(SERIALINTERFACE_CARD, "SANWA: No physical card dispenser");
        m_status.s = S::CARD_FULL;
      }
      else
      {
        FinishCommand();
      }
      return;
    }

    if (!m_card_backend->IsWriteEnabled())
    {
      ERROR_LOG_FMT(SERIALINTERFACE_CARD,
                    "SANWA: Physical card writing is disabled for new card creation");
      Core::DisplayMessage(
          "Physical card writing is disabled. Enable it before starting the game to create a "
          "new card.",
          8000);
      SetPError(P::WRITE_ERR);
      return;
    }

    BackendResponse response;
    const BackendResult result = m_card_backend->Capture(&response);

    if (result == BackendResult::Pending)
    {
        m_waiting_for_physical_blank_card = true;

        ApplyBackendStatus(response);

        // Physical SANWA has no dispenser, but expose the normal
        // dispenser-in-progress state to the game.
        m_status.r = R::DISPENSER_THERMAL;
        m_status.p = P::NO_ERR;
        m_status.s = S::RUNNING_COMMAND;

        INFO_LOG_FMT(
            SERIALINTERFACE_CARD,
            "SANWA: Waiting for blank card (virtual dispenser state)");

        if (!m_waiting_message_shown)
        {
            Core::DisplayMessage(
                "Insert a blank magnetic card",
                10000);

            m_waiting_message_shown = true;
        }

        return;
    }

    m_waiting_for_physical_blank_card = false;

    if (!HandleBackendResult(result, response, P::READ_ERR))
        return;

    ClearCardInMemory();

    if (response.payload.size() == TRACK_SIZE)
        StoreBackendTrack(0, response);

    m_status.p = P::NO_ERR;
    MoveCard(R::READ_WRITE_HEAD);
    m_physical_new_card = true;

    INFO_LOG_FMT(
        SERIALINTERFACE_CARD,
        "SANWA: Blank card captured for new card creation");

    FinishCommand();
    return;
  }

  switch (m_current_step)
  {
  case 2:
    if (mode == Mode::CheckOnly)
    {
      if (m_card_settings->report_dispenser_empty)
      {
        m_status.s = S::DISPENSER_EMPTY;
      }
      else
      {
        m_status.s = S::CARD_FULL;
      }
    }
    else
    {
      DispenseCard();
    }
    break;
  case 3:
    if (m_status.r == R::DISPENSER_THERMAL)
    {
      MoveCard(R::READ_WRITE_HEAD);
    }
    break;
  default:
    break;
  }

  if (m_current_step >= 3)
    FinishCommand();
}

void MagneticCardReader::Command_C0_ControlLED()
{
  // We don't need to handle this properly but let's leave some notes.
  enum class Mode : u8
  {
    Off = 0x30,
    On = 0x31,
    SlowBlink = 0x32,
    FastBlink = 0x33,
  };

  m_status.SoftReset();
  FinishCommand();
}

void MagneticCardReader::Command_C1_SetPrintRetry()
{
  // We don't need to handle this properly but let's leave some notes
  // m_current_packet[0] == 0x31 NONE ~ 0x39 MAX8
  m_status.SoftReset();
  FinishCommand();
}

void MagneticCardReader::Command_D0_ControlShutter()
{
  // Only BR model supports this command.
  SetSError(S::ILLEGAL_COMMAND);
}

void MagneticCardReader::Command_F0_GetVersion()
{
  if (m_card_backend->IsPhysical())
  {
    BackendResponse response;
    if (!HandleBackendResult(m_card_backend->GetVersion(&response), response))
      return;
    if (m_status.p != P::NO_ERR)
    {
      SetPError(P::SYSTEM_ERR);
      return;
    }
    AppendRange(&m_command_payload, response.payload);
    INFO_LOG_FMT(SERIALINTERFACE_CARD, "SANWA: Reader version {}",
                 std::string_view{reinterpret_cast<const char*>(response.payload.data()),
                                  response.payload.size()});
    FinishCommand();
    return;
  }
  AppendRange(&m_command_payload, VERSION_STRING);

  m_status.SoftReset();
  FinishCommand();
}

void MagneticCardReader::ClearCardInMemory()
{
  m_card_data.fill(std::nullopt);
}

void MagneticCardReader::ReadCardFile()
{
  ClearCardInMemory();
  BackendResponse response;
  if (m_card_backend->Capture(&response) != BackendResult::Success)
    return;

  for (std::size_t track = 0; track < NUM_TRACKS; ++track)
  {
    response = {};
    if (m_card_backend->ReadTrack(track, &response) != BackendResult::Success)
      break;
    StoreBackendTrack(track, response);
  }
}

void MagneticCardReader::WriteCardFile()
{
  // Note: Creating empty cards upsets games when reinserting them later.
  // Games expect to dispense their own blank cards, not have such cards inserted.
  // We only write files when the game itself writes, so this won't happen.

  m_card_backend->BeginWrite();
  for (std::size_t track_num = 0; track_num != m_card_data.size(); ++track_num)
  {
    const auto& track_data = m_card_data[track_num];

    if (!track_data.has_value())
    {
      DEBUG_LOG_FMT(SERIALINTERFACE_CARD, "WriteCardFile: Skipping empty track:{}", track_num);
      continue;
    }

    BackendResponse response;
    if (m_card_backend->WriteTrack(track_num, *track_data, &response) != BackendResult::Success)
    {
      ERROR_LOG_FMT(SERIALINTERFACE_CARD, "File write failed.");
    }
  }
}

void MagneticCardReader::SetPError(P error_code)
{
  WARN_LOG_FMT(SERIALINTERFACE_CARD, "SetPError: {:02x}", u8(error_code));
  m_status.p = error_code;
  FinishCommand();
}

void MagneticCardReader::SetSError(S error_code)
{
  WARN_LOG_FMT(SERIALINTERFACE_CARD, "SetSError: {:02x}", u8(error_code));
  m_status.s = error_code;
  FinishCommand();
}

void MagneticCardReader::PollAsyncPrintCompletion()
{
  if (!m_async_print_completion_armed)
    return;
  if (!IsRunningCommand())
  {
    m_async_print_completion_armed = false;
    return;
  }

  m_backend_result_pending = false;
  switch (m_current_command)
  {
  case 0x78:
    Command_78_PrintSettings();
    break;
  case 0x7A:
    Command_7A_RegisterFont();
    break;
  case 0x7B:
    Command_7B_PrintImage();
    break;
  case 0x7C:
    Command_7C_PrintLine();
    break;
  case 0x7D:
    Command_7D_Erase();
    break;
  case 0x7E:
    Command_7E_PrintBarcode();
    break;
  default:
    m_async_print_completion_armed = false;
    return;
  }

  if (m_backend_result_pending || IsRunningCommand())
    return;

  INFO_LOG_FMT(SERIALINTERFACE_CARD,
               "SANWA: Sending asynchronous command {:02X} completion response to game "
               "R/P/S={:02X}/{:02X}/{:02X}",
               m_current_command, GetPositionValue(), u8(m_status.p), u8(m_status.s));
  BuildPacket();
  m_async_print_completion_armed = false;
}

void MagneticCardReader::PollPendingBlankCardCapture()
{
    if (!m_waiting_for_physical_blank_card ||
        m_current_command != 0xB0 ||
        !IsRunningCommand())
    {
        return;
    }

    Command_B0_DispenseCard();

    if (IsRunningCommand())
        return;

    INFO_LOG_FMT(
        SERIALINTERFACE_CARD,
        "SANWA: B0 COMPLETE cmd={:02X} step={} R/P/S={:02X}/{:02X}/{:02X}",
        m_current_command,
        m_current_step,
        GetPositionValue(),
        u8(m_status.p),
        u8(m_status.s));

    // B0 was completed asynchronously while the game was paused.
    // Send the completed B0 response immediately so the game can continue.
    BuildPacket();

    INFO_LOG_FMT(
        SERIALINTERFACE_CARD,
        "SANWA: Manual dispense completion response sent to game");
}

void MagneticCardReader::Update()
{
  PollPendingBlankCardCapture();

  bool processed_enquiry = false;
  while (true)
  {
    const auto read = GetRxByteSpan();
    if (read.empty())
      break;

    const u8 first_byte = read.front();
    if (first_byte == ENQUIRY)
    {
      processed_enquiry = true;
      // ENQUIRY
      // The host sends this regularly.
      // This triggers sending of the latest command buffer.
      // We also step the state machine here.

      DEBUG_LOG_FMT(SERIALINTERFACE_CARD, "Process: ENQ");

      INFO_LOG_FMT(
    SERIALINTERFACE_CARD,
    "CARD ENQ: cmd={:02X} running={} step={} R/P/S={:02X}/{:02X}/{:02X}",
    m_current_command,
    IsRunningCommand(),
    m_current_step,
    GetPositionValue(),
    u8(m_status.p),
    u8(m_status.s));

      // TODO: Get time from Core rather than assuming.
      const auto elapsed_time = std::chrono::milliseconds{50};

      StepStateMachine(elapsed_time);
      StepStatePerson(elapsed_time);

      if (m_async_print_completion_armed)
      {
        INFO_LOG_FMT(SERIALINTERFACE_CARD,
                     "SANWA: Replying to command {:02X} ENQ while physical operation is "
                     "pending R/P/S={:02X}/{:02X}/{:02X}",
                     m_current_command, GetPositionValue(), u8(m_status.p), u8(m_status.s));
      }
      BuildPacket();

      ConsumeRxBytes(1);
      continue;
    }

    if (first_byte != START_OF_TEXT)
    {
      ERROR_LOG_FMT(SERIALINTERFACE_CARD, "Process: Unexpected {:02x}", first_byte);
      ConsumeRxBytes(1);
      continue;
    }

    // START_OF_TEXT
    // This is a command packet. The next byte provides the size.
    // Upon read they ACK or NACK and start processing of a command.

    if (read.size() < 2)
      break;  // Wait for more data.

    const std::size_t packet_size = read[1];
    if (packet_size > read.size() - 2)
      break;  // Wait for more data.

    if (ReceivePacket(read.subspan(2, packet_size)))
    {
      DEBUG_LOG_FMT(SERIALINTERFACE_CARD, "Writing ACK");
      WriteTxByte(ACK);
    }
    else
    {
      WARN_LOG_FMT(SERIALINTERFACE_CARD, "Writing NACK");
      WriteTxByte(NACK);
    }

    ConsumeRxBytes(packet_size + 2);
  }

  if (!processed_enquiry)
    PollAsyncPrintCompletion();
}

bool MagneticCardReader::ReceivePacket(std::span<const u8> packet)
{
  DEBUG_LOG_FMT(SERIALINTERFACE_CARD, "ReceivePacket: {}", HexDump(packet));

  if (packet.size() < 6)
  {
    WARN_LOG_FMT(SERIALINTERFACE_CARD, "ReceivePacket: Bad packet size!");
    return false;
  }

  if (packet[packet.size() - 2] != END_OF_TEXT)
  {
    WARN_LOG_FMT(SERIALINTERFACE_CARD, "ReceivePacket: Missing END_OF_TEXT!");
    return false;
  }

  // The final byte is an XOR checksum of all previous bytes,
  //  including the count byte that we already chopped off.
  if (std::accumulate(packet.begin(), packet.end(), u8(packet.size()), std::bit_xor{}) != 0)
  {
    WARN_LOG_FMT(SERIALINTERFACE_CARD, "ReceivePacket: Bad checksum!");
    return false;
  }

  const u8 new_command = packet[0];

  INFO_LOG_FMT(
    SERIALINTERFACE_CARD,
    "CARD RX: new={:02X} current={:02X} running={} step={} R/P/S={:02X}/{:02X}/{:02X}",
    new_command,
    m_current_command,
    IsRunningCommand(),
    m_current_step,
    GetPositionValue(),
    u8(m_status.p),
    u8(m_status.s));

  if (IsRunningCommand())
  {
    if (new_command == 0x40)  // Cancel.
    {
      INFO_LOG_FMT(SERIALINTERFACE_CARD, "ReceivePacket: Cancelling command: {:02x}",
                   m_current_command);
    }
    else if (new_command != 0x7B || m_current_command != 0x7B)
    {
      // What does the real hardware do here ?
      WARN_LOG_FMT(SERIALINTERFACE_CARD,
                   "ReceivePacket: Running command: {:02x} interrupted by command: {:02x}",
                   m_current_command, new_command);
    }
  }

  // Copy the payload.
  // We're skipping the command number and the host's 3 status bytes,
  //  and dropping the END_OF_TEXT and checksum.
  std::vector<u8> new_payload(packet.size() - 6);
  std::ranges::copy(packet.subspan(4, new_payload.size()), new_payload.data());

  if (new_command == 0x7B && m_card_backend->IsPhysical() &&
      !m_card_backend->StagePrintCommand(PrintCommand::Image, new_payload))
  {
    WARN_LOG_FMT(SERIALINTERFACE_CARD, "SANWA: Rejecting invalid PrintImage chunk");
    return false;
  }

  m_current_command = new_command;
  m_current_packet = std::move(new_payload);

  switch (new_command)
  {
  case 0x78:
  case 0x7A:
  case 0x7B:
  case 0x7C:
  case 0x7D:
  case 0x7E:
    LogAndDumpPrintPacket(new_command);
    break;
  default:
    break;
  }

  // TODO: Is this sensible for every command ?
  m_status.SoftReset();

  // Start the new command.
  m_status.s = S::RUNNING_COMMAND;
  m_current_step = 1;
  m_command_payload.clear();
  m_backend_track_cursor = 0;
  m_backend_command_prepared = false;
  m_backend_result_pending = false;
  m_async_print_completion_armed = false;
  m_backend_verifying_write = false;
  m_waiting_message_shown = false;
  m_waiting_for_physical_blank_card = false;

  return true;
}

void MagneticCardReader::StepStatePerson(DT elapsed_time)
{
  if (m_card_backend->IsPhysical())
    return;

  m_time_since_person_moved_card += elapsed_time;

  // F-Zero AX: Polls for a card with command 0x20 ReadStatus().
  //  It demands a card is removed from "ENTRY_SLOT" during boot.
  //  It pauses and spams ReadStatus() until that happens.
  //  When wanted, it loads a card detected at the "ENTRY_SLOT" position.
  //  There's not a perfectly reliably way to detect when it wants a card.
  //
  // MarioKart GP: Polls for wanted cards with command 0x33 ReadData(Mode:CardCapture).
  //  It does this regardless of the card being detected in the "ENTRY_SLOT" position.
  //  This makes it easy to detect when cards are wanted.
  //  It pauses until cards are pulled from "ENTRY_SLOT" on game over.

  // This logic tries to emulate a person following those rules.

  // People can't interact with cards inside the machine.
  if (IsCardLoaded())
    return;

  Common::Lazy<bool> card_exists{[&] {
    const auto full_path = m_card_settings->card_path + m_card_settings->card_name;
    return File::Exists(full_path);
  }};

  if (!IsCardPresent())
  {
    if (m_card_settings->insert_card_when_possible && IsReadyForCard() &&
        m_time_since_person_moved_card > std::chrono::milliseconds{500} && *card_exists)
    {
      // Place the card in the entry slot after a delay.
      NOTICE_LOG_FMT(SERIALINTERFACE_CARD, "Inserting card.");
      m_status.r = R::ENTRY_SLOT;
      m_time_since_person_moved_card = {};
    }

    return;
  }

  const bool machine_moved_card_last =
      m_time_since_machine_moved_card < m_time_since_person_moved_card;
  if ((machine_moved_card_last &&
       m_time_since_machine_moved_card > std::chrono::milliseconds{100}) ||
      !*card_exists)
  {
    // Take the card from the machine when ejected or if the file is deleted.
    NOTICE_LOG_FMT(SERIALINTERFACE_CARD, "Removing card.");
    m_status.r = R::NO_CARD;
    m_time_since_person_moved_card = {};
  }
}

void MagneticCardReader::StepStateMachine(DT elapsed_time)
{
  m_time_since_machine_moved_card += elapsed_time;

  if (!IsRunningCommand())
    return;

  if (m_card_backend->IsPhysical() && !EnsureBackendReady())
    return;

  DEBUG_LOG_FMT(SERIALINTERFACE_CARD, "StepStateMachine command: {:02x}", GetCurrentCommand());

  switch (GetCurrentCommand())
  {
  case 0x10:
    Command_10_Initialize();
    break;
  case 0x20:
    Command_20_ReadStatus();
    break;
  case 0x33:
    Command_33_ReadData();
    break;
  case 0x35:
    Command_35_GetData();
    break;
  case 0x40:
    Command_40_Cancel();
    break;
  case 0x53:
    Command_53_WriteData();
    break;
  case 0x78:
    Command_78_PrintSettings();
    break;
  case 0x7A:
    Command_7A_RegisterFont();
    break;
  case 0x7B:
    Command_7B_PrintImage();
    break;
  case 0x7C:
    Command_7C_PrintLine();
    break;
  case 0x7D:
    Command_7D_Erase();
    break;
  case 0x7E:
    Command_7E_PrintBarcode();
    break;
  case 0x80:
    Command_80_EjectCard();
    break;
  case 0xA0:
    Command_A0_Clean();
    break;
  case 0xB0:
    Command_B0_DispenseCard();
    break;
  case 0xC0:
    Command_C0_ControlLED();
    break;
  case 0xC1:
    Command_C1_SetPrintRetry();
    break;
  case 0xD0:
    Command_D0_ControlShutter();
    break;
  case 0xF0:
    Command_F0_GetVersion();
    break;
  default:
    WARN_LOG_FMT(SERIALINTERFACE_CARD, "HandlePacket: Unhandled command {:02x}",
                 GetCurrentCommand());
    SetSError(S::ILLEGAL_COMMAND);
    break;
  }

  if (IsRunningCommand())
    ++m_current_step;
}

void MagneticCardReader::BuildPacket()
{
  INFO_LOG_FMT(
    SERIALINTERFACE_CARD,
    "CARD TX: cmd={:02X} step={} R/P/S={:02X}/{:02X}/{:02X} payload={}",
    m_current_command,
    m_current_step,
    GetPositionValue(),
    u8(m_status.p),
    u8(m_status.s),
    m_command_payload.size());

  // Header and footer add 6 bytes.
  const u8 payload_size = u8(m_command_payload.size() + 6);

  WriteTxByte(START_OF_TEXT);  // Not included in the checksum.

  const auto lead_in = std::to_array<u8>({
      payload_size,
      GetCurrentCommand(),
      GetPositionValue(),
      u8(m_status.p),
      u8(m_status.s),
  });
  WriteTxBytes(lead_in);

  WriteTxBytes(m_command_payload);

  WriteTxByte(END_OF_TEXT);

  // Checksum is XOR of bytes after START_OF_TEXT.
  const u8 packet_checksum = std::accumulate(lead_in.begin(), lead_in.end(), u8{}, std::bit_xor{}) ^
                             std::accumulate(m_command_payload.begin(), m_command_payload.end(),
                                             END_OF_TEXT, std::bit_xor{});
  WriteTxByte(packet_checksum);
}

bool MagneticCardReader::IsRunningCommand() const
{
  return m_current_step > 0;
}

void MagneticCardReader::FinishCommand()
{
  m_current_step = 0;

  if (m_status.s != S::ILLEGAL_COMMAND)
    m_status.s = S::NO_JOB;
}

u8 MagneticCardReader::GetCurrentCommand() const
{
  return m_current_command;
}

bool MagneticCardReader::IsCardPresent() const
{
  return m_status.r != R::NO_CARD;
}

bool MagneticCardReader::IsCardLoaded() const
{
  return m_status.r != R::NO_CARD && m_status.r != R::ENTRY_SLOT;
}

void MagneticCardReader::MoveCard(R new_position)
{
  if (m_status.r == new_position)
    return;

  static constexpr const char* position_descriptions[] = {
      "NO_CARD", "READ_WRITE_HEAD", "THERMAL_HEAD", "DISPENSER_THERMAL", "ENTRY_SLOT",
  };

  INFO_LOG_FMT(SERIALINTERFACE_CARD, "MoveCard: {}",
               position_descriptions[std::size_t(new_position)]);

  m_status.r = new_position;
  m_time_since_machine_moved_card = {};
}

void MagneticCardReader::EjectCard()
{
  if (IsCardLoaded())
  {
    NOTICE_LOG_FMT(SERIALINTERFACE_CARD, "Ejecting card.");

    if (!m_card_backend->IsPhysical())
    {
      BackendResponse response;
      m_card_backend->Eject(&response);
    }
    ClearCardInMemory();
    MoveCard(R::ENTRY_SLOT);

    Core::DisplayMessage("Ejected Magnetic Card", 4000);
  }
}

void MagneticCardReader::DispenseCard()
{
  // TODO: Think about how multiple card management UX should work.
  // Since this is a new card, we maybe shouldn't be overwriting existing files.

  if (IsCardLoaded())
  {
    SetSError(S::ILLEGAL_COMMAND);
    return;
  }

  if (m_card_settings->report_dispenser_empty)
  {
    m_status.s = S::DISPENSER_EMPTY;
    return;
  }

  NOTICE_LOG_FMT(SERIALINTERFACE_CARD, "Dispensing a new card.");
  Core::DisplayMessage("Created Magnetic Card", 4000);

  // TODO: This behavior doesn't seem to match protocol dumps.
  MoveCard(R::DISPENSER_THERMAL);
}

bool MagneticCardReader::IsReadyForCard()
{
  return !IsCardPresent();
}

void MagneticCardReader::DoState(PointerWrap& p)
{
  SerialDevice::DoState(p);

  // Outgoing packet.
  p.Do(m_status);
  p.Do(m_current_command);
  p.Do(m_command_payload);

  // Command state.
  p.Do(m_current_packet);
  p.Do(m_current_step);

  // The card data in memory.
  for (auto& track : m_card_data)
    p.Do(track);

  p.Do(m_time_since_machine_moved_card);
  p.Do(m_time_since_person_moved_card);
  p.Do(m_backend_track_cursor);
  p.Do(m_backend_command_prepared);
  p.Do(m_backend_result_pending);
  p.Do(m_async_print_completion_armed);
  p.Do(m_backend_verifying_write);
  p.Do(m_waiting_message_shown);
  p.Do(m_waiting_for_physical_blank_card);
  p.Do(m_physical_new_card);
  p.Do(m_physical_dispenser_warning_shown);
}

}  // namespace MagCard
