// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/models/debuglogmodel.h>
#include <qml/offguideleter.h>

#include <logging.h>

#include <algorithm>
#include <map>
#include <utility>

#ifdef WIN32
#include <io.h>
#include <qt_windows.h>
#else
#include <sys/stat.h>
#endif

#include <QDateTime>
#include <QDesktopServices>
#include <QFile>
#include <QFileInfo>
#include <QPointer>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QSet>
#include <QStringList>
#include <QUrl>

static const QRegularExpression TIMESTAMP_RX(
    QStringLiteral(R"(^(?:\[\*\]\s*)?(\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2})(\.\d+)?Z\s*(.*)$)"));
static const QRegularExpression BRACKET_PREFIX_RX(
    QStringLiteral(R"(^\[([^\]]+)\]\s*)"));
static const QRegularExpression LEGACY_LEVEL_RX(
    QStringLiteral(R"(^(ERROR|WARNING):\s*(.*)$)"),
    QRegularExpression::CaseInsensitiveOption);

namespace {
constexpr qint64 TAIL_READ_BLOCK_SIZE{64 * 1024};
constexpr qint64 FILE_ANCHOR_SIZE{256};
constexpr qint64 MAX_DELTA_BYTES{8 * 1024 * 1024};

std::optional<std::array<uint64_t, 4>> FileIdentity(QFile& file)
{
#ifdef WIN32
    const auto handle = reinterpret_cast<HANDLE>(_get_osfhandle(file.handle()));
    BY_HANDLE_FILE_INFORMATION info{};
    if (handle == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(handle, &info)) return {};
    return std::array<uint64_t, 4>{info.dwVolumeSerialNumber,
        (uint64_t{info.nFileIndexHigh} << 32) | info.nFileIndexLow,
        info.ftLastWriteTime.dwHighDateTime, info.ftLastWriteTime.dwLowDateTime};
#else
    struct stat info{};
    if (fstat(file.handle(), &info) != 0) return {};
#ifdef __APPLE__
    const auto modified = info.st_mtimespec;
#else
    const auto modified = info.st_mtim;
#endif
    return std::array<uint64_t, 4>{static_cast<uint64_t>(info.st_dev), static_cast<uint64_t>(info.st_ino),
        static_cast<uint64_t>(modified.tv_sec), static_cast<uint64_t>(modified.tv_nsec)};
#endif
}

QByteArray ReadAnchor(QFile& file, qint64 file_size)
{
    const qint64 anchor_size = std::min(file_size, FILE_ANCHOR_SIZE);
    if (anchor_size <= 0 || !file.seek(file_size - anchor_size)) return {};
    return file.read(anchor_size);
}

bool IsLogLevel(const QString& value)
{
    static const QSet<QString> levels{
        QStringLiteral("trace"),
        QStringLiteral("debug"),
        QStringLiteral("info"),
        QStringLiteral("warning"),
        QStringLiteral("error"),
    };
    return levels.contains(value);
}

bool IsLogCategory(const QString& value)
{
    static const QSet<QString> categories = [] {
        QSet<QString> result{QStringLiteral("all")};
        for (const LogCategory& category : LogInstance().LogCategoriesList()) {
            result.insert(QString::fromStdString(category.category));
        }
        return result;
    }();
    return categories.contains(value);
}

} // namespace

struct DebugLogModel::State {
    std::optional<std::array<uint64_t, 4>> file_identity;
    QList<LogLine> all;
    QList<LogLine> display;
    qint64 file_size{-1};
    QByteArray partial;
    QByteArray anchor;
    bool oversized{false};
    bool has_more{false};
    bool memory_limited{false};
    int loaded_limit{0};
};

struct DebugLogModel::Update {
    std::shared_ptr<const QList<LogLine>> display;
    bool file_opened{false};
    bool did_read{false};
    bool has_more{false};
    bool force_reset{false};
    QString error;
    QString watch_file;
    QString watch_parent;
    int newly_completed{0};
    int loaded_limit{0};
    int old_start{0};
    int new_start{0};
    int common{0};
    quint64 activation_generation{0};
};

DebugLogModel::DebugLogModel(const fs::path& path, bool log_to_file, execution::Executor& executor,
                             guithread::Post post, QObject* parent)
    : QAbstractListModel(parent),
      m_log_path(path),
      m_log_to_file(log_to_file),
      m_queue(std::make_shared<execution::WorkerQueue>(executor.makeQueue(execution::WorkerKind::Pool))),
      m_post(guithread::ReliablePost(std::move(post))),
      m_task(std::make_unique<execution::AsyncTask>(
          m_queue,
          [this] { if (!m_stopped) Q_EMIT busyChanged(); },
          m_post)),
      m_state(std::make_shared<State>()),
      m_open_local_file_fn([](const QString& value) { return QDesktopServices::openUrl(QUrl::fromLocalFile(value)); })
{
    m_debounce.setSingleShot(true);
    m_debounce.setInterval(500);
    connect(&m_debounce, &QTimer::timeout, this, [this] { refresh(); });
    connectFileWatcher();
    if (!m_log_to_file) {
        m_open_error = tr("Writing the debug log to a file is turned off.");
        m_log_available = false;
    }
}

