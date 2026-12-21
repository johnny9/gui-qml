// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/models/addresslistmodel.h>

#include <addresstype.h>
#include <interfaces/wallet.h>
#include <key_io.h>
#include <qml/bitcoinunits.h>
#include <qml/guithread.h>
#include <qml/models/bitcoinaddress.h>
#include <qml/models/walletmodel.h>
#include <wallet/types.h>

#include <QVariantMap>
#include <algorithm>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <utility>

using wallet::AddressPurpose;

namespace {
QString CategoryName(AddressListModel::Category category)
{
    switch (category) {
    case AddressListModel::SingleUse: return QStringLiteral("single-use");
    case AddressListModel::Change: return QStringLiteral("change");
    }
    return {};
}

QString ScriptTypeName(const CTxDestination& destination)
{
    if (std::get_if<PKHash>(&destination)) return QStringLiteral("P2PKH");
    if (std::get_if<ScriptHash>(&destination)) return QStringLiteral("P2SH");
    if (std::get_if<WitnessV0KeyHash>(&destination)) return QStringLiteral("P2WPKH");
    if (std::get_if<WitnessV0ScriptHash>(&destination)) return QStringLiteral("P2WSH");
    if (std::get_if<WitnessV1Taproot>(&destination)) return QStringLiteral("P2TR");
    if (std::get_if<PayToAnchor>(&destination)) return QStringLiteral("P2A");
    if (std::get_if<WitnessUnknown>(&destination)) return QStringLiteral("Witness");
    if (std::get_if<PubKeyDestination>(&destination)) return QStringLiteral("P2PK");
    return {};
}

QString DisplayAmount(CAmount amount, int display_unit)
{
    const QmlBitcoinUnits::Unit unit{QmlBitcoinUnits::fromDisplayUnit(display_unit)};
    return QmlBitcoinUnits::formatForDisplay(unit, amount) + QStringLiteral(" ") + QmlBitcoinUnits::label(unit, amount);
}
} // namespace

AddressListModel::AddressListModel(WalletModel* parent)
    : QAbstractListModel(parent)
    , m_wallet_model(parent)
{
    if (m_wallet_model) {
        connect(m_wallet_model, &WalletModel::addressInventoryChanged, this, &AddressListModel::refresh);
        connect(m_wallet_model, &WalletModel::addressLabelsChanged, this, &AddressListModel::refreshLabels);
        connect(m_wallet_model, &WalletModel::walletContentsChanged, this, &AddressListModel::refresh);
    }
    refresh();
}

AddressListModel::~AddressListModel() { closeImpl(false); }

int AddressListModel::rowCount(const QModelIndex& parent) const
{
    if (parent.isValid()) return 0;
    return static_cast<int>(m_entries.size());
}

int AddressListModel::count() const
{
    return static_cast<int>(m_entries.size());
}

QModelIndex AddressListModel::index(int row, int column, const QModelIndex& parent) const
{
    if (parent.isValid() || column != 0 || row < 0 || row >= count()) return {};
    return createIndex(row, column);
}

QVariant AddressListModel::data(const QModelIndex& index, int role) const
{
    if (!index.isValid() || index.model() != this || index.column() != 0 ||
        index.row() < 0 || index.row() >= count()) {
        return {};
    }
    const auto& entry = m_entries[static_cast<size_t>(index.row())];
    switch (role) {
    case AddressRole: return entry.address;
    case FormattedAddressRole: return entry.formatted_address;
    case EllipsesAddressRole: return entry.ellipses_address;
    case LabelRole: return entry.label;
    case CategoryRole: return entry.category_text;
    case UsedRole: return entry.used;
    case CurrentBalanceRole: return entry.balance_text;
    case DisplayAmountRole: return entry.display_amount;
    case HasAmountRole: return entry.current_balance != 0;
    case ScriptTypeRole: return entry.script_type;
    case CanEditLabelRole: return entry.can_edit_label;
    case CanCreatePaymentRequestRole: return entry.can_create_payment_request;
    }
    return {};
}

