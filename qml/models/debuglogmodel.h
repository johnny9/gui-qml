// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_MODELS_DEBUGLOGMODEL_H
#define BITCOIN_QML_MODELS_DEBUGLOGMODEL_H

#include <qml/asynctask.h>
#include <qml/executor.h>
#include <qml/guithread.h>
#include <util/fs.h>

#include <QAbstractListModel>
#include <QByteArray>
#include <QFileSystemWatcher>
#include <QList>
#include <QString>
#include <QTimer>

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>

//! List model for the in-app debug.log viewer.
//!
//! Exposes structured log records for the Debug Log V2 table:
//!   - MessageRole    — the message with recognised logging metadata removed
//!   - TimestampRole  — local wall-clock time preserving the file's precision
//!   - IsErrorRole    — true only for error-level records
//!   - IsWarningRole  — true only for warning-level records
//!
//! Pagination: only the most recent `loadLimit` lines are kept in memory.
//! Call loadMore() to increase the limit by 1000, up to kMaxLoadLimit.
//!
//! File watching: the model only watches the log while active and coalesces
//! rapid writes with a 500 ms debounce timer before calling refresh(). Reads
//! and retained-state filtering run on a WorkerKind::Pool queue via AsyncTask.
class DebugLogModel : public QAbstractListModel
{
    Q_OBJECT

    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    Q_PROPERTY(bool hasMoreLines READ hasMoreLines NOTIFY hasMoreLinesChanged)
    Q_PROPERTY(bool active READ active WRITE setActive NOTIFY activeChanged)
    Q_PROPERTY(QString filter READ filter WRITE setFilter NOTIFY filterChanged)
    Q_PROPERTY(bool warningsAndErrorsOnly READ warningsAndErrorsOnly WRITE setWarningsAndErrorsOnly NOTIFY warningsAndErrorsOnlyChanged)
    Q_PROPERTY(QString openError READ openError NOTIFY openErrorChanged)
    Q_PROPERTY(bool logAvailable READ logAvailable NOTIFY logAvailableChanged)
    Q_PROPERTY(bool fileLoggingEnabled READ fileLoggingEnabled CONSTANT)

public:
    enum Role {
        MessageRole = Qt::UserRole + 1,
        TimestampRole,
        IsErrorRole,
        IsWarningRole,
    };
    Q_ENUM(Role)

    //! Hard ceiling on loadLimit to protect against unbounded memory growth.
    static constexpr int kMaxLoadLimit = 50'000;

    //! Individual physical log lines larger than this are omitted from the
    //! in-app viewer. The debug.log file itself is never modified.
    static constexpr qsizetype kMaxLogLineBytes = 1024 * 1024;

    struct LogLine {
        QString message;
        QString timestamp;
        qint64 source_offset{-1}; // byte offset in debug.log (stable across appends)
        int chunk{0};
        bool is_error{false};
        bool is_warning{false};

        bool operator==(const LogLine& o) const
        {
            return source_offset == o.source_offset && chunk == o.chunk
                && message == o.message
                && timestamp == o.timestamp
                && is_error == o.is_error
                && is_warning == o.is_warning;
        }
    };

    //! log_path is the file the node writes to. Pass log_to_file = false when
    //! the node writes no log file (-nodebuglogfile): the model then reads
    //! nothing, since any file at log_path is left over from an earlier run.
    DebugLogModel(const fs::path& log_path, bool log_to_file, execution::Executor& executor,
                  guithread::Post post = {}, QObject* parent = nullptr);
    ~DebugLogModel() override;

    // QAbstractListModel interface
    int rowCount(const QModelIndex& parent = QModelIndex()) const override;
    QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;

    bool busy() const { return !m_stopped && m_task && m_task->busy(); }
    bool hasMoreLines() const { return m_has_more_lines; }

    bool active() const { return m_active; }
    void setActive(bool active);

    int loadLimit() const { return m_load_limit; }
    void setLoadLimit(int limit);

    QString filter() const { return m_filter; }
    void setFilter(const QString& filter);

    bool warningsAndErrorsOnly() const { return m_warnings_and_errors_only; }
    void setWarningsAndErrorsOnly(bool warnings_and_errors_only);

