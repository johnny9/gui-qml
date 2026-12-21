// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_WALLETSEND_H
#define BITCOIN_QML_WALLETSEND_H

#include <qml/models/psbtfee.h>
#include <qml/walletrequests.h>
#include <qml/secretinput.h>
#include <qml/psbtpolicy.h>
#include <qml/psbtsignatures.h>
#include <atomic>

namespace walletsend {
bool VerifyExternalTransaction(interfaces::Wallet& wallet, const CTransaction& transaction);
enum class Submission { Unknown, Mempool, Confirmed, NotInMempool, Conflicted, Abandoned };
enum class Action { Submit, SignOnly };
enum class Notice { SweepConsentRequired, CredentialsRequired, Finished, Notes };
enum class Stage { Idle, AwaitingSweepConsent, AwaitingCredentials, SigningOnly, Submitting, Finished };
enum class Record { Unknown, NotFound, Recorded };
enum class Error { None, Rejected, InvalidStructure, CannotSign, NeedsUnlock, IncorrectPassphrase, InvalidFee, ChangedTransaction, Incomplete, Signer, Uncertain, Cancelled, NeedsSignerApproval, InvalidSignature, NodePolicy, UnverifiedSignatures, UncommittedOutputs };
/** Explicit review withdrawal may win before the irreversible commit boundary.
 * Observer destruction does not withdraw an already accepted action. */
class CommitConsent {
public:
    bool withdrawn() const { return m_state.load() == Withdrawn; }
    bool claim() { State expected{Awaiting}; return m_state.compare_exchange_strong(expected, Committing); }
    void withdraw() { State expected{Awaiting}; m_state.compare_exchange_strong(expected, Withdrawn); }
private:
    enum State { Awaiting, Committing, Withdrawn };
    std::atomic<State> m_state{Awaiting};
};
struct Request {
    Action action{Action::Submit};
    // Opaque model command and exact reviewed-candidate identity. User
    // continuations must present both values; they cannot retarget a later
    // review or a replacement opening.
    uint64_t attempt_id{0}, review_id{0};
    CTransactionRef reviewed;
    std::shared_ptr<const PartiallySignedTransaction> psbt;
    std::shared_ptr<const PartiallySignedTransaction> assessment;
    // Completion belongs to the captured assessment, never a fresh metadata
    // read or the export document's potentially incomplete script fields.
    bool assessed_complete{false};
    std::shared_ptr<const psbtfee::Analysis> proof;
    std::optional<CAmount> approved_fee;
    std::optional<SecureString> passphrase;
    secretinput::Captured captured_passphrase;
    std::shared_ptr<CommitConsent> consent;
    psbtpolicy::Read policy;
    bool sweeps_wallet{false}, full_wallet_consent{false};
    QMap<QString, QString> notes;
};
struct Result {
    Error error{Error::None};
    Txid candidate_txid{};
    Wtxid candidate_wtxid{};
    CTransactionRef committed{};
    CTransactionRef candidate{};
    CTransactionRef signed_transaction{};
    // SignOnly returns the captured document even when the wallet can add only
    // a subset of signatures. It never returns a committed transaction.
    std::shared_ptr<const PartiallySignedTransaction> document;
    std::shared_ptr<const PartiallySignedTransaction> quarantined_document;
    psbtsignatures::Status signature_status{psbtsignatures::Status::Unknown};
    size_t signed_inputs{0};
    bool partial{false};
    Record record{Record::Unknown};
    Submission submission{Submission::Unknown};
    std::optional<common::PSBTError> signer_error{};
    bool relock_failed{false}, notes_requested{false}, update_failed{false};
    QString policy_error;
    std::shared_ptr<walletrequests::Operation> notes{};
    execution::Rejection notes_rejection{execution::Rejection::None};
};
class SendTask : public std::enable_shared_from_this<SendTask>
{
public:
    using Notify = std::function<void(Notice)>;
    SendTask(std::shared_ptr<walletopening::Session> opening,
              std::shared_ptr<walletrequests::Store> notes, Notify notify)
        : m_opening(std::move(opening)), m_notes(std::move(notes)), m_notify(std::move(notify)) {}
    execution::SubmitResult start(Request request, std::shared_ptr<const walletopening::Session::Action> action = {});
    execution::SubmitResult confirmSweep(uint64_t attempt_id, uint64_t review_id);
    execution::SubmitResult providePassphrase(uint64_t attempt_id, uint64_t review_id, secretinput::Captured passphrase);
    execution::SubmitResult cancelPrompt(uint64_t attempt_id, uint64_t review_id);
    Stage stage() const;
    Error promptError() const;
    std::optional<Result> result() const;
private:
    execution::SubmitResult plan(std::function<void()> work);
    void beginOnDomain();
    void dispatchNative(secretinput::Captured passphrase = {});
    void nativeCompleted(Result result);
    void complete(Result result);
    void updateFailed();
    const std::shared_ptr<walletopening::Session> m_opening;
    const std::shared_ptr<walletrequests::Store> m_notes;
    const Notify m_notify;
    mutable std::mutex m_mutex;
    bool m_started{false}, m_update_failed{false}, m_continuation_pending{false};
    Stage m_stage{Stage::Idle};
    Error m_prompt_error{Error::None};
    uint64_t m_attempt_id{0}, m_review_id{0};
    Request m_request;
    std::shared_ptr<const walletopening::Session::Action> m_action;
    std::shared_ptr<CTransactionRef> m_native_result;
    std::shared_ptr<PartiallySignedTransaction> m_native_document_result;
    std::optional<Result> m_result;
};
} // namespace walletsend

namespace walletsigning {
enum class Error { None, InvalidFee, ChangedTransaction, SignerNotFound, SignerFailed, Fill, Failed, Uncertain, UnverifiedInputs, InvalidSignature, UnverifiedSignatures, FeeUnavailable, UncommittedOutputs };
struct Request {
    CTransactionRef reviewed;
    std::shared_ptr<const PartiallySignedTransaction> document;
    std::shared_ptr<const psbtfee::Analysis> proof;
    std::optional<CAmount> approved_fee;
};
struct Result {
    std::shared_ptr<const void> lifetime{};
    Error error{Error::None};
    std::optional<common::PSBTError> fill_error{};
    std::shared_ptr<const PartiallySignedTransaction> document{};
    // Recoverable bytes are separate from the approved review. Unknown
    // contributions may be exported explicitly, never installed or submitted.
    std::shared_ptr<const PartiallySignedTransaction> quarantined_document{};
    psbtsignatures::Status signature_status{psbtsignatures::Status::Unknown};
    CTransactionRef signed_transaction{};
    bool partial{false};
};
Result Approve(interfaces::Wallet& wallet, const Request& request, std::shared_ptr<walletopening::Session> opening = {});
// Production reserves this output before starting the device action, so
// accepted work does not need new allocation start after shutdown closes.
Result ApproveInto(interfaces::Wallet& wallet, const Request& request, std::shared_ptr<Result> output);
} // namespace walletsigning

#endif // BITCOIN_QML_WALLETSEND_H
