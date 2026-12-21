// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/models/bumptransactionmodel.h>
#include <qml/bitcoinunits.h>
#include <qml/guithread.h>
#include <qml/secretinput.h>
#include <QPointer>

namespace {
QString ErrorMessage(walletbump::Error error)
{
    switch (error) {
    case walletbump::Error::None: return {};
    case walletbump::Error::Invalid: return BumpTransactionModel::tr("Invalid fee-bump request.");
    case walletbump::Error::InvalidId: return BumpTransactionModel::tr("Invalid transaction ID.");
    case walletbump::Error::Ineligible: return BumpTransactionModel::tr("Transaction can no longer be bumped.");
    case walletbump::Error::Unavailable: return BumpTransactionModel::tr("The transaction state could not be checked. Prepare it again before confirming.");
    case walletbump::Error::Create: return BumpTransactionModel::tr("Failed to create bump transaction.");
    case walletbump::Error::NeedsUnlock: return BumpTransactionModel::tr("Enter your wallet password to update this transaction.");
    case walletbump::Error::IncorrectPassphrase: return BumpTransactionModel::tr("The wallet password you entered was incorrect.");
    case walletbump::Error::Sign: return BumpTransactionModel::tr("Failed to sign transaction.");
    case walletbump::Error::Changed: return BumpTransactionModel::tr("Signer changed the reviewed replacement transaction.");
    case walletbump::Error::InvalidSignature: return BumpTransactionModel::tr("The replacement transaction has invalid or unverified signatures.");
    case walletbump::Error::Policy: return BumpTransactionModel::tr("The reviewed replacement no longer meets current node policy. Prepare it again before confirming.");
    case walletbump::Error::RelockFailed: return BumpTransactionModel::tr("The wallet lock could not be restored. Check its security state before retrying.");
    case walletbump::Error::Commit: return BumpTransactionModel::tr("The replacement may not have been sent. Check the transaction before trying again.");
    case walletbump::Error::Uncertain: return BumpTransactionModel::tr("The fee may not have been increased. Check Activity before trying again.");
    }
    return {};
}
} // namespace

BumpTransactionModel::BumpTransactionModel(QObject* parent) : FeeBumpOperation(parent) {}

void BumpTransactionModel::setOpening(std::shared_ptr<walletopening::Session> opening, guithread::Post post,
                                      walletbump::Services bump_services)
{
    if (m_closed || busy() || (m_opening && m_opening != opening)) return;
    m_opening = std::move(opening);
    m_post = post ? std::move(post) : guithread::QueuedPost();
    m_bump_services = std::move(bump_services);
}

transactionattempt::CurrentState BumpTransactionModel::attemptInfo() const
{
    return {m_opening ? m_opening->identity() : transactionattempt::SessionId{},
            m_preparation.candidateReview(),
            m_opening && m_opening->available()};
}

BumpTransactionModel::State BumpTransactionModel::ProjectState(transactionattempt::Phase phase)
{
    switch (phase) {
    case transactionattempt::Phase::Idle: return Idle;
    case transactionattempt::Phase::Preparing: return Preparing;
    case transactionattempt::Phase::NeedsUnlock: return NeedsConfirmation;
    case transactionattempt::Phase::Reviewing: return NeedsConfirmation;
    case transactionattempt::Phase::NeedsRevalidation: return NeedsRevalidation;
    case transactionattempt::Phase::Submitting: return Committing;
    case transactionattempt::Phase::Settled: return Succeeded;
    case transactionattempt::Phase::Failed: return Failed;
    case transactionattempt::Phase::Closed: return Closed;
    case transactionattempt::Phase::Uncertain: return Uncertain;
    }
    return Uncertain;
}

void BumpTransactionModel::close()
{
    m_closed = true;
    m_state = Closed;
    m_preparation.close();
    m_review.reset();
    m_commit_result.reset();
    m_observed_outcome.reset();
    m_preparing = m_committing = m_rechecking = false;
}

void BumpTransactionModel::setSecurityStateChangedFn(std::function<void()> fn) { m_security_state_changed = std::move(fn); }

