// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/models/monospaceoutputmodel.h>
#include <qml/models/debuglogmodel.h>
#include <qml/models/rpcconsolemodel.h>
#include <qml/guithread.h>
#include <qml/executor.h>

#include <QTextCursor>
#include <QTextDocument>
#include <QTextDocumentFragment>
#include <QCoreApplication>
#include <QGuiApplication>
#include <QClipboard>
#include <algorithm>
#include <QHash>
#include <atomic>
#include <mutex>
#include <optional>

namespace {
constexpr qsizetype SOURCE_ROW_CHARS{8192};
constexpr qsizetype SOURCE_CHARS{4 * 1024 * 1024};
constexpr qsizetype SNAPSHOT_BYTES{8 * 1024 * 1024};
constexpr int OUTPUT_ROWS{50'000};
constexpr int ROW_CHARS{1024};
constexpr int SEARCH_MATCHES{10'000};

QVariant DebugLogField(const DebugLogModel::LogLine& line, const QString& role)
{
    if (role == QLatin1String("message")) return line.message;
    if (role == QLatin1String("timestamp")) return line.timestamp;
    if (role == QLatin1String("isError")) return line.is_error;
    if (role == QLatin1String("isWarning")) return line.is_warning;
    return {};
}

QVariant RpcRowField(const RpcOutputListModel::Row& row, const QString& role)
{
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

template <typename Work, typename Done, typename Failed>
bool SubmitOutput(const UiServices::Callbacks& callbacks, Work work, Done done, Failed failed)
{
    if (!callbacks.utility) return false;
    auto packet = execution::MakeTask(std::move(work), std::move(done), std::move(failed));
    return callbacks.utility->post([packet = std::move(packet)] {
        packet->execute();
        packet->deliver();
    });
}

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
    //! Kept rows, in the new rows, whose source row or entry bounds moved.
    //! Their text is unchanged, so only those roles change.
    int moved_first{-1};
    int moved_last{-1};

    //! Rows match by what they show. A shift or a longer entry moves their
    //! positions, which are reported through moved_first and moved_last.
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
        // Rows that only moved still need their new positions.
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

struct MonospaceOutputModel::SharedState {
    struct UpdateRecord { quint64 generation{0}; quint64 base_version{0}; Diff diff{}; std::shared_ptr<const Rows> rows; bool truncated{false}; QString error; };
    struct CopyUpdate { quint64 generation; std::shared_ptr<const QString> text; };
    struct SearchUpdate { quint64 revision; std::shared_ptr<const Matches> matches; bool limited; bool reset; };
    std::function<void()> notify;
    std::mutex mutex;
    bool closed{false}, notice{false};
    std::optional<UpdateRecord> update_record;
    std::optional<CopyUpdate> copy;
    std::optional<SearchUpdate> search;
    void wake()
    {
        bool send;
        { std::lock_guard lock{mutex}; send = !closed && !std::exchange(notice, true); }
        if (send) try { notify(); } catch (...) { std::lock_guard lock{mutex}; notice = false; }
    }
    void publish(UpdateRecord value)
    {
        UpdateRecord old{};
        {
            std::lock_guard lock{mutex};
            if (closed) return;
            if (update_record) old = std::move(*update_record);
            update_record = std::move(value);
        }
        old = {}; wake();
    }
    void publishSearch(SearchUpdate value)
    {
        std::optional<SearchUpdate> old;
        { std::lock_guard lock{mutex}; if (closed) return; old = std::exchange(search, std::move(value)); }
        old.reset(); wake();
    }
    void publishCopy(CopyUpdate value) {
        std::optional<CopyUpdate> old;
        { std::lock_guard lock{mutex}; if (closed) return; old = std::exchange(copy, std::move(value)); }
        old.reset(); wake();
    }
};

struct MonospaceOutputModel::Snapshot {
    struct Source { QString text, left, right; int category; bool continuation{false}; QVariant group; int source_row{-1}; };
    std::atomic_bool cancelled{false};
    quint64 generation{0}, source_revision{0}, base_version{0};
    qsizetype source_chars{0}, bytes{0};
    bool rich{false}, truncated{false};
    std::shared_ptr<const Rows> previous;
    Diff diff{};
    Rows rows;
    //! Group value per captured source row, for entry bounds.
    QHash<int, QVariant> entry_keys;
};

struct MonospaceOutputModel::Search {
    std::atomic_bool cancelled{false};
    quint64 revision{0};
    QString text;
    std::shared_ptr<const Rows> rows;
    std::shared_ptr<Matches> matches;
    bool reset{false}, limited{false};
};

MonospaceOutputModel::MonospaceOutputModel(QObject* parent) : QAbstractListModel(parent)
{
    m_refresh_timer.setSingleShot(true);
    m_refresh_timer.setInterval(0);
    connect(&m_refresh_timer, &QTimer::timeout, this, &MonospaceOutputModel::startCapture);
    useCallbacks({});
}

MonospaceOutputModel::~MonospaceOutputModel() { close(); }

void MonospaceOutputModel::setServices(UiServices* services)
{
    if (!services || m_display || m_closed) return;
    m_display = services;
    connect(services, &UiServices::closed, this, &MonospaceOutputModel::close);
    Q_EMIT servicesChanged();
    if (services->isClosed()) close();
    else useCallbacks(services->callbacks(), services->offGuiDelete());
}

void MonospaceOutputModel::useCallbacks(Services services, execution::OffGuiDelete off_gui_delete)
{
    if (m_shared) {
        if (m_snapshot) { m_snapshot->cancelled = true; m_snapshot.reset(); }
        if (m_search) { m_search->cancelled = true; m_search.reset(); }
        m_rows.reset(); m_matches.reset();
        m_visible_start = 0; m_visible_count = 0; ++m_rows_version;
        std::optional<SharedState::UpdateRecord> update_record;
        std::optional<SharedState::SearchUpdate> result;
        std::optional<SharedState::CopyUpdate> copy;
        { std::lock_guard lock{m_shared->mutex}; m_shared->closed = true;
          update_record = std::exchange(m_shared->update_record, {}); result = std::exchange(m_shared->search, {}); copy = std::exchange(m_shared->copy, {}); }
    }
    m_services = std::move(services);
    m_off_gui_delete = std::move(off_gui_delete);
    if (!m_services.post) m_services.post = guithread::QueuedPost();
    m_shared = std::make_shared<SharedState>();
    const QPointer<MonospaceOutputModel> observer{this};
    m_shared->notify = [post = m_services.post, observer] {
        const auto turn = [observer] { if (observer) observer->publish(); };
        post(turn);
    };
    refresh();
}

void MonospaceOutputModel::close()
{
    if (std::exchange(m_closed, true)) return;
    m_refresh_timer.stop();
    if (m_snapshot) { m_snapshot->cancelled = true; m_snapshot.reset(); }
    if (m_search) { m_search->cancelled = true; m_search.reset(); }
    m_rows.reset(); m_matches.reset();
    m_visible_start = 0; m_visible_count = 0; ++m_rows_version;
    std::optional<SharedState::UpdateRecord> update_record;
    std::optional<SharedState::SearchUpdate> search_result;
    std::optional<SharedState::CopyUpdate> copy;
    { std::lock_guard lock{m_shared->mutex}; m_shared->closed = true; update_record = std::exchange(m_shared->update_record, {}); search_result = std::exchange(m_shared->search, {}); copy = std::exchange(m_shared->copy, {}); }
    // Quiet boundary: no scene/model signals while the application stops accepting new requests.
}

int MonospaceOutputModel::rowCount(const QModelIndex& parent) const { return parent.isValid() || !m_rows ? 0 : m_visible_count; }
QVariant MonospaceOutputModel::data(const QModelIndex& index, int role) const
{
    if (!index.isValid() || !m_rows || index.row() < 0 || index.row() >= m_visible_count) return {};
    const auto& row = m_rows->at(m_visible_start + index.row());
    switch (role) {
    case ContentRole: return row.content;
    case PlainContentRole: return row.plain;
    case EntryFirstRole: return row.entry_first;
    case EntryLastRole: return row.entry_last;
    case SourceRowRole: return row.source_row;
    case LeftRole: return row.left;
    case RightRole: return row.right;
    case CategoryRole: return row.category;
    default: return {};
    }
}
QHash<int, QByteArray> MonospaceOutputModel::roleNames() const
{
    return {{ContentRole, "content"}, {PlainContentRole, "plainContent"}, {LeftRole, "leftText"}, {RightRole, "rightText"}, {CategoryRole, "category"}, {EntryFirstRole, "entryFirst"}, {EntryLastRole, "entryLast"}, {SourceRowRole, "sourceRow"}};
}

void MonospaceOutputModel::setSourceModel(QAbstractItemModel* source)
{
    if (m_source == source) return;
    if (m_source) disconnect(m_source, nullptr, this, nullptr);
    m_source = source;
    if (source) {
        const auto changed = [this] { ++m_source_revision; refresh(); };
        connect(source, &QAbstractItemModel::modelReset, this, changed);
        connect(source, &QAbstractItemModel::rowsInserted, this, changed);
        connect(source, &QAbstractItemModel::rowsRemoved, this, changed);
        connect(source, &QAbstractItemModel::dataChanged, this, changed);
        connect(source, &QAbstractItemModel::layoutChanged, this, changed);
        connect(source, &QObject::destroyed, this, changed);
    }
    ++m_source_revision; refresh(); Q_EMIT sourceModelChanged();
}
#define OUTPUT_ROLE_SETTER(Name, Member) \
void MonospaceOutputModel::Name(const QString& role) { if (Member == role) return; Member = role.left(128); ++m_source_revision; refresh(); Q_EMIT sourceModelChanged(); }
OUTPUT_ROLE_SETTER(setContentRole, m_content_role)
OUTPUT_ROLE_SETTER(setLeftRole, m_left_role)
OUTPUT_ROLE_SETTER(setRightRole, m_right_role)
OUTPUT_ROLE_SETTER(setCategoryRole, m_category_role)
OUTPUT_ROLE_SETTER(setGroupRole, m_group_role)
#undef OUTPUT_ROLE_SETTER
void MonospaceOutputModel::setRichText(bool rich) { if (m_rich == rich) return; m_rich = rich; ++m_source_revision; refresh(); Q_EMIT sourceModelChanged(); }
void MonospaceOutputModel::setActive(bool active)
{
    if (m_active == active || m_closed) return;
    m_active = active;
    if (active) refresh();
    else {
        m_refresh_timer.stop();
        if (m_snapshot) { m_snapshot->cancelled = true; m_snapshot.reset(); }
        if (m_search) { m_search->cancelled = true; m_search.reset(); }
        beginResetModel(); m_rows.reset(); m_visible_start = 0; m_visible_count = 0; ++m_rows_version; endResetModel();
        m_matches.reset(); m_match_index = -1;
        m_busy = m_search_busy = false;
        Q_EMIT countChanged(); Q_EMIT searchChanged(); Q_EMIT currentMatchChanged(); Q_EMIT changed();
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
    if (!m_services.utility || !m_off_gui_delete) { m_error = tr("Output is temporarily unavailable."); m_busy = false; Q_EMIT changed(); return; }
    if (m_snapshot) { m_snapshot->cancelled = true; m_snapshot.reset(); }
    auto snapshot = execution::DeleteOffGui<Snapshot>(m_off_gui_delete, [] { return std::make_unique<Snapshot>(); });
    if (!snapshot) { m_error = tr("Output is temporarily unavailable."); m_busy = false; Q_EMIT changed(); return; }
    snapshot->generation = ++m_generation; snapshot->source_revision = m_source_revision; snapshot->rich = m_rich;
    snapshot->base_version = m_rows_version;
    snapshot->previous = m_rows;

    // O(1) immutable snapshot handoff for DebugLogModel and RpcOutputListModel;
    // single-turn synchronous capture fallback for generic QAbstractItemModel sources.
    DebugLogModel::Snapshot debug_snapshot;
    std::shared_ptr<const RpcOutputListModel::Batch> rpc_snapshot;
    QVector<Snapshot::Source> input;
    const QString content_role = m_content_role, left_role = m_left_role, right_role = m_right_role,
                  category_role = m_category_role, group_role = m_group_role;
    const QString long_line_notice = tr("\n[Long output line omitted beyond viewer limit.]");

    if (auto* log = qobject_cast<DebugLogModel*>(m_source.data())) {
        debug_snapshot = log->snapshot();
    } else if (auto* rpc = qobject_cast<RpcOutputListModel*>(m_source.data())) {
        rpc_snapshot = rpc->snapshot();
    }

    if (!debug_snapshot && !rpc_snapshot && m_source) {
        const int count = m_source->rowCount();
        const int first_row = std::max(0, count - OUTPUT_ROWS);
        snapshot->truncated = count > OUTPUT_ROWS;
        const auto roles = m_source->roleNames();
        const auto role_id = [&](const QString& name) { return name.isEmpty() ? -1 : roles.key(name.toUtf8(), -1); };
        const int continuation_id = role_id(QStringLiteral("continuation"));
        const int text_id = role_id(content_role), left_id = role_id(left_role), right_id = role_id(right_role),
                  category_id = role_id(category_role), group_id = role_id(group_role);
        for (int source_row = count - 1; source_row >= first_row; --source_row) {
            const auto index = m_source->index(source_row, 0);
            const auto original = m_source->data(index, text_id).toString();
            auto text = original.left(SOURCE_ROW_CHARS);
            if (text.size() < original.size()) { text += long_line_notice; snapshot->truncated = true; }
            if (snapshot->source_chars + text.size() > SOURCE_CHARS) { snapshot->truncated = true; break; }
            snapshot->source_chars += text.size();
            input.append({std::move(text),
                left_id < 0 ? QString{} : m_source->data(index, left_id).toString().left(128),
                right_id < 0 ? QString{} : m_source->data(index, right_id).toString().left(128),
                category_id < 0 ? -1 : m_source->data(index, category_id).toInt(),
                continuation_id >= 0 && m_source->data(index, continuation_id).toBool(),
                group_id < 0 ? QVariant{} : m_source->data(index, group_id), source_row});
        }
    }

    m_snapshot = snapshot; m_busy = true; m_error.clear(); Q_EMIT changed();

    const auto shared_state = m_shared;
    const auto accepted = SubmitOutput(m_services,
        [snapshot, debug_snapshot = std::move(debug_snapshot), rpc_snapshot = std::move(rpc_snapshot),
         input = std::move(input), content_role, left_role, right_role, category_role, group_role, long_line_notice]() mutable {
            if (snapshot->cancelled) return false;
            auto append_source = [&](const auto& field_of, int count) {
                const int first_row = std::max(0, count - OUTPUT_ROWS);
                if (count > OUTPUT_ROWS) snapshot->truncated = true;
                for (int source_row = count - 1; source_row >= first_row; --source_row) {
                    if (snapshot->cancelled) return;
                    const auto original = field_of(source_row, content_role).toString();
                    auto text = original.left(SOURCE_ROW_CHARS);
                    if (text.size() < original.size()) { text += long_line_notice; snapshot->truncated = true; }
                    if (snapshot->source_chars + text.size() > SOURCE_CHARS) { snapshot->truncated = true; break; }
                    snapshot->source_chars += text.size();
                    input.append({std::move(text),
                        left_role.isEmpty() ? QString{} : field_of(source_row, left_role).toString().left(128),
                        right_role.isEmpty() ? QString{} : field_of(source_row, right_role).toString().left(128),
                        category_role.isEmpty() ? -1 : field_of(source_row, category_role).toInt(),
                        field_of(source_row, QStringLiteral("continuation")).toBool(),
                        group_role.isEmpty() ? QVariant{} : field_of(source_row, group_role), source_row});
                }
            };
            if (debug_snapshot) {
                append_source([&](int row, const QString& role) { return DebugLogField(debug_snapshot->at(row), role); },
                              int(debug_snapshot->size()));
            } else if (rpc_snapshot) {
                append_source([&](int row, const QString& role) { return RpcRowField(rpc_snapshot->at(row), role); },
                              int(rpc_snapshot->size()));
            }
            if (snapshot->cancelled) return false;
            for (const auto& source : input) {
                if (snapshot->cancelled) return false;
                // A request and its reply are separate entries; 0 or no value groups nothing.
                if (const auto key = source.group.toString(); !key.isEmpty() && key != QLatin1String("0"))
                    snapshot->entry_keys.insert(source.source_row, QStringLiteral("%1:%2").arg(key).arg(source.category));
                std::optional<QTextDocument> document; // Only rich text needs a document.
                QString plain = source.text;
                if (snapshot->rich) { document.emplace(); document->setHtml(source.text); plain = document->toPlainText(); }
                QVector<Row> chunks;
                int start{0};
                do {
                    int end = std::min(start + ROW_CHARS, int(plain.size()));
                    const auto newline = plain.indexOf(QLatin1Char('\n'), start);
                    if (newline >= 0 && newline < end) end = newline;
                    if (end > start && end < plain.size() && plain[end - 1].isHighSurrogate() && plain[end].isLowSurrogate()) --end;
                    const auto text = plain.mid(start, end - start);
                    QString content = snapshot->rich ? FragmentHtml(*document, start, end) : text;
                    if (content.size() > SOURCE_ROW_CHARS) { content = text.toHtmlEscaped(); snapshot->truncated = true; }
                    const qsizetype bytes = sizeof(Row) + 2 * (content.size() + text.size() + source.left.size() + source.right.size());
                    if (snapshot->bytes + bytes > SNAPSHOT_BYTES || snapshot->rows.size() + chunks.size() >= OUTPUT_ROWS) { snapshot->truncated = true; break; }
                    snapshot->bytes += bytes;
                    chunks.append({std::move(content), text, start == 0 ? source.left : QString{}, start == 0 ? source.right : QString{}, source.category,
                        start == 0 ? source.continuation : plain[start - 1] != QLatin1Char('\n'), -1, -1, source.source_row, source.group});
                    start = end + (newline == end ? 1 : 0);
                    if (start == end && end == plain.size()) break;
                } while (start <= plain.size());
                for (auto it = chunks.crbegin(); it != chunks.crend(); ++it) snapshot->rows.append(*it);
            }
            std::reverse(snapshot->rows.begin(), snapshot->rows.end());
            // Entry bounds off the GUI thread. Each source row and each run of
            // equal group values forms an entry; without a group role, rows
            // split from one source row still belong together.
            auto& rows = snapshot->rows;
            for (int first = 0; first < rows.size();) {
                int last = first;
                while (last + 1 < rows.size() && (rows[last + 1].source_row == rows[first].source_row ||
                        (snapshot->entry_keys.value(rows[last + 1].source_row).isValid() &&
                         snapshot->entry_keys.value(rows[last + 1].source_row) == snapshot->entry_keys.value(rows[first].source_row)))) ++last;
                for (int row = first; row <= last; ++row) { rows[row].entry_first = first; rows[row].entry_last = last; }
                first = last + 1;
            }
            if (snapshot->previous) snapshot->diff = Diff::compute(*snapshot->previous, snapshot->rows);
            snapshot->previous.reset();
            return true;
        },
        [shared_state, snapshot, off_gui_delete = m_off_gui_delete](bool done) {
            if (!done || snapshot->cancelled) { snapshot->previous.reset(); return; }
            auto rows = execution::DeleteOffGui<Rows>(off_gui_delete, [&] {
                return std::make_unique<Rows>(std::move(snapshot->rows));
            });
            if (!rows) { shared_state->publish({snapshot->generation, 0, {}, {}, false, tr("Output could not be prepared.")}); return; }
            shared_state->publish({snapshot->generation, snapshot->base_version, snapshot->diff, std::move(rows), snapshot->truncated, {}});
        },
        [shared_state, snapshot](std::exception_ptr) {
            snapshot->previous.reset();
            shared_state->publish({snapshot->generation, 0, {}, {}, false, tr("Output could not be prepared.")});
        });
    if (!accepted) { m_busy = false; m_error = tr("Output could not be shown."); Q_EMIT changed(); }
}

void MonospaceOutputModel::publish()
{
    // Take one update kind per GUI turn. Unprocessed large values stay
    // shared state-owned across reentrant Qt signals and are tracked by the services.
    const auto shared_state = m_shared;
    std::optional<SharedState::UpdateRecord> update_record;
    std::optional<SharedState::SearchUpdate> result;
    std::optional<SharedState::CopyUpdate> copy;
    {
        std::lock_guard lock{shared_state->mutex}; shared_state->notice = false;
        if (shared_state->update_record) update_record = std::exchange(shared_state->update_record, {});
        else if (shared_state->search) result = std::exchange(shared_state->search, {});
        else copy = std::exchange(shared_state->copy, {});
    }
    if (m_closed || !m_active) return;
    const QPointer<MonospaceOutputModel> observer{this};
    if (update_record) {
        if (update_record->generation == m_generation) {
            m_busy = false; m_error = update_record->error; m_truncated = update_record->truncated;
            if (m_snapshot && m_snapshot->generation == update_record->generation) m_snapshot.reset();
            if (update_record->rows) {
                bool keep_selection{true}, shifted{false};
                {
                    const auto previous = m_rows;
                    const auto same_row = [&](int row) {
                        return row >= 0 && previous && row < previous->size() && row < update_record->rows->size()
                            && previous->at(row).plain == update_record->rows->at(row).plain && previous->at(row).source_row == update_record->rows->at(row).source_row;
                    };
                    keep_selection = !hasSelection() || (same_row(m_anchor_row) && same_row(m_focus_row));
                    shifted = previous && !previous->isEmpty() && !same_row(0);
                }
                const bool diff_valid = update_record->base_version == m_rows_version && bool(m_rows) &&
                    m_visible_start == 0 && m_visible_count == static_cast<int>(m_rows->size());
                const auto diff = diff_valid ? update_record->diff : Diff{};
                bool rows_changed{true};
                bool count_changed{true};
                switch (diff.kind) {
                case Diff::Kind::Unchanged:
                    rows_changed = false;
                    count_changed = false;
                    break;
                case Diff::Kind::Append:
                    beginInsertRows({}, diff.start, diff.start + diff.count - 1);
                    if (!observer) return;
                    if (m_closed) { endInsertRows(); return; }
                    m_rows = std::move(update_record->rows);
                    m_visible_start = 0; m_visible_count = static_cast<int>(m_rows->size()); ++m_rows_version;
                    endInsertRows();
                    if (!observer || m_closed) return;
                    break;
                case Diff::Kind::RemoveTail:
                    beginRemoveRows({}, diff.start, diff.start + diff.count - 1);
                    if (!observer) return;
                    if (m_closed) { endRemoveRows(); return; }
                    m_rows = std::move(update_record->rows);
                    m_visible_start = 0; m_visible_count = static_cast<int>(m_rows->size()); ++m_rows_version;
                    endRemoveRows();
                    if (!observer || m_closed) return;
                    break;
                case Diff::Kind::ChangeRange:
                    m_rows = std::move(update_record->rows);
                    m_visible_start = 0; m_visible_count = static_cast<int>(m_rows->size()); ++m_rows_version;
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
                    if (!observer || m_closed || !m_active || update_record->generation != m_generation) return;
                    if (diff.extra > 0) {
                        beginInsertRows({}, kept, kept + diff.extra - 1);
                        if (!observer) return;
                        if (m_closed) { endInsertRows(); return; }
                        m_rows = std::move(update_record->rows);
                        m_visible_start = 0; m_visible_count = static_cast<int>(m_rows->size()); ++m_rows_version;
                        endInsertRows();
                        if (!observer || m_closed) return;
                    } else {
                        m_rows = std::move(update_record->rows);
                        m_visible_start = 0; m_visible_count = static_cast<int>(m_rows->size()); ++m_rows_version;
                    }
                    break;
                }
                case Diff::Kind::EditAndAppend: {
                    const int old_n = m_visible_count;
                    beginInsertRows({}, old_n, old_n + diff.extra - 1);
                    if (!observer) return;
                    if (m_closed) { endInsertRows(); return; }
                    m_rows = std::move(update_record->rows);
                    m_visible_start = 0; m_visible_count = static_cast<int>(m_rows->size()); ++m_rows_version;
                    endInsertRows();
                    if (!observer || m_closed || !m_active || update_record->generation != m_generation) return;
                    if (diff.count > 0) Q_EMIT dataChanged(index(diff.start), index(diff.start + diff.count - 1));
                    if (!observer || m_closed) return;
                    break;
                }
                case Diff::Kind::EditAndRemoveTail: {
                    const int new_n = m_visible_count - diff.extra;
                    beginRemoveRows({}, new_n, m_visible_count - 1);
                    if (!observer) return;
                    if (m_closed) { endRemoveRows(); return; }
                    m_rows = std::move(update_record->rows);
                    m_visible_start = 0; m_visible_count = static_cast<int>(m_rows->size()); ++m_rows_version;
                    endRemoveRows();
                    if (!observer || m_closed || !m_active || update_record->generation != m_generation) return;
                    if (diff.count > 0) Q_EMIT dataChanged(index(diff.start), index(diff.start + diff.count - 1));
                    if (!observer || m_closed) return;
                    break;
                }
                case Diff::Kind::Reset:
                    beginResetModel();
                    if (!observer) return;
                    if (m_closed) { endResetModel(); return; }
                    m_rows = std::move(update_record->rows);
                    m_visible_start = 0; m_visible_count = static_cast<int>(m_rows->size()); ++m_rows_version;
                    endResetModel();
                    if (!observer || m_closed) return;
                    break;
                }
                if (diff.kind != Diff::Kind::Reset && diff.kind != Diff::Kind::Unchanged && diff.moved_first >= 0 &&
                    diff.moved_last < static_cast<int>(m_rows->size())) {
                    Q_EMIT dataChanged(index(diff.moved_first), index(diff.moved_last), {EntryFirstRole, EntryLastRole, SourceRowRole});
                    if (!observer || m_closed) return;
                }
                if (shifted) { Q_EMIT rowsShifted(); if (!observer || m_closed) return; }
                if (!keep_selection) { m_anchor_row = m_focus_row = -1; Q_EMIT selectionChanged(); if (!observer || m_closed) return; }
                if (count_changed) {
                    Q_EMIT countChanged(); if (!observer || m_closed) return;
                }
                if (rows_changed) {
                    search(false); if (!observer || m_closed) return;
                }
            }
            Q_EMIT changed(); if (!observer || m_closed) return;
        }
    }
    if (result) {
        if (result->revision == m_search_revision) {
            m_matches = std::move(result->matches);
            m_search_busy = false; m_search_limited = result->limited;
            m_match_index = searchResultCount() == 0 ? -1 : result->reset || m_match_index < 0 ? 0 : std::min(m_match_index, searchResultCount() - 1);
            Q_EMIT searchChanged(); if (!observer || m_closed) return;
            Q_EMIT currentMatchChanged(); if (!observer || m_closed) return;
        }
    }
    if (copy) {
        const bool copied = copy->generation == m_generation && bool(copy->text) && QGuiApplication::clipboard();
        if (copied) QGuiApplication::clipboard()->setText(*copy->text);
        copy.reset();
        if (!observer || m_closed) return;
        if (!copied) { m_error = tr("Output could not be copied."); Q_EMIT changed(); if (!observer || m_closed) return; }
        Q_EMIT copyFinished(copied); if (!observer || m_closed) return;
    }
    bool remaining{false};
    { std::lock_guard lock{shared_state->mutex}; remaining = shared_state->update_record || shared_state->search || shared_state->copy; }
    if (remaining) shared_state->wake();
}

void MonospaceOutputModel::setSearchText(const QString& text)
{
    const auto bounded = text.left(256);
    if (m_search_text == bounded) return;
    m_search_text = bounded; search(true); Q_EMIT searchChanged();
}

void MonospaceOutputModel::search(bool reset)
{
    if (m_search) { m_search->cancelled = true; m_search.reset(); }
    ++m_search_revision;
    if (m_closed || !m_active || m_search_text.isEmpty() || !m_rows) {
        m_matches.reset(); m_match_index = -1; m_search_busy = m_search_limited = false;
        Q_EMIT searchChanged(); Q_EMIT currentMatchChanged(); return;
    }
    auto work = execution::DeleteOffGui<Search>(m_off_gui_delete, [] { return std::make_unique<Search>(); });
    auto matches = execution::DeleteOffGui<Matches>(m_off_gui_delete, [] { return std::make_unique<Matches>(); });
    if (!work || !matches) { m_search_busy = false; m_search_limited = true; Q_EMIT searchChanged(); return; }
    work->revision = m_search_revision; work->text = m_search_text; work->rows = m_rows; work->matches = std::move(matches); work->reset = reset;
    m_search = work; m_search_busy = true;
    const auto shared_state = m_shared;
    const auto accepted = SubmitOutput(m_services, [work] {
        for (int row = 0; !work->cancelled && row < work->rows->size(); ++row) {
            const auto& text = work->rows->at(row).plain;
            int start{0};
            while ((start = text.indexOf(work->text, start, Qt::CaseInsensitive)) >= 0) {
                if (work->matches->size() >= SEARCH_MATCHES) { work->limited = true; return true; }
                work->matches->append({row, start, start + int(work->text.size())});
                start += work->text.size();
            }
        }
        return !work->cancelled;
    }, [shared_state, work](bool done) {
        if (done && !work->cancelled) shared_state->publishSearch({work->revision, work->matches, work->limited, work->reset});
    }, [shared_state, work](std::exception_ptr) {
        shared_state->publishSearch({work->revision, std::make_shared<const Matches>(), true, work->reset});
    });
    if (!accepted) { m_search_busy = false; m_search_limited = true; Q_EMIT searchChanged(); }
}

void MonospaceOutputModel::copyAll()
{
    if (m_closed || !m_active || !m_rows) { Q_EMIT copyFinished(false); return; }
    const auto shared_state = m_shared;
    const auto generation = m_generation;
    const auto submitted = SubmitOutput(m_services, [rows = m_rows, off_gui_delete = m_off_gui_delete] {
        QString text;
        for (int row = 0; row < rows->size(); ++row) {
            const auto& value = rows->at(row);
            if (row && !value.continuation) text += QLatin1Char('\n');
            text += value.plain;
        }
        return execution::DeleteOffGui<QString>(off_gui_delete, [&] {
            return std::make_unique<QString>(std::move(text));
        });
    }, [shared_state, generation](std::shared_ptr<const QString> text) { shared_state->publishCopy({generation, std::move(text)}); },
    [shared_state, generation](std::exception_ptr) { shared_state->publishCopy({generation, {}}); });
    if (!submitted) Q_EMIT copyFinished(false);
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
    m_anchor_row = m_focus_row = -1; m_anchor_position = m_focus_position = 0;
    Q_EMIT selectionChanged();
}
void MonospaceOutputModel::copySelection()
{
    if (m_closed || !m_active || !hasSelection()) { Q_EMIT copyFinished(false); return; }
    const auto shared_state = m_shared;
    const auto generation = m_generation;
    const int first = selectionStartRow(), last = selectionEndRow(), start = selectionStartPosition(), end = selectionEndPosition();
    const auto submitted = SubmitOutput(m_services, [rows = m_rows, first, last, start, end, off_gui_delete = m_off_gui_delete] {
        QString text;
        for (int row = first; row <= last && row < rows->size(); ++row) {
            const auto& value = rows->at(row);
            if (row > first && !value.continuation) text += QLatin1Char('\n');
            const int from = row == first ? start : 0;
            const int to = row == last ? end : value.plain.size();
            text += value.plain.mid(from, std::max(0, to - from));
        }
        return execution::DeleteOffGui<QString>(off_gui_delete, [&] {
            return std::make_unique<QString>(std::move(text));
        });
    }, [shared_state, generation](std::shared_ptr<const QString> text) { shared_state->publishCopy({generation, std::move(text)}); },
    [shared_state, generation](std::exception_ptr) { shared_state->publishCopy({generation, {}}); });
    if (!submitted) Q_EMIT copyFinished(false);
}
QVariantMap MonospaceOutputModel::rowInfo(int row) const
{
    if (!m_rows || row < 0 || row >= m_rows->size()) return {};
    const auto& value = m_rows->at(row);
    return {{QStringLiteral("entryFirst"), value.entry_first}, {QStringLiteral("entryLast"), value.entry_last},
            {QStringLiteral("sourceRow"), value.source_row}, {QStringLiteral("group"), value.group},
            {QStringLiteral("category"), value.category}};
}
