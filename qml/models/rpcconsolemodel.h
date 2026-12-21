// Copyright (c) 2022-2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_MODELS_RPCCONSOLEMODEL_H
#define BITCOIN_QML_MODELS_RPCCONSOLEMODEL_H

#include <qml/asynctask.h>
#include <qml/executor.h>
#include <qml/guithread.h>
#include <qml/models/monospaceoutputmodel.h>
#include <qml/models/rpccommandexecutor.h>

#include <QAbstractListModel>
#include <QColor>
#include <QList>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariantMap>

#include <memory>
#include <optional>

namespace interfaces {
class Node;
}

/**
 * List model exposing the console output rows.
 *
 * Owned by RpcConsoleModel and exposed to QML via the outputModel property;
 * the MonospaceOutputView in CommandConsole.qml binds to it directly. Rows
 * are capped at kMaxRows — the oldest entries are dropped whole when the cap
 * is hit, protecting against runaway output from chatty RPCs.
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
        int category{0};
        bool continuation{false};
        quint64 command_id{0};
        quint64 generation{0};
        RpcCommandContext context{};
        QString command{};
        bool redacted{false};
    };
    using Batch = QList<Row>;

    explicit RpcOutputListModel(QObject* parent = nullptr);

    int rowCount(const QModelIndex& parent = QModelIndex()) const override;
    QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;

    void appendRows(const Batch& rows, int offset, int count);
    Q_INVOKABLE QVariantMap entry(int row) const;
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

/**
 * Model for the RPC command console page.
 *
 * Executes regular RPCs single-flight on a WorkerKind::Pool queue (so slow
 * commands never block node polling), runs `stop` on WorkerKind::Priority,
 * and filters autocomplete suggestions synchronously from cached metadata.
 */
class RpcConsoleModel : public QObject
{
    Q_OBJECT

    Q_PROPERTY(QString completionPrefix READ completionPrefix WRITE setCompletionPrefix NOTIFY completionChanged)
    Q_PROPERTY(QStringList completionSuggestions READ completionSuggestions NOTIFY completionChanged)
    Q_PROPERTY(QString completionError READ completionError NOTIFY completionChanged)
    Q_PROPERTY(bool executing READ executing NOTIFY executingChanged)
    Q_PROPERTY(RpcOutputListModel* outputModel READ outputModel CONSTANT)
    Q_PROPERTY(QColor requestColor MEMBER m_request_color)
    Q_PROPERTY(QColor replyColor MEMBER m_reply_color)
    Q_PROPERTY(QColor errorColor MEMBER m_error_color)
    Q_PROPERTY(QColor keyColor MEMBER m_key_color)

public:
    enum MessageCategory {
        CMD_REQUEST = 0,
        CMD_REPLY   = 1,
        CMD_ERROR   = 2
    };
    Q_ENUM(MessageCategory)

    static constexpr qsizetype kMaxInputCharacters = 65'536;

    RpcConsoleModel(interfaces::Node& node, execution::Executor& executor,
                    guithread::Post post = {}, QObject* parent = nullptr);
    ~RpcConsoleModel() override;

    void close();
    void beginShutdown();

    QString completionPrefix() const { return m_completion_prefix; }
    void setCompletionPrefix(const QString& prefix);
    QStringList completionSuggestions() const { return m_completion_suggestions; }
    QString completionError() const { return m_completion_error; }
    bool executing() const { return !m_stopping && m_command_task && m_command_task->busy(); }
    quint64 commandId() const { return m_command_id; }
    quint64 outputGeneration() const { return m_output_generation; }
    RpcCommandContext commandContext() const { return m_command_context; }
    QStringList availableCommands() const { return m_available_commands; }
    RpcOutputListModel* outputModel() { return &m_output_model; }

    Q_INVOKABLE bool submitNodeCommand(const QString& command);
    Q_INVOKABLE bool submitWalletCommand(const QString& command, const QString& wallet_name);
    Q_INVOKABLE bool submitInput(const QString& command, bool wallet_context,
                                 const QString& wallet_name, bool target_available);
    Q_INVOKABLE QString browseHistory(int direction, const QString& currentText);
    Q_INVOKABLE void resetHistoryNavigation();
    Q_INVOKABLE void clear();

public Q_SLOTS:
    void onNodeInitialized();

Q_SIGNALS:
    void drained();
    void executingChanged();
    void completionChanged();

private:
    bool submitCommandForContext(const QString& command, const RpcCommandContext& context);
    void applyOutput(std::shared_ptr<const RpcOutputListModel::Batch> rows, QString history,
                     quint64 command_id, quint64 generation, const RpcCommandContext& context);
    void finishDrain();
    void cleanupOutput(std::shared_ptr<const void> value);

    interfaces::Node& m_node;
    std::shared_ptr<execution::WorkerQueue> m_rpc_queue;
    std::shared_ptr<execution::WorkerQueue> m_priority_queue;
    guithread::Post m_post;
    std::unique_ptr<execution::AsyncTask> m_command_task;
    std::unique_ptr<execution::AsyncTask> m_stop_task;
    std::unique_ptr<execution::AsyncTask> m_metadata_task;

    QStringList m_available_commands;
    RpcOutputListModel m_output_model;

    QColor m_request_color{"#888888"};
    QColor m_reply_color{"#CCCCCC"};
    QColor m_error_color{"#EC6363"};
    QColor m_key_color{"#98C379"};

    QStringList m_history;
    QList<RpcCommandContext> m_history_contexts;
    struct Recalled { QString text; RpcCommandContext context; };
    std::optional<Recalled> m_recalled;
    int m_history_idx{-1};
    QString m_pending_text;

    std::optional<RpcCommandContext> m_last_command_context{RpcCommandContext::ForNode()};
    RpcCommandContext m_command_context;
    quint64 m_next_command_id{0};
    quint64 m_command_id{0};
    quint64 m_output_generation{1};

    bool m_stopping{false};
    bool m_destroying{false};
    bool m_shutdown_started{false};
    bool m_drained{false};

    QString m_completion_prefix;
    QString m_completion_error;
    QStringList m_completion_suggestions;
};

#endif // BITCOIN_QML_MODELS_RPCCONSOLEMODEL_H
