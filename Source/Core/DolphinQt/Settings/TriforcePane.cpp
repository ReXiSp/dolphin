// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/Settings/TriforcePane.h"

#include <QCheckBox>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QHeaderView>
#include <QLabel>
#include <QPushButton>
#include <QTableWidget>
#include <QVBoxLayout>

#include <fmt/format.h>
#include <fmt/ranges.h>

#include "Common/Logging/Log.h"

#include "Core/Config/MainSettings.h"
#include "Core/Core.h"
#include "Core/HW/DVD/AMMediaboard.h"
#include "Core/System.h"

#include "DolphinQt/Config/ConfigControls/ConfigBool.h"
#include "DolphinQt/Config/ConfigControls/ConfigInteger.h"
#include "DolphinQt/Config/ConfigControls/ConfigText.h"
#include "DolphinQt/Config/Mapping/MappingWindow.h"
#include "DolphinQt/QtUtils/NonDefaultQPushButton.h"
#include "DolphinQt/QtUtils/QtUtils.h"
#include "DolphinQt/Settings.h"

namespace
{

constexpr int COLUMN_EMULATED = 0;
constexpr int COLUMN_REAL = 1;
constexpr int COLUMN_DESCRIPTION = 2;

class IPRedirectionsDialog final : public QDialog
{
public:
  explicit IPRedirectionsDialog(QWidget* parent);

private:
  void LoadConfig();
  void SaveConfig() const;

  void LoadDefault();
  void OnClear();

  QTableWidget* m_ip_redirections_table;
};

}  // namespace

TriforcePane::TriforcePane()
{
  auto* const main_layout = new QVBoxLayout{this};

  auto* const sanwa_group = new QGroupBox{tr("SANWA Physical Card Reader")};
  auto* const sanwa_layout = new QVBoxLayout{sanwa_group};

  m_use_sanwa_serial = new ConfigBool{tr("Use direct serial physical card reader"),
                                      Config::MAIN_TRIFORCE_USE_SANWA_SERIAL};
  m_sanwa_allow_write = new ConfigBool{tr("Allow writing to physical cards"),
                                       Config::MAIN_TRIFORCE_SANWA_ALLOW_WRITE};
  m_sanwa_allow_print = new ConfigBool{tr("Allow printing to physical cards"),
                                       Config::MAIN_TRIFORCE_SANWA_ALLOW_PRINT};
  m_sanwa_serial_port = new ConfigText{Config::MAIN_TRIFORCE_SANWA_SERIAL_PORT};
  m_sanwa_baud_rate =
      new ConfigInteger{1200, 115200, Config::MAIN_TRIFORCE_SANWA_BAUD_RATE, 1200};
  m_sanwa_timeout_ms =
      new ConfigInteger{100, 120000, Config::MAIN_TRIFORCE_SANWA_TIMEOUT_MS, 100};
  m_sanwa_use_physical_dispenser = new ConfigBool{
      tr("Use physical card dispenser"), Config::MAIN_TRIFORCE_SANWA_USE_PHYSICAL_DISPENSER};

  const QString stopped_only_tooltip =
      tr("This setting can only be changed while emulation is stopped.");
  m_use_sanwa_serial->SetDescription(stopped_only_tooltip);
  m_sanwa_allow_write->SetDescription(stopped_only_tooltip);
  m_sanwa_allow_print->SetDescription(stopped_only_tooltip);
  m_sanwa_serial_port->setToolTip(stopped_only_tooltip);
  m_sanwa_baud_rate->SetDescription(stopped_only_tooltip);
  m_sanwa_timeout_ms->SetDescription(stopped_only_tooltip);
  m_sanwa_use_physical_dispenser->SetDescription(stopped_only_tooltip);

  auto* const serial_form = new QFormLayout;
  serial_form->addRow(tr("Serial port:"), m_sanwa_serial_port);
  serial_form->addRow(tr("Baud rate:"), m_sanwa_baud_rate);
  serial_form->addRow(tr("Timeout (ms):"), m_sanwa_timeout_ms);

  auto* const sanwa_description = new QLabel{
      tr("Direct serial communication uses 8 data bits, even parity, and 1 stop bit.<br>"
         "When physical dispenser control is unavailable, insert a blank card manually.<br><br>"
         "SANWA card reader settings cannot be changed while emulation is running.")};
  sanwa_description->setWordWrap(true);

  sanwa_layout->addWidget(m_use_sanwa_serial);
  sanwa_layout->addLayout(serial_form);
  sanwa_layout->addWidget(m_sanwa_allow_write);
  sanwa_layout->addWidget(m_sanwa_allow_print);
  sanwa_layout->addWidget(m_sanwa_use_physical_dispenser);
  sanwa_layout->addWidget(sanwa_description);
  main_layout->addWidget(sanwa_group);

  connect(m_use_sanwa_serial, &QCheckBox::toggled, this, [this] {
    UpdateSanwaSettings(Core::GetState(Core::System::GetInstance()));
  });
  connect(&Settings::Instance(), &Settings::EmulationStateChanged, this,
          &TriforcePane::UpdateSanwaSettings);
  UpdateSanwaSettings(Core::GetState(Core::System::GetInstance()));

  auto* const controllers_group = new QGroupBox{tr("Controllers")};
  main_layout->addWidget(controllers_group);

  auto* const controllers_layout = new QVBoxLayout{controllers_group};

  auto* const configure_controllers_button = new NonDefaultQPushButton{tr("Configure")};
  controllers_layout->addWidget(configure_controllers_button);

  connect(configure_controllers_button, &QPushButton::clicked, this, [this] {
    auto* const window = new MappingWindow(this, MappingWindow::Type::MAPPING_AM_BASEBOARD, 0);
    window->setAttribute(Qt::WA_DeleteOnClose, true);
    window->setWindowModality(Qt::WindowModality::WindowModal);
    window->show();
  });

  auto* const ip_redirection_group = new QGroupBox{tr("IP Address Redirections")};
  main_layout->addWidget(ip_redirection_group);

  auto* const ip_redirection_layout = new QVBoxLayout{ip_redirection_group};

  auto* const configure_ip_redirections_button = new NonDefaultQPushButton{tr("Configure")};
  ip_redirection_layout->addWidget(configure_ip_redirections_button);

  connect(configure_ip_redirections_button, &QPushButton::clicked, this, [this] {
    auto* const ip_redirections = new IPRedirectionsDialog{this};
    ip_redirections->setAttribute(Qt::WA_DeleteOnClose);
    ip_redirections->open();
  });

  main_layout->addStretch(1);
}