DebugLogModel::~DebugLogModel()
{
    m_destroying = true;
    stop();
    m_changing_rows = false;
    finishStop();
}

int DebugLogModel::rowCount(const QModelIndex& parent) const
{
    return parent.isValid() ? 0 : int(m_display_lines.size());
}

QVariant DebugLogModel::data(const QModelIndex& index, int role) const
{
    if (!index.isValid() || index.row() < 0 || size_t(index.row()) >= m_display_lines.size()) return {};
    const LogLine& line = m_display_lines.at(size_t(index.row()));
    switch (role) {
    case MessageRole:   return line.message;
    case TimestampRole: return line.timestamp;
    case IsErrorRole:   return line.is_error;
    case IsWarningRole: return line.is_warning;
    }
    return {};
}

QHash<int, QByteArray> DebugLogModel::roleNames() const
{
    return {
        {MessageRole,   "message"},
        {TimestampRole, "timestamp"},
        {IsErrorRole,   "isError"},
        {IsWarningRole, "isWarning"},
    };
}

void DebugLogModel::setLoadLimit(int limit)
{
    if (m_stopped) return;
    limit = std::clamp(limit, 1, kMaxLoadLimit);
    if (m_load_limit == limit) return;
    const QPointer<DebugLogModel> observer{this};
    const int previous_limit = m_load_limit;
    m_load_limit = limit;
    Q_EMIT loadLimitChanged();
    if (!observer || m_stopped || m_load_limit != limit) return;

    if (m_load_limit < previous_limit) requestUpdate(/*read_file=*/false, /*full_load=*/false, /*force_reset=*/false);
    else if (m_active) refresh(/*full_load=*/true);
}

void DebugLogModel::setActive(bool active)
{
    if (m_stopped || m_active == active) return;

    const QPointer<DebugLogModel> observer{this};
    m_active = active;
    const auto activation = ++m_activation_generation;
    Q_EMIT activeChanged();
    if (!observer || m_stopped || m_activation_generation != activation) return;

    if (m_active) {
        watchLogPath();
        refresh(/*full_load=*/m_loaded_limit < m_load_limit);
        return;
    }

    m_debounce.stop();
    if (const auto files = m_watcher.files(); !files.isEmpty()) m_watcher.removePaths(files);
    if (const auto dirs = m_watcher.directories(); !dirs.isEmpty()) m_watcher.removePaths(dirs);
    m_pending.read_file = false;
    m_pending.full_load = false;
}

void DebugLogModel::setFilter(const QString& filter)
{
    if (m_stopped) return;
    const auto bounded = filter.left(256);
    if (m_filter == bounded) return;
    const QPointer<DebugLogModel> observer{this};
    m_filter = bounded;
    Q_EMIT filterChanged();
    if (!observer || m_stopped || m_filter != bounded) return;
    requestUpdate(/*read_file=*/false, /*full_load=*/false, /*force_reset=*/true);
}

void DebugLogModel::setWarningsAndErrorsOnly(bool warnings_and_errors_only)
{
    if (m_stopped || m_warnings_and_errors_only == warnings_and_errors_only) return;
    const QPointer<DebugLogModel> observer{this};
    m_warnings_and_errors_only = warnings_and_errors_only;
    Q_EMIT warningsAndErrorsOnlyChanged();
    if (!observer || m_stopped || m_warnings_and_errors_only != warnings_and_errors_only) return;
    requestUpdate(/*read_file=*/false, /*full_load=*/false, /*force_reset=*/true);
}

void DebugLogModel::refresh(bool full_load)
{
    if (!m_active || m_stopped || !m_log_to_file) return;
    requestUpdate(/*read_file=*/true, full_load, /*force_reset=*/false);
}

