// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#include <qml/models/walletcreationmodel.h>
#include <qml/localeformat.h>
#include <qml/util.h>
#include <outputtype.h>
#include <QDateTime>
#include <QUuid>
#include <QVariantMap>
#include <algorithm>
#include <functional>
#include <utility>
#include <vector>

namespace {
QString CreatedDate(qint64 time)
{
    return LocaleFormat::format(QDateTime::fromSecsSinceEpoch(time).date(), QStringLiteral("d MMM yyyy"));
}
} // namespace
void WalletCreationText::edit(const QString& text)
{
    if (text.size() > m_maximum) { m_transport_rejected = true; Q_EMIT changed(); return; }
    const bool was_rejected = std::exchange(m_transport_rejected, false);
    if (m_text == text && !was_rejected) return;
    m_text = text;
    const QPointer<WalletCreationText> guard{this};
    Q_EMIT edited(); if (guard) Q_EMIT changed();
}
void WalletCreationText::setError(QString error) { if (m_error == error) return; m_error = std::move(error); Q_EMIT changed(); }
WalletCreationModel::WalletCreationModel(QObject* parent)
    : QObject(parent), m_editor_id(QUuid::createUuid().toString(QUuid::WithoutBraces))
{
    connect(&m_name, &WalletCreationText::edited, this, &WalletCreationModel::edited);
    connect(&m_key, &WalletCreationText::edited, this, &WalletCreationModel::edited);
}
WalletCreationModel::WalletCreationModel(Services services, QObject* parent)
    : WalletCreationModel(parent)
{
    setServices(std::move(services));
}
void WalletCreationModel::setServices(Services services)
{
    if (m_check || m_closed || !services.operation.native.node) return;
    m_services = std::move(services);
    m_check = std::make_unique<WalletValidationModel>(*m_services.operation.native.node, m_services.operation.native.gui_post, this,
        m_services.operation.native.initialized, m_services.operation.native.open_names, m_services.operation.native.shutdown, true,
        WalletValidationModel::Queues{m_services.operation.native.core, m_services.operation.native.outcomes},
        m_services.operation.native.history_start);
    connect(m_check.get(), &WalletValidationModel::changed, this, &WalletCreationModel::validationChanged);
    const QPointer<WalletCreationModel> guard{this};
    edited(); if (guard) Q_EMIT changed();
}
WalletCreationModel::~WalletCreationModel() { discard(); }
WalletCreationModel::SetupPhase WalletCreationModel::setupPhase() const
{
    if (m_closed) return SetupCancelled;
    const auto& native = m_services.operation.native;
    if (!native.node || !native.off_gui_delete || !native.core || !native.outcomes) return SetupRejected;
    return m_setup_phase;
}
WalletLifecycleOperationError WalletCreationModel::setupError() const
{
    return setupPhase() == SetupRejected ? WalletLifecycleOperationError{QStringLiteral("Unavailable"), tr("Wallet creation is unavailable."), {}, {}} : WalletLifecycleOperationError{};
}
QString WalletCreationModel::selectedSignerId() const
{
    if (m_kind != ExternalSigner || !m_services.signer) return {};
    const auto snapshot = m_services.signer();
    return snapshot.id.isEmpty() ? snapshot.name : snapshot.id;
}
bool WalletCreationModel::canCreate() const
{
    const auto creation_guard = m_services.operation.native.creation_guard;
    if (setupPhase() != SetupReady || !creation_guard || creation_guard->creationPending() || creation_guard->legacyBusy() || !m_check || !m_check->ready() || !m_check->nameError().isEmpty() || !m_name.error().isEmpty()) return false;
    if (m_kind == WatchOnly && (!m_check->xpubValid() || !m_key.error().isEmpty() || (needsAddressType() && m_address_type.isEmpty()) || (needsBirthDate() && !birthPeriodAvailable(m_birth_period, QDateTime::currentSecsSinceEpoch())))) return false;
    if (m_kind == ExternalSigner) {
        const auto signer = m_services.signer ? m_services.signer() : walletcreation::SignerSnapshot{};
        if (signer.pending || !signer.configured || signer.count != 1 || !signer.error.isEmpty()) return false;
    }
    return true;
}
void WalletCreationModel::edited()
{
    if (m_closed) return;
    ++m_revision; m_command_error = {};
    if (m_check) { m_check->setName(m_name.text()); m_check->setXpub(m_key.text()); }
    Q_EMIT changed();
}
void WalletCreationModel::validationChanged()
{
    if (m_closed || !m_check) return;
    if (m_setup_phase == SetupRequested && !m_check->pending() && m_services.operation.native.initialized && m_services.operation.native.initialized->load()) m_setup_phase = m_check->error().isEmpty() ? SetupReady : SetupRejected;
    const QPointer<WalletCreationModel> guard{this};
    QString name_error;
    if (!m_check->pending()) name_error = m_check->error().isEmpty() ? m_check->nameError() : m_check->error();
    m_name.setError(std::move(name_error));
    if (!guard) return;
    const auto& summary = m_check->watchOnly();
    // Choices made for one key or set of descriptors do not carry over to another.
    if (!summary.import_id.isEmpty()) {
        if (!m_import_id.isEmpty() && summary.import_id != m_import_id && (!m_address_type.isEmpty() || m_birth_period != BirthUnset)) {
            m_address_type.clear(); m_birth_period = BirthUnset; ++m_revision;
            m_check->setAddressType({});
        }
        m_import_id = summary.import_id;
    }
    m_key.setError(m_check->ready() && !m_key.text().trimmed().isEmpty() && !m_check->xpubValid()
        ? (summary.error.isEmpty() ? tr("Invalid extended public key.") : summary.error) : QString{});
    if (guard) Q_EMIT changed();
}
void WalletCreationModel::chooseAddressType(const QString& type)
{
    if (m_closed || m_address_type == type || (!type.isEmpty() && !ParseOutputType(type.toStdString()))) return;
    m_address_type = type; ++m_revision;
    if (m_check) m_check->setAddressType(type);
    Q_EMIT changed();
}
void WalletCreationModel::chooseBirthPeriod(BirthPeriod period)
{
    if (m_closed || period < BirthUnset || period > BirthSinceOldestBlock || m_birth_period == period) return;
    m_birth_period = period; ++m_revision; Q_EMIT changed();
}
WalletCreationModel::ImportKind WalletCreationModel::importKind() const
{
    if (!m_check) return NoImport;
    switch (m_check->watchOnly().kind) {
    case walletcreation::WatchOnlyImport::Kind::ExtendedKey: return ExtendedKeyImport;
    case walletcreation::WatchOnlyImport::Kind::Descriptors: return DescriptorImport;
    case walletcreation::WatchOnlyImport::Kind::DescriptorJson: return DescriptorJsonImport;
    case walletcreation::WatchOnlyImport::Kind::Empty: break;
    }
    return NoImport;
}
int WalletCreationModel::importErrorLine() const { return m_check ? m_check->watchOnly().error_line : -1; }
QString WalletCreationModel::importWarning() const { return m_check ? m_check->watchOnly().warning : QString{}; }
QString WalletCreationModel::importSummary() const
{
    const auto* summary = m_check ? &m_check->watchOnly() : nullptr;
    if (!summary || !summary->valid) return tr("Only public information is imported. Private keys stay with your signer.");
    const auto types = summary->address_types.join(QStringLiteral(", "));
    QString text;
    if (summary->kind == walletcreation::WatchOnlyImport::Kind::ExtendedKey) {
        if (summary->address_types.isEmpty()) return tr("Extended key. Choose its address type below.");
        //: %1 is an address type, such as "Bech32 (SegWit)".
        text = tr("Extended key. Imported as %1 receive and change addresses.").arg(types);
    } else {
        text = summary->descriptor_count == 1
            //: %1 is an address type, such as "Bech32 (SegWit)".
            ? tr("1 descriptor: %1.").arg(types)
            //: %1 is a number of descriptors, %2 lists address types, such as "Bech32 (SegWit), Bech32m (Taproot)".
            : tr("%1 descriptors: %2.").arg(summary->descriptor_count).arg(types);
        //: %1 is the date the oldest pasted descriptor was created.
        if (summary->created_time >= 0) text += QLatin1Char(' ') + tr("Created %1.").arg(CreatedDate(summary->created_time));
    }
    return summary->warning.isEmpty() ? text : text + QLatin1Char(' ') + summary->warning;
}
int WalletCreationModel::importDescriptorCount() const { return m_check ? m_check->watchOnly().descriptor_count : 0; }
QStringList WalletCreationModel::importAddressTypes() const { return m_check ? m_check->watchOnly().address_types : QStringList{}; }
qint64 WalletCreationModel::importCreatedTime() const { return m_check ? m_check->watchOnly().created_time : -1; }
QVariantList WalletCreationModel::importRows() const
{
    if (!m_check) return {};
    const auto& summary = m_check->watchOnly();
    QVariantList rows;
    for (const auto& value : summary.rows) {
        auto row = value.toMap();
        // Only a descriptor created on another day than the import says so.
        const auto time = row.value(QStringLiteral("createdTime")).toLongLong();
        const auto created = time >= 0 && summary.created_time >= 0 ? CreatedDate(time) : QString{};
        //: %1 is the date a descriptor was created.
        row.insert(QStringLiteral("created"), created.isEmpty() || created == CreatedDate(summary.created_time) ? QString{} : tr("created %1").arg(created));
        rows.append(row);
    }
    return rows;
}
bool WalletCreationModel::needsAddressType() const { return m_check && m_check->watchOnly().valid && m_check->watchOnly().needs_address_type; }
bool WalletCreationModel::needsBirthDate() const { return m_check && m_check->watchOnly().valid && m_check->watchOnly().needs_birth_date; }
qint64 WalletCreationModel::importHistoryStart() const { return needsBirthDate() ? m_check->historyStart() : -1; }
qint64 WalletCreationModel::birthTime(BirthPeriod period, qint64 now) const
{
    constexpr qint64 day{24 * 60 * 60};
    switch (period) {
    case BirthLastMonth: return now - 31 * day;
    case BirthLastYear: return now - 366 * day;
    case BirthUnknown: return 0;
    case BirthSinceOldestBlock: return importHistoryStart();
    case BirthUnset: break;
    }
    return -1;
}
bool WalletCreationModel::birthPeriodAvailable(BirthPeriod period, qint64 now) const
{
    const qint64 start{importHistoryStart()};
    if (period == BirthUnset || (period == BirthSinceOldestBlock && start < 0)) return false;
    return start < 0 || birthTime(period, now) >= start;
}
QVariantList WalletCreationModel::birthOptions() const
{
    const qint64 now{QDateTime::currentSecsSinceEpoch()};
    std::vector<std::pair<BirthPeriod, QString>> periods{{BirthLastMonth, QStringLiteral("month")}, {BirthLastYear, QStringLiteral("year")}, {BirthUnknown, QStringLiteral("unknown")}};
    if (importHistoryStart() >= 0) periods.emplace_back(BirthSinceOldestBlock, QStringLiteral("kept"));
    // Newest first, so the oldest block sits between the dates it divides.
    std::ranges::stable_sort(periods, std::ranges::greater{}, [&](const auto& period) { return birthTime(period.first, now); });
    QVariantList options;
    for (const auto& [period, choice] : periods) {
        options.append(QVariantMap{{QStringLiteral("period"), int(period)}, {QStringLiteral("choice"), choice},
                                   {QStringLiteral("time"), birthTime(period, now)}, {QStringLiteral("available"), birthPeriodAvailable(period, now)}});
    }
    return options;
}
QVariantList WalletCreationModel::addressTypeOptions() const
{
    QVariantList options;
    for (const OutputType type : {OutputType::BECH32, OutputType::BECH32M, OutputType::P2SH_SEGWIT, OutputType::LEGACY})
        options.append(QVariantMap{{QStringLiteral("id"), QString::fromStdString(FormatOutputType(type))}, {QStringLiteral("label"), QmlUtil::OutputTypeLabel(type)}});
    return options;
}
void WalletCreationModel::chooseKind(Kind kind) { if (m_closed || kind < Software || kind > ExternalSigner || m_kind == kind) return; m_kind = kind; ++m_revision; Q_EMIT changed(); }
void WalletCreationModel::setEncryptRequested(bool encrypt) { if (m_closed || m_encrypt == encrypt) return; m_encrypt = encrypt; ++m_revision; Q_EMIT changed(); }
WalletLifecycleOperation* WalletCreationModel::create(const QString& passphrase, const QString& confirmation)
{
    walletcreation::Request request;
    if (m_closed) request.transport_error = {QStringLiteral("FactoryClosed"), tr("This creation editor has closed."), {}, {}};
    request.editor_revision = m_revision; request.kind = static_cast<walletcreation::Kind>(m_kind);
    request.submitted_name = m_name.text(); request.extended_public_key = m_key.text(); request.signer_id = selectedSignerId();
    if (m_kind == WatchOnly) {
        request.address_type = m_address_type;
        // The rescan starts at the chosen time.
        request.birth_time = birthTime(m_birth_period, QDateTime::currentSecsSinceEpoch());
    }
    request.encrypt = m_encrypt;
    request.signer = m_services.signer ? m_services.signer() : walletcreation::SignerSnapshot{};
    if (m_name.transportRejected() || m_key.transportRejected() || request.submitted_name.size() > 32768 || request.extended_public_key.size() > walletcreation::MAX_WATCH_ONLY_IMPORT || request.signer_id.size() > 4096) request.transport_error = {QStringLiteral("SizeLimit"), tr("This wallet input is too long. No wallet was created."), {}, {}};
    if (m_kind == Software && m_encrypt && request.transport_error.empty()) {
        auto captured_passphrase = m_services.operation.native.capture(passphrase);
        auto captured_confirmation = m_services.operation.native.capture(confirmation);
        if (!captured_passphrase || !captured_confirmation) {
            request.transport_error = {QStringLiteral("InputUnavailable"), tr("The password could not be used. No wallet was created."), QStringLiteral("credentials"), {}};
        } else {
            request.passphrase = std::move(captured_passphrase.input);
            request.confirmation = std::move(captured_confirmation.input);
        }
    }
    auto* operation = WalletLifecycleOperation::Make(m_services.operation, std::move(request));
    if (!operation->accepted()) {
        m_command_error = operation->error();
        const QPointer<WalletCreationModel> guard{this};
        Q_EMIT commandRejected(operation->operationId(), m_command_error); if (guard) Q_EMIT changed();
        return operation;
    }
    m_command_error = {};
    m_operation = operation;
    const QPointer<WalletCreationModel> guard{this}; const QPointer<WalletLifecycleOperation> op_ref{operation};
    Q_EMIT operationCreated(operation);
    if (op_ref) operation->start();
    if (guard) Q_EMIT changed();
    return op_ref;
}
void WalletCreationModel::refreshCapabilities() { if (!m_closed) validationChanged(); }
void WalletCreationModel::discard() { if (m_closed) return; m_closed = true; if (m_check) m_check->close(); m_services.operation.native.open_names.reset(); m_services.operation.publisher.reset(); Q_EMIT changed(); }