bool BumpTransactionModel::publish()
{
    const QPointer<BumpTransactionModel> observer{this};
    Q_EMIT needsUnlockChanged(); if (!observer) return false;
    Q_EMIT resultChanged(); if (!observer) return false;
    Q_EMIT stateChanged(); return bool(observer);
}

void BumpTransactionModel::clearDisplay()
{
    m_old_fee.clear(); m_new_fee.clear(); m_increase.clear(); m_old_txid.clear(); m_new_txid.clear();
    m_error.clear(); m_unlock_error.clear(); m_needs_unlock = false;
}

void BumpTransactionModel::setDisplayUnit(int unit)
{
    if (m_closed || unit < 0 || unit > 3 || m_display_unit == unit) return;
    m_display_unit = unit;
    refreshFeeDisplay();
    Q_EMIT resultChanged();
}

void BumpTransactionModel::refreshFeeDisplay()
{
    if (!m_review) return;
    const auto unit = QmlBitcoinUnits::fromDisplayUnit(m_display_unit);
    const auto format = [unit](CAmount amount) -> QString {
        return QmlBitcoinUnits::formatForDisplay(unit, amount) + QStringLiteral(" ") + QmlBitcoinUnits::label(unit, amount);
    };
    m_old_fee = format(m_review->old_fee);
    m_new_fee = format(m_review->new_fee);
    m_increase = format(m_review->new_fee - m_review->old_fee);
}

quint64 BumpTransactionModel::requestReviewFeeBump(const QString& txid, unsigned int target_blocks)
{
    if (m_closed || !m_opening || !m_opening->available()) return 0;
    if (m_state == Uncertain) return txid == m_old_txid ? m_attempt_id : 0;
    return requestPrepareFeeBump(txid, target_blocks);
}

quint64 BumpTransactionModel::requestPrepareFeeBump(const QString& txid, unsigned int target_blocks)
{
    if (m_closed || busy()) return 0;
    if (m_state == Uncertain || m_state == Committing) return 0;
    if (!m_opening || !m_opening->available()) {
        m_error = tr("No wallet available."); m_state = Failed; publish(); return 0;
    }
    const auto action = m_opening->startAction();
    if (!action) return 0;

    const auto attempt = m_attempt_id + 1;
    const auto revision = m_view_revision + 1;
    const transactionattempt::CurrentState current_state{m_opening->identity(), 0, m_opening->available()};
    m_preparation = transactionattempt::Preparation{};
    m_preparation.draftChanged(revision);
    const auto attempt_id = m_preparation.begin(current_state.session, current_state.review, attempt);
    if (attempt_id.id == 0) {
        m_error = tr("The fee increase could not be prepared. Try again.");
        m_state = Failed;
        publish();
        return 0;
    }

    m_attempt_id = attempt;
    m_view_revision = revision;
    m_review.reset();
    m_commit_result.reset();
    m_observed_outcome.reset();
    clearDisplay();

    const auto start_error = transactionattempt::ValidateReplacement(current_state, txid);
    if (start_error != transactionattempt::StartError::None) {
        const auto phase = start_error == transactionattempt::StartError::Closed
            ? transactionattempt::Phase::Closed : transactionattempt::Phase::Failed;
        m_preparation.reject(attempt_id, phase);
        m_state = ProjectState(m_preparation.phase());
        m_error = m_state == Failed ? tr("The replacement transaction could not be prepared.") : QString{};
        publish();
        return attempt;
    }

    m_preparing = true;
    m_state = Preparing;
    if (!publish()) return 0;

    const QPointer<BumpTransactionModel> observer{this};
    auto review = std::make_shared<walletbump::Prepared>();
    const auto post = m_post ? m_post : guithread::QueuedPost();
    const bool submitted = m_opening->actionPost(action)(
        [opening = m_opening, txid, target_blocks, review = std::move(review), post, observer, attempt, revision]() mutable {
            std::optional<walletbump::Preparation> value;
            std::exception_ptr error;
            try {
                value = opening->withWallet([&](interfaces::Wallet& wallet) {
                    return walletbump::Prepare(wallet, txid, target_blocks, std::move(review));
                });
            } catch (...) {
                error = std::current_exception();
            }
            review.reset();
            post([observer, attempt, revision, value = std::move(value), error = std::move(error)]() mutable {
                if (observer) observer->publishPreparation(attempt, revision, std::move(value), std::move(error));
            });
        });
    if (!submitted) {
        m_preparation.fail(attempt_id, current_state, transactionattempt::Phase::Failed);
        m_preparing = false;
        m_error = tr("The fee increase could not be prepared. Try again.");
        m_state = Failed;
        publish();
    }
    return attempt;
}

