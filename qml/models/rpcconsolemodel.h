// Copyright (c) 2022-2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_MODELS_RPCCONSOLEMODEL_H
#define BITCOIN_QML_MODELS_RPCCONSOLEMODEL_H

#include <qml/execution.h>
#include <qml/executor.h>
#include <qml/guithread.h>
#include <qml/models/monospaceoutputmodel.h>
#include <qml/models/rpccommandexecutor.h>

#include <QAbstractListModel>
#include <QVariantMap>
#include <QColor>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVector>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>

namespace interfaces {
class Node;
}

struct RpcConsoleState;
struct RpcConsoleDrainState;

/**
 * List model exposing the console output rows.
 *
 * Owned by RpcConsoleModel and exposed to QML via the outputModel property;
 * the MonospaceOutputView in CommandConsole.qml binds to it directly. Rows
 * are capped at kMaxRows — the oldest entries are dropped whole when the cap
 * is hit, protecting against runaway output from chatty RPCs.
 *
 * Rows of one submitted command share its command id. The rows echoing a
 * request also carry the command and whether secrets were redacted from it,
 * so the view can offer to run it again.
 */
class RpcOutputListModel : public QAbstractListModel, public MonospaceOutputSource
{
    Q_OBJECT
    Q_PROPERTY(int count READ rowCount NOTIFY countChanged)

public:
    enum Role {
        TimestampRole = Qt::UserRole + 1,
        ContentRole,
        CategoryRole,
        ContinuationRole,
        CommandIdRole,
        GenerationRole,
        WalletContextRole,
        WalletNameRole,
        CommandRole,
        RedactedRole,
    };

    static constexpr int kMaxRows = 5000;
    static constexpr qsizetype kMaxCharacters = 2 * 1024 * 1024;
    static constexpr int kRowCharacters = 1024;
    struct Row {
        QString timestamp;
        QString contentHtml;
        int category;
        bool continuation{false};
        quint64 command_id{0};
        quint64 generation{0};
        RpcCommandContext context{};
        //! The request a row echoes, runnable as is; empty for other rows.
        QString command{};
        //! Whether the echoed request had secrets redacted, so it cannot be rerun.
        bool redacted{false};
    };
    using Batch = QList<Row>;

    explicit RpcOutputListModel(QObject* parent = nullptr);

    int rowCount(const QModelIndex& parent = QModelIndex()) const override;
    QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;

    void appendRows(const Batch& rows, int offset, int count);
    /** The entry facts of @p row for the view's per-entry actions. */
    Q_INVOKABLE QVariantMap entry(int row) const;
    /** The entry facts of @p command_id and @p category, stable across front trimming. */
    Q_INVOKABLE QVariantMap entryForCommand(quint64 command_id, int category) const;
    std::shared_ptr<const Batch> snapshot() const;
    std::shared_ptr<const MonospaceOutputSnapshot> monospaceSnapshot() const override;
    std::shared_ptr<const Batch> releaseRows(bool notify = true);

Q_SIGNALS:
    void countChanged();

private:
    Batch m_rows;
    mutable std::shared_ptr<const Batch> m_snapshot;
    qsizetype m_characters{0};
};

struct RpcCommandResult {
    enum class Outcome { Succeeded, KnownError, NotStarted, Uncertain };
    quint64 command_id{0};
    quint64 generation{0};
    RpcCommandContext context;
    Outcome outcome{Outcome::NotStarted};
    bool attempted{false};
};

class RpcCommandHandle final {
public:
    struct Result {
        std::optional<RpcCommandResult> value;
        std::exception_ptr error;
    };
    explicit RpcCommandHandle(std::function<void()> notify = {}) : m_notify(std::move(notify)) {}
    std::optional<Result> result() const
    {
        std::lock_guard lock{m_mutex};
        return m_result;
    }
    void succeed(RpcCommandResult value)
    {
        {
            std::lock_guard lock{m_mutex};
            if (m_result) return;
            m_result = Result{std::move(value), {}};
        }
        if (m_notify) m_notify();
    }
    void fail(std::exception_ptr error)
    {
        {
            std::lock_guard lock{m_mutex};
            if (m_result) return;
            m_result = Result{std::nullopt, std::move(error)};
        }
        if (m_notify) m_notify();
    }
private:
    mutable std::mutex m_mutex;
    std::optional<Result> m_result;
    std::function<void()> m_notify;
};

/**
 * Model for the RPC command console page.
 *
 * Exposes:
 *  - availableCommands  – sorted list of all RPC commands for autocomplete
 *  - executing          – true while an RPC call is in flight
 *  - outputModel        – list of output rows (timestamp + pre-formatted HTML)
 *  - requestColor / replyColor / errorColor / keyColor –
 *        palette used to render rows; QML writes these from Theme so the
 *        colours update when the user toggles dark/light mode (already-
 *        emitted rows keep their baked-in colours, which is intentional).
 *
 * Invokable from QML:
 *  - submitInput(command, walletContext, walletName, targetAvailable) → bool
 *        (false if rejected, e.g. empty or
 *        refused while another command is executing)
 *  - browseHistory(direction, currentText) → QString
 *  - resetHistoryNavigation()
 *  - clear()
 */
class RpcConsoleModel : public QObject
{
    Q_OBJECT