void DebugLogModel::requestUpdate(bool read_file, bool full_load, bool force_reset)
{
    if (m_stopped || !m_task) return;
    if (m_task->busy()) {
        m_pending.needed = true;
        m_pending.read_file |= read_file;
        m_pending.full_load |= full_load;
        m_pending.force_reset |= force_reset;
        return;
    }

    force_reset |= std::exchange(m_force_reset_next, false);
    const auto state = m_state;
    const auto path = m_log_path;
    const auto limit = m_load_limit;
    const auto filter = m_filter.left(256);
    const auto warnings = m_warnings_and_errors_only;
    const auto activation = m_activation_generation;

    const QPointer<DebugLogModel> observer{this};
    const bool accepted = m_task->refresh(
        [state, path, limit, filter, warnings, activation, read_file, full_load, force_reset](
            const std::atomic_bool& cancel) -> std::shared_ptr<Update> {
            ReadResult read;
            if (read_file) {
                read = ReadAndFilter(path, limit, full_load, state->file_size,
                                     state->partial, state->oversized, state->anchor,
                                     state->file_identity, cancel);
            }
            if (read_file && !read.file_opened && read.error_message.isEmpty() && !cancel.load(std::memory_order_acquire)) {
                read.error_message = QObject::tr("Could not finish reading the debug log. Refresh to try again.");
            }
            auto update = Reduce(*state, std::move(read), read_file, limit, filter, warnings,
                                 force_reset, QString::fromStdString(path.utf8string()));
            update->activation_generation = activation;
            return update;
        },
        [this](std::shared_ptr<Update> update) { applyUpdate(std::move(update)); },
        [this, state, activation, read_file](std::exception_ptr) {
            auto failed = std::make_shared<Update>();
            failed->did_read = read_file;
            failed->activation_generation = activation;
            failed->error = tr("Could not read debug log.");
            applyUpdate(std::move(failed));
        });

    if (!observer || m_stopped) return;
    if (!accepted) {
        m_open_error = tr("The debug log could not be read. Try again.");
        Q_EMIT openErrorChanged();
    }
}

void DebugLogModel::launchPending()
{
    if (m_stopped) return;
    const Pending next = std::exchange(m_pending, {});
    const bool read = next.read_file && m_active;
    if (read || next.needed) requestUpdate(read, next.full_load, next.force_reset);
}

void DebugLogModel::applyUpdate(std::shared_ptr<Update> update)
{
    if (m_stopped || !update) return;
    const auto queue = m_queue;
    const auto drop_update = qScopeGuard([&] { execution::DropOffGui(queue, std::move(update)); });
    const QPointer<DebugLogModel> observer{this};

    if (update->did_read && update->activation_generation != m_activation_generation) {
        // Worker state advanced under an old visit; discard its GUI payload and
        // require a clean reset when the current visit catches up.
        m_force_reset_next = true;
        if (m_active) {
            m_pending.needed = true;
            m_pending.read_file = true;
            m_pending.full_load |= m_loaded_limit < m_load_limit;
            m_pending.force_reset = true;
        }
        launchPending();
        return;
    }

    if (update->did_read) {
        if (m_log_available != update->file_opened) {
            m_log_available = update->file_opened;
            Q_EMIT logAvailableChanged();
            if (!observer || m_stopped) return;
        }
        if (m_open_error != update->error) {
            m_open_error = update->error;
            Q_EMIT openErrorChanged();
            if (!observer || m_stopped) return;
        }
    }

    if (!update->display) {
        launchPending();
        return;
    }

    m_watch_file = update->watch_file;
    m_watch_parent = update->watch_parent;
    watchLogPath();
    m_loaded_limit = update->loaded_limit;
    if (m_has_more_lines != update->has_more) {
        m_has_more_lines = update->has_more;
        Q_EMIT hasMoreLinesChanged();
        if (!observer || m_stopped) return;
    }

    if (update->force_reset) {
        m_changing_rows = true;
        beginResetModel();
        if (!observer) return;
        auto old_display = std::exchange(m_display_lines, {});
        endResetModel();
        if (!observer) return;
        m_changing_rows = false;
        execution::DropOffGui(queue, std::move(old_display));
        if (m_stopped) { finishStop(); return; }
        update->old_start = update->new_start = update->common = 0;
    }

    const auto& lines = *update->display;
    const int tail_target = update->common ? update->old_start + update->common : 0;
    if (const int tail_remove = int(m_display_lines.size()) - tail_target; tail_remove > 0) {
        const int first = int(m_display_lines.size()) - tail_remove;
        m_changing_rows = true;
        beginRemoveRows({}, first, int(m_display_lines.size()) - 1);
        if (!observer) return;
        for (int i = 0; i < tail_remove; ++i) m_display_lines.pop_back();
        endRemoveRows();
        if (!observer) return;
        m_changing_rows = false;
        if (m_stopped) { finishStop(); return; }
    }
    if (const int head_remove = int(m_display_lines.size()) - update->common; head_remove > 0) {
        m_changing_rows = true;
        beginRemoveRows({}, 0, head_remove - 1);
        if (!observer) return;
        for (int i = 0; i < head_remove; ++i) m_display_lines.pop_front();
        endRemoveRows();
        if (!observer) return;
        m_changing_rows = false;
        if (m_stopped) { finishStop(); return; }
    }
    if (update->new_start > 0) {
        m_changing_rows = true;
        beginInsertRows({}, 0, update->new_start - 1);
        if (!observer) return;
        for (int i = update->new_start - 1; i >= 0; --i) m_display_lines.push_front(lines[i]);
        endInsertRows();
        if (!observer) return;
        m_changing_rows = false;
        if (m_stopped) { finishStop(); return; }
    }
    const int tail_start = update->new_start + update->common;
    if (const int tail_insert = int(lines.size()) - tail_start; tail_insert > 0) {
        const int first = int(m_display_lines.size());
        m_changing_rows = true;
        beginInsertRows({}, first, first + tail_insert - 1);
        if (!observer) return;
        for (int i = tail_start; i < int(lines.size()); ++i) m_display_lines.push_back(lines[i]);
        endInsertRows();
        if (!observer) return;
        m_changing_rows = false;
        if (m_stopped) { finishStop(); return; }
    }

    if (const int newly_completed = update->newly_completed; newly_completed > 0) {
        Q_EMIT newLinesAdded(std::min(newly_completed, m_load_limit));
        if (!observer || m_stopped) return;
    }

    launchPending();
}

