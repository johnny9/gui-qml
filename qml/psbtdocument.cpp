// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/psbtdocument.h>
#include <qml/psbtsignatures.h>

#include <QCoreApplication>

namespace {
QString Tr(const char* text, const char* comment = nullptr, int n = -1)
{
    return QCoreApplication::translate("PsbtQmlModel", text, comment, n);
}
} // namespace

void psbtdocument::Qualify(psbtwork::Snapshot& snapshot)
{
    const auto transaction = snapshot.document ? snapshot.document->GetUnsignedTx() : std::nullopt;
    const bool structure = transaction && !transaction->vin.empty() && !transaction->vout.empty()
        && snapshot.document->inputs.size() == transaction->vin.size()
        && snapshot.document->outputs.size() == transaction->vout.size();
    const auto& assessed = snapshot.assessment ? snapshot.assessment : snapshot.document;
    const bool amounts_verified = structure && snapshot.proof
        && psbtfee::MatchesReview(*snapshot.document, *snapshot.proof, snapshot.proof->amount)
        && assessed && psbtfee::MatchesReview(*assessed, *snapshot.proof, snapshot.proof->amount);
    if (amounts_verified && !psbtsignatures::VerifyFinalizedInputs(*assessed, snapshot.complete)) {
        snapshot.complete = false;
        snapshot.signature_state = psbtwork::SignatureState::Invalid;
        snapshot.metadata_failed = true;
        snapshot.error = Tr("The PSBT contains invalid signatures.");
    } else snapshot.signature_state = !amounts_verified ? psbtwork::SignatureState::Unverified
        : snapshot.complete ? psbtwork::SignatureState::Verified : psbtwork::SignatureState::Incomplete;
    const bool authorized = amounts_verified && !snapshot.metadata_failed;
    const auto node = psbtpolicy::Evaluate(snapshot.node_info);
    snapshot.node_state = node.state;
    snapshot.can_broadcast = authorized && snapshot.signature_state == psbtwork::SignatureState::Verified
        && node.state != psbtpolicy::State::Blocked;
    if (!authorized && !amounts_verified && snapshot.error.isEmpty()) {
        snapshot.error = Tr("The transaction fee is missing or invalid.");
    }
}
