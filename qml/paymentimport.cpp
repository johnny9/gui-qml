// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/paymentimport.h>
#include <qml/models/bitcoinuri.h>
#include <qml/psbtwork.h>

#include <QCryptographicHash>
#include <QFile>
#include <QFileInfo>
#include <QUrl>
#include <key_io.h>
#include <psbt.h>

#include <span>
#include <utility>

namespace paymentimport {
namespace {
constexpr qsizetype MAX_TEXT{1024 * 1024}, MAX_FILE{MAX_FILE_SIZE_PSBT};
Inspection Invalid(const QString& error) { Inspection result; result.error = error.left(4096); return result; }
QString PaymentIdentity(const senddraft::PaymentRequest& payment)
{
    const auto destination = DecodeDestination(payment.address.toStdString());
    const auto address = IsValidDestination(destination) ? QString::fromStdString(EncodeDestination(destination)) : payment.address;
    QByteArray bytes;
    for (const auto& field : {address, payment.amount ? QString::number(*payment.amount) : QStringLiteral("absent"), payment.label, payment.message}) {
        const auto encoded = field.toUtf8();
        bytes += QByteArray::number(encoded.size()) + ':' + encoded;
    }
    return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}
} // namespace

Inspection ReadSource(const Input& input)
{
    auto kind = input.kind;
    QString value = input.value;
    if (kind == Input::Kind::Drop) {
        if (input.url_count < 0 || input.url_count > 1) return Invalid(QStringLiteral("Drop one payment request or PSBT at a time."));
        if (input.url_count == 1) value = input.url.toString();
        kind = input.url_count == 1 && input.url.isLocalFile() ? Input::Kind::File : Input::Kind::Text;
    } else if (kind == Input::Kind::File && !input.url.isEmpty()) {
        value = input.url.toString();
    }
    QByteArray bytes;
    QString identity_path;
    if (kind == Input::Kind::File) {
        const auto path = psbtwork::LocalFilePath(value);
        if (path.isEmpty() || path.size() > 4096) return Invalid(QStringLiteral("The import path is invalid."));
        if (!QFileInfo(path).isFile()) return Invalid(QStringLiteral("The import source must be a regular local file."));
        QFile file{path};
        if (!file.open(QIODevice::ReadOnly)) return Invalid(QStringLiteral("The import source could not be opened."));
        identity_path = QFileInfo(file).canonicalFilePath();
        if (identity_path.isEmpty()) return Invalid(QStringLiteral("The import file path could not be resolved."));
        bytes = file.read(MAX_FILE + 1);
        if (file.error() != QFileDevice::NoError || bytes.size() > MAX_FILE || !file.atEnd())
            return Invalid(QStringLiteral("The import source is too large or could not be read."));
    } else {
        if (value.size() > MAX_TEXT) return Invalid(QStringLiteral("The import source is too large."));
        bytes = value.toUtf8();
    }
    Inspection result;
    result.field = input.field;
    result.source_identity = QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex()) + QLatin1Char(':') +
        QString::fromLatin1(QCryptographicHash::hash(identity_path.toUtf8(), QCryptographicHash::Sha256).toHex());
    const auto text = QString::fromUtf8(bytes).trimmed();
    if (text.startsWith(QStringLiteral("bitcoin:"), Qt::CaseInsensitive)) {
        const auto payment = BitcoinUri::Parse(text);
        if (!payment.success) return Invalid(payment.error);
        if (payment.address.size() > 1024 || payment.label.size() > senddraft::Limits::note ||
            payment.message.size() > senddraft::Limits::message) return Invalid(QStringLiteral("The payment request metadata is too large."));
        result.kind = Kind::Payment;
        result.payment.address = payment.address;
        result.payment.label = payment.label;
        result.payment.message = payment.message;
        if (payment.has_amount) result.payment.amount = payment.amount_sats;
        result.payment_identity = PaymentIdentity(result.payment);
        // Public URI fields never manufacture a user-authored private note.
        return result;
    }
    const auto raw = DecodeRawPSBT(std::as_bytes(std::span{bytes.constData(), static_cast<size_t>(bytes.size())}));
    auto document = raw ? std::optional<PartiallySignedTransaction>{*raw} : std::nullopt;
    if (!document) {
        const auto decoded = DecodeBase64PSBT(text.toStdString());
        if (decoded) document = *decoded;
    }
    if (!document) return Invalid(QStringLiteral("The source is not a supported payment request or PSBT."));
    const auto transaction = document->GetUnsignedTx();
    if (!transaction || transaction->vin.empty() || transaction->vout.empty() ||
        document->inputs.size() != transaction->vin.size() || document->outputs.size() != transaction->vout.size())
        return Invalid(QStringLiteral("The PSBT is malformed."));
    auto parsed = std::make_shared<psbtwork::Snapshot>();
    parsed->document = std::make_shared<const PartiallySignedTransaction>(std::move(*document));
    result.kind = Kind::Psbt;
    result.psbt = std::move(parsed);
    return result;
}

Inspection AnalyzeSource(const Inspection& source, const psbtfee::Lookup& lookup)
{
    if (source.kind != Kind::Psbt || !source.psbt || !source.psbt->document) return Invalid(QStringLiteral("No PSBT is available for inspection."));
    psbtwork::Request request;
    request.kind = psbtwork::Kind::Inspect;
    request.document = source.psbt->document;
    psbtwork::Context context;
    context.lookup = lookup;
    const auto analyzed = psbtwork::Execute(nullptr, std::move(request), context);
    if (!analyzed.snapshot) return Invalid(analyzed.error.isEmpty() ? QStringLiteral("The PSBT could not be inspected.") : analyzed.error);
    auto result = source;
    result.psbt = analyzed.snapshot;
    return result;
}
} // namespace paymentimport
