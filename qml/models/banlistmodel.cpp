// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#include <qml/models/banlistmodel.h>
#include <qml/models/sortedlistdiff.h>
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
                           std::shared_ptr<execution::WorkerQueue> node_queue)
    : QAbstractListModel(parent),
      m_node(node),
      m_backend_ready(backend_ready)
{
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
    connect(this, &QAbstractItemModel::modelReset, this, &BanListModel::countChanged);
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
    if (!m_rows.empty()) {
        if (m_destroying) {
            m_rows.clear();
        } else {
            beginResetModel();
            m_rows.clear();
            endResetModel();
        }
    }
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
    const bool accepted = m_read_task->refresh(
        [node_ptr]() {
            banmap_t banned;
            if (!node_ptr->getBanned(banned)) throw std::runtime_error("Ban list unavailable");
            const QLocale locale{QmlUtil::GregorianLocale()};
            auto group = std::make_shared<std::vector<BanRow>>();
            group->reserve(banned.size());
            for (const auto& [subnet, entry] : banned) {
                BanRow row;
                row.subnet = subnet;
                row.address = QString::fromStdString(subnet.ToString());
                row.ban_until = LocaleFormat::latinDigits(
                    locale.toString(QDateTime::fromSecsSinceEpoch(entry.nBanUntil), QLocale::ShortFormat), locale);
                group->push_back(std::move(row));
            }
            std::sort(group->begin(), group->end(), [](const BanRow& a, const BanRow& b) {
                return a.address < b.address;
            });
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
    struct Hooks {
        BanListModel* model;
        const QPointer<BanListModel>& guard;
        bool exists() const { return bool(guard); }
        bool alive() const { return guard && !model->m_stopping; }
        void beginRemove(int first, int last) { model->beginRemoveRows({}, first, last); }
        void endRemove() { model->endRemoveRows(); }
        void beginInsert(int first, int last) { model->beginInsertRows({}, first, last); }
        void endInsert() { model->endInsertRows(); }
        void onRemoved(const std::shared_ptr<const BanRow>&) const {}
        void onUpdated(const std::shared_ptr<const BanRow>&) const {}
        void emitChanged(int first, int last) { Q_EMIT model->dataChanged(model->index(first, 0), model->index(last, 0)); }
    };
    listdiff::ApplySorted(
        m_rows, std::move(next),
        [](const std::shared_ptr<const BanRow>& row) { return row->address; },
        [](const std::shared_ptr<const BanRow>& a, const std::shared_ptr<const BanRow>& b) { return SameBanRow(*a, *b); },
        Hooks{this, guard});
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