    QString openError() const { return !m_external_open_error.isEmpty() ? m_external_open_error : m_open_error; }
    bool logAvailable() const { return m_log_available; }
    bool fileLoggingEnabled() const { return m_log_to_file; }

    Q_INVOKABLE void refresh(bool full_load = false);
    Q_INVOKABLE void loadMore();
    Q_INVOKABLE bool openLogFile();
    Q_INVOKABLE void clearOpenError();
    void stop();

    using OpenLocalFileFn = std::function<bool(const QString&)>;
    void setOpenLocalFileFnForTesting(OpenLocalFileFn fn) { m_open_local_file_fn = std::move(fn); }

Q_SIGNALS:
    void drained();
    void busyChanged();
    void hasMoreLinesChanged();
    void activeChanged();
    void loadLimitChanged();
    void filterChanged();
    void warningsAndErrorsOnlyChanged();
    void openErrorChanged();
    void logAvailableChanged();
    //! Emitted when new lines are appended during an auto-refresh.
    void newLinesAdded(int count);

private:
    struct ReadResult {
        std::optional<std::array<uint64_t, 4>> file_identity;
        bool file_opened{false};
        bool memory_limited{false};
        QString error_message;
        QList<LogLine> lines;
        bool full_snapshot{true};
        bool continuity_lost{false};
        bool has_more_lines{false};
        int snapshot_limit{0};
        qint64 file_size{-1};
        QByteArray trailing_partial;
        bool discarding_oversized_line{false};
        QByteArray file_anchor;
    };

    static ReadResult ReadAndFilter(const fs::path& log_path,
                                    int load_limit,
                                    bool full_load,
                                    qint64 previous_file_size,
                                    const QByteArray& previous_partial,
                                    bool previous_discarding_oversized_line,
                                    const QByteArray& previous_anchor,
                                    const std::optional<std::array<uint64_t, 4>>& previous_identity,
                                    const std::atomic_bool& cancelled);

    static ReadResult ReadTail(const fs::path& log_path,
                               int load_limit,
                               const std::atomic_bool& cancelled);

    static QList<LogLine> ParseCompleteLines(const QByteArray& bytes,
                                             qint64 base_offset,
                                             int max_filtered_lines,
                                             const std::atomic_bool& cancelled);

    struct State;
    struct Update;
    struct Pending {
        bool needed{false};
        bool read_file{false};
        bool full_load{false};
        bool force_reset{false};
    };

    void requestUpdate(bool read_file, bool full_load, bool force_reset);
    void applyUpdate(std::shared_ptr<Update> update);
    void launchPending();
    void finishStop();
    void finishDrain();
    void connectFileWatcher();
    void watchLogPath();

    static std::shared_ptr<Update> Reduce(State& state, ReadResult read,
                                          bool did_read, int limit, const QString& filter,
                                          bool warnings_only, bool force_reset,
                                          const QString& path);
    static void PopulateParsedFields(LogLine& entry, const QString& raw_message);
    static QString FormatTime(const QString& utc_seconds);

    fs::path m_log_path;
    bool m_log_to_file{true};

    std::shared_ptr<execution::WorkerQueue> m_queue;
    guithread::Post m_post;
    std::unique_ptr<execution::AsyncTask> m_task;

    //! Worker-owned retained state, serialized by m_queue.
    std::shared_ptr<State> m_state;

    //! Bounded UI records, kept in a deque for bounded delta edits.
    std::deque<LogLine> m_display_lines;

    QString m_filter;
    bool m_warnings_and_errors_only{false};
    int m_load_limit{1000};
    bool m_has_more_lines{false};
    int m_loaded_limit{0};
    QString m_open_error;
    QString m_external_open_error;
    bool m_log_available{false};
    OpenLocalFileFn m_open_local_file_fn;
    QString m_watch_file;
    QString m_watch_parent;

    Pending m_pending;
    bool m_force_reset_next{false};
    bool m_active{false};
    bool m_stopped{false};
    bool m_drained{false};
    bool m_changing_rows{false};
    bool m_destroying{false};
    quint64 m_activation_generation{0};
    quint64 m_open_generation{0};

    QFileSystemWatcher m_watcher;
    QTimer m_debounce;
};

#endif // BITCOIN_QML_MODELS_DEBUGLOGMODEL_H
