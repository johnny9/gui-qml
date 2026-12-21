// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/models/monospaceoutputmodel.h>
#include <qml/executor.h>
#include <qml/guithread.h>
#include <qml/offguideleter.h>

#include <QClipboard>
#include <QGuiApplication>
#include <QHash>
#include <QTextCursor>
#include <QTextDocument>
#include <QTextDocumentFragment>

#include <algorithm>
#include <atomic>
#include <optional>
#include <utility>

namespace {
constexpr qsizetype SOURCE_ROW_CHARS{8192};
constexpr qsizetype SOURCE_CHARS{4 * 1024 * 1024};
constexpr qsizetype SNAPSHOT_BYTES{8 * 1024 * 1024};
constexpr int OUTPUT_ROWS{50'000};
constexpr int ROW_CHARS{1024};
constexpr int SEARCH_MATCHES{10'000};

template <typename T>
struct OffGuiPayload {
    std::shared_ptr<execution::WorkerQueue> cleanup;
    std::shared_ptr<const T> value;

    OffGuiPayload() = default;
    OffGuiPayload(std::shared_ptr<execution::WorkerQueue> q, std::shared_ptr<const T> v)
        : cleanup(std::move(q)), value(std::move(v)) {}
    OffGuiPayload(OffGuiPayload&&) noexcept = default;
    OffGuiPayload& operator=(OffGuiPayload&& other) noexcept
    {
        if (this != &other) {
            release();
            cleanup = std::move(other.cleanup);
            value = std::move(other.value);
        }
        return *this;
    }
    OffGuiPayload(const OffGuiPayload&) = delete;
    OffGuiPayload& operator=(const OffGuiPayload&) = delete;
    ~OffGuiPayload() { release(); }

    std::shared_ptr<const T> take() { return std::exchange(value, {}); }
    void release()
    {
        if (value) execution::DropOffGui(cleanup, std::exchange(value, {}));
    }
};

struct SourceEntry {
    QString text, left, right;
    int category{-1};
    bool continuation{false};
    QVariant group;
    int source_row{-1};
};

QString FragmentHtml(QTextDocument& document, int start, int end)
{
    QTextCursor cursor{&document};
    cursor.setPosition(start);
    cursor.setPosition(end, QTextCursor::KeepAnchor);
    QString html = cursor.selection().toHtml();
    const auto begin = html.indexOf(QStringLiteral("<!--StartFragment-->"));
    const auto finish = html.indexOf(QStringLiteral("<!--EndFragment-->"));
    if (begin >= 0 && finish >= begin) return html.mid(begin + 20, finish - begin - 20);
    const auto body = html.indexOf(QLatin1Char('>'), html.indexOf(QStringLiteral("<body")));
    const auto close = html.lastIndexOf(QStringLiteral("</body>"));
    return body >= 0 && close > body ? html.mid(body + 1, close - body - 1) : html;
}
} // namespace

struct MonospaceOutputModel::Diff {
    enum class Kind { Reset, Unchanged, Append, RemoveTail, ChangeRange, ShiftAppend, EditAndAppend, EditAndRemoveTail };
    Kind kind{Kind::Reset};
    int start{0};
    int count{0};
    int extra{0};
    int moved_first{-1};
    int moved_last{-1};

    static bool same(const Row& a, const Row& b)
    {
        return a.content == b.content && a.plain == b.plain && a.left == b.left && a.right == b.right &&
               a.category == b.category && a.continuation == b.continuation;
    }

    static Diff compute(const Rows& prev, const Rows& next)
    {
        Diff diff{compare(prev, next)};
        if (diff.kind == Kind::Reset) return diff;
        const int old_n = int(prev.size());
        const int new_n = int(next.size());
        const auto note = [&](int old_row, int new_row) {
            const Row& a{prev[old_row]};
            const Row& b{next[new_row]};
            if (a.source_row == b.source_row && a.entry_first == b.entry_first && a.entry_last == b.entry_last && a.group == b.group) return;
            diff.moved_first = diff.moved_first < 0 ? new_row : std::min(diff.moved_first, new_row);
            diff.moved_last = std::max(diff.moved_last, new_row);
        };
        if (diff.kind == Kind::ShiftAppend) {
            for (int row = 0; row < old_n - diff.count; ++row) note(diff.count + row, row);
        } else {
            int prefix{0};
            for (; prefix < old_n && prefix < new_n && same(prev[prefix], next[prefix]); ++prefix) note(prefix, prefix);
            for (int suffix = 0; prefix + suffix < old_n && prefix + suffix < new_n &&
                                 same(prev[old_n - 1 - suffix], next[new_n - 1 - suffix]); ++suffix) {
                note(old_n - 1 - suffix, new_n - 1 - suffix);
            }
        }
        if (diff.kind == Kind::Unchanged && diff.moved_first >= 0) {
            return {Kind::ChangeRange, diff.moved_first, diff.moved_last - diff.moved_first + 1, 0, -1, -1};
        }
        return diff;
    }

private:
    static Diff compare(const Rows& prev, const Rows& next)
    {
        const int old_n = int(prev.size());
        const int new_n = int(next.size());
        if (old_n == 0 && new_n == 0) return {Kind::Unchanged, 0, 0, 0};
        if (old_n == 0 || new_n == 0) return {Kind::Reset, 0, 0, 0};

        int prefix{0};
        while (prefix < old_n && prefix < new_n && same(prev[prefix], next[prefix])) ++prefix;
        if (prefix == old_n && prefix == new_n) return {Kind::Unchanged, 0, 0, 0};
        if (prefix == old_n && new_n > old_n) return {Kind::Append, old_n, new_n - old_n, 0};
        if (prefix == new_n && old_n > new_n) return {Kind::RemoveTail, new_n, old_n - new_n, 0};

        if (old_n >= 2) {
            const int max_shift = std::min(old_n - 1, 256);
            for (int shift = 1; shift <= max_shift; ++shift) {
                const int kept = old_n - shift;
                if (kept > new_n) continue;
                if (!same(prev[shift], next[0]) || !same(prev[old_n - 1], next[kept - 1])) continue;
                if (std::equal(prev.cbegin() + shift, prev.cend(), next.cbegin(), same)) {
                    return {Kind::ShiftAppend, 0, shift, new_n - kept};
                }
            }
        }

        int suffix{0};
        while (prefix + suffix < old_n && prefix + suffix < new_n &&
               same(prev[old_n - 1 - suffix], next[new_n - 1 - suffix])) {
            ++suffix;
        }
        if (prefix == 0 && suffix == 0) return {Kind::Reset, 0, 0, 0};
        const int old_mid = old_n - prefix - suffix;
        const int new_mid = new_n - prefix - suffix;
        if (old_mid == new_mid) return {Kind::ChangeRange, prefix, old_mid, 0};
        if (suffix == 0) {
            if (new_n > old_n) return {Kind::EditAndAppend, prefix, old_n - prefix, new_n - old_n};
            return {Kind::EditAndRemoveTail, prefix, new_n - prefix, old_n - new_n};
        }
        return {Kind::Reset, 0, 0, 0};
    }
};

struct MonospaceOutputModel::CaptureResult {
    quint64 base_version{0};
    Diff diff{};
    OffGuiPayload<Rows> rows;
    bool truncated{false};
    bool cancelled{false};
    QString error;
};

struct MonospaceOutputModel::SearchResult {
    OffGuiPayload<Matches> matches;
    bool limited{false};
    bool reset{false};
    bool cancelled{false};
};

struct MonospaceOutputModel::CopyResult {
    OffGuiPayload<QString> text;
};

MonospaceOutputModel::MonospaceOutputModel(QObject* parent) : QAbstractListModel(parent)
{
    m_refresh_timer.setSingleShot(true);
    m_refresh_timer.setInterval(0);
    connect(&m_refresh_timer, &QTimer::timeout, this, &MonospaceOutputModel::startCapture);
}

MonospaceOutputModel::~MonospaceOutputModel() { close(); }

void MonospaceOutputModel::setServices(UiServices* services)
{
    if (!services || m_display || m_closed) return;
    m_display = services;
    connect(services, &UiServices::closed, this, &MonospaceOutputModel::close);
    Q_EMIT servicesChanged();
    if (services->isClosed()) {
        close();
        return;
    }
    m_services = services->callbacks();
    const auto post = m_services.post ? m_services.post : guithread::QueuedPost();
    if (m_services.utility) {
        m_capture_task = std::make_unique<execution::AsyncTask>(
            m_services.utility,
            [this] { if (!m_closed && !m_suppress_busy) Q_EMIT changed(); },
            post);
        m_search_task = std::make_unique<execution::AsyncTask>(
            m_services.utility,
            [this] { if (!m_closed && !m_suppress_busy) Q_EMIT searchChanged(); },
            post);
        m_copy_task = std::make_unique<execution::AsyncTask>(m_services.utility, nullptr, post);
    }
    refresh();
}

std::shared_ptr<execution::WorkerQueue> MonospaceOutputModel::cleanupQueue() const
{
    return m_services.cleanup ? m_services.cleanup : m_services.utility;
}

void MonospaceOutputModel::close()
{
    if (std::exchange(m_closed, true)) return;
    m_refresh_timer.stop();
    if (m_capture_task) m_capture_task->close();
    if (m_search_task) m_search_task->close();
    if (m_copy_task) m_copy_task->close();
    const auto cleanup = cleanupQueue();
    execution::DropOffGui(cleanup, std::exchange(m_rows, {}));
    execution::DropOffGui(cleanup, std::exchange(m_matches, {}));
    m_visible_start = 0;
    m_visible_count = 0;
    ++m_rows_version;
}

int MonospaceOutputModel::rowCount(const QModelIndex& parent) const
{
    return parent.isValid() || !m_rows ? 0 : m_visible_count;
}

QVariant MonospaceOutputModel::data(const QModelIndex& index, int role) const
{
    if (!index.isValid() || !m_rows || index.row() < 0 || index.row() >= m_visible_count) return {};
    const auto& row = m_rows->at(m_visible_start + index.row());
    switch (role) {
    case ContentRole:      return row.content;
    case PlainContentRole: return row.plain;
    case EntryFirstRole:   return row.entry_first;
    case EntryLastRole:    return row.entry_last;
    case SourceRowRole:    return row.source_row;
    case LeftRole:         return row.left;
    case RightRole:        return row.right;
    case CategoryRole:     return row.category;
    default:               return {};
    }
}

QHash<int, QByteArray> MonospaceOutputModel::roleNames() const
{
    return {
        {ContentRole,      "content"},
        {PlainContentRole, "plainContent"},
        {LeftRole,         "leftText"},
        {RightRole,        "rightText"},
        {CategoryRole,     "category"},
        {EntryFirstRole,   "entryFirst"},
        {EntryLastRole,    "entryLast"},
        {SourceRowRole,    "sourceRow"},
    };
}

void MonospaceOutputModel::setSourceModel(QAbstractItemModel* source)
{
    if (m_source == source) return;
    if (m_source) disconnect(m_source, nullptr, this, nullptr);
    m_source = source;
    if (source) {
        const auto on_changed = [this] { refresh(); };
        connect(source, &QAbstractItemModel::modelReset, this, on_changed);
        connect(source, &QAbstractItemModel::rowsInserted, this, on_changed);
        connect(source, &QAbstractItemModel::rowsRemoved, this, on_changed);
        connect(source, &QAbstractItemModel::dataChanged, this, on_changed);
        connect(source, &QAbstractItemModel::layoutChanged, this, on_changed);
        connect(source, &QObject::destroyed, this, on_changed);
    }
    refresh();
    Q_EMIT sourceModelChanged();
}

#define OUTPUT_ROLE_SETTER(Name, Member) \
void MonospaceOutputModel::Name(const QString& role) \
{ \
    if (Member == role) return; \
    Member = role.left(128); \
    refresh(); \
    Q_EMIT sourceModelChanged(); \
}
OUTPUT_ROLE_SETTER(setContentRole, m_content_role)
OUTPUT_ROLE_SETTER(setLeftRole, m_left_role)
OUTPUT_ROLE_SETTER(setRightRole, m_right_role)
OUTPUT_ROLE_SETTER(setCategoryRole, m_category_role)
OUTPUT_ROLE_SETTER(setGroupRole, m_group_role)
#undef OUTPUT_ROLE_SETTER

void MonospaceOutputModel::setRichText(bool rich)
{
    if (m_rich == rich) return;
    m_rich = rich;
    refresh();
    Q_EMIT sourceModelChanged();
}

void MonospaceOutputModel::setActive(bool active)
{
    if (m_active == active || m_closed) return;
    m_active = active;
    if (active) {
        refresh();
    } else {
        m_refresh_timer.stop();
        m_suppress_busy = true;
        if (m_capture_task) m_capture_task->discard();
        if (m_search_task) m_search_task->discard();
        if (m_copy_task) m_copy_task->discard();
        m_suppress_busy = false;
        const auto cleanup = cleanupQueue();
        beginResetModel();
        execution::DropOffGui(cleanup, std::exchange(m_rows, {}));
        m_visible_start = 0;
        m_visible_count = 0;
        ++m_rows_version;
        endResetModel();
        execution::DropOffGui(cleanup, std::exchange(m_matches, {}));
        m_match_index = -1;
        Q_EMIT countChanged();
        Q_EMIT searchChanged();
        Q_EMIT currentMatchChanged();
        Q_EMIT changed();
    }
    Q_EMIT activeChanged();
}

void MonospaceOutputModel::refresh()
{
    if (!m_active || m_closed) return;
    m_refresh_timer.start();
}

void MonospaceOutputModel::startCapture()
{
    if (!m_active || m_closed) return;
    if (!m_capture_task) {
        m_error = tr("Output is temporarily unavailable.");
        Q_EMIT changed();
        return;
    }
    if (m_copy_task) m_copy_task->discard();

    const auto cleanup = cleanupQueue();
    const quint64 base_version = m_rows_version;
    auto previous = m_rows;
    const bool rich = m_rich;
    const QString content_role = m_content_role;
    const QString left_role = m_left_role;
    const QString right_role = m_right_role;
    const QString category_role = m_category_role;
    const QString group_role = m_group_role;
    const QString long_line_notice = tr("\n[Long output line omitted beyond viewer limit.]");

    std::shared_ptr<const MonospaceOutputSnapshot> source_snapshot;
    QVector<SourceEntry> input;
    qsizetype source_chars{0};
    bool initial_truncated{false};

    if (const auto* provider = dynamic_cast<const MonospaceOutputSource*>(m_source.data())) {
        source_snapshot = provider->monospaceSnapshot();
    }
    if (!source_snapshot && m_source) {
        const int count = m_source->rowCount();
        const int first_row = std::max(0, count - OUTPUT_ROWS);
        initial_truncated = count > OUTPUT_ROWS;
        const auto roles = m_source->roleNames();
        const auto role_id = [&](const QString& name) { return name.isEmpty() ? -1 : roles.key(name.toUtf8(), -1); };
        const int continuation_id = role_id(QStringLiteral("continuation"));
        const int text_id = role_id(content_role);
        const int left_id = role_id(left_role);
        const int right_id = role_id(right_role);
        const int category_id = role_id(category_role);
        const int group_id = role_id(group_role);
        for (int source_row = count - 1; source_row >= first_row; --source_row) {
            const auto index = m_source->index(source_row, 0);
            const auto original = m_source->data(index, text_id).toString();
            auto text = original.left(SOURCE_ROW_CHARS);
            if (text.size() < original.size()) { text += long_line_notice; initial_truncated = true; }
            if (source_chars + text.size() > SOURCE_CHARS) { initial_truncated = true; break; }
            source_chars += text.size();
            input.append({std::move(text),
                left_id < 0 ? QString{} : m_source->data(index, left_id).toString().left(128),
                right_id < 0 ? QString{} : m_source->data(index, right_id).toString().left(128),
                category_id < 0 ? -1 : m_source->data(index, category_id).toInt(),
                continuation_id >= 0 && m_source->data(index, continuation_id).toBool(),
                group_id < 0 ? QVariant{} : m_source->data(index, group_id),
                source_row});
        }
    }

    m_error.clear();
    const bool accepted = m_capture_task->replace(
        [cleanup, base_version, previous = std::move(previous), source_snapshot = std::move(source_snapshot),
         input = std::move(input), source_chars, initial_truncated, rich, content_role, left_role,
         right_role, category_role, group_role, long_line_notice](const std::atomic_bool& cancel) mutable -> CaptureResult {
            CaptureResult out;
            out.base_version = base_version;
            out.truncated = initial_truncated;
            if (cancel.load(std::memory_order_acquire)) { out.cancelled = true; return out; }

            if (source_snapshot) {
                const int count = source_snapshot->count();
                const int first_row = std::max(0, count - OUTPUT_ROWS);
                if (count > OUTPUT_ROWS) out.truncated = true;
                for (int source_row = count - 1; source_row >= first_row; --source_row) {
                    if (cancel.load(std::memory_order_acquire)) { out.cancelled = true; return out; }
                    const auto original = source_snapshot->field(source_row, content_role).toString();
                    auto text = original.left(SOURCE_ROW_CHARS);
                    if (text.size() < original.size()) { text += long_line_notice; out.truncated = true; }
                    if (source_chars + text.size() > SOURCE_CHARS) { out.truncated = true; break; }
                    source_chars += text.size();
                    input.append({std::move(text),
                        left_role.isEmpty() ? QString{} : source_snapshot->field(source_row, left_role).toString().left(128),
                        right_role.isEmpty() ? QString{} : source_snapshot->field(source_row, right_role).toString().left(128),
                        category_role.isEmpty() ? -1 : source_snapshot->field(source_row, category_role).toInt(),
                        source_snapshot->field(source_row, QStringLiteral("continuation")).toBool(),
                        group_role.isEmpty() ? QVariant{} : source_snapshot->field(source_row, group_role),
                        source_row});
                }
            }

            auto rows = std::make_shared<Rows>();
            QHash<int, QVariant> entry_keys;
            qsizetype bytes{0};
            for (const auto& source : input) {
                if (cancel.load(std::memory_order_acquire)) { out.cancelled = true; return out; }
                if (const auto key = source.group.toString(); !key.isEmpty() && key != QLatin1String("0")) {
                    entry_keys.insert(source.source_row, QStringLiteral("%1:%2").arg(key).arg(source.category));
                }
                std::optional<QTextDocument> document;
                QString plain = source.text;
                if (rich) { document.emplace(); document->setHtml(source.text); plain = document->toPlainText(); }
                QVector<Row> chunks;
                int start{0};
                do {
                    int end = std::min(start + ROW_CHARS, int(plain.size()));
                    const auto newline = plain.indexOf(QLatin1Char('\n'), start);
                    if (newline >= 0 && newline < end) end = newline;
                    if (end > start && end < plain.size() && plain[end - 1].isHighSurrogate() && plain[end].isLowSurrogate()) --end;
                    const auto text = plain.mid(start, end - start);
                    QString content = rich ? FragmentHtml(*document, start, end) : text;
                    if (content.size() > SOURCE_ROW_CHARS) { content = text.toHtmlEscaped(); out.truncated = true; }
                    const qsizetype row_bytes = sizeof(Row) + 2 * (content.size() + text.size() + source.left.size() + source.right.size());
                    if (bytes + row_bytes > SNAPSHOT_BYTES || rows->size() + chunks.size() >= OUTPUT_ROWS) { out.truncated = true; break; }
                    bytes += row_bytes;
                    chunks.append({std::move(content), text,
                        start == 0 ? source.left : QString{}, start == 0 ? source.right : QString{},
                        source.category,
                        start == 0 ? source.continuation : plain[start - 1] != QLatin1Char('\n'),
                        -1, -1, source.source_row, source.group});
                    start = end + (newline == end ? 1 : 0);
                    if (start == end && end == plain.size()) break;
                } while (start <= plain.size());
                for (auto it = chunks.crbegin(); it != chunks.crend(); ++it) rows->append(*it);
            }

            std::reverse(rows->begin(), rows->end());
            for (int first = 0; first < rows->size();) {
                int last = first;
                while (last + 1 < rows->size() && ((*rows)[last + 1].source_row == (*rows)[first].source_row ||
                       (entry_keys.value((*rows)[last + 1].source_row).isValid() &&
                        entry_keys.value((*rows)[last + 1].source_row) == entry_keys.value((*rows)[first].source_row)))) {
                    ++last;
                }
                for (int row = first; row <= last; ++row) {
                    (*rows)[row].entry_first = first;
                    (*rows)[row].entry_last = last;
                }
                first = last + 1;
            }
            if (previous) out.diff = Diff::compute(*previous, *rows);
            previous.reset();
            out.rows = OffGuiPayload<Rows>{cleanup, std::move(rows)};
            return out;
        },
        [this](CaptureResult result) { applyCapture(std::move(result)); },
        [this](std::exception_ptr) {
            if (m_closed || !m_active) return;
            m_error = tr("Output could not be prepared.");
            Q_EMIT changed();
        });

    if (!accepted) {
        m_error = tr("Output could not be shown.");
        Q_EMIT changed();
    }
}

void MonospaceOutputModel::applyCapture(CaptureResult result)
{
    if (m_closed || !m_active || result.cancelled) return;
    const auto cleanup = cleanupQueue();
    const QPointer<MonospaceOutputModel> observer{this};

    m_error = result.error;
    m_truncated = result.truncated;
    auto next_rows = result.rows.take();
    if (next_rows) {
        auto previous = m_rows;
        const auto same_row = [&](int row) {
            return row >= 0 && previous && row < previous->size() && row < next_rows->size()
                && previous->at(row).plain == next_rows->at(row).plain
                && previous->at(row).source_row == next_rows->at(row).source_row;
        };
        const bool keep_selection = !hasSelection() || (same_row(m_anchor_row) && same_row(m_focus_row));
        const bool shifted = previous && !previous->isEmpty() && !same_row(0);

        const bool diff_valid = result.base_version == m_rows_version && bool(m_rows)
            && m_visible_start == 0 && m_visible_count == int(m_rows->size());
        const auto diff = diff_valid ? result.diff : Diff{};
        bool rows_changed{true};
        bool count_changed{true};

        switch (diff.kind) {
        case Diff::Kind::Unchanged:
            rows_changed = false;
            count_changed = false;
            execution::DropOffGui(cleanup, std::move(next_rows));
            break;
        case Diff::Kind::Append:
            beginInsertRows({}, diff.start, diff.start + diff.count - 1);
            if (!observer) return;
            if (m_closed) { endInsertRows(); return; }
            m_rows = std::move(next_rows);
            m_visible_start = 0; m_visible_count = int(m_rows->size()); ++m_rows_version;
            endInsertRows();
            if (!observer || m_closed) return;
            break;
        case Diff::Kind::RemoveTail:
            beginRemoveRows({}, diff.start, diff.start + diff.count - 1);
            if (!observer) return;
            if (m_closed) { endRemoveRows(); return; }
            m_rows = std::move(next_rows);
            m_visible_start = 0; m_visible_count = int(m_rows->size()); ++m_rows_version;
            endRemoveRows();
            if (!observer || m_closed) return;
            break;
        case Diff::Kind::ChangeRange:
            m_rows = std::move(next_rows);
            m_visible_start = 0; m_visible_count = int(m_rows->size()); ++m_rows_version;
            count_changed = false;
            Q_EMIT dataChanged(index(diff.start), index(diff.start + diff.count - 1));
            if (!observer || m_closed) return;
            break;
        case Diff::Kind::ShiftAppend: {
            const int kept = m_visible_count - diff.count;
            beginRemoveRows({}, 0, diff.count - 1);
            if (!observer) return;
            if (m_closed) { endRemoveRows(); return; }
            m_visible_start = diff.count; m_visible_count = kept;
            endRemoveRows();
            if (!observer || m_closed || !m_active) return;
            if (diff.extra > 0) {
                beginInsertRows({}, kept, kept + diff.extra - 1);
                if (!observer) return;
                if (m_closed) { endInsertRows(); return; }
                m_rows = std::move(next_rows);
                m_visible_start = 0; m_visible_count = int(m_rows->size()); ++m_rows_version;
                endInsertRows();
                if (!observer || m_closed) return;
            } else {
                m_rows = std::move(next_rows);
                m_visible_start = 0; m_visible_count = int(m_rows->size()); ++m_rows_version;
            }
            break;
        }
        case Diff::Kind::EditAndAppend: {
            const int old_n = m_visible_count;
            beginInsertRows({}, old_n, old_n + diff.extra - 1);
            if (!observer) return;
            if (m_closed) { endInsertRows(); return; }
            m_rows = std::move(next_rows);
            m_visible_start = 0; m_visible_count = int(m_rows->size()); ++m_rows_version;
            endInsertRows();
            if (!observer || m_closed || !m_active) return;
            if (diff.count > 0) Q_EMIT dataChanged(index(diff.start), index(diff.start + diff.count - 1));
            if (!observer || m_closed) return;
            break;
        }
        case Diff::Kind::EditAndRemoveTail: {
            const int new_n = m_visible_count - diff.extra;
            beginRemoveRows({}, new_n, m_visible_count - 1);
            if (!observer) return;
            if (m_closed) { endRemoveRows(); return; }
            m_rows = std::move(next_rows);
            m_visible_start = 0; m_visible_count = int(m_rows->size()); ++m_rows_version;
            endRemoveRows();
            if (!observer || m_closed || !m_active) return;
            if (diff.count > 0) Q_EMIT dataChanged(index(diff.start), index(diff.start + diff.count - 1));
            if (!observer || m_closed) return;
            break;
        }
        case Diff::Kind::Reset:
            beginResetModel();
            if (!observer) return;
            if (m_closed) { endResetModel(); return; }
            m_rows = std::move(next_rows);
            m_visible_start = 0; m_visible_count = int(m_rows->size()); ++m_rows_version;
            endResetModel();
            if (!observer || m_closed) return;
            break;
        }

        if (previous != m_rows) execution::DropOffGui(cleanup, std::move(previous));
        if (diff.kind != Diff::Kind::Reset && diff.kind != Diff::Kind::Unchanged
            && diff.moved_first >= 0 && diff.moved_last < int(m_rows->size())) {
            Q_EMIT dataChanged(index(diff.moved_first), index(diff.moved_last),
                               {EntryFirstRole, EntryLastRole, SourceRowRole});
            if (!observer || m_closed) return;
        }
        if (shifted) { Q_EMIT rowsShifted(); if (!observer || m_closed) return; }
        if (!keep_selection) { m_anchor_row = m_focus_row = -1; Q_EMIT selectionChanged(); if (!observer || m_closed) return; }
        if (count_changed) { Q_EMIT countChanged(); if (!observer || m_closed) return; }
        if (rows_changed) { search(false); if (!observer || m_closed) return; }
    }
    Q_EMIT changed();
}

void MonospaceOutputModel::setSearchText(const QString& text)
{
    const auto bounded = text.left(256);
    if (m_search_text == bounded) return;
    m_search_text = bounded;
    search(true);
    Q_EMIT searchChanged();
}

void MonospaceOutputModel::search(bool reset)
{
    const auto cleanup = cleanupQueue();
    if (m_closed || !m_active || m_search_text.isEmpty() || !m_rows || !m_search_task) {
        if (m_search_task) {
            m_suppress_busy = true;
            m_search_task->discard();
            m_suppress_busy = false;
        }
        execution::DropOffGui(cleanup, std::exchange(m_matches, {}));
        m_match_index = -1;
        m_search_limited = false;
        Q_EMIT searchChanged();
        Q_EMIT currentMatchChanged();
        return;
    }

    const QString query = m_search_text;
    const auto rows = m_rows;
    const bool accepted = m_search_task->replace(
        [cleanup, query, rows, reset](const std::atomic_bool& cancel) -> SearchResult {
            SearchResult out;
            out.reset = reset;
            auto matches = std::make_shared<Matches>();
            for (int row = 0; !cancel.load(std::memory_order_acquire) && row < rows->size(); ++row) {
                const auto& text = rows->at(row).plain;
                int start{0};
                while ((start = text.indexOf(query, start, Qt::CaseInsensitive)) >= 0) {
                    if (matches->size() >= SEARCH_MATCHES) { out.limited = true; break; }
                    matches->append({row, start, start + int(query.size())});
                    start += query.size();
                }
                if (out.limited) break;
            }
            if (cancel.load(std::memory_order_acquire)) { out.cancelled = true; return out; }
            out.matches = OffGuiPayload<Matches>{cleanup, std::move(matches)};
            return out;
        },
        [this](SearchResult result) { applySearch(std::move(result)); },
        [this, reset](std::exception_ptr) {
            SearchResult failed;
            failed.limited = true;
            failed.reset = reset;
            failed.matches = OffGuiPayload<Matches>{cleanupQueue(), std::make_shared<const Matches>()};
            applySearch(std::move(failed));
        });

    if (!accepted) {
        m_search_limited = true;
        Q_EMIT searchChanged();
    }
}

void MonospaceOutputModel::applySearch(SearchResult result)
{
    if (m_closed || !m_active || result.cancelled) return;
    const QPointer<MonospaceOutputModel> observer{this};
    execution::DropOffGui(cleanupQueue(), std::exchange(m_matches, result.matches.take()));
    m_search_limited = result.limited;
    m_match_index = searchResultCount() == 0 ? -1
        : (result.reset || m_match_index < 0 ? 0 : std::min(m_match_index, searchResultCount() - 1));
    Q_EMIT searchChanged();
    if (!observer || m_closed) return;
    Q_EMIT currentMatchChanged();
}

void MonospaceOutputModel::copyAll()
{
    if (m_closed || !m_active || !m_rows || !m_copy_task) { Q_EMIT copyFinished(false); return; }
    const auto cleanup = cleanupQueue();
    const bool accepted = m_copy_task->replace(
        [cleanup, rows = m_rows]() -> CopyResult {
            QString text;
            for (int row = 0; row < rows->size(); ++row) {
                const auto& value = rows->at(row);
                if (row && !value.continuation) text += QLatin1Char('\n');
                text += value.plain;
            }
            return {OffGuiPayload<QString>{cleanup, std::make_shared<const QString>(std::move(text))}};
        },
        [this](CopyResult result) { applyCopy(std::move(result)); },
        [this](std::exception_ptr) { applyCopy({}); });
    if (!accepted) Q_EMIT copyFinished(false);
}

void MonospaceOutputModel::applyCopy(CopyResult result)
{
    if (m_closed || !m_active) return;
    const QPointer<MonospaceOutputModel> observer{this};
    auto text = result.text.take();
    const bool copied = bool(text) && QGuiApplication::clipboard();
    if (copied) QGuiApplication::clipboard()->setText(*text);
    execution::DropOffGui(cleanupQueue(), std::move(text));
    if (!observer || m_closed) return;
    if (!copied) {
        m_error = tr("Output could not be copied.");
        Q_EMIT changed();
        if (!observer || m_closed) return;
    }
    Q_EMIT copyFinished(copied);
}

int MonospaceOutputModel::searchResultCount() const { return m_matches ? m_matches->size() : 0; }
int MonospaceOutputModel::currentSearchRow() const { return m_matches && m_match_index >= 0 ? m_matches->at(m_match_index).row : -1; }
int MonospaceOutputModel::currentSearchStart() const { return m_matches && m_match_index >= 0 ? m_matches->at(m_match_index).start : -1; }
int MonospaceOutputModel::currentSearchEnd() const { return m_matches && m_match_index >= 0 ? m_matches->at(m_match_index).end : -1; }
void MonospaceOutputModel::setMatchIndex(int index) { m_match_index = index; Q_EMIT currentMatchChanged(); }
void MonospaceOutputModel::nextSearchResult() { if (searchResultCount()) setMatchIndex((m_match_index + 1) % searchResultCount()); }
void MonospaceOutputModel::previousSearchResult() { if (searchResultCount()) setMatchIndex((m_match_index + searchResultCount() - 1) % searchResultCount()); }

bool MonospaceOutputModel::hasSelection() const
{
    return m_rows && m_anchor_row >= 0 && m_focus_row >= 0 && (m_anchor_row != m_focus_row || m_anchor_position != m_focus_position);
}
int MonospaceOutputModel::selectionStartRow() const { return !hasSelection() ? -1 : std::min(m_anchor_row, m_focus_row); }
int MonospaceOutputModel::selectionEndRow() const { return !hasSelection() ? -1 : std::max(m_anchor_row, m_focus_row); }
int MonospaceOutputModel::selectionStartPosition() const
{
    if (!hasSelection()) return 0;
    if (m_anchor_row != m_focus_row) return m_anchor_row < m_focus_row ? m_anchor_position : m_focus_position;
    return std::min(m_anchor_position, m_focus_position);
}
int MonospaceOutputModel::selectionEndPosition() const
{
    if (!hasSelection()) return 0;
    if (m_anchor_row != m_focus_row) return m_anchor_row < m_focus_row ? m_focus_position : m_anchor_position;
    return std::max(m_anchor_position, m_focus_position);
}

void MonospaceOutputModel::select(int anchor_row, int anchor_position, int focus_row, int focus_position)
{
    if (!m_rows || m_rows->isEmpty()) { clearSelection(); return; }
    const int last = m_rows->size() - 1;
    const auto bound = [&](int row, int position) {
        row = std::clamp(row, 0, last);
        return std::pair{row, std::clamp(position, 0, int(m_rows->at(row).plain.size()))};
    };
    const auto [ar, ap] = bound(anchor_row, anchor_position);
    const auto [fr, fp] = bound(focus_row, focus_position);
    if (ar == m_anchor_row && ap == m_anchor_position && fr == m_focus_row && fp == m_focus_position) return;
    m_anchor_row = ar; m_anchor_position = ap; m_focus_row = fr; m_focus_position = fp;
    Q_EMIT selectionChanged();
}

void MonospaceOutputModel::selectRows(int first_row, int last_row)
{
    if (!m_rows || m_rows->isEmpty()) return;
    last_row = std::clamp(last_row, 0, int(m_rows->size()) - 1);
    select(first_row, 0, last_row, m_rows->at(last_row).plain.size());
}

void MonospaceOutputModel::clearSelection()
{
    if (m_anchor_row < 0 && m_focus_row < 0) return;
    m_anchor_row = m_focus_row = -1;
    m_anchor_position = m_focus_position = 0;
    Q_EMIT selectionChanged();
}

void MonospaceOutputModel::copySelection()
{
    if (m_closed || !m_active || !hasSelection() || !m_copy_task) { Q_EMIT copyFinished(false); return; }
    const auto cleanup = cleanupQueue();
    const int first = selectionStartRow(), last = selectionEndRow();
    const int start = selectionStartPosition(), end = selectionEndPosition();
    const bool accepted = m_copy_task->replace(
        [cleanup, rows = m_rows, first, last, start, end]() -> CopyResult {
            QString text;
            for (int row = first; row <= last && row < rows->size(); ++row) {
                const auto& value = rows->at(row);
                if (row > first && !value.continuation) text += QLatin1Char('\n');
                const int from = row == first ? start : 0;
                const int to = row == last ? end : value.plain.size();
                text += value.plain.mid(from, std::max(0, to - from));
            }
            return {OffGuiPayload<QString>{cleanup, std::make_shared<const QString>(std::move(text))}};
        },
        [this](CopyResult result) { applyCopy(std::move(result)); },
        [this](std::exception_ptr) { applyCopy({}); });
    if (!accepted) Q_EMIT copyFinished(false);
}

QVariantMap MonospaceOutputModel::rowInfo(int row) const
{
    if (!m_rows || row < 0 || row >= m_rows->size()) return {};
    const auto& value = m_rows->at(row);
    return {
        {QStringLiteral("entryFirst"), value.entry_first},
        {QStringLiteral("entryLast"), value.entry_last},
        {QStringLiteral("sourceRow"), value.source_row},
        {QStringLiteral("group"), value.group},
        {QStringLiteral("category"), value.category},
    };
}