    Q_PROPERTY(QString completionPrefix READ completionPrefix WRITE setCompletionPrefix NOTIFY completionChanged)
    Q_PROPERTY(QStringList completionSuggestions READ completionSuggestions NOTIFY completionChanged)
    Q_PROPERTY(QString completionError READ completionError NOTIFY completionChanged)
    Q_PROPERTY(bool completionBusy READ completionBusy NOTIFY completionChanged)
    Q_PROPERTY(bool executing READ executing NOTIFY executingChanged)
    Q_PROPERTY(RpcOutputListModel* outputModel READ outputModel CONSTANT)
    Q_PROPERTY(QColor requestColor MEMBER m_request_color)
    Q_PROPERTY(QColor replyColor   MEMBER m_reply_color)
    Q_PROPERTY(QColor errorColor   MEMBER m_error_color)
    Q_PROPERTY(QColor keyColor     MEMBER m_key_color)

public:
    enum MessageCategory {
        CMD_REQUEST = 0,
        CMD_REPLY   = 1,
        CMD_ERROR   = 2
    };
    Q_ENUM(MessageCategory)

    RpcConsoleModel(interfaces::Node& node, execution::Executor& executor, guithread::Post post = {}, QObject* parent = nullptr);
    ~RpcConsoleModel();
    void close();
    void beginShutdown();

    QString completionPrefix() const { return m_completion_prefix; }
    void setCompletionPrefix(const QString& prefix);
    QStringList completionSuggestions() const { return m_completion_suggestions; }
    QString completionError() const { return m_completion_error; }
    bool completionBusy() const { return m_completion_busy; }
    bool executing() const { return m_executing; }
    quint64 commandId() const { return m_command_id; }
    quint64 outputGeneration() const { return m_output_generation; }
    std::shared_ptr<const RpcCommandHandle> commandStatus() const { return m_command; }
    static constexpr qsizetype kMaxInputCharacters = 65'536;
    QStringList availableCommands() const { return m_available_commands; }
    RpcOutputListModel* outputModel() { return &m_output_model; }

    Q_INVOKABLE bool submitNodeCommand(const QString& command);
    Q_INVOKABLE bool submitWalletCommand(const QString& command, const QString& wallet_name);
    Q_INVOKABLE bool submitInput(const QString& command, bool wallet_context,
                                const QString& wallet_name, bool target_available);

    /**
     * Navigate command history.
     * @param direction  +1 = older entry, -1 = newer entry
     * @param currentText  current input text (saved as pending on first call)
     * @return  the history entry to display, or empty string if at newest end
     */
    Q_INVOKABLE QString browseHistory(int direction, const QString& currentText);

    /** Reset history navigation pointer (call when user starts typing a new command). */
    Q_INVOKABLE void resetHistoryNavigation();

    /** Clear the console output. */
    Q_INVOKABLE void clear();

public Q_SLOTS:
    void onNodeInitialized();

Q_SIGNALS:
    void drained();
    void executingChanged();
    void completionChanged();

private Q_SLOTS:
    void onResultReady();

private:
    void setExecuting(bool executing);
    bool submitCommandForContext(const QString& command, const RpcCommandContext& context);
    void finishDrain();
    void appendPendingRows();
    void cleanupOutput(std::shared_ptr<const void> value);

    interfaces::Node& m_node;
    bool m_executing{false};
    QStringList m_available_commands;
    RpcOutputListModel m_output_model;

    // Palette — populated from QML via the Q_PROPERTY MEMBERs. Sensible
    // fall-back values so the console is legible before QML binds them.
    QColor m_request_color{"#888888"};
    QColor m_reply_color{"#CCCCCC"};
    QColor m_error_color{"#EC6363"};
    QColor m_key_color{"#98C379"};

    // History (stores redacted/filtered versions only)
    QStringList m_history;
    // #1131: the endpoint each history entry ran against, aligned with m_history.
    QList<RpcCommandContext> m_history_contexts;
    // A recalled entry is guarded once if the console now targets another wallet.
    struct Recalled { QString text; RpcCommandContext context; };
    std::optional<Recalled> m_recalled;
    int m_history_idx{-1};
    QString m_pending_text; // text being edited before browsing history
    std::optional<RpcCommandContext> m_last_command_context{RpcCommandContext::ForNode()};
    RpcCommandContext m_command_context;
    quint64 m_next_command_id{0}, m_command_id{0}, m_command_generation{0}, m_output_generation{1};
    std::shared_ptr<RpcCommandHandle> m_command, m_stop_command;

    bool m_stopping{false};
    bool m_shutdown_started{false};
    bool m_drained{false};
    bool m_stop_pending{false};
    std::shared_ptr<RpcConsoleState> m_shared;
    std::shared_ptr<RpcConsoleDrainState> m_drain_state;
    QString m_completion_prefix, m_completion_error;
    QStringList m_completion_suggestions;
    quint64 m_completion_generation{0};
    bool m_completion_busy{false};
    bool m_metadata_pending{false};
    bool m_command_finished{false};
    struct PendingRows { std::shared_ptr<const RpcOutputListModel::Batch> rows; int offset{0}; };
    std::deque<PendingRows> m_pending_rows;
};

#endif // BITCOIN_QML_MODELS_RPCCONSOLEMODEL_H
