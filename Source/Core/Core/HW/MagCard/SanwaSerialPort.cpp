// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/HW/MagCard/SanwaSerialPort.h"

#include <algorithm>
#include <chrono>
#include <cerrno>
#include <cstring>
#include <string_view>

#include <fmt/format.h>

#ifdef _WIN32
#include <windows.h>

#include "Common/StringUtil.h"
#else
#include <fcntl.h>
#include <poll.h>
#include <termios.h>
#include <unistd.h>
#endif

namespace MagCard
{

class SanwaSerialPort::Impl
{
public:
  ~Impl() { Close(); }

  bool Open(const std::string& device, u32 baud_rate, u32 timeout_ms)
  {
    Close();
    m_timeout_ms = std::max(timeout_ms, 1u);

#ifdef _WIN32
    std::string device_path = device;
    if (device_path.size() >= 3 &&
        (device_path[0] == 'C' || device_path[0] == 'c') &&
        (device_path[1] == 'O' || device_path[1] == 'o') &&
        (device_path[2] == 'M' || device_path[2] == 'm') &&
        !device_path.starts_with("\\\\.\\"))
    {
      device_path.insert(0, "\\\\.\\");
    }

    m_handle = CreateFileW(UTF8ToWString(device_path).c_str(), GENERIC_READ | GENERIC_WRITE, 0,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (m_handle == INVALID_HANDLE_VALUE)
      return SetSystemError(SerialPortError::OpenFailed, "CreateFile");

    DCB state{};
    state.DCBlength = sizeof(state);
    if (!GetCommState(m_handle, &state))
      return SetSystemErrorAndClose(SerialPortError::ConfigurationFailed, "GetCommState");

    state.BaudRate = baud_rate;
    state.fBinary = TRUE;
    state.fParity = TRUE;
    state.fOutxCtsFlow = FALSE;
    state.fOutxDsrFlow = FALSE;
    state.fDtrControl = DTR_CONTROL_ENABLE;
    state.fDsrSensitivity = FALSE;
    state.fOutX = FALSE;
    state.fInX = FALSE;
    state.fRtsControl = RTS_CONTROL_ENABLE;
    state.ByteSize = 8;
    state.Parity = EVENPARITY;
    state.StopBits = ONESTOPBIT;
    if (!SetCommState(m_handle, &state))
      return SetSystemErrorAndClose(SerialPortError::ConfigurationFailed, "SetCommState");

    COMMTIMEOUTS timeouts{};
    timeouts.ReadIntervalTimeout = m_timeout_ms;
    timeouts.ReadTotalTimeoutConstant = m_timeout_ms;
    timeouts.WriteTotalTimeoutConstant = m_timeout_ms;
    if (!SetCommTimeouts(m_handle, &timeouts))
      return SetSystemErrorAndClose(SerialPortError::ConfigurationFailed, "SetCommTimeouts");

    SetupComm(m_handle, 4096, 4096);
    PurgeComm(m_handle, PURGE_RXABORT | PURGE_RXCLEAR | PURGE_TXABORT | PURGE_TXCLEAR);
#else
    const speed_t speed = GetBaudRate(baud_rate);
    if (speed == 0)
    {
      SetError(SerialPortError::UnsupportedBaudRate,
               fmt::format("Unsupported baud rate {}", baud_rate));
      return false;
    }

    m_fd = open(device.c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (m_fd < 0)
      return SetSystemError(SerialPortError::OpenFailed, "open");

    termios state{};
    if (tcgetattr(m_fd, &state) != 0)
      return SetSystemErrorAndClose(SerialPortError::ConfigurationFailed, "tcgetattr");

    cfmakeraw(&state);
    state.c_cflag |= CLOCAL | CREAD | CS8 | PARENB;
    state.c_cflag &= ~(CSTOPB | PARODD | CRTSCTS);
    state.c_iflag |= INPCK;
    state.c_cc[VMIN] = 0;
    state.c_cc[VTIME] = 0;
    if (cfsetispeed(&state, speed) != 0 || cfsetospeed(&state, speed) != 0 ||
        tcsetattr(m_fd, TCSANOW, &state) != 0)
    {
      return SetSystemErrorAndClose(SerialPortError::ConfigurationFailed, "tcsetattr");
    }
    tcflush(m_fd, TCIOFLUSH);
#endif

    SetError(SerialPortError::None, {});
    return true;
  }

  void Close()
  {
#ifdef _WIN32
    if (m_handle != INVALID_HANDLE_VALUE)
    {
      CloseHandle(m_handle);
      m_handle = INVALID_HANDLE_VALUE;
    }
#else
    if (m_fd >= 0)
    {
      close(m_fd);
      m_fd = -1;
    }
#endif
  }

  bool IsOpen() const
  {
#ifdef _WIN32
    return m_handle != INVALID_HANDLE_VALUE;
#else
    return m_fd >= 0;
#endif
  }

  bool WriteAll(std::span<const u8> data)
  {
    std::size_t offset = 0;
    while (offset < data.size())
    {
#ifdef _WIN32
      DWORD transferred = 0;
      if (!WriteFile(m_handle, data.data() + offset, static_cast<DWORD>(data.size() - offset),
                     &transferred, nullptr))
      {
        return SetSystemError(SerialPortError::IoError, "WriteFile");
      }
      if (transferred == 0)
      {
        SetError(SerialPortError::Timeout, "Serial write timed out");
        return false;
      }
#else
      if (!WaitFor(POLLOUT))
        return false;
      const ssize_t transferred = write(m_fd, data.data() + offset, data.size() - offset);
      if (transferred < 0)
      {
        if (errno == EINTR || errno == EAGAIN)
          continue;
        return SetSystemError(SerialPortError::IoError, "write");
      }
      if (transferred == 0)
      {
        SetError(SerialPortError::Timeout, "Serial write timed out");
        return false;
      }
#endif
      offset += static_cast<std::size_t>(transferred);
    }
    return true;
  }

  bool ReadExact(std::span<u8> data)
  {
    std::size_t offset = 0;
    while (offset < data.size())
    {
#ifdef _WIN32
      DWORD transferred = 0;
      if (!ReadFile(m_handle, data.data() + offset, static_cast<DWORD>(data.size() - offset),
                    &transferred, nullptr))
      {
        return SetSystemError(SerialPortError::IoError, "ReadFile");
      }
      if (transferred == 0)
      {
        SetError(SerialPortError::Timeout, "Serial read timed out");
        return false;
      }
#else
      if (!WaitFor(POLLIN))
        return false;
      const ssize_t transferred = read(m_fd, data.data() + offset, data.size() - offset);
      if (transferred < 0)
      {
        if (errno == EINTR || errno == EAGAIN)
          continue;
        return SetSystemError(SerialPortError::IoError, "read");
      }
      if (transferred == 0)
        continue;
#endif
      offset += static_cast<std::size_t>(transferred);
    }
    return true;
  }

  SerialPortError GetLastError() const { return m_last_error; }
  const std::string& GetLastErrorMessage() const { return m_last_error_message; }

private:
#ifndef _WIN32
  static speed_t GetBaudRate(u32 baud_rate)
  {
    switch (baud_rate)
    {
    case 1200:
      return B1200;
    case 2400:
      return B2400;
    case 4800:
      return B4800;
    case 9600:
      return B9600;
    case 19200:
      return B19200;
    case 38400:
      return B38400;
    case 57600:
      return B57600;
    case 115200:
      return B115200;
    default:
      return 0;
    }
  }

  bool WaitFor(short events)
  {
    pollfd descriptor{m_fd, events, 0};
    int result;
    do
    {
      result = poll(&descriptor, 1, static_cast<int>(m_timeout_ms));
    } while (result < 0 && errno == EINTR);

    if (result == 0)
    {
      SetError(SerialPortError::Timeout, "Serial operation timed out");
      return false;
    }
    if (result < 0)
      return SetSystemError(SerialPortError::IoError, "poll");
    if ((descriptor.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0)
    {
      SetError(SerialPortError::IoError,
               fmt::format("Serial poll failed with events 0x{:x}", descriptor.revents));
      return false;
    }
    return true;
  }
#endif

  void SetError(SerialPortError error, std::string message)
  {
    m_last_error = error;
    m_last_error_message = std::move(message);
  }

  bool SetSystemError(SerialPortError error, std::string_view operation)
  {
#ifdef _WIN32
    SetError(error, fmt::format("{} failed with error {}", operation, ::GetLastError()));
#else
    SetError(error, fmt::format("{} failed: {}", operation, std::strerror(errno)));
#endif
    return false;
  }

  bool SetSystemErrorAndClose(SerialPortError error, std::string_view operation)
  {
    SetSystemError(error, operation);
    Close();
    return false;
  }

#ifdef _WIN32
  HANDLE m_handle = INVALID_HANDLE_VALUE;
#else
  int m_fd = -1;
#endif
  u32 m_timeout_ms = 10000;
  SerialPortError m_last_error = SerialPortError::None;
  std::string m_last_error_message;
};

SanwaSerialPort::SanwaSerialPort() : m_impl(std::make_unique<Impl>())
{
}

SanwaSerialPort::~SanwaSerialPort() = default;

bool SanwaSerialPort::Open(const std::string& device, u32 baud_rate, u32 timeout_ms)
{
  return m_impl->Open(device, baud_rate, timeout_ms);
}

void SanwaSerialPort::Close()
{
  m_impl->Close();
}

bool SanwaSerialPort::IsOpen() const
{
  return m_impl->IsOpen();
}

bool SanwaSerialPort::WriteAll(std::span<const u8> data)
{
  return m_impl->WriteAll(data);
}

bool SanwaSerialPort::ReadExact(std::span<u8> data)
{
  return m_impl->ReadExact(data);
}

SerialPortError SanwaSerialPort::GetLastError() const
{
  return m_impl->GetLastError();
}

const std::string& SanwaSerialPort::GetLastErrorMessage() const
{
  return m_impl->GetLastErrorMessage();
}

}  // namespace MagCard
