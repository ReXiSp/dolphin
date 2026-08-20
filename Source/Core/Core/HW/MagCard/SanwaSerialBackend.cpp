// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/HW/MagCard/SanwaSerialBackend.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "Common/Logging/Log.h"
#include "Common/StringUtil.h"
#include "Core/Core.h"
#include "Core/HW/MagCard/SanwaCardProtocol.h"

namespace MagCard
{
namespace
{
enum class Operation
{
  Initialize,
  Status,
  Version,
  Capture,
  Read,
  Write,
  Eject,
  Clean,
  Cancel,
  PrintSettings,
  RegisterFont,
  PrintImage,
  PrintLine,
  Erase,
  PrintBarcode,
};

struct PendingRequest
{
  Operation operation;
  std::vector<u8> payload;
  std::vector<std::vector<u8>> chunks;
};

bool IsSameRequest(const PendingRequest& lhs, const PendingRequest& rhs)
{
  return lhs.operation == rhs.operation && lhs.payload == rhs.payload && lhs.chunks == rhs.chunks;
}

struct CompletedRequest
{
  PendingRequest request;
  BackendResult result = BackendResult::Error;
  BackendResponse response;
};

bool InRange(u8 value, u8 minimum, u8 maximum)
{
  return value >= minimum && value <= maximum;
}

bool IsDocumentedFontNumber(u8 value)
{
  return InRange(value, 0x01, 0x2f) || InRange(value, 0x3a, 0xff);
}

bool IsSupportedCardType(u8 value)
{
  return InRange(value, 0x30, 0x34) || InRange(value, 0x37, 0x38);
}
}  // namespace

class SanwaSerialBackend::Impl
{
public:
  Impl(std::string serial_port, u32 baud_rate, u32 timeout_ms)
      : m_serial_port(std::move(serial_port)), m_baud_rate(baud_rate), m_timeout_ms(timeout_ms),
        m_worker([this](std::stop_token stop_token) { WorkerLoop(stop_token); })
  {
  }

  ~Impl()
  {
    m_worker.request_stop();
    m_request_ready.notify_all();
  }

  BackendResult Execute(Operation operation, std::span<const u8> payload,
                        BackendResponse* response)
  {
    return Execute(PendingRequest{operation, {payload.begin(), payload.end()}, {}}, response);
  }

  BackendResult ExecutePrintImage(BackendResponse* response)
  {
    std::unique_lock lock(m_mutex);
    if (m_completed && m_completed->request.operation == Operation::PrintImage)
      return TakeCompleted(response);
    if (m_active_request)
      return BackendResult::Pending;
    if (m_staged_image_chunks.empty() ||
        m_staged_image_chunks.size() != m_staged_image_chunk_count)
    {
      response->result = s32(SanwaProtocolError::InvalidRequest);
      ERROR_LOG_FMT(SERIALINTERFACE_CARD,
                    "SANWA: PrintImage ENQ received before all chunks were staged ({}/{})",
                    m_staged_image_chunks.size(), m_staged_image_chunk_count);
      return BackendResult::Error;
    }

    PendingRequest request{Operation::PrintImage, {}, std::move(m_staged_image_chunks)};
    m_staged_image_chunk_count = 0;
    QueueRequest(request);
    return BackendResult::Pending;
  }

  bool StagePrintImageChunk(std::span<const u8> payload)
  {
    if (payload.size() < SANWA_PRINT_IMAGE_HEADER_SIZE || payload.size() > SANWA_MAX_PAYLOAD_SIZE)
    {
      ERROR_LOG_FMT(SERIALINTERFACE_CARD, "SANWA: Invalid PrintImage chunk size {}",
                    payload.size());
      return false;
    }

    const u8 index = payload[10];
    const u8 count = payload[11];
    if (index == 0 || count == 0 || index > count)
    {
      ERROR_LOG_FMT(SERIALINTERFACE_CARD, "SANWA: Invalid PrintImage chunk index {}/{}", index,
                    count);
      return false;
    }

    std::lock_guard lock(m_mutex);
    if (index == 1)
    {
      m_staged_image_chunks.clear();
      m_staged_image_chunk_count = count;
    }
    if (count != m_staged_image_chunk_count || index != m_staged_image_chunks.size() + 1)
    {
      ERROR_LOG_FMT(SERIALINTERFACE_CARD,
                    "SANWA: Out-of-sequence PrintImage chunk {}/{}; expected {}/{}", index, count,
                    m_staged_image_chunks.size() + 1, m_staged_image_chunk_count);
      m_staged_image_chunks.clear();
      m_staged_image_chunk_count = 0;
      return false;
    }

    m_staged_image_chunks.emplace_back(payload.begin(), payload.end());
    DEBUG_LOG_FMT(SERIALINTERFACE_CARD, "SANWA: Staged PrintImage chunk {}/{} ({} bytes)", index,
                  count, payload.size() - SANWA_PRINT_IMAGE_HEADER_SIZE);
    return true;
  }

