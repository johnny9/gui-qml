// Copyright (c) 2022-2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/models/rpcconsolemodel.h>
#include <qml/offguideleter.h>

#include <interfaces/node.h>
#include <qml/models/rpccommandexecutor.h>
#include <univalue.h>

#include <algorithm>
#include <atomic>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <QDateTime>
#include <QPointer>

static constexpr int HISTORY_MAX = 50;

// ---------------------------------------------------------------------------
// RpcOutputListModel
// ---------------------------------------------------------------------------

RpcOutputListModel::RpcOutputListModel(QObject* parent)
    : QAbstractListModel(parent) {}

int RpcOutputListModel::rowCount(const QModelIndex& parent) const
{
    return parent.isValid() ? 0 : m_rows.size();
}

QVariant RpcOutputListModel::data(const QModelIndex& index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= m_rows.size()) return {};
    const Row& r = m_rows.at(index.row());
    switch (role) {
    case TimestampRole:     return r.timestamp;
    case ContentRole:       return r.contentHtml;
    case CategoryRole:      return r.category;
    case ContinuationRole:  return r.continuation;
    case CommandIdRole:     return QVariant::fromValue(r.command_id);
    case GenerationRole:    return QVariant::fromValue(r.generation);
    case WalletContextRole: return r.context.target == RpcCommandContext::Target::Wallet;
    case WalletNameRole:    return r.context.wallet_name;
    case CommandRole:       return r.command;
    case RedactedRole:      return r.redacted;
    }
    return {};
}

QHash<int, QByteArray> RpcOutputListModel::roleNames() const
{
    return {
        {TimestampRole,     "timestamp"},
        {ContentRole,       "content"},
        {CategoryRole,      "category"},
        {ContinuationRole,  "continuation"},
        {CommandIdRole,     "commandId"},
        {GenerationRole,    "generation"},
        {WalletContextRole, "walletContext"},
        {WalletNameRole,    "walletName"},
        {CommandRole,       "command"},
        {RedactedRole,      "redacted"},
    };
}

namespace {
QVariantMap EntryFacts(const RpcOutputListModel::Row& r)
{
    return {
        {QStringLiteral("commandId"), QVariant::fromValue(r.command_id)},
        {QStringLiteral("command"), r.command},
        {QStringLiteral("redacted"), r.redacted},
        {QStringLiteral("walletContext"), r.context.target == RpcCommandContext::Target::Wallet},
        {QStringLiteral("walletName"), r.context.wallet_name},
    };
}
} // namespace

QVariantMap RpcOutputListModel::entry(int row) const
{
    if (row < 0 || row >= m_rows.size()) return {};
    return EntryFacts(m_rows.at(row));
}

QVariantMap RpcOutputListModel::entryForCommand(quint64 command_id, int category) const
{
    if (command_id == 0) return {};
    for (const Row& r : m_rows) {
        if (r.command_id == command_id && r.category == category) return EntryFacts(r);
    }
    return {};
}

void RpcOutputListModel::appendRows(const Batch& rows, int offset, int count)
{
    if (offset < 0 || offset >= rows.size()) return;
    count = std::min(count, int(rows.size()) - offset);
    if (count <= 0) return;

    Batch bounded;
    qsizetype incoming{0};
    for (int i = count - 1; i >= std::max(0, count - kMaxRows); --i) {
        auto row = rows[offset + i];
        if (row.contentHtml.size() > 8192) row.contentHtml = tr("[Output row omitted by the viewer limit.]");
        row.timestamp = row.timestamp.left(32);
        row.context.wallet_name = row.context.wallet_name.left(1024);
        if (incoming + row.contentHtml.size() > kMaxCharacters) break;
        incoming += row.contentHtml.size();
        bounded.append(std::move(row));
    }
    std::reverse(bounded.begin(), bounded.end());
    count = bounded.size();
    if (!count) return;
    if (bounded.front().timestamp.isEmpty()) bounded.front().timestamp = rows[offset].timestamp.left(32);

    int remove{0};
    while (remove < m_rows.size() && (m_rows.size() - remove + count > kMaxRows || m_characters + incoming > kMaxCharacters)) {
        m_characters -= m_rows[remove++].contentHtml.size();
    }
    const auto starts_entry = [&](int row) {
        return !m_rows[row].timestamp.isEmpty() || m_rows[row].command_id != m_rows[row - 1].command_id;
    };
    while (remove > 0 && remove < m_rows.size() && !starts_entry(remove)) {
        m_characters -= m_rows[remove++].contentHtml.size();
    }
    if (remove) {
        beginRemoveRows({}, 0, remove - 1);
        m_rows.remove(0, remove);
        endRemoveRows();
    }
    const int first = m_rows.size();
    beginInsertRows({}, first, first + count - 1);
    for (const auto& row : bounded) m_rows.append(row);
    m_characters += incoming;
    m_snapshot.reset();
    endInsertRows();
    Q_EMIT countChanged();
}

