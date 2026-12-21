// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#ifndef BITCOIN_QML_MODELS_RUNTIMEPROMPTMODEL_H
#define BITCOIN_QML_MODELS_RUNTIMEPROMPTMODEL_H

#include <qml/models/startupdiagnosticsmodel.h>

#include <QObject>
#include <QPointer>
#include <QString>

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>

/** Blocking synchronization cell shared between a Core thread awaiting a modal
 * prompt answer and the GUI thread presenting the dialog. */
class RuntimePromptAnswer final
{
public:
    explicit RuntimePromptAnswer(uint32_t buttons);

    uint32_t buttons() const { return m_buttons; }
    bool answer(uint32_t button);
    void cancel();
    bool waitAffirmative();

private:
    const uint32_t m_buttons;
    mutable std::mutex m_mutex;
    std::condition_variable m_cv;
    std::optional<uint32_t> m_button;
    bool m_answered{false};
};

/** Immutable UI/command handle for exactly one prompt. Retaining an
 * old popup cannot answer the next prompt. */
class RuntimePromptModel final : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QString title READ title CONSTANT)
    Q_PROPERTY(QString message READ message CONSTANT)
    Q_PROPERTY(QString icon READ icon CONSTANT)
    Q_PROPERTY(unsigned int buttons READ buttons CONSTANT)
    Q_PROPERTY(bool question READ question CONSTANT)
    Q_PROPERTY(QAbstractItemModel* diagnostics READ diagnostics CONSTANT)

public:
    struct Callbacks {
        std::function<bool(uint64_t)> on_presented;
        std::function<bool(uint64_t, uint32_t)> on_answer;
        std::function<bool(uint64_t)> on_dismiss;
    };

    RuntimePromptModel(uint64_t id, uint32_t style, uint32_t buttons, bool question,
                       QString message, StartupDiagnosticsModel* diagnostics,
                       Callbacks callbacks, QObject* parent = nullptr);

    uint64_t id() const { return m_id; }
    QString title() const;
    QString message() const { return m_message; }
    QString icon() const;
    unsigned int buttons() const { return m_buttons; }
    bool question() const;
    QAbstractItemModel* diagnostics() const { return m_diagnostics; }

    Q_INVOKABLE bool presented();
    Q_INVOKABLE bool answer(unsigned int button);
    Q_INVOKABLE bool dismiss();
    Q_INVOKABLE bool unavailable();

private:
    const uint64_t m_id;
    const uint32_t m_style;
    const uint32_t m_buttons;
    const bool m_question;
    const QString m_message;
    const QPointer<StartupDiagnosticsModel> m_diagnostics;
    const Callbacks m_callbacks;
    bool m_presented{false};
    bool m_completed{false};
};

#endif // BITCOIN_QML_MODELS_RUNTIMEPROMPTMODEL_H