void BumpTransactionModel::publishPreparation(quint64 attempt, quint64 revision,
                                              std::optional<walletbump::Preparation> value, std::exception_ptr error)
{
    if (!m_preparing || attempt != m_attempt_id || m_closed) return;
    if (revision != m_view_revision) {
        m_preparing = false;
        m_state = Idle;
        publish();
        return;
    }
    m_preparing = false;
    const auto attempt_id = m_preparation.attemptId();
    const transactionattempt::CurrentState current_state{attempt_id.session, attempt_id.prior_review, m_opening && m_opening->available()};
    const auto prep = value.value_or(walletbump::Preparation{});
    if (error || prep.error != walletbump::Error::None || !prep.review) {
        const auto code = error ? walletbump::Error::Uncertain : prep.error;
        const auto outcome = code == walletbump::Error::Uncertain ? transactionattempt::Phase::Uncertain : transactionattempt::Phase::Failed;
        m_error = prep.message.isEmpty() ? ErrorMessage(code) : prep.message;
        m_preparation.fail(attempt_id, current_state, outcome);
        m_state = ProjectState(m_preparation.phase());
        m_review.reset();
        publish();
        return;
    }
    auto candidate = std::make_shared<walletreview::Snapshot>();
    candidate->replacement = prep.review;
    candidate->fee = prep.review->new_fee;
    const auto transition = m_preparation.install(attempt_id, current_state, std::move(candidate), attempt);
    m_state = ProjectState(m_preparation.phase());
    if (transition == transactionattempt::Transition::Accepted && m_preparation.candidate()) {
        m_review = m_preparation.candidate()->replacement;
        refreshFeeDisplay();
        m_old_txid = m_review->old_txid;
    } else {
        m_review.reset();
        if (m_state == Failed && m_error.isEmpty()) {
            m_error = tr("The replacement transaction could not be prepared.");
        }
    }
    publish();
}

quint64 BumpTransactionModel::requestConfirmFeeBump() { return confirm({}); }

quint64 BumpTransactionModel::requestConfirmFeeBumpWithPassphrase(const QString& passphrase)
{
    if (m_closed || busy() || m_state != NeedsConfirmation) return 0;
    const auto captured = secretinput::Capture(passphrase);
    if (!captured) { m_error = tr("The password could not be used. Try again."); publish(); return 0; }
    return confirm({}, captured.input);
}