QHash<int, QByteArray> AddressListModel::roleNames() const
{
    QHash<int, QByteArray> roles;
    roles[AddressRole] = "address";
    roles[FormattedAddressRole] = "formattedAddress";
    roles[EllipsesAddressRole] = "ellipsesAddress";
    roles[LabelRole] = "label";
    roles[CategoryRole] = "category";
    roles[UsedRole] = "isUsed";
    roles[CurrentBalanceRole] = "currentBalance";
    roles[DisplayAmountRole] = "displayAmount";
    roles[HasAmountRole] = "hasAmount";
    roles[ScriptTypeRole] = "scriptType";
    roles[CanEditLabelRole] = "canEditLabel";
    roles[CanCreatePaymentRequestRole] = "canCreatePaymentRequest";
    return roles;
}

AddressListModel::Category AddressListModel::category() const
{
    return m_category;
}

void AddressListModel::setCategory(Category category)
{
    if (m_stopping || m_category == category) return;
    ++m_generation;
    m_dirty = true;
    m_labels_dirty = false;
    m_has_inventory = false;
    m_category = category;
    const QPointer<AddressListModel> observer{this};
    Q_EMIT categoryChanged();
    if (observer && !m_stopping) rebuild(/*replace_active=*/true);
}

QVariantList AddressListModel::categoryOptions() const
{
    return {
        QVariantMap{{QStringLiteral("value"), static_cast<int>(SingleUse)}, {QStringLiteral("text"), tr("Receive")}},
        QVariantMap{{QStringLiteral("value"), static_cast<int>(Change)}, {QStringLiteral("text"), tr("Change")}},
    };
}

bool AddressListModel::showUsed() const
{
    return m_show_used;
}

void AddressListModel::setShowUsed(bool show_used)
{
    if (m_stopping || m_show_used == show_used) return;
    ++m_generation;
    m_dirty = true;
    m_labels_dirty = false;
    m_has_inventory = false;
    m_show_used = show_used;
    const QPointer<AddressListModel> observer{this};
    Q_EMIT showUsedChanged();
    if (observer && !m_stopping) rebuild(/*replace_active=*/true);
}

void AddressListModel::setDisplayUnit(int unit)
{
    if (unit == m_display_unit || m_stopping) return;
    m_display_unit = unit;
    ++m_generation;
    m_dirty = true;
    m_labels_dirty = false;
    m_has_inventory = false;
    rebuild(/*replace_active=*/true);
}

void AddressListModel::refresh()
{
    if (m_stopping) return;
    m_dirty = true;
    m_labels_dirty = false;
    if (m_notifying) return;
    rebuild(/*replace_active=*/!m_active_is_full);
}

void AddressListModel::refreshLabels()
{
    if (m_stopping) return;
    m_labels_dirty = true;
    if (!m_has_inventory) m_dirty = true;
    if (m_notifying) return;
    rebuild(/*replace_active=*/!m_active_is_full && !m_dirty);
}

bool AddressListModel::refreshPending() const
{
    return !m_stopping && ((m_read_task && m_read_task->busy()) || (m_opening && (m_dirty || m_labels_dirty)));
}

void AddressListModel::notifyRefreshState()
{
    const bool pending = refreshPending();
    if (std::exchange(m_refresh_pending, pending) != pending) Q_EMIT refreshStateChanged();
}

ReceiveRequestOperation* AddressListModel::setAddressLabel(const QString& address, const QString& label)
{
    if (!m_wallet_model || address.isEmpty()) return nullptr;
    return m_wallet_model->setAddressLabel(address, label);
}

TextEditorModel* AddressListModel::labelEditor(const QString& address) const
{
    return m_label_editors.value(address);
}