  void RequestCancel()
  {
    std::lock_guard lock(m_mutex);
    m_staged_image_chunks.clear();
    m_staged_image_chunk_count = 0;
    if (m_active_request)
    {
      m_cancel_after_active_request = true;
      return;
    }
    QueueRequest(PendingRequest{Operation::Cancel, {}, {}});
  }

  void SetAutoResumeOnCapture(bool enabled)
  {
    std::lock_guard lock(m_mutex);
    m_auto_resume_on_capture = enabled;
  }

private:
  BackendResult Execute(PendingRequest requested, BackendResponse* response)
  {
    std::unique_lock lock(m_mutex);
    if (m_completed && IsSameRequest(m_completed->request, requested))
      return TakeCompleted(response);
    if (m_active_request)
    {
      if (m_pending_response)
        *response = *m_pending_response;
      return BackendResult::Pending;
    }

    QueueRequest(requested);
    if (requested.operation == Operation::RegisterFont)
    {
      constexpr auto immediate_completion_timeout = std::chrono::milliseconds{500};
      m_request_complete.wait_for(lock, immediate_completion_timeout, [this, &requested] {
        return m_completed && IsSameRequest(m_completed->request, requested);
      });
      if (m_completed && IsSameRequest(m_completed->request, requested))
        return TakeCompleted(response);
    }
    return BackendResult::Pending;
  }

  BackendResult TakeCompleted(BackendResponse* response)
  {
    *response = std::move(m_completed->response);
    const BackendResult result = m_completed->result;
    m_completed.reset();
    return result;
  }

  void QueueRequest(const PendingRequest& request)
  {
    m_pending_response.reset();
    m_active_request = request;
    m_queued_request = request;
    m_request_ready.notify_one();
  }

  void WorkerLoop(std::stop_token stop_token)
  {
    while (!stop_token.stop_requested())
    {
      PendingRequest request;
      {
        std::unique_lock lock(m_mutex);
        m_request_ready.wait(lock, stop_token,
                             [this] { return static_cast<bool>(m_queued_request); });
        if (stop_token.stop_requested())
          break;
        request = std::move(*m_queued_request);
        m_queued_request.reset();
      }

      BackendResponse response;
      BackendResult result = Transact(request, &response);
      if (result == BackendResult::Pending)
      {
        std::lock_guard lock(m_mutex);
        m_pending_response = response;
      }
      if ((request.operation == Operation::Capture || request.operation == Operation::Clean) &&
          result == BackendResult::Pending)
      {
        INFO_LOG_FMT(SERIALINTERFACE_CARD, "SANWA: Polling command {:02X} on the backend worker",
                     request.operation == Operation::Capture ? 0x33 : 0xa0);
        while (result == BackendResult::Pending && !stop_token.stop_requested())
        {
          bool cancel_requested;
          {
            std::lock_guard lock(m_mutex);
            cancel_requested = m_cancel_after_active_request;
          }
          if (cancel_requested)
            break;
          std::this_thread::sleep_for(std::chrono::milliseconds{100});
          response = {};
          result = Transact(request, &response);
          if (result == BackendResult::Pending)
          {
            std::lock_guard lock(m_mutex);
            m_pending_response = response;
          }
        }
      }
      if (stop_token.stop_requested())
        break;

      const bool capture_request = request.operation == Operation::Capture;
      bool cancel_after_request;
      {
        std::lock_guard lock(m_mutex);
        cancel_after_request = std::exchange(m_cancel_after_active_request, false);
      }
      if (cancel_after_request && request.operation != Operation::Cancel)
      {
        BackendResponse cancel_response;
        Transact(PendingRequest{Operation::Cancel, {}, {}}, &cancel_response);
      }

      bool resume_after_capture = false;
      {
        std::lock_guard lock(m_mutex);
        if (capture_request && !cancel_after_request)
        {
          resume_after_capture =
              std::exchange(m_auto_resume_on_capture, false) && result == BackendResult::Success;
        }
        m_completed = CompletedRequest{request, result, std::move(response)};
        m_pending_response.reset();
        m_active_request.reset();
      }
      m_request_complete.notify_all();

      if (resume_after_capture)
      {
        INFO_LOG_FMT(SERIALINTERFACE_CARD, "SANWA: Blank card captured; resuming emulation");
        Core::QueueHostJob([](Core::System& system) {
          if (Core::GetState(system) == Core::State::Paused)
            Core::SetState(system, Core::State::Running);
        });
      }
    }

    ShutdownDevice();
  }