quint64 BumpTransactionModel::confirm(std::optional<SecureString> passphrase, secretinput::Captured captured)
{
    if (m_closed || busy() || m_state != NeedsConfirmation || !m_review || !m_opening || !m_opening->available()
        || m_preparation.attemptId().id == 0) return 0;
    const auto expected = m_preparation.phase();
    if (expected != transactionattempt::Phase::Reviewing && expected != transactionattempt::Phase::NeedsUnlock) return 0;
    const auto action = m_opening->startAction();
    if (!action) return 0;

    const auto attempt_id = m_preparation.attemptId();
    const auto current_state = attemptInfo();
    if (m_preparation.advance(attempt_id, current_state, expected, transactionattempt::Phase::Submitting)
        != transactionattempt::Transition::Accepted) {
        m_state = ProjectState(m_preparation.phase());
        publish();
        return 0;
    }

    const auto attempt = m_attempt_id;
    const auto commit = m_commit_id + 1;
    const auto revision = m_view_revision;
    m_commit_id = commit;
    m_committing = true;
    m_needs_unlock = false;
    m_error.clear();
    m_unlock_error.clear();
    m_state = Committing;

    const QPointer<BumpTransactionModel> observer{this};
    auto secret = std::make_shared<std::optional<SecureString>>(std::move(passphrase));
    const auto review = m_review;
    const auto bump_services = m_bump_services;
    const auto post = m_post ? m_post : guithread::QueuedPost();

    const bool started = m_opening->actionPost(action)(
        [opening = m_opening, review_copy = review, secret = std::move(secret), captured = std::move(captured),
         bump_services, post, observer, attempt, commit, revision]() mutable {
            std::optional<walletbump::Commit> value;
            std::exception_ptr error;
            try {
                value = opening->withWallet([&](interfaces::Wallet& wallet) {
                    return walletbump::Execute(wallet, *review_copy, std::move(*secret), captured, bump_services);
                });
            } catch (...) {
                error = std::current_exception();
            }
            secret.reset();
            captured = {};
            review_copy.reset();
            post([observer, attempt, commit, revision, value = std::move(value), error = std::move(error)]() mutable {
                if (observer) observer->publishCommit(attempt, commit, revision, std::move(value), std::move(error));
            });
        });
    if (!started) {
        m_preparation.advance(attempt_id, {current_state.session, current_state.review, m_opening->available()},
                              transactionattempt::Phase::Submitting, transactionattempt::Phase::Failed);
        m_committing = false;
        m_error = tr("The fee increase could not be sent. Try again.");
        m_state = ProjectState(m_preparation.phase());
        publish();
        return 0;
    }
    publish();
    return commit;
}

void BumpTransactionModel::publishCommit(quint64 attempt, quint64 commit, quint64 revision,
                                         std::optional<walletbump::Commit> value, std::exception_ptr error)
{
    if (!m_committing || attempt != m_attempt_id || commit != m_commit_id || m_closed || revision != m_view_revision) return;
    auto commit_value = value.value_or(walletbump::Commit{});
    if (error) commit_value.error = walletbump::Error::Uncertain;
    m_commit_result = commit_value;
    const auto outcome = commit_value.committed ? transactionattempt::Phase::Settled
        : commit_value.error == walletbump::Error::NeedsUnlock || commit_value.error == walletbump::Error::IncorrectPassphrase ? transactionattempt::Phase::NeedsUnlock
        : commit_value.error == walletbump::Error::Ineligible || commit_value.error == walletbump::Error::Unavailable || commit_value.error == walletbump::Error::Policy ? transactionattempt::Phase::NeedsRevalidation
        : commit_value.error == walletbump::Error::Uncertain || commit_value.error == walletbump::Error::Commit || commit_value.error == walletbump::Error::RelockFailed || error ? transactionattempt::Phase::Uncertain
        : transactionattempt::Phase::Failed;

    m_preparation.advance(m_preparation.attemptId(), attemptInfo(), transactionattempt::Phase::Submitting, outcome);
    m_state = ProjectState(m_preparation.phase());
    m_committing = false;
    m_needs_unlock = commit_value.error == walletbump::Error::NeedsUnlock || commit_value.error == walletbump::Error::IncorrectPassphrase;
    m_unlock_error = commit_value.error == walletbump::Error::IncorrectPassphrase ? ErrorMessage(commit_value.error) : QString{};
    if (commit_value.committed) {
        m_new_txid = QString::fromStdString(commit_value.txid.GetHex());
        m_error.clear();
    } else {
        m_error = commit_value.message.isEmpty() ? ErrorMessage(commit_value.error) : commit_value.message;
        if (m_state == NeedsRevalidation || m_state == Failed) m_review.reset();
    }
    const bool published = publish();
    if (published && m_opening && m_opening->available() && m_security_state_changed) {
        m_security_state_changed();
    }
}

std::optional<walletbump::Commit> BumpTransactionModel::commitResult() const
{
    return m_observed_outcome ? m_observed_outcome : m_commit_result;
}