TextEditorModel* AddressListModel::editLabel(const QString& address)
{
    if (m_stopping || !m_wallet_model || address.isEmpty() || address.size() > 128) return nullptr;
    if (auto* held = labelEditor(address); held && held->phase() != TextEditorModel::Closed) return held;
    const auto found = std::lower_bound(m_entries.begin(), m_entries.end(), address,
        [](const AddressEntry& entry, const QString& value) { return entry.address < value; });
    if (found == m_entries.end() || found->address != address || !found->can_edit_label) return nullptr;
    for (auto it = m_label_editors.begin(); it != m_label_editors.end();) {
        if (!it.value() || it.value()->phase() == TextEditorModel::Closed) {
            if (it.value()) it.value()->deleteLater();
            it = m_label_editors.erase(it);
        } else ++it;
    }
    // Keep dirty drafts instead of evicting them to accept another editor.
    if (m_label_editors.size() >= 32) return nullptr;
    auto* editor = m_wallet_model->editAddressLabel(address, this);
    if (editor) {
        m_label_editors.insert(address, editor);
        connect(this, &QAbstractItemModel::dataChanged, editor, [address, editor](const QModelIndex& first, const QModelIndex& last, const QList<int>& roles) {
            if (!roles.isEmpty() && !roles.contains(LabelRole)) return;
            if (first == last && first.data(AddressRole).toString() != address) return;
            editor->refresh();
        });
    }
    return editor;
}

QString AddressListModel::addressAt(int row) const
{
    if (row < 0 || row >= count()) return {};
    return m_entries[static_cast<size_t>(row)].address;
}

QVariantMap AddressListModel::entryForAddress(const QString& address) const
{
    const auto details = [](const AddressEntry& entry) -> QVariantMap {
        return {{QStringLiteral("address"), entry.address}, {QStringLiteral("used"), entry.used},
            {QStringLiteral("amount"), entry.display_amount}, {QStringLiteral("hasAmount"), entry.current_balance != 0}};
    };
    if (address.isEmpty()) return {};
    const auto visible = std::lower_bound(m_entries.begin(), m_entries.end(), address,
        [](const AddressEntry& entry, const QString& value) { return entry.address < value; });
    if (visible != m_entries.end() && visible->address == address) return details(*visible);
    const auto hidden = std::lower_bound(m_hidden.begin(), m_hidden.end(), address,
        [](const AddressEntry& entry, const QString& value) { return entry.address < value; });
    return hidden != m_hidden.end() && hidden->address == address ? details(*hidden) : QVariantMap{};
}

void AddressListModel::configureSession(std::shared_ptr<walletopening::Session> opening, guithread::Post post)
{
    attachSession(std::move(opening), std::move(post));
    rebuild();
}

void AddressListModel::attachSession(std::shared_ptr<walletopening::Session> opening, guithread::Post post)
{
    Q_ASSERT(!m_read_task && !m_has_inventory);
    m_opening = std::move(opening);
    m_post = std::move(post);
    if (!m_post) {
        m_bridge = guithread::MakeGuiObject();
        m_post = [bridge = m_bridge](auto turn) { QMetaObject::invokeMethod(bridge.get(), std::move(turn), Qt::QueuedConnection); };
    }
    m_post = guithread::ReliablePost(std::move(m_post));
    if (m_opening) {
        m_read_task = std::make_unique<execution::AsyncTask>(
            m_opening->readPost(),
            std::function<void()>{},
            m_post);
    }
}

void AddressListModel::close()
{
    closeImpl(true);
}

void AddressListModel::closeImpl(bool notify)
{
    if (std::exchange(m_stopping, true)) return;
    for (const auto& editor : m_label_editors) if (editor) editor->dispose();
    ++m_generation;
    m_dirty = false;
    m_labels_dirty = false;
    if (m_read_task) m_read_task->close();
    if (!m_notifying) {
        m_entries.clear();
        m_hidden.clear();
    }
    if (notify) notifyRefreshState();
    else m_refresh_pending = false;
}