  BackendResult Transact(const PendingRequest& request, BackendResponse* response)
  {
    switch (request.operation)
    {
    case Operation::Initialize:
      return InitializeDevice(response);
    case Operation::Status:
      return RunCommand(0x20, {}, response);
    case Operation::Version:
      return RunCommand(0xf0, {}, response);
    case Operation::Capture:
      return CaptureCard(response);
    case Operation::Read:
      return ReadTrack(request.payload, response);
    case Operation::Write:
      return WriteTrack(request.payload, response);
    case Operation::Eject:
      m_capture_pending = false;
      m_cleaning_pending = false;
      return RunCommand(0x80, {}, response);
    case Operation::Clean:
      return CleanReader(response);
    case Operation::Cancel:
      m_capture_pending = false;
      m_cleaning_pending = false;
      return RunCommand(0x40, {}, response);
    case Operation::PrintSettings:
      return SetPrint(request.payload, response);
    case Operation::RegisterFont:
      return RegisterFont(request.payload, response);
    case Operation::PrintImage:
      return RunChunkedCommand(0x7b, request.chunks, response);
    case Operation::PrintLine:
      return PrintLine(request.payload, response);
    case Operation::Erase:
      INFO_LOG_FMT(SERIALINTERFACE_CARD,
                   "SANWA: Physical erase is not supported; command skipped");
      return RunCommand(0x20, {}, response);
    case Operation::PrintBarcode:
      return RunCommand(0x7e, request.payload, response, 120000);
    }
    response->result = s32(SanwaProtocolError::InvalidRequest);
    return BackendResult::Error;
  }

  BackendResult InitializeDevice(BackendResponse* response)
  {
    m_protocol.Close();
    m_capture_pending = false;
    m_cleaning_pending = false;
    m_physical_font_numbers.clear();
    m_allocated_physical_font_numbers.clear();
    if (!m_protocol.Open(m_serial_port, m_baud_rate, m_timeout_ms))
    {
      ERROR_LOG_FMT(SERIALINTERFACE_CARD, "SANWA: Unable to open serial port {}: {}",
                    m_serial_port, m_protocol.GetLastErrorMessage());
      response->result = s32(m_protocol.GetLastError());
      return BackendResult::Error;
    }

    INFO_LOG_FMT(SERIALINTERFACE_CARD, "SANWA: Serial port {} opened at {} baud (8E1)",
                 m_serial_port, m_baud_rate);
    BackendResult result = RunCommand(0x10, std::array<u8, 1>{0x30}, response);
    if (result != BackendResult::Success || response->p != 0x30 || response->s != 0x30)
    {
      m_protocol.Close();
      return result;
    }
    return RunCommand(0xc1, std::array<u8, 1>{0x03}, response);
  }

  BackendResult CaptureCard(BackendResponse* response)
  {
    if (!m_capture_pending)
    {
      constexpr std::array<u8, 3> payload{0x32, 0x31, 0x30};
      const SanwaProtocolError error = m_protocol.SendCommandOnly(0x33, payload);
      if (error != SanwaProtocolError::None)
        return ProtocolError(error, response);
      m_capture_pending = true;
    }

    SanwaProtocolResult result = m_protocol.Enquire(0x33);
    if (!result.Succeeded())
    {
      m_capture_pending = false;
      return ProtocolError(result.error, response);
    }
    CopyResponse(result, response);
    if (result.response.s == 0x33 || result.response.s == 0x34)
      return BackendResult::Pending;
    m_capture_pending = false;
    return BackendResult::Success;
  }

