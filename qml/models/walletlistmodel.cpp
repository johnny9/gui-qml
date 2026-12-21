// Copyright (c) 2024-2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/models/walletlistmodel.h>

#include <interfaces/node.h>
#include <qml/bitcoinunits.h>
#include <qml/models/walletmodel.h>
#include <qml/walletidentity.h>

#include <QDir>
#include <QSettings>

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <utility>

WalletListModel::WalletListModel(interfaces::Node& node, execution::Executor& executor, guithread::Post post, QObject* parent)
    : QAbstractListModel(parent),
      m_node(node),
      m_queue(std::make_shared<execution::WorkerQueue>(executor.makeQueue(execution::WorkerKind::Pool))),
      m_refresh_task(m_queue, [this] { if (!m_stopping) Q_EMIT stateChanged(); }, std::move(post))
{
}

WalletListModel::~WalletListModel()
{
    m_destroying = true;
    close();
}

void WalletListModel::close()
{
    if (std::exchange(m_stopping, true)) return;
    m_pending_directory = false;
    m_refresh_task.close();
    m_queue->close();
    if (!m_rows.empty()) {
        if (m_destroying) {
            m_rows.clear();
        } else {
            beginResetModel();
            m_rows.clear();
            endResetModel();
        }
    }
    if (!m_destroying) Q_EMIT stateChanged();
}

void WalletListModel::whenClosed(std::function<void()> done)
{
    m_queue->whenDrained(std::move(done));
}

bool WalletListModel::fresh() const
{
    return !m_stopping && m_availability == BackendAvailability::Available
        && m_wallet_dir_loaded && m_error.isEmpty() && !m_refresh_task.busy() && !m_pending_directory;
}

void WalletListModel::listWalletDir()
{
    if (m_stopping || m_availability != BackendAvailability::Available) return;
    ++m_directory_generation;
    m_pending_directory = true;
    scheduleRefresh(/*read_directory=*/true);
}

void WalletListModel::refresh()
{
    listWalletDir();
}

void WalletListModel::refreshDisplayNames()
{
    if (m_stopping) return;
    scheduleRefresh(/*read_directory=*/m_pending_directory && m_availability == BackendAvailability::Available);
}

void WalletListModel::scheduleRefresh(bool read_directory)
{
    const quint64 generation = m_directory_generation;
    const QPointer<WalletListModel> guard{this};
    interfaces::Node* node = &m_node;
    const bool submitted = m_refresh_task.refresh(
        [node, read_directory] {
            RefreshOutput out;
            if (read_directory) {
                try {
                    out.directory = node->walletLoader().listWalletDir();
                } catch (...) {
                    out.directory_failed = true;
                }
            }
            QSettings settings;
            out.aliases = walletidentity::ReadAliases(settings);
            if (settings.status() != QSettings::NoError) {
                throw std::runtime_error("Wallet display names could not be read");
            }
            return out;
        },
        [guard, read_directory, generation](RefreshOutput out) {
            if (!guard || guard->m_stopping) return;
            const bool latest_directory = generation == guard->m_directory_generation;
            bool directory_changed{false};
            bool first_load{false};
            if (read_directory) {
                if (out.directory_failed) {
                    if (latest_directory) {
                        guard->m_pending_directory = false;
                        guard->m_error = tr("Wallet directory could not be read.");
                    }
                } else if (out.directory) {
                    first_load = !guard->m_wallet_dir_loaded;
                    guard->m_directory = std::move(*out.directory);
                    guard->m_wallet_dir_loaded = true;
                    directory_changed = true;
                    if (latest_directory) {
                        guard->m_pending_directory = false;
                        guard->m_error.clear();
                    }
                }
            }
            guard->m_aliases = std::move(out.aliases);
            guard->rebuild(directory_changed, first_load);
        },
        [guard, read_directory, generation](std::exception_ptr) {
            if (!guard || guard->m_stopping) return;
            if (!read_directory || generation == guard->m_directory_generation) {
                if (read_directory) guard->m_pending_directory = false;
                guard->m_error = tr("Wallet list could not be refreshed.");
            }
            Q_EMIT guard->stateChanged();
        });
    if (!submitted && guard && !m_stopping) {
        if (read_directory && generation == m_directory_generation) m_pending_directory = false;
        m_error = tr("Wallet list could not be refreshed.");
        Q_EMIT stateChanged();
    }
}

void WalletListModel::setWalletLoadState(const QString& name, LoadState state, const QString& error)
{
    if (m_stopping) return;
    if (state == LoadState::Loading) {
        m_loading = name;
        m_failed.reset();
        m_row_error.clear();
    } else if (state == LoadState::LoadError) {
        m_loading.reset();
        m_failed = name;
        m_row_error = error;
    } else {
        if (state == LoadState::Open) {
            m_open.insert(name);
            if (QDir::isAbsolutePath(name)) m_observed_external.insert(name);
        } else {
            m_open.remove(name);
        }
        if (m_loading == name) m_loading.reset();
        if (m_failed == name) {
            m_failed.reset();
            m_row_error.clear();
        }
    }
    rebuild(/*directory_changed=*/false);
}

