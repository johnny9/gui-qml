// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#include <qml/secretinput.h>
#include <support/cleanse.h>
#include <QByteArray>
#include <limits>

namespace secretinput {
Input::Input(QString text, size_t bytes) : m_text(std::move(text)), m_bytes(bytes)
{
    m_text.detach();
}

Input::~Input()
{
    if (!m_text.isEmpty() && m_text.isDetached()) {
        memory_cleanse(m_text.data(), static_cast<size_t>(m_text.size()) * sizeof(QChar));
    }
}

CaptureResult Capture(const QString& text)
{
    // Peak conservative accounting: retained UTF16 plus temporary UTF8 and
    // secure UTF8 allocation. No scan of the original literal is necessary.
    constexpr size_t BYTES_PER_CODE_UNIT{8};
    constexpr size_t OVERHEAD{512};
    const auto units = static_cast<size_t>(text.size());
    if (units > (std::numeric_limits<size_t>::max() - OVERHEAD) / BYTES_PER_CODE_UNIT)
        return {{}, Error::SizeLimit};
    const size_t bytes = OVERHEAD + units * BYTES_PER_CODE_UNIT;
    try {
        return {std::make_shared<const Input>(text, bytes), Error::None, bytes};
    } catch (...) {
        return {{}, Error::Unavailable, bytes};
    }
}

size_t Bytes(const Captured& input) { return input ? input->bytes() : 0; }
SecureString Materialize(const Captured& input)
{
    if (!input) throw Failure{Error::Unavailable};
    return input->materialize();
}
SecureString Input::materialize() const
{
    // Native-only boundary. Manual executors intentionally control this same
    // action in tests without relying on a physical GUI/thread identity check.
    QByteArray utf8;
    try {
        utf8 = m_text.toUtf8();
        SecureString secret;
        try {
            secret.assign(utf8.constData(), utf8.constData() + utf8.size());
        } catch (...) {
            if (!utf8.isEmpty()) memory_cleanse(utf8.data(), static_cast<size_t>(utf8.size()));
            throw;
        }
        if (!utf8.isEmpty()) memory_cleanse(utf8.data(), static_cast<size_t>(utf8.size()));
        return secret;
    } catch (...) {
        throw Failure{Error::Materialization};
    }
}
}