  BackendResult CleanReader(BackendResponse* response)
  {
    if (!m_cleaning_pending)
    {
      const SanwaProtocolError error = m_protocol.SendCommandOnly(0xa0);
      if (error != SanwaProtocolError::None)
        return ProtocolError(error, response);
      m_cleaning_pending = true;
    }

    SanwaProtocolResult result = m_protocol.Enquire(0xa0);
    if (!result.Succeeded())
    {
      m_cleaning_pending = false;
      return ProtocolError(result.error, response);
    }
    CopyResponse(result, response);
    if (result.response.s == 0x33 || result.response.s == 0x34)
      return BackendResult::Pending;
    m_cleaning_pending = false;
    return BackendResult::Success;
  }

  BackendResult ReadTrack(std::span<const u8> payload, BackendResponse* response)
  {
    if (payload.size() != 1 || payload[0] >= CARD_TRACK_COUNT)
      return InvalidRequest(response);
    const std::array<u8, 3> wire_payload{0x30, 0x31, static_cast<u8>(0x30 + payload[0])};
    return RunCommand(0x33, wire_payload, response);
  }

  BackendResult WriteTrack(std::span<const u8> payload, BackendResponse* response)
  {
    if (payload.size() != CARD_TRACK_SIZE + 1 || payload[0] >= CARD_TRACK_COUNT)
      return InvalidRequest(response);
    std::vector<u8> wire_payload{0x30, 0x31, static_cast<u8>(0x30 + payload[0])};
    wire_payload.insert(wire_payload.end(), payload.begin() + 1, payload.end());
    return RunCommand(0x53, wire_payload, response);
  }

  BackendResult SetPrint(std::span<const u8> payload, BackendResponse* response)
  {
    if ((payload.size() != 3 && payload.size() != 4) || !IsSupportedCardType(payload[0]) ||
        !InRange(payload[1], 0x30, 0x31) ||
        (payload.size() == 4 && !InRange(payload[2], 0x30, 0x31)) ||
        !InRange(payload.back(), 0x30, 0x34))
    {
      ERROR_LOG_FMT(SERIALINTERFACE_CARD, "SANWA: Unsupported print setting payload:{}",
                    HexDump(payload));
      return InvalidRequest(response);
    }

    std::vector<u8> wire_payload;
    if (payload.size() == 3)
      wire_payload = {payload[0], payload[1], payload[2], 0x30, 0x30};
    else
      wire_payload = {payload[0], payload[1], payload[3], 0x30, 0x30, payload[2]};
    return RunCommand(0x78, wire_payload, response);
  }

  BackendResult RegisterFont(std::span<const u8> payload, BackendResponse* response)
  {
    if (payload.size() != 73 || payload[0] == 0)
      return InvalidRequest(response);

    const u8 logical_number = payload[0];
    u8 physical_number = 0;
    bool newly_allocated = false;
    if (!GetPhysicalFontNumber(logical_number, &physical_number, &newly_allocated))
    {
      ERROR_LOG_FMT(SERIALINTERFACE_CARD, "SANWA: No physical font slots remain for font {:02X}",
                    logical_number);
      return InvalidRequest(response);
    }

    std::vector<u8> wire_payload(payload.begin(), payload.end());
    wire_payload[0] = physical_number;
    if (logical_number != physical_number)
    {
      INFO_LOG_FMT(SERIALINTERFACE_CARD, "SANWA: Remapping game font {:02X} to slot {:02X}",
                   logical_number, physical_number);
    }

    const auto started = std::chrono::steady_clock::now();
    const BackendResult result = RunCommand(0x7a, wire_payload, response);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started);
    INFO_LOG_FMT(SERIALINTERFACE_CARD,
                 "SANWA: RegisterFont {:02X}->{:02X} completed after {} ms", logical_number,
                 physical_number, elapsed.count());
    if (newly_allocated &&
        (result != BackendResult::Success || response->p != 0x30 || response->s == 0x32))
    {
      m_physical_font_numbers.erase(logical_number);
      m_allocated_physical_font_numbers.erase(physical_number);
    }
    return result;
  }

  BackendResult PrintLine(std::span<const u8> payload, BackendResponse* response)
  {
    if (payload.size() < 3 || payload.size() > SANWA_MAX_PAYLOAD_SIZE ||
        !InRange(payload[0], 0x30, 0x31) || !InRange(payload[1], 0x30, 0x31))
    {
      return InvalidRequest(response);
    }
    std::vector<u8> wire_payload(payload.begin(), payload.end());
    RewriteFontReferences(wire_payload);
    return RunCommand(0x7c, wire_payload, response, 120000);
  }