void AddressListModel::rebuild(bool replace_active)
{
    if (m_stopping || m_notifying) return;
    if (!m_opening && m_wallet_model) {
        const auto opening = m_wallet_model->opening();
        if (!m_wallet_model->available() || !opening) return;
        attachSession(opening, {});
    }
    if (!m_opening || !m_opening->available() || !m_read_task) return;
    if (!m_dirty && !m_labels_dirty) { notifyRefreshState(); return; }
    if (m_read_task->busy() && !replace_active) {
        notifyRefreshState();
        return;
    }
    if (m_dirty || !m_has_inventory) {
        launchFull(replace_active);
    } else {
        launchLabels(replace_active);
    }
}

void AddressListModel::launchFull(bool replace_active)
{
    m_dirty = false;
    m_labels_dirty = false;
    m_active_is_full = true;
    const auto generation = ++m_generation;
    const QPointer<AddressListModel> observer{this};
    auto work = [opening = m_opening, category = m_category, show_used = m_show_used, unit = m_display_unit] {
        auto read = opening->readOnStrand([category, show_used, unit](interfaces::Wallet& wallet) {
            FullReadResult out;
            out.entries = collectEntries(wallet, category, show_used, unit, &out.hidden);
            if (out.entries.size() > size_t(std::numeric_limits<int>::max())) {
                throw std::length_error("Too many addresses for Qt model rows");
            }
            return out;
        });
        if (!read) throw execution::NotStarted{execution::NotStarted::Cause::Cancelled};
        return std::move(*read);
    };
    auto on_done = [this, generation](FullReadResult result) { publishFull(generation, std::move(result)); };
    auto on_failed = [this, generation](std::exception_ptr) { publishFullFailed(generation); };
    const bool accepted = replace_active
        ? m_read_task->replace(std::move(work), std::move(on_done), std::move(on_failed))
        : m_read_task->refresh(std::move(work), std::move(on_done), std::move(on_failed));
    if (!observer || m_stopping || generation != m_generation) return;
    if (!accepted) {
        recordFullFailed(generation);
        return;
    }
    notifyRefreshState();
}

void AddressListModel::launchLabels(bool replace_active)
{
    m_labels_dirty = false;
    m_active_is_full = false;
    const auto generation = ++m_generation;
    const QPointer<AddressListModel> observer{this};
    auto work = [opening = m_opening] {
        auto read = opening->readOnStrand([](interfaces::Wallet& wallet) {
            std::map<QString, QString> labels;
            for (const auto& address : wallet.getAddresses()) {
                labels[QString::fromStdString(EncodeDestination(address.dest))] = QString::fromStdString(address.name);
            }
            return labels;
        });
        if (!read) throw execution::NotStarted{execution::NotStarted::Cause::Cancelled};
        return std::move(*read);
    };
    auto on_done = [this, generation](std::map<QString, QString> labels) { publishLabels(generation, std::move(labels)); };
    auto on_failed = [this, generation](std::exception_ptr) { publishLabelsFailed(generation); };
    const bool accepted = replace_active
        ? m_read_task->replace(std::move(work), std::move(on_done), std::move(on_failed))
        : m_read_task->refresh(std::move(work), std::move(on_done), std::move(on_failed));
    if (!observer || m_stopping || generation != m_generation) return;
    if (!accepted) {
        recordLabelsFailed(generation);
        return;
    }
    notifyRefreshState();
}

void AddressListModel::publishFull(quint64 generation, FullReadResult result)
{
    if (m_stopping || generation != m_generation || (m_opening && !m_opening->updatesOpen())) return;
    const QPointer<AddressListModel> observer{this};
    m_inventory_failed = false;
    if (!m_read_error.isEmpty()) {
        m_read_error.clear();
        Q_EMIT readErrorChanged();
        if (!observer || m_stopping || generation != m_generation) return;
    }
    m_has_inventory = true;
    m_hidden = std::move(result.hidden);
    applyEntries(generation, std::move(result.entries));
    if (!observer || m_stopping || generation != m_generation) return;
    if (m_dirty || m_labels_dirty) rebuild();
    else notifyRefreshState();
}

