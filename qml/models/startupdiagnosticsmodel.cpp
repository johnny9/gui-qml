// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#include <qml/models/startupdiagnosticsmodel.h>
#include <qml/executor.h>
#include <qml/guithread.h>

#include <QPointer>
#include <QSet>

#include <cstdlib>
#include <utility>
#include <vector>

bool startupdiagnostics::Collection::append(QString message, bool warning)
{
    if (static_cast<size_t>(message.size()) > MAX_CHARS) return false;
    return append(QStringList{std::move(message)}, warning);
}

bool startupdiagnostics::Collection::append(QStringList messages, bool warning)
{
    if (static_cast<size_t>(messages.size()) > MAX_BATCH_MESSAGES) return false;
    size_t chars{0};
    for (const auto& message : messages) {
        if (static_cast<size_t>(message.size()) > MAX_CHARS - chars) return false;
        chars += static_cast<size_t>(message.size());
    }
    std::lock_guard lock{mutex};
    if (sealed || owned_batches >= MAX_BATCHES
        || static_cast<size_t>(messages.size()) > MAX_MESSAGES - owned_messages
        || chars > MAX_CHARS - owned_chars) {
        return false;
    }
    batches.push_back({warning, std::move(messages), {}});
    owned_chars += chars;
    owned_messages += static_cast<size_t>(batches.back().messages.size());
    ++owned_batches;
    return true;
}

bool startupdiagnostics::Collection::attachEntry(std::shared_ptr<const Collection> previous)
{
    if (!previous) return true;
    if (previous.get() == this || !previous->sealed) return false;
    const auto chars = previous->owned_chars.load();
    const auto messages = previous->owned_messages.load();
    const auto count = previous->owned_batches.load();
    std::lock_guard lock{mutex};
    if (sealed || count >= MAX_BATCHES - owned_batches
        || messages > MAX_MESSAGES - owned_messages
        || chars > MAX_CHARS - owned_chars) {
        return false;
    }
    batches.push_back({false, {}, std::move(previous)});
    owned_chars += chars;
    owned_messages += messages;
    owned_batches += count + 1;
    return true;
}

int startupdiagnostics::FinalExitStatus(int original, bool diagnostic_loss)
{
    return original == EXIT_SUCCESS && diagnostic_loss ? EXIT_FAILURE : original;
}

void startupdiagnostics::Collection::seal() const
{
    std::lock_guard lock{mutex};
    sealed = true;
}

std::shared_ptr<const QString> startupdiagnostics::RetainText(const std::shared_ptr<TextLimit>& size_limit, QString message)
{
    if (!size_limit || static_cast<uint64_t>(message.size()) > TextLimit::MAX_CHARS) return {};
    const auto chars = static_cast<uint64_t>(message.size());
    const auto before = size_limit->used.fetch_add(chars);
    if (before > TextLimit::MAX_CHARS - chars) {
        size_limit->used.fetch_sub(chars);
        return {};
    }
    struct Text {
        QString value;
        std::shared_ptr<TextLimit> size_limit;
        uint64_t chars;
        ~Text() { size_limit->used.fetch_sub(chars); }
    };
    std::shared_ptr<Text> retained{new Text{std::move(message), size_limit, chars}};
    return std::shared_ptr<const QString>{retained, &retained->value};
}

std::shared_ptr<startupdiagnostics::Collection> startupdiagnostics::Create()
{
    return std::make_shared<Collection>();
}

StartupDiagnosticsModel::StartupDiagnosticsModel(guithread::Post post, UiServices& diagnostics, QObject* parent)
    : QAbstractListModel(parent),
      m_utility(diagnostics.callbacks().utility),
      m_task(m_utility ? std::make_unique<execution::AsyncTask>(m_utility, nullptr, guithread::ReliablePost(std::move(post))) : nullptr)
{
    m_input = m_utility ? startupdiagnostics::Create() : nullptr;
    if (!m_input) m_error = tr("Startup diagnostic is unavailable.");
}

