// Copyright (c) 2025-2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/models/sendrecipient.h>
#include <qml/models/walletmodel.h>
#include <chainparams.h>
#include <key_io.h>
#include <policy/feerate.h>
#include <policy/policy.h>
#include <QPointer>
#include <atomic>
#include <memory>

namespace {
std::atomic<quint64> NEXT_RECIPIENT{0};
bool SameText(const QString& a, const QString& b) { return a.size() == b.size() && (a.isEmpty() || a.constData() == b.constData()); }
const CChainParams& MainChainParams()
{
    static const std::unique_ptr<const CChainParams> params = CChainParams::Main();
    return *params;
}
const CChainParams& TestNetChainParams()
{
    static const std::unique_ptr<const CChainParams> params = CChainParams::TestNet();
    return *params;
}
} // namespace

SendRecipient::SendRecipient(WalletModel* wallet, QObject* parent)
    : QObject(parent), m_wallet(wallet), m_identity(++NEXT_RECIPIENT),
      m_address(new BitcoinAddress(this)), m_amount(new BitcoinAmount(this))
{
    connect(m_address, &BitcoinAddress::addressChanged, this, [this] {
        if (closed()) return;
        const QPointer<SendRecipient> guard{this};
        Q_EMIT addressChanged();
        if (guard && !closed()) validate();
    });
    connect(m_address, &BitcoinAddress::normalizationChanged, this, [this] {
        // A closed recipient ignores its address editor.
        if (closed()) return;
        const QPointer<SendRecipient> guard{this};
        // The address field also requests canonical formatting on blur. An
        // unchanged address is UI, not a new user intent. Changes
        // during a payment import belong to the import.
        const auto address = m_address->address();
        const bool input_changed = address != m_address_intent_value;
        m_address_intent_value = address;
        if (input_changed && !m_batching && !inputLocked()) Q_EMIT inputEdited();
        if (guard && !closed()) validate();
    });
    connect(m_amount, &BitcoinAmount::valueEdited, this, &SendRecipient::recordAmountEdit);
    connect(m_amount, &BitcoinAmount::amountChanged, this, [this] { validate(); });
    connect(m_amount, &BitcoinAmount::inputChanged, this, [this] { validate(); });
    if (m_wallet) {
        connect(m_wallet, &WalletModel::balanceChanged, this, [this] { validate(); });
        connect(m_wallet, &WalletModel::balanceStatusChanged, this, [this] { validate(); });
        connect(m_wallet, &WalletModel::sendLimitsChanged, this, [this] { validate(); });
    }
    validate(/*notify=*/false);
}

SendRecipient::~SendRecipient() { close(); }

bool SendRecipient::inputLocked() const { return m_closed || (m_importing && m_importing->load()); }

void SendRecipient::setOpening(std::shared_ptr<walletopening::Session> opening, guithread::Post)
{
    if (closed() || (m_opening && m_opening != opening)) return;
    if (m_opening == opening) return;
    m_opening = std::move(opening);
    if (!m_opening || !m_opening->available()) return;
    validate();
}

void SendRecipient::close()
{
    if (m_closed) return;
    m_closed = true;
    m_validated.reset();
}

SendRecipient::Snapshot SendRecipient::draft() const
{
    if (m_validated && m_validated->revision == m_revision) return *m_validated;
    return editorDraft();
}

SendRecipient::Snapshot SendRecipient::editorDraft() const
{
    Snapshot value;
    value.recipient_id = m_identity;
    value.revision = m_revision;
    value.amount_intent_revision = m_amount_intent_revision;
    value.address = m_address->address();
    value.label = m_label;
    value.message = m_message;
    value.request_label = m_request_label;
    value.request_address = m_request_address;
    value.payment_request = hasPaymentRequest();
    value.mode = m_amount_mode == AmountMode::Maximum ? senddraft::AmountMode::Maximum : senddraft::AmountMode::Fixed;
    value.amount_set = m_amount->isSet();
    value.validation_pending = false;
    value.amount = m_amount->satoshi();
    value.input_acceptable = m_amount->inputAcceptable() && m_limit_error.isEmpty();
    value.input_error = m_limit_error.isEmpty() ? m_amount->inputError() : m_limit_error;
    return value;
}