void WalletListModel::setDisplayUnit(int unit)
{
    if (m_stopping || m_unit == unit) return;
    m_unit = unit;
    rebuild(/*directory_changed=*/false);
}

void WalletListModel::setWalletInfo(const QString& name, qint64 balance, int keySchemeKind, bool balanceKnown)
{
    if (m_stopping) return;
    m_information[name] = {balance, keySchemeKind, balanceKnown};
    rebuild(/*directory_changed=*/false);
}

void WalletListModel::setBackendAvailability(BackendAvailability availability)
{
    if (m_stopping || availability == m_availability) return;
    m_availability = availability;
    if (m_availability == BackendAvailability::Available) {
        listWalletDir();
        return;
    }
    m_pending_directory = false;
    Q_EMIT stateChanged();
}

void WalletListModel::setOpenWallet(const QString& walletId, WalletModel* wallet)
{
    if (m_stopping) return;
    const auto existing = m_open_wallets.constFind(walletId);
    if (existing != m_open_wallets.cend() && existing->identity == wallet) return;
    if (existing == m_open_wallets.cend() && !wallet) return;
    if (existing != m_open_wallets.cend()) disconnect(existing->destroyed);
    if (!wallet) {
        m_open_wallets.remove(walletId);
    } else {
        const auto destroyed = connect(wallet, &QObject::destroyed, this, [this, walletId, identity = wallet] {
            const auto found = m_open_wallets.constFind(walletId);
            if (found != m_open_wallets.cend() && found->identity == identity) setOpenWallet(walletId, nullptr);
        });
        m_open_wallets.insert(walletId, {wallet, wallet, destroyed});
    }
    rebuild(/*directory_changed=*/false);
}

void WalletListModel::setOperationId(const QString& walletId, const QString& operationId, bool restoring)
{
    if (m_stopping) return;
    if (operationId.isEmpty()) {
        m_operations.erase(walletId);
    } else {
        m_operations[walletId] = {operationId, restoring};
    }
    rebuild(/*directory_changed=*/false);
}