void DebugLogModel::loadMore()
{
    if (m_stopped) return;
    const QPointer<DebugLogModel> observer{this};
    if (m_load_limit >= kMaxLoadLimit) {
        if (m_has_more_lines) {
            m_has_more_lines = false;
            Q_EMIT hasMoreLinesChanged();
        }
        return;
    }
    const int next_limit = std::min(m_load_limit + 1000, kMaxLoadLimit);
    m_load_limit = next_limit;
    Q_EMIT loadLimitChanged();
    if (!observer || m_stopped || m_load_limit != next_limit) return;
    refresh(/*full_load=*/true);
}

bool DebugLogModel::openLogFile()
{
    const QString path_str = QString::fromStdString(m_log_path.utf8string());
    if (m_stopped || !m_log_to_file || !m_log_available) return false;
    const QPointer<DebugLogModel> observer{this};
    const auto token = ++m_open_generation;
    const auto open_file = m_open_local_file_fn;
    const bool ok = open_file(path_str);
    if (!observer || m_stopped || m_open_generation != token) return ok;
    if (!ok) {
        m_external_open_error = tr("Could not open debug log file. "
                                   "No application is associated with this file type.");
        Q_EMIT openErrorChanged();
        return false;
    }
    if (!m_external_open_error.isEmpty()) {
        m_external_open_error.clear();
        Q_EMIT openErrorChanged();
    }
    return true;
}

void DebugLogModel::clearOpenError()
{
    if (m_stopped || m_external_open_error.isEmpty()) return;
    ++m_open_generation;
    m_external_open_error.clear();
    Q_EMIT openErrorChanged();
}

void DebugLogModel::stop()
{
    if (std::exchange(m_stopped, true)) return;
    m_debounce.stop();
    if (const auto files = m_watcher.files(); !files.isEmpty()) m_watcher.removePaths(files);
    if (const auto dirs = m_watcher.directories(); !dirs.isEmpty()) m_watcher.removePaths(dirs);
    if (m_task) m_task->close();
    if (!m_changing_rows) finishStop();
}

void DebugLogModel::finishStop()
{
    if (!m_stopped || m_changing_rows) return;
    if (auto queue = std::exchange(m_queue, {})) {
        queue->close();
        const QPointer<DebugLogModel> observer{this};
        queue->whenDrained([observer, post = m_post,
                            old_display = std::exchange(m_display_lines, {}),
                            old_state = std::exchange(m_state, {})]() mutable {
            old_display.clear();
            old_state.reset();
            post([observer] { if (observer) observer->finishDrain(); });
        });
    }
}

void DebugLogModel::finishDrain()
{
    if (m_destroying || !m_stopped || m_drained) return;
    m_drained = true;
    Q_EMIT drained();
}

// ── Private file reading & parsing ───────────────────────────────────────────

