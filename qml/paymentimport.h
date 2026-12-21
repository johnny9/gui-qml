// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_PAYMENTIMPORT_H
#define BITCOIN_QML_PAYMENTIMPORT_H

#include <qml/models/psbtfeeservices.h>
#include <qml/paymentimportbatch.h>
#include <qml/psbtworktypes.h>

#include <QString>
#include <QUrl>
#include <memory>

namespace paymentimport {
enum class Kind { Unknown, Payment, Psbt };

struct Input {
    enum class Kind { Text, File, Drop };
    Kind kind{Kind::Text};
    QString value;
    SourceField field{SourceField::WholeRequest};
    int url_count{0};
    QUrl url{};
};

struct Inspection {
    Kind kind{Kind::Unknown};
    senddraft::PaymentRequest payment;
    SourceField field{SourceField::WholeRequest};
    std::shared_ptr<const psbtwork::Snapshot> psbt;
    QString error;
    QString source_identity;
    QString payment_identity;
};

Inspection ReadSource(const Input& input);
Inspection AnalyzeSource(const Inspection& source, const psbtfee::Lookup& lookup = {});
} // namespace paymentimport

#endif // BITCOIN_QML_PAYMENTIMPORT_H