void AddressListModel::recordFullFailed(quint64 generation)
{
    if (m_stopping || generation != m_generation || (m_opening && !m_opening->updatesOpen())) return;
    const QPointer<AddressListModel> observer{this};
    m_inventory_failed = true;
    const auto error = tr("Wallet addresses could not be refreshed.");
    if (m_read_error != error) {
        m_read_error = error;
        Q_EMIT readErrorChanged();
        if (!observer || m_stopping || generation != m_generation) return;
    }
    notifyRefreshState();
}

void AddressListModel::publishFullFailed(quint64 generation)
{
    const QPointer<AddressListModel> observer{this};
    recordFullFailed(generation);
    if (!observer || m_stopping || generation != m_generation || (m_opening && !m_opening->updatesOpen())) return;
    if (m_dirty || m_labels_dirty) rebuild();
}

void AddressListModel::publishLabels(quint64 generation, std::map<QString, QString> labels)
{
    if (m_stopping || generation != m_generation || !m_opening || !m_opening->updatesOpen()) return;
    const QPointer<AddressListModel> observer{this};
    if (m_dirty || m_labels_dirty) {
        rebuild();
        return;
    }
    const auto error = m_inventory_failed ? tr("Wallet addresses could not be refreshed.") : QString{};
    if (m_read_error != error) {
        m_read_error = error;
        Q_EMIT readErrorChanged();
        if (!observer || m_stopping || generation != m_generation) return;
    }
    for (size_t row = 0; row < m_entries.size(); ++row) {
        const auto found = labels.find(m_entries[row].address);
        if (found == labels.end() || found->second == m_entries[row].label) continue;
        m_entries[row].label = found->second;
        m_notifying = true;
        Q_EMIT dataChanged(index(static_cast<int>(row)), index(static_cast<int>(row)), {LabelRole});
        if (!observer) return;
        m_notifying = false;
        if (m_stopping) { m_entries.clear(); m_hidden.clear(); return; }
        if (generation != m_generation) { rebuild(); return; }
    }
    for (auto& entry : m_hidden) {
        const auto found = labels.find(entry.address);
        if (found != labels.end()) entry.label = found->second;
    }
    if (m_dirty || m_labels_dirty) rebuild();
    else notifyRefreshState();
}

void AddressListModel::recordLabelsFailed(quint64 generation)
{
    if (m_stopping || generation != m_generation || !m_opening || !m_opening->updatesOpen()) return;
    const QPointer<AddressListModel> observer{this};
    const auto error = tr("Wallet address labels could not be refreshed.");
    if (m_read_error != error) {
        m_read_error = error;
        Q_EMIT readErrorChanged();
        if (!observer || m_stopping || generation != m_generation) return;
    }
    notifyRefreshState();
}

void AddressListModel::publishLabelsFailed(quint64 generation)
{
    if (m_stopping || generation != m_generation || !m_opening || !m_opening->updatesOpen()) return;
    if (m_dirty || m_labels_dirty) {
        rebuild();
        return;
    }
    recordLabelsFailed(generation);
}

QList<int> AddressListModel::changedRoles(const AddressEntry& before, const AddressEntry& after)
{
    QList<int> roles;
    if (before.label != after.label) roles.append(LabelRole);
    if (before.category != after.category) roles.append(CategoryRole);
    if (before.used != after.used) roles.append(UsedRole);
    if (before.current_balance != after.current_balance) roles.append(HasAmountRole);
    if (before.balance_text != after.balance_text) roles.append(CurrentBalanceRole);
    if (before.display_amount != after.display_amount) roles.append(DisplayAmountRole);
    if (before.script_type != after.script_type) roles.append(ScriptTypeRole);
    if (before.can_edit_label != after.can_edit_label) roles.append(CanEditLabelRole);
    if (before.can_create_payment_request != after.can_create_payment_request) roles.append(CanCreatePaymentRequestRole);
    return roles;
}