StartupDiagnosticsModel::~StartupDiagnosticsModel()
{
    m_closed = true;
    if (m_task) m_task->close();
    m_input.reset();
    m_prepared.reset();
}

int StartupDiagnosticsModel::rowCount(const QModelIndex& parent) const
{
    return parent.isValid() || !m_prepared ? 0 : static_cast<int>(m_prepared->rows.size());
}

QVariant StartupDiagnosticsModel::data(const QModelIndex& index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= rowCount() || role != Qt::UserRole + 1) return {};
    return m_prepared->rows[index.row()];
}

QHash<int, QByteArray> StartupDiagnosticsModel::roleNames() const
{
    return {{Qt::UserRole + 1, "content"}};
}

std::shared_ptr<const MonospaceOutputSnapshot> StartupDiagnosticsModel::monospaceSnapshot() const
{
    auto prepared = m_prepared;
    if (!prepared) return {};
    struct View final : MonospaceOutputSnapshot {
        std::shared_ptr<const Prepared> prepared;
        explicit View(std::shared_ptr<const Prepared> p) : prepared(std::move(p)) {}
        int count() const override { return static_cast<int>(prepared->rows.size()); }
        QVariant field(int row, const QString& role) const override
        {
            if (row < 0 || row >= prepared->rows.size()) return {};
            return role == QLatin1String("content") ? QVariant{prepared->rows[row]} : QVariant{};
        }
    };
    return std::make_shared<View>(std::move(prepared));
}

QString StartupDiagnosticsModel::summary() const { return m_prepared ? m_prepared->summary : QString{}; }
bool StartupDiagnosticsModel::hasWarnings() const { return m_prepared && m_prepared->warnings; }

bool StartupDiagnosticsModel::append(QString message, bool warning)
{
    if (m_closed || busy() || !m_input) return false;
    const bool accepted = m_input->append(std::move(message), warning);
    if (!accepted) m_intake_error = tr("Some diagnostics were too large to keep in full.");
    return accepted;
}

bool StartupDiagnosticsModel::append(QStringList messages, bool warning)
{
    if (m_closed || busy() || !m_input) return false;
    const bool accepted = m_input->append(std::move(messages), warning);
    if (!accepted) m_intake_error = tr("Some diagnostics were too large to keep in full.");
    return accepted;
}

bool StartupDiagnosticsModel::attachEntry(std::shared_ptr<const startupdiagnostics::Collection> previous)
{
    if (m_closed || busy() || !m_input) return false;
    const bool accepted = m_input->attachEntry(std::move(previous));
    if (!accepted) m_intake_error = tr("Some diagnostics were too large to keep in full.");
    return accepted;
}