DebugLogModel::ReadResult DebugLogModel::ReadAndFilter(const fs::path& log_path,
                                                      int load_limit,
                                                      bool full_load,
                                                      qint64 previous_file_size,
                                                      const QByteArray& previous_partial,
                                                      bool previous_discarding_oversized_line,
                                                      const QByteArray& previous_anchor,
                                                      const std::optional<std::array<uint64_t, 4>>& previous_identity,
                                                      const std::atomic_bool& cancelled)
{
    if (cancelled.load(std::memory_order_relaxed)) return {};
    if (full_load || previous_file_size < 0) {
        return ReadTail(log_path, load_limit, cancelled);
    }

    const QString path_str = QString::fromStdString(log_path.utf8string());
    QFile file(path_str);
    ReadResult result;
    if (!file.open(QIODevice::ReadOnly)) {
        result.error_message = fs::exists(log_path)
            ? QObject::tr("Could not open debug log file: %1").arg(path_str)
            : QObject::tr("Debug log file not found: %1").arg(path_str);
        return result;
    }
    result.file_opened = true;
    result.file_identity = FileIdentity(file);

    const qint64 snapshot_size = file.size();
    bool continuity_valid = result.file_identity && previous_identity
        && (*result.file_identity)[0] == (*previous_identity)[0]
        && (*result.file_identity)[1] == (*previous_identity)[1]
        && (snapshot_size != previous_file_size || result.file_identity == previous_identity)
        && snapshot_size >= previous_file_size
        && previous_partial.size() <= previous_file_size;
    if (continuity_valid && previous_file_size > 0) {
        continuity_valid = !previous_anchor.isEmpty()
            && file.seek(previous_file_size - previous_anchor.size())
            && file.read(previous_anchor.size()) == previous_anchor;
    }
    if (!continuity_valid) {
        file.close();
        result = ReadTail(log_path, load_limit, cancelled);
        result.continuity_lost = result.file_opened;
        return result;
    }

    const qint64 appended_size = snapshot_size - previous_file_size;
    if (appended_size > MAX_DELTA_BYTES
        || previous_partial.size() > MAX_DELTA_BYTES - appended_size) {
        file.close();
        return ReadTail(log_path, load_limit, cancelled);
    }

    if (cancelled.load(std::memory_order_relaxed)
        || !file.seek(previous_file_size)) {
        return {};
    }
    const QByteArray appended = file.read(appended_size);
    if (appended.size() != appended_size) {
        file.close();
        result = ReadTail(log_path, load_limit, cancelled);
        result.continuity_lost = result.file_opened;
        return result;
    }

    QByteArray combined;
    qint64 combined_offset{previous_file_size - previous_partial.size()};
    if (previous_discarding_oversized_line) {
        const qsizetype newline = appended.indexOf('\n');
        if (newline < 0) {
            result.full_snapshot = false;
            result.file_size = snapshot_size;
            result.file_anchor = ReadAnchor(file, snapshot_size);
            result.discarding_oversized_line = true;
            return result;
        }
        combined = appended.mid(newline + 1);
        combined_offset = previous_file_size + newline + 1;
    } else {
        combined = previous_partial + appended;
    }

    const qsizetype last_newline = combined.lastIndexOf('\n');
    result.full_snapshot = false;
    result.file_size = snapshot_size;
    result.file_anchor = ReadAnchor(file, snapshot_size);
    if (last_newline < 0) {
        if (combined.size() <= kMaxLogLineBytes) {
            result.trailing_partial = combined;
        } else {
            result.discarding_oversized_line = true;
        }
        return result;
    }

    const qsizetype complete_size = last_newline + 1;
    result.trailing_partial = combined.mid(complete_size);
    if (result.trailing_partial.size() > kMaxLogLineBytes) {
        result.trailing_partial.clear();
        result.discarding_oversized_line = true;
    }
    result.lines = ParseCompleteLines(
        combined.first(complete_size),
        combined_offset,
        std::min(load_limit, kMaxLoadLimit) + 1,
        cancelled);
    result.has_more_lines = result.lines.size() > load_limit;
    return result;
}

