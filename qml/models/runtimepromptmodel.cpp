// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#include <qml/models/runtimepromptmodel.h>
#include <node/interface_ui.h>

#include <bit>
#include <utility>

namespace {
bool AllowedButton(uint32_t button, uint32_t buttons)
{
    return std::has_single_bit(button) && (button & buttons) == button;
}
} // namespace

RuntimePromptAnswer::RuntimePromptAnswer(uint32_t buttons) : m_buttons(buttons) {}

bool RuntimePromptAnswer::answer(uint32_t button)
{
    if (!AllowedButton(button, m_buttons)) return false;
    {
        std::lock_guard lock{m_mutex};
        if (m_button) return false;
        m_button = button;
        m_answered = true;
    }
    m_cv.notify_all();
    return true;
}

void RuntimePromptAnswer::cancel()
{
    {
        std::lock_guard lock{m_mutex};
        if (m_button) return;
        m_button = CClientUIInterface::BTN_CANCEL;
        m_answered = false;
    }
    m_cv.notify_all();
}

bool RuntimePromptAnswer::waitAffirmative()
{
    std::unique_lock lock{m_mutex};
    m_cv.wait(lock, [this] { return m_button.has_value(); });
    return m_answered && *m_button == CClientUIInterface::BTN_OK;
}

RuntimePromptModel::RuntimePromptModel(uint64_t id, uint32_t style, uint32_t buttons, bool question,
                                       QString message, StartupDiagnosticsModel* diagnostics,
                                       Callbacks callbacks, QObject* parent)
    : QObject(parent),
      m_id(id),
      m_style(style),
      m_buttons(buttons),
      m_question(question),
      m_message(std::move(message)),
      m_diagnostics(diagnostics),
      m_callbacks(std::move(callbacks))
{
}

QString RuntimePromptModel::title() const
{
    return (m_style & CClientUIInterface::ICON_ERROR)     ? tr("Error")
         : (m_style & CClientUIInterface::ICON_WARNING)   ? tr("Warning")
                                                          : tr("Information");
}

QString RuntimePromptModel::icon() const
{
    return (m_style & CClientUIInterface::ICON_ERROR)     ? QStringLiteral("image://images/error")
         : (m_style & CClientUIInterface::ICON_WARNING)   ? QStringLiteral("image://images/alert-filled")
                                                          : QStringLiteral("image://images/info-filled");
}

bool RuntimePromptModel::question() const
{
    return m_question || (m_buttons && (m_buttons & (m_buttons - 1)));
}

bool RuntimePromptModel::presented()
{
    if (m_completed) return false;
    m_presented = true;
    return m_callbacks.on_presented ? m_callbacks.on_presented(m_id) : true;
}

bool RuntimePromptModel::answer(unsigned int button)
{
    if (m_completed || !m_presented || !AllowedButton(button, m_buttons)) return false;
    if (!m_callbacks.on_answer || !m_callbacks.on_answer(m_id, button)) return false;
    m_completed = true;
    return true;
}

bool RuntimePromptModel::dismiss()
{
    if (m_completed) return false;
    if (!m_callbacks.on_dismiss || !m_callbacks.on_dismiss(m_id)) return false;
    m_completed = true;
    return true;
}

bool RuntimePromptModel::unavailable()
{
    return dismiss();
}