void TriforcePane::UpdateSanwaSettings(Core::State state)
{
  const bool emulation_stopped = state == Core::State::Uninitialized;
  const bool serial_enabled = emulation_stopped && m_use_sanwa_serial->isChecked();
  m_use_sanwa_serial->setEnabled(emulation_stopped);
  m_sanwa_serial_port->setEnabled(serial_enabled);
  m_sanwa_baud_rate->setEnabled(serial_enabled);
  m_sanwa_timeout_ms->setEnabled(serial_enabled);
  m_sanwa_allow_write->setEnabled(serial_enabled);
  m_sanwa_allow_print->setEnabled(serial_enabled);
  m_sanwa_use_physical_dispenser->setEnabled(serial_enabled);
}

IPRedirectionsDialog::IPRedirectionsDialog(QWidget* parent) : QDialog{parent}
{
  setWindowTitle(tr("IP Address Redirections"));

  auto* const main_layout = new QVBoxLayout{this};

  auto* const load_default_button = new QPushButton(tr("Default"));
  connect(load_default_button, &QPushButton::clicked, this, &IPRedirectionsDialog::LoadDefault);

  auto* const clear_button = new QPushButton(tr("Clear"));
  connect(clear_button, &QPushButton::clicked, this, &IPRedirectionsDialog::OnClear);

  m_ip_redirections_table = new QTableWidget;
  main_layout->addWidget(m_ip_redirections_table);

  m_ip_redirections_table->setColumnCount(3);
  m_ip_redirections_table->setHorizontalHeaderLabels(
      {tr("Emulated"), tr("Real"), tr("Description")});
  m_ip_redirections_table->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
  m_ip_redirections_table->setSizeAdjustPolicy(QTableWidget::AdjustToContents);

  m_ip_redirections_table->setEditTriggers(QAbstractItemView::DoubleClicked |
                                           QAbstractItemView::EditKeyPressed);

  auto* const button_box = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
  main_layout->addWidget(button_box);

  button_box->addButton(load_default_button, QDialogButtonBox::ActionRole);
  button_box->addButton(clear_button, QDialogButtonBox::ActionRole);

  connect(button_box, &QDialogButtonBox::accepted, this, &IPRedirectionsDialog::accept);
  connect(button_box, &QDialogButtonBox::rejected, this, &IPRedirectionsDialog::reject);

  connect(this, &IPRedirectionsDialog::accepted, this, &IPRedirectionsDialog::SaveConfig);

  connect(m_ip_redirections_table, &QTableWidget::itemChanged, this,
          [this](QTableWidgetItem* item) {
            const int row_count = m_ip_redirections_table->rowCount();
            const bool is_last_row = item->row() == row_count - 1;
            if (is_last_row)
            {
              if (!item->text().isEmpty())
                m_ip_redirections_table->insertRow(row_count);
            }
            else if (item->column() != COLUMN_DESCRIPTION && item->text().isEmpty())
            {
              // Just remove inner rows that have text erased.
              // This UX could be less weird, but it's good enough for now.
              m_ip_redirections_table->removeRow(item->row());
            }
          });

  LoadConfig();

  QtUtils::AdjustSizeWithinScreen(this);
}