DebugLogModel::ReadResult DebugLogModel::ReadTail(const fs::path& log_path,
                                                 int load_limit,
                                                 const std::atomic_bool& cancelled)
{
    ReadResult result;
    if (cancelled.load(std::memory_order_relaxed)) return result;

    const QString path_str = QString::fromStdString(log_path.utf8string());
    QFile file(path_str);
    if (!file.open(QIODevice::ReadOnly)) {
        result.error_message = fs::exists(log_path)
            ? QObject::tr("Could not open debug log file: %1").arg(path_str)
            : QObject::tr("Debug log file not found: %1").arg(path_str);
        return result;
    }

    result.file_opened = true;
    result.file_identity = FileIdentity(file);
    result.full_snapshot = true;
    result.snapshot_limit = std::min(load_limit, kMaxLoadLimit);
    result.file_size = file.size();
    result.file_anchor = ReadAnchor(file, result.file_size);

    qint64 complete_end{-1};
    qint64 cursor = result.file_size;
    qint64 scanned{0};
    while (cursor > 0) {
        if (cancelled.load(std::memory_order_relaxed)) return {};
        if (scanned >= MAX_DELTA_BYTES) {
            result.memory_limited = result.has_more_lines = true;
            result.discarding_oversized_line = true;
            return result;
        }
        const qint64 start = std::max(qint64{0}, cursor - TAIL_READ_BLOCK_SIZE);
        if (!file.seek(start)) return {};
        const QByteArray chunk = file.read(cursor - start);
        scanned += cursor - start;
        if (chunk.size() != cursor - start) return {};
        const qsizetype last_newline = chunk.lastIndexOf('\n');
        if (last_newline >= 0) {
            complete_end = start + last_newline + 1;
            break;
        }
        cursor = start;
    }

    const qint64 partial_start = std::max(qint64{0}, complete_end);
    const qint64 partial_size = result.file_size - partial_start;
    if (partial_size > kMaxLogLineBytes) {
        result.discarding_oversized_line = true;
    } else if (partial_size > 0) {
        if (!file.seek(partial_start)) return {};
        result.trailing_partial = file.read(partial_size);
        if (result.trailing_partial.size() != partial_size) return {};
    }
    if (complete_end < 0) return result;

    const int target = std::min(load_limit, kMaxLoadLimit) + 1;
    QList<LogLine> newest_first;
    qsizetype retained_bytes{0};
    bool byte_limited{false};
    newest_first.reserve(target);
    QByteArray carry;
    bool discarding_oversized_line{false};
    cursor = complete_end;

    while (cursor > 0 && newest_first.size() < target) {
        if (cancelled.load(std::memory_order_relaxed)) return {};
        if (scanned >= MAX_DELTA_BYTES) { byte_limited = true; break; }
        const qint64 start = std::max(qint64{0}, cursor - TAIL_READ_BLOCK_SIZE);
        if (!file.seek(start)) return {};
        const QByteArray chunk = file.read(cursor - start);
        scanned += cursor - start;
        if (chunk.size() != cursor - start) return {};

        QByteArray data;
        if (discarding_oversized_line) {
            const qsizetype preceding_newline = chunk.lastIndexOf('\n');
            if (preceding_newline < 0) { cursor = start; continue; }
            data = chunk.first(preceding_newline + 1);
            discarding_oversized_line = false;
        } else {
            data = chunk + carry;
        }

        QByteArray complete_segment;
        qint64 segment_offset{start};
        if (start == 0) {
            complete_segment = data;
            carry.clear();
        } else {
            const qsizetype first_newline = data.indexOf('\n');
            if (first_newline < 0) {
                if (data.size() > kMaxLogLineBytes) {
                    carry.clear();
                    discarding_oversized_line = true;
                } else {
                    carry = data;
                }
                cursor = start;
                continue;
            }
            complete_segment = data.mid(first_newline + 1);
            segment_offset = start + first_newline + 1;
            carry = data.first(first_newline + 1);
            if (carry.size() > kMaxLogLineBytes) {
                carry.clear();
                discarding_oversized_line = true;
            }
        }

        QList<LogLine> parsed = ParseCompleteLines(
            complete_segment,
            segment_offset,
            target - newest_first.size(),
            cancelled);
        for (auto& line : parsed) {
            const qsizetype bytes = sizeof(LogLine) + 2 * (line.message.size() + line.timestamp.size());
            if (retained_bytes + bytes > MAX_DELTA_BYTES) { byte_limited = true; break; }
            retained_bytes += bytes;
            newest_first.append(std::move(line));
        }
        if (byte_limited) break;
        cursor = start;
    }

    result.has_more_lines = byte_limited || newest_first.size() > load_limit;
    if (newest_first.size() > load_limit) newest_first.removeLast();
    result.memory_limited = byte_limited;
    result.lines = std::move(newest_first);
    return result;
}

QList<DebugLogModel::LogLine> DebugLogModel::ParseCompleteLines(
    const QByteArray& bytes,
    qint64 base_offset,
    int max_filtered_lines,
    const std::atomic_bool& cancelled)
{
    QList<LogLine> result;
    result.reserve(std::min<int>(max_filtered_lines, 1024));
    qsizetype scan_end = bytes.size();
    while (scan_end > 0 && result.size() < max_filtered_lines) {
        if (cancelled.load(std::memory_order_relaxed)) return {};
        const qsizetype terminator = bytes.at(scan_end - 1) == '\n' ? scan_end - 1 : scan_end;
        const qsizetype previous_newline = terminator > 0 ? bytes.lastIndexOf('\n', terminator - 1) : -1;
        const qsizetype start = previous_newline + 1;
        const qsizetype line_size = terminator - start;
        if (line_size <= kMaxLogLineBytes) {
            QByteArray raw = bytes.mid(start, line_size);
            if (raw.endsWith('\r')) raw.chop(1);

            LogLine entry;
            entry.source_offset = base_offset + start;
            QString raw_message;
            const QString line = QString::fromUtf8(raw);
            const QRegularExpressionMatch match = TIMESTAMP_RX.match(line);
            if (match.hasMatch()) {
                entry.timestamp = FormatTime(match.captured(1));
                raw_message = match.captured(3);
                if (line.startsWith(QLatin1String("[*]"))) {
                    raw_message.prepend(QStringLiteral("[*] "));
                }
            } else {
                raw_message = line;
            }
            PopulateParsedFields(entry, raw_message);
            if (!entry.message.isEmpty() || !entry.timestamp.isEmpty()) {
                result.append(std::move(entry));
            }
        }

        if (previous_newline < 0) break;
        scan_end = previous_newline + 1;
    }
    return result;
}