void SendRecipient::validate(bool notify)
{
    if (closed() || m_batching || (m_opening && !m_opening->available())) return;
    auto value = editorDraft();
    const bool amount_set = m_amount->isSet();
    const bool wallet = bool(m_wallet);
    const bool known = wallet && m_wallet->balanceKnown();
    const auto balance = wallet ? m_wallet->displayedBalanceSatoshi() : CAmount{0};
    const auto dust = wallet ? m_wallet->dustRelayFee() : CFeeRate{DUST_RELAY_TX_FEE};
    if (m_validated) {
        const auto& old = *m_validated;
        if (old.address == value.address && SameText(old.label, value.label) && SameText(old.message, value.message) &&
            SameText(old.request_label, value.request_label) && old.request_address == value.request_address &&
            old.payment_request == value.payment_request && old.amount == value.amount &&
            old.amount_intent_revision == value.amount_intent_revision &&
            old.input_acceptable == value.input_acceptable && old.input_error == value.input_error &&
            m_last_amount_set == amount_set && m_last_wallet == wallet && m_last_balance_known == known &&
            m_last_balance == balance && m_last_dust.GetFeePerK() == dust.GetFeePerK()) {
            return;
        }
    }
    bool source_changed{false};
    if (value.payment_request && value.address != value.request_address) {
        value.payment_request = false;
        value.request_address.clear();
        value.request_label.clear();
        value.message.clear();
        source_changed = m_request_address != value.request_address ||
                         m_request_label != value.request_label ||
                         m_message != value.message;
        m_request_address.clear();
        m_request_label.clear();
        m_message.clear();
    }
    const auto address_std = value.address.toStdString();
    value.destination = DecodeDestination(address_std);
    value.validation_pending = false;
    const bool decoded_valid = IsValidDestination(value.destination);
    value.address_valid = decoded_valid;
    if (!value.address.isEmpty() && !decoded_valid) {
        if (IsValidDestinationString(address_std, MainChainParams())) {
            value.address_error = tr("Address is valid for mainnet, not the current network");
        } else if (IsValidDestinationString(address_std, TestNetChainParams())) {
            value.address_error = tr("Address is valid for testnet, not the current network");
        } else {
            value.address_error = tr("Invalid address format");
        }
    }
    if (amount_set) {
        if (value.amount <= 0) value.amount_error = tr("Amount must be greater than zero");
        else if (value.amount > MAX_MONEY) value.amount_error = tr("Amount exceeds maximum limit of 21,000,000 BTC");
        else if (value.address_valid && IsDust(CTxOut{value.amount, GetScriptForDestination(value.destination)}, dust)) {
            value.amount_error = tr("Amount is too small to send.");
        } else if (wallet && known && value.amount > balance) {
            value.amount_error = tr("Amount exceeds available balance");
        }
    }
    value.valid = (!wallet || known) && value.input_acceptable && value.address_valid && value.amount_error.isEmpty() && value.amount > 0;
    value.revision = ++m_revision;
    m_last_amount_set = amount_set;
    m_last_wallet = wallet;
    m_last_balance_known = known;
    m_last_balance = balance;
    m_last_dust = dust;
    m_addressError = value.address_error;
    m_amountError = value.amount_error;
    m_validated = std::make_shared<const Snapshot>(std::move(value));
    if (!notify) return;
    const QPointer<SendRecipient> guard{this};
    if (source_changed) {
        Q_EMIT paymentRequestChanged(); if (!guard || closed()) return;
        Q_EMIT messageChanged(); if (!guard || closed()) return;
    }
    Q_EMIT addressErrorChanged(); if (!guard || closed()) return;
    Q_EMIT amountErrorChanged(); if (!guard || closed()) return;
    Q_EMIT draftChanged(); if (guard && !closed()) Q_EMIT isValidChanged();
}

BitcoinAddress* SendRecipient::address() const { return m_address; }
void SendRecipient::setAddress(const QString& address) { if (!inputLocked()) m_address->setAddress(address, 0); }
QString SendRecipient::addressError() const { return m_addressError; }
QString SendRecipient::label() const { return m_label; }