  bool GetPhysicalFontNumber(u8 logical_number, u8* physical_number, bool* newly_allocated)
  {
    const auto existing = m_physical_font_numbers.find(logical_number);
    if (existing != m_physical_font_numbers.end())
    {
      *physical_number = existing->second;
      *newly_allocated = false;
      return true;
    }

    if (IsDocumentedFontNumber(logical_number) &&
        !m_allocated_physical_font_numbers.contains(logical_number))
    {
      *physical_number = logical_number;
    }
    else
    {
      *physical_number = 0;
      for (int candidate = 0xff; candidate >= 1; --candidate)
      {
        const u8 value = static_cast<u8>(candidate);
        if (IsDocumentedFontNumber(value) && !m_allocated_physical_font_numbers.contains(value))
        {
          *physical_number = value;
          break;
        }
      }
      if (*physical_number == 0)
        return false;
    }

    m_physical_font_numbers.emplace(logical_number, *physical_number);
    m_allocated_physical_font_numbers.emplace(*physical_number);
    *newly_allocated = true;
    return true;
  }

  void RewriteFontReferences(std::span<u8> text)
  {
    for (std::size_t index = 3; index + 2 < text.size(); ++index)
    {
      if (text[index] != 0x1b || text[index + 1] != 0x67)
        continue;
      const u8 logical_number = text[index + 2];
      const auto mapping = m_physical_font_numbers.find(logical_number);
      if (mapping == m_physical_font_numbers.end())
      {
        WARN_LOG_FMT(SERIALINTERFACE_CARD,
                     "SANWA: PrintLine references unregistered font {:02X}", logical_number);
      }
      else
      {
        text[index + 2] = mapping->second;
      }
      index += 2;
    }
  }

  BackendResult RunCommand(u8 command, std::span<const u8> payload, BackendResponse* response,
                           u32 operation_timeout_ms = 0)
  {
    SanwaProtocolResult result =
        m_protocol.SendCommand(command, payload, false, operation_timeout_ms);
    if (!result.Succeeded())
      return ProtocolError(result.error, response);
    CopyResponse(result, response);
    return BackendResult::Success;
  }

  BackendResult RunChunkedCommand(u8 command, std::span<const std::vector<u8>> chunks,
                                  BackendResponse* response)
  {
    SanwaProtocolResult result = m_protocol.SendCommandChunks(command, chunks, 120000);
    if (!result.Succeeded())
      return ProtocolError(result.error, response);
    CopyResponse(result, response);
    return BackendResult::Success;
  }

  void CopyResponse(const SanwaProtocolResult& result, BackendResponse* response)
  {
    response->result = 0;
    response->has_status = true;
    response->r = result.response.r;
    response->p = result.response.p;
    response->s = result.response.s;
    response->payload = result.response.payload;
  }

  BackendResult ProtocolError(SanwaProtocolError error, BackendResponse* response)
  {
    response->result = s32(error);
    ERROR_LOG_FMT(SERIALINTERFACE_CARD, "SANWA: Communication failed: {}",
                  m_protocol.GetLastErrorMessage());
    return BackendResult::Error;
  }

  BackendResult InvalidRequest(BackendResponse* response)
  {
    response->result = s32(SanwaProtocolError::InvalidRequest);
    return BackendResult::Error;
  }

  void ShutdownDevice()
  {
    if (!m_protocol.IsOpen())
      return;
    if (m_capture_pending || m_cleaning_pending)
    {
      m_protocol.SendCommand(0x40);
      m_capture_pending = false;
      m_cleaning_pending = false;
    }

    const SanwaProtocolResult status = m_protocol.SendCommand(0x20);
    if (status.Succeeded() && status.response.p == 0x30 && status.response.r != 0x30 &&
        status.response.r != 0x34)
    {
      INFO_LOG_FMT(SERIALINTERFACE_CARD, "SANWA: Card retained at shutdown; ejecting");
      m_protocol.SendCommand(0x80);
    }
    m_protocol.Close();
  }

  const std::string m_serial_port;
  const u32 m_baud_rate;
  const u32 m_timeout_ms;
  SanwaCardProtocol m_protocol;
  bool m_capture_pending = false;
  bool m_cleaning_pending = false;
  std::unordered_map<u8, u8> m_physical_font_numbers;
  std::unordered_set<u8> m_allocated_physical_font_numbers;

