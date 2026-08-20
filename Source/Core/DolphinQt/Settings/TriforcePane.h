// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <QWidget>

namespace Core
{
enum class State;
}

class ConfigBool;
class ConfigInteger;
class ConfigText;

class TriforcePane final : public QWidget
{
  Q_OBJECT

public:
  TriforcePane();

private:
  void UpdateSanwaSettings(Core::State state);

  ConfigBool* m_use_sanwa_serial = nullptr;
  ConfigBool* m_sanwa_allow_write = nullptr;
  ConfigBool* m_sanwa_allow_print = nullptr;
  ConfigText* m_sanwa_serial_port = nullptr;
  ConfigInteger* m_sanwa_baud_rate = nullptr;
  ConfigInteger* m_sanwa_timeout_ms = nullptr;
  ConfigBool* m_sanwa_use_physical_dispenser = nullptr;
};