bool SendRecipient::editPrivateNote(const QString& value)
{
    if (inputLocked()) return false;
    const bool accepted = value.size() <= senddraft::Limits::note;
    const QPointer<SendRecipient> guard{this};
    setLabel(value);
    return guard && !inputLocked() && accepted;
}

void SendRecipient::setLabel(const QString& label)
{
    if (inputLocked()) return;
    if (label.size() > senddraft::Limits::note) {
        m_limit_error = tr("Private note exceeds the 256-character limit.");
        const QPointer<SendRecipient> guard{this};
        Q_EMIT inputEdited();
        if (guard && !inputLocked()) validate();
        return;
    }
    const bool changed = !SameText(m_label, label), had_error = !m_limit_error.isEmpty();
    m_limit_error.clear();
    if (!changed && !had_error) return;
    m_label = label;
    const QPointer<SendRecipient> guard{this};
    if (!m_batching) Q_EMIT inputEdited();
    if (!guard || inputLocked()) return;
    if (changed) Q_EMIT labelChanged();
    if (guard && !inputLocked()) validate();
}

BitcoinAmount* SendRecipient::amount() const { return m_amount; }
QString SendRecipient::amountError() const { return m_amount->inputAcceptable() ? m_amountError : m_amount->inputError(); }
QString SendRecipient::message() const { return m_message; }

void SendRecipient::setMessage(const QString& message)
{
    if (inputLocked()) return;
    if (message.size() > senddraft::Limits::message) {
        m_limit_error = tr("Payment message exceeds the 2048-character limit.");
        validate();
        return;
    }
    m_limit_error.clear();
    if (SameText(m_message, message)) { validate(); return; }
    m_message = message;
    const QPointer<SendRecipient> guard{this};
    if (!m_batching) Q_EMIT inputEdited();
    if (!guard || inputLocked()) return;
    Q_EMIT messageChanged();
    if (guard && !inputLocked()) validate();
}

CAmount SendRecipient::cAmount() const { return m_amount->satoshi(); }

void SendRecipient::recordAmountEdit()
{
    if (inputLocked()) return;
    ++m_amount_intent_revision;
    if (!m_batching) Q_EMIT inputEdited();
}

void SendRecipient::chooseFixedAmount()
{
    const QPointer<SendRecipient> guard{this};
    recordAmountEdit();
    if (guard && !closed()) validate();
}

void SendRecipient::chooseMaximum()
{
    if (!inputLocked()) Q_EMIT amountModeRequested(AmountMode::Maximum);
}

void SendRecipient::projectAmountMode(senddraft::AmountMode mode)
{
    const auto value = mode == senddraft::AmountMode::Maximum ? AmountMode::Maximum : AmountMode::Fixed;
    if (closed() || m_amount_mode == value) return;
    m_amount_mode = value;
    Q_EMIT amountModeChanged();
}

void SendRecipient::clearImportedMetadata()
{
    if (inputLocked()) return;
    m_request_address.clear();
    m_request_label.clear();
    m_message.clear();
    const QPointer<SendRecipient> guard{this};
    Q_EMIT inputEdited();
    if (!guard || inputLocked()) return;
    Q_EMIT paymentRequestChanged();
    if (!guard || inputLocked()) return;
    Q_EMIT messageChanged();
    if (guard && !inputLocked()) validate();
}

void SendRecipient::applyPaymentRequest(const QString& address, const QString& pay_to, const QString& message)
{
    applyImportedPayment({address, pay_to, message, {}, {}, false});
}

void SendRecipient::projectImportedPayment(const Snapshot& value, const QString& formatted_address,
                                           bool amount_changed, bool private_note_changed)
{
    if (closed() || value.recipient_id != m_identity) return;
    const QPointer<SendRecipient> guard{this};
    ++m_import_sequence;
    m_batching = true;
    if (private_note_changed) m_limit_error.clear();
    m_request_address = value.request_address;
    m_request_label = value.request_label;
    m_message = value.message;
    m_label = value.label;
    m_amount_intent_revision = value.amount_intent_revision;
    m_address_intent_value = value.address;
    m_address->projectAddress(value.address, formatted_address);
    if (!guard || closed()) return;
    // An omitted URI amount preserves the raw editor, including incomplete
    // text and Maximum intent. Only an explicit imported amount replaces it.
    if (amount_changed) m_amount->setSatoshi(value.amount, BitcoinAmount::Origin::Model);
    if (!guard || closed()) return;
    projectAmountMode(value.mode);
    if (!guard || closed()) return;
    m_batching = false;
    Q_EMIT paymentRequestChanged(); if (!guard || closed()) return;
    Q_EMIT messageChanged(); if (!guard || closed()) return;
    Q_EMIT labelChanged(); if (guard && !closed()) validate();
}