void IPRedirectionsDialog::LoadConfig()
{
  m_ip_redirections_table->setRowCount(0);

  // Add the final empty row.
  m_ip_redirections_table->insertRow(0);

  int row = 0;

  const auto ip_redirections_str = Config::Get(Config::MAIN_TRIFORCE_IP_REDIRECTIONS);
  for (auto&& ip_pair : ip_redirections_str | std::views::split(','))
  {
    const auto ip_pair_str = std::string_view{ip_pair};
    const auto parsed = AMMediaboard::ParseIPRedirection(ip_pair_str);
    if (!parsed.has_value())
    {
      ERROR_LOG_FMT(COMMON, "Bad IP redirection string: {}", ip_pair_str);
      continue;
    }

    m_ip_redirections_table->insertRow(row);

    m_ip_redirections_table->setItem(row, COLUMN_EMULATED,
                                     new QTableWidgetItem(QString::fromUtf8(parsed->original)));
    m_ip_redirections_table->setItem(row, COLUMN_REAL,
                                     new QTableWidgetItem(QString::fromUtf8(parsed->replacement)));
    m_ip_redirections_table->setItem(row, COLUMN_DESCRIPTION,
                                     new QTableWidgetItem(QString::fromUtf8(parsed->description)));

    ++row;
  }
}

void IPRedirectionsDialog::SaveConfig() const
{
  // Ignore our empty row.
  const int row_count = m_ip_redirections_table->rowCount() - 1;

  std::vector<std::string> replacements(row_count);
  for (int row = 0; row < row_count; ++row)
  {
    auto* const original_item = m_ip_redirections_table->item(row, COLUMN_EMULATED);
    auto* const replacement_item = m_ip_redirections_table->item(row, COLUMN_REAL);

    // Skip incomplete rows.
    if (original_item == nullptr || replacement_item == nullptr)
      continue;

    replacements[row] = fmt::format("{}={}", StripWhitespace(original_item->text().toStdString()),
                                    replacement_item->text().toStdString());

    auto* const description_item = m_ip_redirections_table->item(row, COLUMN_DESCRIPTION);
    if (description_item == nullptr)
      continue;

    const auto description = description_item->text().toStdString();

    if (!description.empty())
      (replacements[row] += ' ') += description;
  }

  Config::SetBaseOrCurrent(Config::MAIN_TRIFORCE_IP_REDIRECTIONS,
                           fmt::format("{}", fmt::join(replacements, ",")));
}

void IPRedirectionsDialog::LoadDefault()
{
  // This alters the config before "OK" is pressed. Bad UX..

  Config::SetBaseOrCurrent(Config::MAIN_TRIFORCE_IP_REDIRECTIONS, Config::DefaultState{});

  LoadConfig();
}

void IPRedirectionsDialog::OnClear()
{
  m_ip_redirections_table->setRowCount(0);
  // Add the final empty row.
  m_ip_redirections_table->insertRow(0);
}