std::shared_ptr<DebugLogModel::Update> DebugLogModel::Reduce(State& state, ReadResult read,
    bool did_read, int limit, const QString& filter, bool warnings_only, bool force_reset,
    const QString& path)
{
    auto result = std::make_shared<Update>();
    result->did_read = did_read;
    result->file_opened = read.file_opened;
    result->error = read.error_message;
    const QFileInfo info(path);
    result->watch_file = info.isFile() ? path : QString{};
    result->watch_parent = info.absolutePath();
    if (did_read && read.file_opened) {
        state.file_identity = read.file_identity;
        state.file_size = read.file_size;
        state.partial = std::move(read.trailing_partial);
        state.oversized = read.discarding_oversized_line;
        state.anchor = std::move(read.file_anchor);
        if (read.full_snapshot) {
            if (read.lines.size() > limit) read.lines.resize(limit);
            std::reverse(read.lines.begin(), read.lines.end());
            state.all = std::move(read.lines);
            state.loaded_limit = std::min(read.snapshot_limit, limit);
            state.has_more = read.has_more_lines;
            state.memory_limited = read.memory_limited;
        } else {
            result->newly_completed = read.lines.size();
            std::reverse(read.lines.begin(), read.lines.end());
            state.all.append(read.lines);
            state.has_more |= read.has_more_lines;
        }
        force_reset |= read.continuity_lost;
    }
    qsizetype bytes{0};
    int keep{0};
    bool byte_limited{false};
    for (int i = state.all.size() - 1; i >= 0 && keep < limit; --i) {
        const auto& line = state.all[i];
        const qsizetype size = sizeof(LogLine) + 2 * (line.message.size() + line.timestamp.size());
        if (bytes + size > MAX_DELTA_BYTES) { byte_limited = true; break; }
        bytes += size;
        ++keep;
    }
    if (keep < state.all.size()) {
        state.all = state.all.last(keep);
        state.has_more = true;
    }
    state.memory_limited |= byte_limited;
    state.loaded_limit = std::min(state.loaded_limit, limit);
    result->has_more = state.has_more && limit < kMaxLoadLimit;
    result->loaded_limit = state.loaded_limit;

    auto display = std::make_shared<QList<LogLine>>();
    qsizetype display_bytes{0};
    bool display_limited{state.memory_limited};
    for (auto entry = state.all.crbegin(); entry != state.all.crend(); ++entry) {
        const auto& line = *entry;
        if (warnings_only && !line.is_error && !line.is_warning) continue;
        if (!filter.isEmpty()) {
            const QString searchable = line.timestamp + QLatin1Char(' ') +
                (line.is_error ? QStringLiteral("error ") : line.is_warning ? QStringLiteral("warning ") : QStringLiteral("regular ")) + line.message;
            if (!searchable.contains(filter, Qt::CaseInsensitive)) continue;
        }
        QList<LogLine> chunks;
        for (qsizetype offset = 0, chunk = 0; offset < std::max(qsizetype{1}, line.message.size()); ++chunk) {
            auto row = line;
            qsizetype count = std::min(qsizetype{1024}, line.message.size() - offset);
            if (count > 0 && offset + count < line.message.size() && line.message[offset + count - 1].isHighSurrogate()) --count;
            row.message = line.message.mid(offset, count);
            row.chunk = chunk;
            if (chunk) row.timestamp.clear();
            chunks.append(std::move(row));
            offset += std::max(qsizetype{1}, count);
        }
        bool full{false};
        for (auto row = chunks.crbegin(); row != chunks.crend(); ++row) {
            const qsizetype row_bytes = sizeof(LogLine) + 2 * (row->message.size() + row->timestamp.size());
            if (display->size() >= kMaxLoadLimit - 1 || display_bytes + row_bytes > MAX_DELTA_BYTES - 1024) {
                full = display_limited = true;
                break;
            }
            display_bytes += row_bytes;
            display->append(*row);
        }
        if (full) break;
    }
    std::reverse(display->begin(), display->end());
    if (display_limited) {
        LogLine notice;
        notice.message = QObject::tr("[Older output omitted by the viewer limit. Open debug.log for the full log.]");
        display->prepend(std::move(notice));
    }
    if (!force_reset) {
        std::map<std::pair<qint64, int>, int> positions;
        for (int i = 0; i < display->size(); ++i) {
            positions.insert_or_assign({display->at(i).source_offset, display->at(i).chunk}, i);
        }
        for (int i = 0; i < state.display.size(); ++i) {
            const auto& row = state.display.at(i);
            const auto found = positions.find({row.source_offset, row.chunk});
            if (found == positions.cend() || !(row == display->at(found->second))) continue;
            result->old_start = i;
            result->new_start = found->second;
            while (i + result->common < state.display.size() && found->second + result->common < display->size()
                   && state.display.at(i + result->common) == display->at(found->second + result->common)) {
                ++result->common;
            }
            break;
        }
    }
    result->force_reset = force_reset || (did_read && read.full_snapshot && state.display.isEmpty());
    state.display = *display;
    result->display = std::move(display);
    return result;
}