bool StartupDiagnosticsModel::project(bool success, QString failure, QString warning_heading, QString error_prefix, bool normalize)
{
    if (m_closed || busy() || !m_input || !m_task) return false;
    auto input = m_input;
    const QString intake_error = m_intake_error;
    m_error.clear();

    const QPointer<StartupDiagnosticsModel> self{this};
    const bool started = m_task->replace(
        [input, success, failure = std::move(failure), warning_heading = std::move(warning_heading),
         error_prefix = std::move(error_prefix), normalize, intake_error]() -> std::shared_ptr<const Prepared> {
            auto prepared = std::make_shared<Prepared>();
            QStringList warnings, errors;
            QSet<QString> warning_set, error_set;
            struct Cursor {
                const startupdiagnostics::Collection* collection;
                std::list<startupdiagnostics::Collection::Batch>::const_iterator next;
            };
            input->seal();
            std::vector<Cursor> stack{{input.get(), input->batches.begin()}};
            while (!stack.empty()) {
                auto& cursor = stack.back();
                if (cursor.next == cursor.collection->batches.end()) {
                    stack.pop_back();
                    continue;
                }
                const auto& batch = *cursor.next++;
                if (batch.previous) {
                    batch.previous->seal();
                    stack.push_back({batch.previous.get(), batch.previous->batches.begin()});
                    continue;
                }
                for (const auto& raw : batch.messages) {
                    const auto text = normalize ? raw.trimmed() : raw;
                    auto& seen = batch.warning ? warning_set : error_set;
                    if (text.isEmpty() || seen.contains(text)) continue;
                    seen.insert(text);
                    (batch.warning ? warnings : errors).push_back(text);
                }
            }
            prepared->warnings = !warnings.empty();
            QString text;
            if (success) {
                text = warnings.join(QStringLiteral("\n\n"));
            } else {
                text = errors.empty() ? failure : errors.join(QStringLiteral("\n\n"));
                if (!error_prefix.isEmpty()) {
                    text = error_prefix + (text.isEmpty() ? QString{} : QStringLiteral("\n\n") + text);
                }
                if (!warnings.empty()) {
                    text = warning_heading + QStringLiteral("\n") + warnings.join(QStringLiteral("\n\n"))
                        + QStringLiteral("\n\n") + text;
                }
            }
            prepared->intake_error = intake_error;
            if (!intake_error.isEmpty()) text = intake_error + QStringLiteral("\n\n") + text;
            prepared->summary = text.left(16384);
            if (text.size() > 16384) prepared->summary += QObject::tr("\n[Complete diagnostics are available below.]");
            for (qsizetype offset = 0; offset < text.size(); offset += 1024) {
                prepared->rows.push_back(text.mid(offset, 1024));
            }
            return prepared;
        },
        [this](std::shared_ptr<const Prepared> value) {
            if (m_closed) return;
            const QPointer<StartupDiagnosticsModel> guard{this};
            m_resetting = true;
            m_clear_after_reset = false;
            beginResetModel();
            if (!guard) return;
            if (!m_clear_after_reset && !m_closed) {
                m_prepared = std::move(value);
                m_error = m_prepared ? m_prepared->intake_error : QString{};
            } else {
                m_prepared.reset();
                m_clear_after_reset = false;
            }
            endResetModel();
            if (!guard) return;
            m_resetting = false;
            if (m_clear_after_reset) {
                m_clear_after_reset = false;
                clearRows();
                if (!guard) return;
            }
            Q_EMIT changed();
            if (guard && !m_closed && !busy() && !m_input) Q_EMIT finished();
        },
        [this, input](std::exception_ptr) {
            if (m_closed) return;
            m_input = input;
            m_error = tr("Startup diagnostics could not be shown. Try again.");
            Q_EMIT changed();
        });

    if (started) {
        m_input.reset();
    } else {
        m_error = tr("Startup diagnostics could not be shown. Try again.");
    }
    if (self && !m_resetting) Q_EMIT changed();
    return started;
}

bool StartupDiagnosticsModel::resetInput()
{
    const QPointer<StartupDiagnosticsModel> self{this};
    if (m_task) m_task->discard();
    m_closed = false;
    m_error.clear();
    m_intake_error.clear();
    m_input = m_utility ? startupdiagnostics::Create() : nullptr;
    if (!m_input) m_error = tr("Startup diagnostic is unavailable.");
    if (m_resetting) {
        m_clear_after_reset = true;
    } else {
        clearRows();
        if (self) Q_EMIT changed();
    }
    return self && bool(m_input);
}

void StartupDiagnosticsModel::close()
{
    if (m_closed) return;
    const QPointer<StartupDiagnosticsModel> self{this};
    m_closed = true;
    if (m_task) m_task->discard();
    m_input.reset();
    m_error.clear();
    m_intake_error.clear();
    if (m_resetting) {
        m_clear_after_reset = true;
    } else {
        clearRows();
        if (self) Q_EMIT changed();
    }
}

void StartupDiagnosticsModel::clearRows()
{
    if (m_resetting) {
        m_clear_after_reset = true;
        return;
    }
    const QPointer<StartupDiagnosticsModel> self{this};
    m_resetting = true;
    beginResetModel();
    if (!self) return;
    m_prepared.reset();
    endResetModel();
    if (!self) return;
    m_resetting = false;
}