void SendRecipient::applyImportedPayment(const senddraft::PaymentRequest& request)
{
    if (inputLocked() || (m_opening && !m_opening->available())) return;
    if (request.label.size() > senddraft::Limits::note || request.message.size() > senddraft::Limits::message ||
        request.private_note.size() > senddraft::Limits::note || request.address.size() > 1024 ||
        (request.amount && !MoneyRange(*request.amount))) {
        m_limit_error = tr("The payment request exceeds the Send draft input limits.");
        validate();
        return;
    }
    const QPointer<SendRecipient> guard{this};
    const auto sequence = ++m_import_sequence;
    m_batching = true;
    m_limit_error.clear();
    if (request.amount) chooseFixedAmount();
    if (!guard || inputLocked() || m_import_sequence != sequence) return;
    const auto amount_intent = m_amount_intent_revision;
    // The canonical address editor owns normalization. All imported public
    // fields belong to this one request; private text changes only with approval.
    m_request_address = request.address;
    m_request_label = request.label;
    m_message = request.message;
    const bool note_changed = !request.private_note.isEmpty() && (m_label.isEmpty() || request.replace_private_note);
    if (note_changed) m_label = request.private_note;
    setAddress(request.address);
    if (!guard || inputLocked() || m_import_sequence != sequence) return;
    // The request's address is the editor's normalized form of it.
    m_request_address = m_address->address();
    if (request.amount && m_amount_intent_revision == amount_intent) {
        m_amount->setSatoshi(*request.amount, BitcoinAmount::Origin::Model);
    }
    if (!guard || inputLocked() || m_import_sequence != sequence) return;
    m_batching = false;
    Q_EMIT inputEdited(); if (!guard || inputLocked()) return;
    Q_EMIT paymentRequestChanged(); if (!guard || inputLocked()) return;
    Q_EMIT messageChanged(); if (!guard || inputLocked()) return;
    if (note_changed) Q_EMIT labelChanged();
    if (guard && !inputLocked()) validate();
}

void SendRecipient::applyParsedPaymentRequest(const QVariantMap& parsed, bool replace_private_note)
{
    if (!parsed.value("success").toBool()) return;
    senddraft::PaymentRequest request;
    request.address = parsed.value("address").toString();
    if (parsed.value("hasLabel").toBool()) request.label = parsed.value("label").toString();
    if (parsed.value("hasMessage").toBool()) request.message = parsed.value("uriMessage").toString();
    if (parsed.value("hasAmount").toBool()) request.amount = parsed.value("amountSats").toLongLong();
    request.private_note = parsed.value("privateNote").toString();
    request.replace_private_note = replace_private_note;
    applyImportedPayment(request);
}

void SendRecipient::clear()
{
    if (inputLocked()) return;
    m_request_address.clear();
    m_request_label.clear();
    m_label.clear();
    m_message.clear();
    m_limit_error.clear();
    ++m_import_sequence;
    m_batching = true;
    const QPointer<SendRecipient> guard{this};
    m_address->setAddress("", 0); if (!guard || inputLocked()) return;
    m_amount->clear(); if (!guard || inputLocked()) return;
    m_batching = false;
    Q_EMIT inputEdited(); if (!guard || inputLocked()) return;
    Q_EMIT paymentRequestChanged(); if (!guard || inputLocked()) return;
    Q_EMIT labelChanged(); if (!guard || inputLocked()) return;
    Q_EMIT messageChanged(); if (guard && !inputLocked()) validate();
}

bool SendRecipient::isValid() const
{
    return !closed() && (!m_wallet || m_wallet->available()) && m_validated &&
           m_validated->revision == m_revision && m_validated->valid;
}