void WalletListModel::rebuild(bool directory_changed, bool first_load)
{
    if (m_stopping) return;
    std::vector<Row> next;
    if (m_wallet_dir_loaded) {
        QSet<QString> listed;
        for (const auto& [path, format] : m_directory) {
            Row item;
            item.name = walletidentity::Canonical(QString::fromStdString(path));
            item.format = QString::fromStdString(format);
            item.from_wallet_dir = true;
            listed.insert(item.name);
            next.push_back(std::move(item));
        }
        for (const auto& name : m_open | m_observed_external) {
            if (!listed.contains(name)) {
                listed.insert(name);
                Row item;
                item.name = name;
                next.push_back(std::move(item));
            }
        }
        for (const auto& [name, operation] : m_operations) {
            if (operation.restoring && !name.isEmpty() && !listed.contains(name)) {
                listed.insert(name);
                Row item;
                item.name = name;
                next.push_back(std::move(item));
            }
        }
        if (next.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
            m_error = tr("Wallet list could not be refreshed.");
            Q_EMIT stateChanged();
            return;
        }
        for (auto& item : next) {
            if (const auto alias = m_aliases.find(item.name); alias != m_aliases.end()) item.display_name = alias->second;
            if (item.display_name.isEmpty()) item.display_name = walletidentity::Display(item.name);
            if (const auto found = m_information.find(item.name); found != m_information.end()) {
                item.balance = found->second.balance;
                item.balance_known = found->second.known;
                item.key_scheme = found->second.scheme;
            }
            if (const auto found = m_operations.find(item.name); found != m_operations.end()) {
                item.operation = found->second.id;
                item.restoring = found->second.restoring;
            }
            if (const auto found = m_open_wallets.constFind(item.name); found != m_open_wallets.cend()) {
                item.open_wallet = found->identity;
            }
            if (item.balance_known) {
                item.balance_text = QmlBitcoinUnits::formatForDisplay(QmlBitcoinUnits::fromDisplayUnit(m_unit), item.balance);
            }
            item.load_state = m_failed == item.name ? LoadState::LoadError
                : (m_loading == item.name || item.restoring) ? LoadState::Loading
                : m_open.contains(item.name) ? LoadState::Open
                : LoadState::Closed;
            item.section = m_open.contains(item.name) ? QStringLiteral("open") : QStringLiteral("closed");
            if (m_failed == item.name) item.error = m_row_error;
        }
        std::stable_sort(next.begin(), next.end(), [&](const Row& a, const Row& b) {
            const bool a_open = m_open.contains(a.name), b_open = m_open.contains(b.name);
            if (a_open != b_open) return a_open;
            for (auto sensitivity : {Qt::CaseInsensitive, Qt::CaseSensitive}) {
                const int order = QString::compare(a.name, b.name, sensitivity);
                if (order) return order < 0;
            }
            const int order = QString::compare(a.format, b.format, Qt::CaseInsensitive);
            return order ? order < 0 : QString::compare(a.format, b.format, Qt::CaseSensitive) < 0;
        });
    }

    const QPointer<WalletListModel> guard{this};
    const bool count_changed = m_rows.size() != next.size();
    bool structure_changed = count_changed;
    for (size_t row = 0; !structure_changed && row < next.size(); ++row) {
        const auto& a = m_rows[row];
        const auto& b = next[row];
        structure_changed = a.name != b.name || a.format != b.format || a.from_wallet_dir != b.from_wallet_dir;
    }

    if (structure_changed) {
        beginResetModel();
        if (!guard) return;
        if (m_stopping) {
            endResetModel();
            return;
        }
        m_rows = std::move(next);
        endResetModel();
        if (!guard || m_stopping) return;
    } else {
        std::vector<std::pair<int, QList<int>>> updates;
        for (size_t row = 0; row < next.size(); ++row) {
            const auto& a = m_rows[row];
            const auto& b = next[row];
            QList<int> roles;
            if (a.display_name != b.display_name) roles.append({Qt::DisplayRole, DisplayNameRole});
            if (a.load_state != b.load_state) roles.append(LoadStateRole);
            if (a.section != b.section) roles.append(WalletSectionRole);
            if (a.error != b.error) roles.append({ErrorMessageRole, RowErrorRole});
            if (a.operation != b.operation || a.restoring != b.restoring) roles.append({OperationIdRole, RestoringRole});
            if (a.open_wallet != b.open_wallet) roles.append(OpenWalletRole);
            if (a.balance != b.balance || a.balance_known != b.balance_known || a.key_scheme != b.key_scheme) {
                roles.append({BalanceRole, BalanceSatoshiRole, BalanceKnownRole, KeySchemeKindRole});
            } else if (a.balance_text != b.balance_text) {
                roles.append(BalanceRole);
            }
            if (!roles.isEmpty()) updates.emplace_back(static_cast<int>(row), std::move(roles));
        }
        m_rows = std::move(next);
        for (const auto& [row, roles] : updates) {
            Q_EMIT dataChanged(index(row), index(row), roles);
            if (!guard || m_stopping) return;
        }
    }

    if (directory_changed || first_load || count_changed) {
        Q_EMIT walletListChanged(!m_rows.empty());
        if (!guard || m_stopping) return;
    }
    if (first_load) {
        Q_EMIT walletDirLoadedChanged();
        if (!guard || m_stopping) return;
    }
    Q_EMIT stateChanged();
}

int WalletListModel::rowCount(const QModelIndex& parent) const
{
    return parent.isValid() ? 0 : static_cast<int>(m_rows.size());
}

QVariant WalletListModel::data(const QModelIndex& index, int role) const
{
    if (!index.isValid() || index.model() != this || index.row() < 0 || index.row() >= rowCount()) return {};
    const auto& item = m_rows[static_cast<size_t>(index.row())];
    switch (role) {
    case Qt::DisplayRole: case DisplayNameRole: return item.display_name;
    case NameRole: case WalletIdRole: return item.name;
    case FormatRole: return item.format;
    case LoadStateRole: return static_cast<int>(item.load_state);
    case ErrorMessageRole: case RowErrorRole: return item.error;
    case BalanceRole: return item.balance_text;
    case BalanceSatoshiRole: return item.balance;
    case BalanceKnownRole: return item.balance_known;
    case WalletSectionRole: return item.section;
    case KeySchemeKindRole: return item.key_scheme;
    case OperationIdRole: return item.operation;
    case RestoringRole: return item.restoring;
    case OpenWalletRole: return QVariant::fromValue(m_open_wallets.value(item.name).wallet.data());
    }
    return {};
}

QHash<int, QByteArray> WalletListModel::roleNames() const
{
    return {
        {NameRole, "name"},
        {FormatRole, "format"},
        {DisplayNameRole, "displayName"},
        {LoadStateRole, "loadState"},
        {ErrorMessageRole, "errorMessage"},
        {BalanceRole, "balance"},
        {BalanceSatoshiRole, "balanceSatoshi"},
        {BalanceKnownRole, "balanceKnown"},
        {KeySchemeKindRole, "keySchemeKind"},
        {WalletSectionRole, "walletSection"},
        {WalletIdRole, "walletId"},
        {OpenWalletRole, "openWallet"},
        {OperationIdRole, "operationId"},
        {RowErrorRole, "rowError"},
        {RestoringRole, "restoring"},
    };
}