void DebugLogModel::connectFileWatcher()
{
    connect(&m_watcher, &QFileSystemWatcher::fileChanged,
            this, [this](const QString&) {
                if (!m_active || m_stopped) return;
                watchLogPath();
                m_debounce.start();
            });
    connect(&m_watcher, &QFileSystemWatcher::directoryChanged,
            this, [this](const QString&) {
                if (!m_active || m_stopped) return;
                watchLogPath();
                m_debounce.start();
            });
}

void DebugLogModel::watchLogPath()
{
    if (!m_active || m_stopped || !m_log_to_file) return;
    const auto files = m_watcher.files();
    if (!m_watch_file.isEmpty() && !files.contains(m_watch_file)) m_watcher.addPath(m_watch_file);
    if (!m_watch_file.isEmpty() && m_watcher.files().contains(m_watch_file)) {
        if (const auto dirs = m_watcher.directories(); !dirs.isEmpty()) m_watcher.removePaths(dirs);
        return;
    }
    if (!files.isEmpty()) m_watcher.removePaths(files);
    if (!m_watch_parent.isEmpty() && !m_watcher.directories().contains(m_watch_parent)) {
        m_watcher.addPath(m_watch_parent);
    }
}

void DebugLogModel::PopulateParsedFields(LogLine& entry, const QString& raw_message)
{
    QString remaining = raw_message.trimmed();
    QStringList preserved_prefixes;
    entry.is_error = false;
    entry.is_warning = false;

    while (true) {
        const QRegularExpressionMatch prefix_match = BRACKET_PREFIX_RX.match(remaining);
        if (!prefix_match.hasMatch()) break;

        const QString original = QStringLiteral("[%1]").arg(prefix_match.captured(1));
        const QString value = prefix_match.captured(1).trimmed().toLower();
        bool recognised{false};

        if (IsLogLevel(value)) {
            entry.is_error = value == QLatin1String("error");
            entry.is_warning = value == QLatin1String("warning");
            recognised = true;
        } else {
            const qsizetype separator = value.indexOf(QLatin1Char(':'));
            if (separator > 0 && value.indexOf(QLatin1Char(':'), separator + 1) < 0) {
                const QString category = value.first(separator);
                const QString level = value.sliced(separator + 1);
                if (IsLogCategory(category) && IsLogLevel(level)) {
                    entry.is_error = level == QLatin1String("error");
                    entry.is_warning = level == QLatin1String("warning");
                    recognised = true;
                }
            } else if (IsLogCategory(value)) {
                recognised = true;
            }
        }

        if (!recognised) preserved_prefixes.append(original);
        remaining.remove(0, prefix_match.capturedLength());
        remaining = remaining.trimmed();
    }

    const QRegularExpressionMatch legacy_match = LEGACY_LEVEL_RX.match(remaining);
    if (legacy_match.hasMatch()) {
        entry.is_error = legacy_match.captured(1).compare(QLatin1String("ERROR"), Qt::CaseInsensitive) == 0;
        entry.is_warning = !entry.is_error;
        remaining = legacy_match.captured(2).trimmed();
    }

    if (!preserved_prefixes.isEmpty()) {
        remaining.prepend(preserved_prefixes.join(QLatin1Char(' ')) + QLatin1Char(' '));
    }
    entry.message = remaining.trimmed();
}

QString DebugLogModel::FormatTime(const QString& utc_seconds)
{
    const QDateTime utc_time = QDateTime::fromString(utc_seconds + QLatin1Char('Z'), Qt::ISODate);
    return utc_time.isValid()
        ? utc_time.toLocalTime().toString(QStringLiteral("HH:mm:ss"))
        : utc_seconds.right(8);
}