void AddressListModel::applyEntries(quint64 generation, std::vector<AddressEntry> next_entries)
{
    const QPointer<AddressListModel> observer{this};
    const int before_count = count();

    if (m_entries.empty() && !next_entries.empty()) {
        m_notifying = true;
        beginInsertRows({}, 0, static_cast<int>(next_entries.size()) - 1);
        if (!observer) return;
        m_entries = std::move(next_entries);
        endInsertRows();
        if (!observer) return;
        m_notifying = false;
        if (m_stopping) { m_entries.clear(); m_hidden.clear(); return; }
        if (before_count != count()) {
            Q_EMIT countChanged();
            if (!observer || m_stopping) return;
        }
        return;
    }

    if (!m_entries.empty() && next_entries.empty()) {
        m_notifying = true;
        beginRemoveRows({}, 0, static_cast<int>(m_entries.size()) - 1);
        if (!observer) return;
        m_entries.clear();
        endRemoveRows();
        if (!observer) return;
        m_notifying = false;
        if (m_stopping) { m_entries.clear(); m_hidden.clear(); return; }
        if (before_count != count()) {
            Q_EMIT countChanged();
            if (!observer || m_stopping) return;
        }
        return;
    }

    // Single-turn in-place diff over sorted entries (no beginResetModel(), #1119).
    size_t i{0}, j{0};
    while (i < m_entries.size() || j < next_entries.size()) {
        if (i < m_entries.size() && (j == next_entries.size() || m_entries[i].address < next_entries[j].address)) {
            size_t end = i + 1;
            while (end < m_entries.size() && (j == next_entries.size() || m_entries[end].address < next_entries[j].address)) {
                ++end;
            }
            m_notifying = true;
            beginRemoveRows({}, static_cast<int>(i), static_cast<int>(end - 1));
            if (!observer) return;
            m_entries.erase(m_entries.begin() + static_cast<ptrdiff_t>(i), m_entries.begin() + static_cast<ptrdiff_t>(end));
            endRemoveRows();
            if (!observer) return;
            m_notifying = false;
            if (m_stopping) { m_entries.clear(); m_hidden.clear(); return; }
            if (generation != m_generation) {
                if (before_count != count()) { Q_EMIT countChanged(); if (!observer || m_stopping) return; }
                rebuild();
                return;
            }
        } else if (j < next_entries.size() && (i == m_entries.size() || next_entries[j].address < m_entries[i].address)) {
            size_t end = j + 1;
            while (end < next_entries.size() && (i == m_entries.size() || next_entries[end].address < m_entries[i].address)) {
                ++end;
            }
            const size_t added = end - j;
            m_notifying = true;
            beginInsertRows({}, static_cast<int>(i), static_cast<int>(i + added - 1));
            if (!observer) return;
            m_entries.insert(m_entries.begin() + static_cast<ptrdiff_t>(i),
                             std::make_move_iterator(next_entries.begin() + static_cast<ptrdiff_t>(j)),
                             std::make_move_iterator(next_entries.begin() + static_cast<ptrdiff_t>(end)));
            endInsertRows();
            if (!observer) return;
            m_notifying = false;
            if (m_stopping) { m_entries.clear(); m_hidden.clear(); return; }
            i += added;
            j = end;
            if (generation != m_generation) {
                if (before_count != count()) { Q_EMIT countChanged(); if (!observer || m_stopping) return; }
                rebuild();
                return;
            }
        } else {
            if (m_entries[i] != next_entries[j]) {
                const auto roles = changedRoles(m_entries[i], next_entries[j]);
                m_entries[i] = std::move(next_entries[j]);
                m_notifying = true;
                Q_EMIT dataChanged(index(static_cast<int>(i)), index(static_cast<int>(i)), roles);
                if (!observer) return;
                m_notifying = false;
                if (m_stopping) { m_entries.clear(); m_hidden.clear(); return; }
                if (generation != m_generation) {
                    if (before_count != count()) { Q_EMIT countChanged(); if (!observer || m_stopping) return; }
                    rebuild();
                    return;
                }
            }
            ++i;
            ++j;
        }
    }

    if (before_count != count()) Q_EMIT countChanged();
}

