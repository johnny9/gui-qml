// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#include <qml/models/banlistmodel.h>
#include <qml/datelocale.h>
#include <qml/localeformat.h>
#include <interfaces/node.h>

#include <QDateTime>
#include <QLocale>
#include <QMetaObject>
#include <QPointer>

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace {
bool SameBanRow(const BanRow& a, const BanRow& b)
{
    return a.address == b.address && a.ban_until == b.ban_until;
}
} // namespace

BanListModel::BanListModel(interfaces::Node& node, QObject* parent, bool backend_ready,
                           guithread::Post post,
                           std::shared_ptr<execution::WorkerQueue> node_queue,
                           execution::OffGuiDelete off_gui_delete)
    : QAbstractListModel(parent),
      m_node(node),
      m_off_gui_delete(std::move(off_gui_delete)),
      m_bridge(guithread::MakeGuiObject()),
      m_backend_ready(backend_ready)
{
    if (!post) {
        post = [bridge = m_bridge](std::function<void()> fn) {
            QMetaObject::invokeMethod(bridge.get(), std::move(fn), Qt::QueuedConnection);
        };
    }
    auto reliable_post = guithread::ReliablePost(std::move(post));
    if (node_queue) {
        m_read_task = std::make_unique<execution::AsyncTask>(
            node_queue,
            [this] { if (!m_destroying) Q_EMIT stateChanged(); },
            reliable_post);
        m_unban_task = std::make_unique<execution::AsyncTask>(
            std::move(node_queue),
            std::function<void()>{},
            std::move(reliable_post));
    }
    connect(this, &QAbstractItemModel::rowsInserted, this, &BanListModel::countChanged);
    connect(this, &QAbstractItemModel::rowsRemoved, this, &BanListModel::countChanged);
}

BanListModel::~BanListModel()
{
    m_destroying = true;
    close();
}

void BanListModel::close()
{
    if (std::exchange(m_stopping, true)) return;
    if (m_read_task) m_read_task->close();
    if (m_unban_task) m_unban_task->close();
    m_rows.clear();
}

void BanListModel::beginShutdown() { close(); }

void BanListModel::backendInitialized()
{
    if (m_stopping || m_backend_ready) return;
    m_backend_ready = true;
    refresh();
}

void BanListModel::setError(const QString& error)
{
    if (m_error == error) return;
    m_error = error;
    if (!m_destroying) Q_EMIT readErrorChanged();
}

void BanListModel::refresh()
{
    if (!m_backend_ready || m_stopping || !m_read_task) return;
    auto* node_ptr = &m_node;
    auto off_gui_delete = m_off_gui_delete;
    const bool accepted = m_read_task->refresh(
        [node_ptr, off_gui_delete = std::move(off_gui_delete)]() {
            banmap_t banned;
            if (!node_ptr->getBanned(banned)) throw std::runtime_error("Ban list unavailable");
            const QLocale locale{QmlUtil::GregorianLocale()};
            auto build = [&] {
                auto result = std::make_unique<std::vector<BanRow>>();
                result->reserve(banned.size());
                for (const auto& [subnet, entry] : banned) {
                    BanRow row;
                    row.subnet = subnet;
                    row.address = QString::fromStdString(subnet.ToString());
                    row.ban_until = LocaleFormat::latinDigits(
                        locale.toString(QDateTime::fromSecsSinceEpoch(entry.nBanUntil), QLocale::ShortFormat), locale);
                    result->push_back(std::move(row));
                }
                std::sort(result->begin(), result->end(), [](const BanRow& a, const BanRow& b) {
                    return a.address < b.address;
                });
                return result;
            };
            std::shared_ptr<std::vector<BanRow>> group = off_gui_delete
                ? execution::DeleteOffGui<std::vector<BanRow>>(off_gui_delete, build)
                : std::shared_ptr<std::vector<BanRow>>{build()};
            if (!group) throw std::runtime_error("Ban inventory capacity unavailable");
            std::vector<std::shared_ptr<const BanRow>> rows;
            rows.reserve(group->size());
            for (const auto& row : *group) rows.emplace_back(group, &row);
            return rows;
        },
        [this](std::vector<std::shared_ptr<const BanRow>> rows) {
            if (m_stopping) return;
            const QPointer<BanListModel> guard{this};
            setError({});
            if (!guard || m_stopping) return;
            applyRows(std::move(rows));
        },
        [this](std::exception_ptr error) {
            if (m_stopping) return;
            QString message = tr("Unable to refresh ban list.");
            try {
                if (error) std::rethrow_exception(error);
            } catch (const std::exception& e) {
                message = QString::fromUtf8(e.what()).left(512);
            } catch (...) {
            }
            setError(message);
        });
    if (!accepted) {
        setError(tr("Unable to refresh ban list."));
    }
}