std::shared_ptr<const RpcOutputListModel::Batch> RpcOutputListModel::snapshot() const
{
    if (!m_snapshot) m_snapshot = std::make_shared<const Batch>(m_rows);
    return m_snapshot;
}

std::shared_ptr<const MonospaceOutputSnapshot> RpcOutputListModel::monospaceSnapshot() const
{
    auto rows = snapshot();
    if (!rows) return {};
    struct View final : MonospaceOutputSnapshot {
        std::shared_ptr<const Batch> rows;
        explicit View(std::shared_ptr<const Batch> r) : rows(std::move(r)) {}
        int count() const override { return int(rows->size()); }
        QVariant field(int row_idx, const QString& role) const override
        {
            const auto& row = rows->at(row_idx);
            if (role == QLatin1String("content")) return row.contentHtml;
            if (role == QLatin1String("timestamp")) return row.timestamp;
            if (role == QLatin1String("category")) return row.category;
            if (role == QLatin1String("continuation")) return row.continuation;
            if (role == QLatin1String("commandId")) return QVariant::fromValue(row.command_id);
            if (role == QLatin1String("generation")) return QVariant::fromValue(row.generation);
            if (role == QLatin1String("walletContext")) return row.context.target == RpcCommandContext::Target::Wallet;
            if (role == QLatin1String("walletName")) return row.context.wallet_name;
            if (role == QLatin1String("command")) return row.command;
            if (role == QLatin1String("redacted")) return row.redacted;
            return {};
        }
    };
    return std::make_shared<View>(std::move(rows));
}

std::shared_ptr<const RpcOutputListModel::Batch> RpcOutputListModel::releaseRows(bool notify)
{
    m_snapshot.reset();
    if (m_rows.isEmpty()) return {};
    if (notify) beginResetModel();
    auto rows = std::make_shared<const Batch>(std::exchange(m_rows, {}));
    m_characters = 0;
    if (notify) {
        endResetModel();
        Q_EMIT countChanged();
    }
    return rows;
}

// ---------------------------------------------------------------------------
// Reply formatting helpers
// ---------------------------------------------------------------------------