bool BumpTransactionModel::canRecheckOutcome() const
{
    const auto result = commitResult();
    return !m_closed && m_state == Uncertain && !busy() && m_opening && m_opening->available()
        && result && result->commit_attempted && result->candidate_txid != Txid{};
}

quint64 BumpTransactionModel::requestRecheckFeeBumpOutcome()
{
    if (!canRecheckOutcome()) return 0;
    const auto commit_result = *commitResult();
    const auto opening = m_opening;
    const auto action = opening->startAction();
    if (!action) return 0;
    const auto attempt = m_attempt_id, commit = m_commit_id, check_id = ++m_check_id;
    const QPointer<BumpTransactionModel> observer{this};
    const auto post = m_post ? m_post : guithread::QueuedPost();
    m_rechecking = true;
    const bool submitted = opening->actionPost(action)([opening, commit_result, post, observer, attempt, commit, check_id] {
        std::optional<walletbump::Commit> value;
        std::exception_ptr error;
        try {
            value = opening->withWallet([&](interfaces::Wallet& wallet) {
                return walletbump::ObserveOutcome(wallet, commit_result);
            });
        } catch (...) {
            error = std::current_exception();
        }
        post([observer, attempt, commit, check_id, value = std::move(value), error = std::move(error)]() mutable {
            if (observer) observer->publishStatus(attempt, commit, check_id, std::move(value), std::move(error));
        });
    });
    if (!observer || m_closed) return submitted ? check_id : 0;
    if (!submitted) {
        m_rechecking = false;
        m_error = tr("The transaction status could not be checked, so it is not known yet.");
        publish();
        return 0;
    }
    publish();
    return check_id;
}

void BumpTransactionModel::publishStatus(quint64 attempt, quint64 commit, quint64 check_id,
                                         std::optional<walletbump::Commit> value, std::exception_ptr error)
{
    if (m_closed || !m_rechecking || m_attempt_id != attempt || m_commit_id != commit || m_check_id != check_id) return;
    m_rechecking = false;
    if (error || !value) {
        m_error = tr("The transaction status could not be checked, so it is not known yet.");
    } else {
        m_observed_outcome = *value;
        if (value->record == walletbump::Record::Recorded) {
            m_new_txid = QString::fromStdString(value->txid.GetHex());
            m_error = tr("The replacement is recorded in the wallet. Check its status before taking further action.");
        } else {
            m_error = tr("The replacement could not be confirmed in the wallet. No transaction was resubmitted.");
        }
    }
    publish();
}

BumpTransactionModel::WalletRecordState BumpTransactionModel::walletRecordState() const
{
    const auto result = commitResult();
    if (!result) return WalletRecordUnknown;
    switch (result->record) {
    case walletbump::Record::Unknown: return WalletRecordUnknown;
    case walletbump::Record::NotFound: return WalletRecordNotFound;
    case walletbump::Record::Recorded: return WalletRecordRecorded;
    }
    return WalletRecordUnknown;
}

BumpTransactionModel::WalletSubmissionState BumpTransactionModel::walletSubmissionState() const
{
    const auto result = commitResult();
    if (!result) return WalletSubmissionUnknown;
    switch (result->submission) {
    case walletbump::Submission::Unknown: return WalletSubmissionUnknown;
    case walletbump::Submission::Mempool: return WalletSubmissionMempool;
    case walletbump::Submission::Confirmed: return WalletSubmissionConfirmed;
    case walletbump::Submission::NotInMempool: return WalletSubmissionNotInMempool;
    case walletbump::Submission::Conflicted: return WalletSubmissionConflicted;
    case walletbump::Submission::Abandoned: return WalletSubmissionAbandoned;
    }
    return WalletSubmissionUnknown;
}

BumpTransactionModel::RelayState BumpTransactionModel::relayState() const { return RelayUnknown; }

void BumpTransactionModel::reset()
{
    if (m_closed) return;
    ++m_view_revision;
    if (m_committing || m_rechecking || m_state == Uncertain) return;
    m_preparation = transactionattempt::Preparation{};
    m_review.reset();
    clearDisplay();
    m_state = m_preparing ? Discarding : Idle;
    publish();
}