void BanListModel::applyRows(std::vector<std::shared_ptr<const BanRow>> next)
{
    if (m_stopping) return;
    if (m_rows.size() == next.size() &&
        std::equal(m_rows.begin(), m_rows.end(), next.begin(), [](const auto& a, const auto& b) {
            return SameBanRow(*a, *b);
        })) {
        return;
    }

    const QPointer<BanListModel> guard{this};
    if (m_rows.empty() && !next.empty()) {
        beginInsertRows({}, 0, static_cast<int>(next.size()) - 1);
        if (!guard) return;
        m_rows = std::move(next);
        endInsertRows();
        return;
    }
    if (next.empty() && !m_rows.empty()) {
        beginRemoveRows({}, 0, static_cast<int>(m_rows.size()) - 1);
        if (!guard) return;
        m_rows.clear();
        endRemoveRows();
        return;
    }

    std::vector<std::pair<int, int>> remove_ranges;
    {
        size_t i = 0, j = 0;
        while (i < m_rows.size()) {
            while (j < next.size() && next[j]->address < m_rows[i]->address) ++j;
            if (j < next.size() && next[j]->address == m_rows[i]->address) {
                ++i;
                ++j;
            } else {
                const int start = static_cast<int>(i);
                while (i < m_rows.size() && (j >= next.size() || m_rows[i]->address < next[j]->address)) ++i;
                remove_ranges.emplace_back(start, static_cast<int>(i) - 1);
            }
        }
    }
    for (auto it = remove_ranges.rbegin(); it != remove_ranges.rend(); ++it) {
        beginRemoveRows({}, it->first, it->second);
        if (!guard) return;
        m_rows.erase(m_rows.begin() + it->first, m_rows.begin() + it->second + 1);
        endRemoveRows();
        if (!guard || m_stopping) return;
    }

    std::vector<std::pair<int, int>> changed_ranges;
    {
        size_t i = 0, j = 0;
        while (j < next.size()) {
            if (i == m_rows.size() || next[j]->address < m_rows[i]->address) {
                const size_t j_start = j;
                while (j < next.size() && (i == m_rows.size() || next[j]->address < m_rows[i]->address)) ++j;
                const int count = static_cast<int>(j - j_start);
                const int pos = static_cast<int>(i);
                beginInsertRows({}, pos, pos + count - 1);
                if (!guard) return;
                m_rows.insert(m_rows.begin() + pos, next.begin() + static_cast<ptrdiff_t>(j_start),
                              next.begin() + static_cast<ptrdiff_t>(j));
                endInsertRows();
                if (!guard || m_stopping) return;
                i += static_cast<size_t>(count);
            } else {
                if (!SameBanRow(*m_rows[i], *next[j])) {
                    m_rows[i] = next[j];
                    const int row = static_cast<int>(i);
                    if (!changed_ranges.empty() && changed_ranges.back().second + 1 == row) {
                        changed_ranges.back().second = row;
                    } else {
                        changed_ranges.emplace_back(row, row);
                    }
                }
                ++i;
                ++j;
            }
        }
    }
    for (const auto& [first, last] : changed_ranges) {
        Q_EMIT dataChanged(index(first, 0), index(last, 0));
        if (!guard || m_stopping) return;
    }
}

int BanListModel::rowCount(const QModelIndex& parent) const
{
    return parent.isValid() ? 0 : static_cast<int>(m_rows.size());
}

QVariant BanListModel::data(const QModelIndex& index, int role) const
{
    if (!index.isValid() || index.parent().isValid() || index.row() < 0 || index.row() >= rowCount()) return {};
    const auto& row = *m_rows[static_cast<size_t>(index.row())];
    switch (role) {
    case int(BanRoles::AddressRole): return row.address;
    case int(BanRoles::BanUntilRole): return row.ban_until;
    default: return {};
    }
}

Qt::ItemFlags BanListModel::flags(const QModelIndex& index) const
{
    return index.isValid() ? Qt::ItemIsEnabled | Qt::ItemIsSelectable : Qt::NoItemFlags;
}

QHash<int, QByteArray> BanListModel::roleNames() const
{
    return {
        {int(BanRoles::AddressRole), "address"},
        {int(BanRoles::BanUntilRole), "banUntil"},
    };
}

bool BanListModel::unbanAt(int position)
{
    if (m_stopping || !m_backend_ready || !m_unban_task) return false;
    if (position < 0 || position >= rowCount()) return false;
    const CSubNet subnet = m_rows[static_cast<size_t>(position)]->subnet;
    return m_unban_task->tryRun(
        [node = &m_node, subnet] { return node->unban(subnet); },
        [this](bool ok) {
            if (m_stopping) return;
            const QPointer<BanListModel> guard{this};
            refresh();
            if (guard && !m_stopping) Q_EMIT unbanFinished(ok);
        },
        [this](std::exception_ptr) {
            if (m_stopping) return;
            const QPointer<BanListModel> guard{this};
            refresh();
            if (guard && !m_stopping) Q_EMIT unbanFinished(false);
        });
}