  std::mutex m_mutex;
  std::condition_variable_any m_request_ready;
  std::condition_variable_any m_request_complete;
  std::optional<PendingRequest> m_queued_request;
  std::optional<PendingRequest> m_active_request;
  std::optional<CompletedRequest> m_completed;
  std::optional<BackendResponse> m_pending_response;
  std::vector<std::vector<u8>> m_staged_image_chunks;
  std::size_t m_staged_image_chunk_count = 0;
  bool m_cancel_after_active_request = false;
  bool m_auto_resume_on_capture = false;
  std::jthread m_worker;
};

SanwaSerialBackend::SanwaSerialBackend(std::string serial_port, u32 baud_rate, u32 timeout_ms,
                                       bool allow_write, bool allow_print)
    : m_impl(std::make_unique<Impl>(std::move(serial_port), baud_rate, timeout_ms)),
      m_allow_write(allow_write), m_allow_print(allow_print)
{
}

SanwaSerialBackend::~SanwaSerialBackend() = default;

bool SanwaSerialBackend::IsPhysical() const
{
  return true;
}

bool SanwaSerialBackend::IsWriteEnabled() const
{
  return m_allow_write;
}

bool SanwaSerialBackend::IsPrintEnabled() const
{
  return m_allow_print;
}

bool SanwaSerialBackend::SupportsPhysicalDispenser() const
{
  return false;
}

BackendResult SanwaSerialBackend::Initialize(BackendResponse* response)
{
  return m_impl->Execute(Operation::Initialize, {}, response);
}

BackendResult SanwaSerialBackend::GetStatus(BackendResponse* response)
{
  return m_impl->Execute(Operation::Status, {}, response);
}

BackendResult SanwaSerialBackend::GetVersion(BackendResponse* response)
{
  return m_impl->Execute(Operation::Version, {}, response);
}

void SanwaSerialBackend::SetAutoResumeOnCapture(bool enabled)
{
  m_impl->SetAutoResumeOnCapture(enabled);
}

BackendResult SanwaSerialBackend::Capture(BackendResponse* response)
{
  return m_impl->Execute(Operation::Capture, {}, response);
}

BackendResult SanwaSerialBackend::ReadTrack(std::size_t track, BackendResponse* response)
{
  if (track >= CARD_TRACK_COUNT)
    return BackendResult::Error;
  const u8 index = static_cast<u8>(track);
  return m_impl->Execute(Operation::Read, std::span(&index, 1), response);
}

void SanwaSerialBackend::BeginWrite()
{
}

BackendResult SanwaSerialBackend::WriteTrack(std::size_t track, std::span<const u8> data,
                                             BackendResponse* response)
{
  if (track >= CARD_TRACK_COUNT || data.size() != CARD_TRACK_SIZE)
    return BackendResult::Error;
  std::vector<u8> payload;
  payload.reserve(data.size() + 1);
  payload.push_back(static_cast<u8>(track));
  payload.insert(payload.end(), data.begin(), data.end());
  return m_impl->Execute(Operation::Write, payload, response);
}

BackendResult SanwaSerialBackend::Eject(BackendResponse* response)
{
  return m_impl->Execute(Operation::Eject, {}, response);
}

BackendResult SanwaSerialBackend::Clean(BackendResponse* response)
{
  return m_impl->Execute(Operation::Clean, {}, response);
}

bool SanwaSerialBackend::StagePrintCommand(PrintCommand command, std::span<const u8> payload)
{
  return command != PrintCommand::Image || m_impl->StagePrintImageChunk(payload);
}

BackendResult SanwaSerialBackend::ExecutePrintCommand(PrintCommand command,
                                                       std::span<const u8> payload,
                                                       BackendResponse* response)
{
  switch (command)
  {
  case PrintCommand::Settings:
    return m_impl->Execute(Operation::PrintSettings, payload, response);
  case PrintCommand::RegisterFont:
    return m_impl->Execute(Operation::RegisterFont, payload, response);
  case PrintCommand::Image:
    return m_impl->ExecutePrintImage(response);
  case PrintCommand::Line:
    return m_impl->Execute(Operation::PrintLine, payload, response);
  case PrintCommand::Erase:
    return m_impl->Execute(Operation::Erase, payload, response);
  case PrintCommand::Barcode:
    return m_impl->Execute(Operation::PrintBarcode, payload, response);
  }
  return BackendResult::Error;
}

void SanwaSerialBackend::Cancel()
{
  m_impl->RequestCancel();
}

}  // namespace MagCard