std::vector<AddressListModel::AddressEntry> AddressListModel::collectEntries(
    interfaces::Wallet& wallet, Category category, bool show_used, int unit, std::vector<AddressEntry>* hidden)
{
    const auto addresses = wallet.getAddresses();
    const auto coins = wallet.listCoins();
    const auto transactions = wallet.getWalletTxs();
    std::map<QString, CAmount> balances;
    std::map<QString, std::string> labels;
    std::set<QString> receive, used, change;
    std::set<COutPoint> change_outpoints;
    for (const auto& address : addresses) {
        const auto text = QString::fromStdString(EncodeDestination(address.dest));
        labels[text] = address.name;
        if (address.is_mine && address.purpose == AddressPurpose::RECEIVE) receive.insert(text);
    }
    for (const auto& tx : transactions) {
        for (size_t i = 0; i < tx.txout_address.size(); ++i) {
            if (i >= tx.txout_address_is_mine.size() || !tx.txout_address_is_mine[i]) continue;
            if (i < tx.txout_is_change.size() && tx.txout_is_change[i]) continue;
            const auto text = QString::fromStdString(EncodeDestination(tx.txout_address[i]));
            if (receive.contains(text)) used.insert(text);
        }
        if (tx.tx) {
            for (size_t i = 0; i < tx.txout_is_change.size(); ++i) {
                if (tx.txout_is_change[i]) change_outpoints.insert({tx.tx->GetHash(), static_cast<uint32_t>(i)});
            }
        }
    }
    for (const auto& [ancestor, outputs] : coins) {
        for (const auto& [outpoint, output] : outputs) {
            if (output.is_spent) continue;
            CTxDestination destination;
            if (!ExtractDestination(output.txout.scriptPubKey, destination)) continue;
            const auto text = QString::fromStdString(EncodeDestination(destination));
            if (text.isEmpty()) continue;
            if (!MoneyRange(output.txout.nValue) || output.txout.nValue > MAX_MONEY - balances[text]) throw std::runtime_error("Invalid address balance");
            balances[text] += output.txout.nValue;
            if (output.txout.nValue > 0 && change_outpoints.contains(outpoint)) change.insert(text);
        }
    }
    std::vector<AddressEntry> entries;
    if (category == Change) {
        for (const auto& text : change) {
            entries.push_back({text, QString::fromStdString(labels[text]), Change, used.contains(text),
                balances[text], ScriptTypeName(DecodeDestination(text.toStdString())), false, false, {}, {}, {}, {}, {}});
        }
    } else {
        for (const auto& address : addresses) {
            if (!address.is_mine || address.purpose != AddressPurpose::RECEIVE) continue;
            const auto text = QString::fromStdString(EncodeDestination(address.dest));
            if (text.isEmpty()) continue;
            const bool hide = !show_used && used.contains(text);
            if (hide && !hidden) continue;
            (hide ? *hidden : entries).push_back({text, QString::fromStdString(address.name), SingleUse, used.contains(text),
                balances[text], ScriptTypeName(address.dest), true, true, {}, {}, {}, {}, {}});
        }
    }
    const auto finish = [unit](std::vector<AddressEntry>& list) {
        for (auto& entry : list) {
            entry.formatted_address = BitcoinAddress::formattedAddress(entry.address);
            entry.ellipses_address = BitcoinAddress::ellipsesAddress(entry.address);
            entry.category_text = CategoryName(entry.category);
            entry.balance_text = QmlBitcoinUnits::format(QmlBitcoinUnits::fromDisplayUnit(unit), entry.current_balance);
            entry.display_amount = DisplayAmount(entry.current_balance, unit);
        }
        std::sort(list.begin(), list.end(), [](const auto& a, const auto& b) { return a.address < b.address; });
    };
    finish(entries);
    if (hidden) finish(*hidden);
    return entries;
}