namespace {

using Rows = RpcOutputListModel::Batch;

QString EscapeAndConvertWhitespace(const QString& text)
{
    const QString escaped = text.toHtmlEscaped();
    QString out;
    out.reserve(escaped.size());
    bool at_line_start = true;
    for (const QChar c : escaped) {
        if (c == QLatin1Char('\n')) {
            out.append(QStringLiteral("<br>"));
            at_line_start = true;
        } else if (c == QLatin1Char(' ') && at_line_start) {
            out.append(QStringLiteral("&nbsp;"));
        } else {
            out.append(c);
            if (c != QLatin1Char(' ')) at_line_start = false;
        }
    }
    return out;
}

void AppendIndent(QString& out, int depth)
{
    for (int i = 0; i < depth * 2; ++i) out.append(QStringLiteral("&nbsp;"));
}

void AppendValue(QString& out, const UniValue& value, const QString& key_color_hex)
{
    struct Frame {
        const UniValue* value;
        size_t next{0};
    };
    std::vector<Frame> stack{{&value}};
    while (!stack.empty()) {
        if (out.size() > 2 * 1024 * 1024) {
            out = QObject::tr("[Output truncated while formatting. Use bitcoin-cli for the full result.]");
            return;
        }
        auto& frame{stack.back()};
        const auto& current{*frame.value};
        const bool object{current.isObject()};
        if (object || current.isArray()) {
            if (frame.next == 0) {
                out.append(object ? QLatin1Char('{') : QLatin1Char('['));
                if (current.empty()) {
                    out.append(object ? QLatin1Char('}') : QLatin1Char(']'));
                    stack.pop_back();
                    continue;
                }
                out.append(QStringLiteral("<br>"));
            } else {
                if (frame.next < current.size()) out.append(QLatin1Char(','));
                out.append(QStringLiteral("<br>"));
            }
            if (frame.next == current.size()) {
                AppendIndent(out, static_cast<int>(stack.size() - 1));
                out.append(object ? QLatin1Char('}') : QLatin1Char(']'));
                stack.pop_back();
                continue;
            }
            AppendIndent(out, static_cast<int>(stack.size()));
            if (object) {
                out.append(QStringLiteral("<span style='color:"));
                out.append(key_color_hex);
                out.append(QStringLiteral("'>\""));
                out.append(QString::fromStdString(current.getKeys()[frame.next]).toHtmlEscaped());
                out.append(QStringLiteral("\"</span>: "));
            }
            const auto* child{&current.getValues()[frame.next++]};
            stack.push_back({child});
            continue;
        }
        switch (current.getType()) {
        case UniValue::VSTR:
            out.append(QLatin1Char('"'));
            out.append(QString::fromStdString(current.get_str()).toHtmlEscaped());
            out.append(QLatin1Char('"'));
            break;
        case UniValue::VNUM:
            out.append(QString::fromStdString(current.getValStr()));
            break;
        case UniValue::VBOOL:
            out.append(current.get_bool() ? QStringLiteral("true") : QStringLiteral("false"));
            break;
        case UniValue::VNULL:
            out.append(QStringLiteral("null"));
            break;
        case UniValue::VOBJ:
        case UniValue::VARR:
            break;
        }
        stack.pop_back();
    }
}

QString FormatJsonReply(const std::string& raw, const QString& key_color_hex)
{
    UniValue v;
    if (!v.read(raw) || (v.getType() != UniValue::VOBJ && v.getType() != UniValue::VARR)) {
        return EscapeAndConvertWhitespace(QString::fromStdString(raw));
    }
    QString out;
    AppendValue(out, v, key_color_hex);
    return out;
}

std::shared_ptr<Rows> SplitRows(const QString& time, int category, const QString& html,
                                quint64 command_id = 0, quint64 generation = 0,
                                const RpcCommandContext& context = {})
{
    auto rows = std::make_shared<Rows>();
    QString piece, span;
    int visible{0};
    bool continuation{false};
    const auto flush = [&](bool continued) {
        rows->append({rows->empty() ? time : QString{},
                      piece + (span.isEmpty() ? QString{} : QStringLiteral("</span>")),
                      category, continuation, command_id, generation, context});
        piece = span;
        visible = 0;
        continuation = continued;
    };
    for (qsizetype i = 0; i < html.size();) {
        if (html.mid(i, 4) == QLatin1String("<br>")) { flush(false); i += 4; continue; }
        const bool surrogate = html[i].isHighSurrogate() && i + 1 < html.size() && html[i + 1].isLowSurrogate();
        if (visible + (surrogate ? 2 : 1) > RpcOutputListModel::kRowCharacters || piece.size() >= 6000) flush(true);
        if (html[i] == QLatin1Char('<')) {
            const auto end = html.indexOf(QLatin1Char('>'), i);
            if (end >= 0) {
                const auto tag = html.mid(i, end - i + 1);
                if (tag.startsWith(QLatin1String("<span"))) span = tag;
                else if (tag == QLatin1String("</span>")) span.clear();
                piece += tag;
                i = end + 1;
                continue;
            }
        }
        if (html[i] == QLatin1Char('&')) {
            const auto end = html.indexOf(QLatin1Char(';'), i);
            if (end >= i && end - i < 16) { piece += html.mid(i, end - i + 1); i = end + 1; ++visible; continue; }
        }
        piece += html[i++];
        ++visible;
        if (i < html.size() && html[i - 1].isHighSurrogate() && html[i].isLowSurrogate()) { piece += html[i++]; ++visible; }
    }
    if (!piece.isEmpty() || rows->isEmpty()) flush(false);
    return rows;
}

QString BoundedText(const std::string& text)
{
    constexpr size_t limit{50'000};
    size_t count = std::min(text.size(), limit);
    if (count < text.size()) while (count && (static_cast<unsigned char>(text[count]) & 0xc0) == 0x80) --count;
    auto result = QString::fromUtf8(text.data(), int(count));
    if (count < text.size()) result += QObject::tr("\n[Output truncated. Use bitcoin-cli for the full result.]");
    return result;
}

void AppendSplit(Rows& out, const QString& time, int category, const QString& text,
                 const QString& key_color, quint64 command_id, quint64 generation,
                 const RpcCommandContext& context, const QString& rerun = {}, bool redacted = false)
{
    const auto html = category == RpcConsoleModel::CMD_REPLY
        ? FormatJsonReply(text.toStdString(), key_color)
        : EscapeAndConvertWhitespace(text);
    auto rows = SplitRows(time, category, html, command_id, generation, context);
    for (auto& row : *rows) {
        if (!rerun.isEmpty() || redacted) {
            row.command = rerun;
            row.redacted = redacted;
        }
        out.append(std::move(row));
    }
}

} // namespace

// ---------------------------------------------------------------------------
// RpcConsoleModel
// ---------------------------------------------------------------------------

RpcConsoleModel::RpcConsoleModel(interfaces::Node& node, execution::Executor& executor,
                                 guithread::Post post, QObject* parent)
    : QObject(parent),
      m_node(node),
      m_rpc_queue(std::make_shared<execution::WorkerQueue>(executor.makeQueue(execution::WorkerKind::Pool))),
      m_priority_queue(std::make_shared<execution::WorkerQueue>(executor.makeQueue(execution::WorkerKind::Priority))),
      m_post(guithread::ReliablePost(std::move(post))),
      m_command_task(std::make_unique<execution::AsyncTask>(
          m_rpc_queue,
          [this] { if (!m_stopping) Q_EMIT executingChanged(); },
          m_post)),
      m_stop_task(std::make_unique<execution::AsyncTask>(m_priority_queue, nullptr, m_post)),
      m_metadata_task(std::make_unique<execution::AsyncTask>(m_rpc_queue, nullptr, m_post))
{
}

RpcConsoleModel::~RpcConsoleModel()
{
    m_destroying = true;
    beginShutdown();
}

void RpcConsoleModel::cleanupOutput(std::shared_ptr<const void> value)
{
    if (!value || !m_rpc_queue) return;
    execution::DropOffGui(m_rpc_queue, std::move(value));
}

bool RpcConsoleModel::submitNodeCommand(const QString& command)
{
    return submitCommandForContext(command, RpcCommandContext::ForNode());
}

bool RpcConsoleModel::submitWalletCommand(const QString& command, const QString& wallet_name)
{
    return submitCommandForContext(command, RpcCommandContext::ForWallet(wallet_name));
}

bool RpcConsoleModel::submitInput(const QString& command, bool wallet_context,
                                  const QString& wallet_name, bool target_available)
{
    if (m_stopping) return false;
    // Handle `stop` independently before wallet routing.
    if (command.size() <= 64 && command.trimmed() == QLatin1String("stop")) return submitNodeCommand(command);
    if (!target_available) {
        m_completion_error = tr("The selected wallet is not ready for RPC commands.");
        Q_EMIT completionChanged();
        return false;
    }
    const auto target = wallet_context ? RpcCommandContext::ForWallet(wallet_name) : RpcCommandContext::ForNode();
    if (const auto recalled = std::exchange(m_recalled, std::nullopt);
        recalled && recalled->text == command && recalled->context.target == RpcCommandContext::Target::Wallet && recalled->context != target) {
        const auto name = [](const RpcCommandContext& context) {
            if (context.target == RpcCommandContext::Target::Node) return tr("the node, with no wallet");
            return context.wallet_name.isEmpty() ? tr("the default wallet") : tr("wallet \"%1\"").arg(context.wallet_name.left(64));
        };
        m_completion_error = tr("This command last ran in %1; the console now targets %2. Press Enter again to run it there.")
                                 .arg(name(recalled->context), name(target));
        Q_EMIT completionChanged();
        return false;
    }
    return wallet_context ? submitWalletCommand(command, wallet_name) : submitNodeCommand(command);
}

bool RpcConsoleModel::submitCommandForContext(const QString& command, const RpcCommandContext& context)
{
    if (m_stopping || command.isEmpty() || (command.size() <= 64 && command.trimmed().isEmpty())) return false;
    if (command.size() > kMaxInputCharacters || context.wallet_name.size() > 1024) {
        m_completion_error = tr("The command exceeds the console input limit.");
        Q_EMIT completionChanged();
        return false;
    }

    const bool stop = command.size() <= 64 && command.trimmed() == QLatin1String("stop");
    execution::AsyncTask* task = stop ? m_stop_task.get() : m_command_task.get();
    if (!task || task->busy()) return false;

    const auto key_color = m_key_color.name();
    const bool context_changed = !m_last_command_context || *m_last_command_context != context;
    const auto command_id = ++m_next_command_id;
    const auto generation = m_output_generation;
    const QPointer<RpcConsoleModel> observer{this};

    const auto previous_id = m_command_id;
    const auto previous_context = m_command_context;
    if (!stop) {
        m_command_id = command_id;
        m_command_context = context;
    }

    const bool started = task->tryRun(
        [observer, post = m_post, node = &m_node, command, context, key_color, stop,
         context_changed, command_id, generation]() -> std::shared_ptr<const Rows> {
            const auto time = QDateTime::currentDateTime().toString("hh:mm:ss");
            auto reply_rows = std::make_shared<Rows>();
            const auto trimmed = command.trimmed();
            const auto executable = trimmed.toStdString() + "\n";

            bool attempted{false};
            try {
                const auto prepared = RpcCommandExecutor::Prepare(executable);
                if (!prepared) {
                    AppendSplit(*reply_rows, time, CMD_ERROR, tr("Parse error: unbalanced ' or \""),
                                key_color, command_id, generation, context);
                    return reply_rows;
                }

                auto history = QString::fromStdString(prepared->filtered()).trimmed();
                const bool redacted{history != trimmed};
                if (history.size() > 4096) history = history.left(4096) + QStringLiteral(" ") + tr("[history truncated]");
                const QString rerun{!redacted && history.size() <= 4096 ? history : QString{}};

                auto echo = std::make_shared<Rows>();
                if (!stop && context_changed) {
                    QString description;
                    if (context.target == RpcCommandContext::Target::Node) {
                        description = tr("Executing command without any wallet");
                    } else if (context.wallet_name.isEmpty()) {
                        description = tr("Executing command using the default wallet");
                    } else {
                        description = tr("Executing command using \"%1\" wallet").arg(context.wallet_name.left(1024));
                    }
                    AppendSplit(*echo, time, CMD_REQUEST, description, key_color, command_id, generation, context);
                }
                AppendSplit(*echo, time, CMD_REQUEST, history, key_color, command_id, generation, context,
                            stop ? QString{} : rerun, redacted);

                // Echo the submitted request on GUI immediately so slow RPCs show progress.
                post([observer, rows = std::shared_ptr<const Rows>{std::move(echo)},
                      hist = stop ? QString{} : std::move(history), command_id, generation, context]() mutable {
                    if (observer) observer->applyOutput(std::move(rows), std::move(hist), command_id, generation, context);
                });

                if (trimmed.compare(QLatin1String("help-console"), Qt::CaseInsensitive) == 0) {
                    AppendSplit(*reply_rows, time, CMD_REPLY, tr("\n"
                        "This console accepts RPC commands using the standard syntax.\n"
                        "   example:    getblockhash 0\n\n"
                        "This console can also accept RPC commands using the parenthesized syntax.\n"
                        "   example:    getblockhash(0)\n\n"
                        "Commands may be nested when specified with the parenthesized syntax.\n"
                        "   example:    getblock(getblockhash(0) 1)\n\n"
                        "A space or a comma can be used to delimit arguments for either syntax.\n"
                        "   example:    getblockhash 0\n"
                        "               getblockhash,0\n\n"
                        "Named results can be queried with a non-quoted key string in brackets.\n"
                        "   example:    getblock(getblockhash(0) 1)[tx]\n\n"
                        "Results without keys can be queried with an integer in brackets.\n"
                        "   example:    getblock(getblockhash(0),1)[tx][0]\n\n"),
                        key_color, command_id, generation, context);
                    return reply_rows;
                }

                const auto result = RpcCommandExecutor::Execute(*node, *prepared, context, attempted);
                AppendSplit(*reply_rows, time, CMD_REPLY, BoundedText(result), key_color, command_id, generation, context);
            } catch (UniValue& error) {
                QString message;
                try {
                    message = BoundedText(error.find_value("message").get_str()) + QStringLiteral(" ")
                              + tr("(code %1)").arg(error.find_value("code").getInt<int>());
                } catch (const std::exception&) {
                    message = BoundedText(error.write());
                }
                AppendSplit(*reply_rows, time, CMD_ERROR, message, key_color, command_id, generation, context);
            } catch (const std::exception& error) {
                AppendSplit(*reply_rows, time, CMD_ERROR, tr("Error: %1").arg(BoundedText(error.what())),
                            key_color, command_id, generation, context);
                if (attempted) {
                    AppendSplit(*reply_rows, time, CMD_ERROR,
                                tr("The command may not have finished. Check its effects before running it again."),
                                key_color, command_id, generation, context);
                }
            }
            return reply_rows;
        },
        [this, command_id, generation, context](std::shared_ptr<const Rows> rows) {
            applyOutput(std::move(rows), {}, command_id, generation, context);
        },
        [this, command_id, generation, context](std::exception_ptr error) {
            bool not_started{false};
            try { std::rethrow_exception(error); }
            catch (const execution::NotStarted&) { not_started = true; }
            catch (...) {}
            const auto message = not_started
                ? tr("The command did not start.")
                : tr("The command may not have finished. Check its effects before running it again.");
            applyOutput(SplitRows({}, CMD_ERROR, message, command_id, generation, context),
                        {}, command_id, generation, context);
        });

    if (!observer || m_stopping) return started;
    if (!started) {
        if (!stop) {
            m_command_id = previous_id;
            m_command_context = previous_context;
        }
        m_completion_error = tr("The command could not start. Try again.");
        Q_EMIT completionChanged();
        return false;
    }
    if (!stop && generation == m_output_generation) m_last_command_context = context;
    if (!m_completion_error.isEmpty()) {
        m_completion_error.clear();
        Q_EMIT completionChanged();
    }
    return true;
}

void RpcConsoleModel::applyOutput(std::shared_ptr<const RpcOutputListModel::Batch> rows, QString history,
                                  quint64 command_id, quint64 generation, const RpcCommandContext& context)
{
    if (m_stopping) {
        cleanupOutput(std::move(rows));
        return;
    }
    if (!history.isEmpty()) {
        if (m_history.isEmpty() || m_history.last() != history || m_history_contexts.last() != context) {
            if (generation != m_output_generation && m_history_idx >= 0) ++m_history_idx;
            m_history.append(std::move(history));
            m_history_contexts.append(context);
        }
        if (m_history.size() > HISTORY_MAX) {
            m_history.removeFirst();
            m_history_contexts.removeFirst();
        }
        m_history_idx = std::min(m_history_idx, int(m_history.size()) - 1);
        if (generation == m_output_generation) {
            m_history_idx = -1;
            m_pending_text.clear();
        }
    }
    if (rows && !rows->isEmpty()) {
        if (!command_id || generation == m_output_generation) {
            m_output_model.appendRows(*rows, 0, rows->size());
        }
        cleanupOutput(std::move(rows));
    }
}

QString RpcConsoleModel::browseHistory(int direction, const QString& currentText)
{
    if (m_stopping || m_history.isEmpty() || (direction != 1 && direction != -1)) {
        return currentText.left(kMaxInputCharacters);
    }
    if (m_history_idx == -1) m_pending_text = currentText.left(kMaxInputCharacters);

    int newIdx = m_history_idx + direction;
    if (newIdx < 0) {
        m_history_idx = -1;
        m_recalled.reset();
        return m_pending_text;
    }
    if (newIdx >= m_history.size()) newIdx = m_history.size() - 1;
    m_history_idx = newIdx;
    const auto index = m_history.size() - 1 - m_history_idx;
    m_recalled = Recalled{m_history.at(index), m_history_contexts.at(index)};
    return m_history.at(index);
}

void RpcConsoleModel::resetHistoryNavigation()
{
    m_history_idx = -1;
    m_pending_text.clear();
    m_recalled.reset();
}

void RpcConsoleModel::clear()
{
    if (m_stopping) return;
    ++m_output_generation;
    if (m_last_command_context && m_last_command_context->target == RpcCommandContext::Target::Wallet) {
        m_last_command_context.reset();
    }
    resetHistoryNavigation();
    const QPointer<RpcConsoleModel> observer{this};
    const auto rpc_queue = m_rpc_queue;
    auto rows = m_output_model.releaseRows();
    if (!observer || m_stopping) {
        execution::DropOffGui(rpc_queue, std::move(rows));
        return;
    }
    cleanupOutput(std::move(rows));
}

void RpcConsoleModel::setCompletionPrefix(const QString& prefix)
{
    const auto bounded = prefix.left(257);
    if (m_stopping || m_completion_prefix == bounded) return;
    m_completion_prefix = bounded;
    m_completion_suggestions.clear();
    m_completion_error.clear();
    if (!bounded.isEmpty() && bounded.size() <= 256) {
        for (const auto& command : m_available_commands) {
            if (command.startsWith(bounded, Qt::CaseInsensitive)) m_completion_suggestions.append(command);
            if (m_completion_suggestions.size() == 10) break;
        }
    }
    Q_EMIT completionChanged();
}

void RpcConsoleModel::onNodeInitialized()
{
    if (m_stopping || !m_metadata_task || m_metadata_task->busy()) return;
    const QPointer<RpcConsoleModel> observer{this};
    const bool started = m_metadata_task->tryRun(
        [node = &m_node]() -> QStringList {
            QStringList list;
            for (const auto& command : node->listRpcCommands()) {
                if (list.size() >= 10000 || command.size() > 256) {
                    throw std::runtime_error("RPC command metadata exceeds the console limit");
                }
                const auto name = QString::fromStdString(command);
                list.append(name);
                list.append(QStringLiteral("help ") + name);
            }
            list.append(QStringLiteral("help-console"));
            list.sort(Qt::CaseInsensitive);
            list.removeDuplicates();
            return list;
        },
        [this](QStringList commands) {
            if (m_stopping || commands.isEmpty()) return;
            m_available_commands = std::move(commands);
            const auto prefix = std::exchange(m_completion_prefix, {});
            setCompletionPrefix(prefix);
        },
        [this](std::exception_ptr error) {
            if (m_stopping) return;
            auto message = tr("RPC command discovery failed.");
            try { std::rethrow_exception(error); }
            catch (const std::exception& cause) { message += QLatin1Char(' ') + BoundedText(cause.what()); }
            catch (...) {}
            applyOutput(SplitRows({}, CMD_ERROR, EscapeAndConvertWhitespace(message)), {}, 0, 0, {});
        });
    if (!observer || m_stopping) return;
    if (!started) {
        m_completion_error = tr("The list of console commands could not be loaded.");
        Q_EMIT completionChanged();
    }
}

void RpcConsoleModel::close()
{
    if (std::exchange(m_stopping, true)) return;
    if (m_command_task) m_command_task->close();
    if (m_stop_task) m_stop_task->close();
    if (m_metadata_task) m_metadata_task->close();
    cleanupOutput(m_output_model.releaseRows(!m_destroying));
    m_available_commands.clear();
    m_history.clear();
    m_history_contexts.clear();
    m_recalled.reset();
    m_pending_text.clear();
    m_completion_prefix.clear();
    m_last_command_context.reset();
}

void RpcConsoleModel::beginShutdown()
{
    if (std::exchange(m_shutdown_started, true)) return;
    close();
    auto rpc = std::exchange(m_rpc_queue, {});
    auto priority = std::exchange(m_priority_queue, {});
    if (!rpc && !priority) { finishDrain(); return; }
    const QPointer<RpcConsoleModel> observer{this};
    const auto remaining = std::make_shared<std::atomic_size_t>((rpc ? 1 : 0) + (priority ? 1 : 0));
    const auto on_drained = [remaining, observer, post = m_post] {
        if (remaining->fetch_sub(1) == 1) {
            post([observer] { if (observer) observer->finishDrain(); });
        }
    };
    if (rpc) { rpc->close(); rpc->whenDrained(on_drained); }
    if (priority) { priority->close(); priority->whenDrained(on_drained); }
}

void RpcConsoleModel::finishDrain()
{
    if (!m_shutdown_started || m_drained) return;
    m_drained = true;
    Q_EMIT drained();
}
