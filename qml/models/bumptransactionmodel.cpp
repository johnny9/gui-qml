// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/models/bumptransactionmodel.h>
#include <qml/bitcoinunits.h>
#include <qml/guithread.h>
#include <qml/secretinput.h>

#include <QPointer>
#include <utility>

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

BumpTransactionModel::~BumpTransactionModel()
{
    close();
}

void BumpTransactionModel::setOpening(std::shared_ptr<walletopening::Session> opening, guithread::Post post,
                                      walletbump::Services bump_services)
{
    if (m_closed || busy() || (m_opening && m_opening != opening)) return;
    m_opening = std::move(opening);
    m_post = guithread::ReliablePost(post ? std::move(post) : guithread::QueuedPost());
    m_bump_services = std::move(bump_services);
    m_task.reset();
    if (m_opening) {
        m_task = std::make_unique<execution::AsyncTask>(m_opening->actionPost(), std::function<void()>{}, m_post);
    }
}

void BumpTransactionModel::close()
{
    m_closed = true;
    m_state = Closed;
    if (m_task) m_task->close();
    m_review.reset();
    m_commit_result.reset();
    m_observed_outcome.reset();
    m_rechecking = false;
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
    if (!m_opening || !m_opening->available() || !m_task) {
        m_error = tr("No wallet available."); m_state = Failed; publish(); return 0;
    }

    const auto attempt = ++m_attempt_id;
    const auto revision = ++m_view_revision;
    m_review.reset();
    m_commit_result.reset();
    m_observed_outcome.reset();
    clearDisplay();

    if (txid.size() != 64) {
        m_state = Failed;
        m_error = tr("The replacement transaction could not be prepared.");
        publish();
        return attempt;
    }

    const QPointer<BumpTransactionModel> observer{this};
    m_state = Preparing;
    const bool submitted = m_task->tryRun(
        [opening = m_opening, txid, target_blocks]() -> walletbump::Preparation {
            return opening->withWallet([&](interfaces::Wallet& wallet) {
                return walletbump::Prepare(wallet, txid, target_blocks);
            });
        },
        [this, attempt, revision](walletbump::Preparation value) {
            publishPreparation(attempt, revision, std::move(value), {});
        },
        [this, attempt, revision](std::exception_ptr error) {
            publishPreparation(attempt, revision, std::nullopt, std::move(error));
        });
    if (!observer) return 0;
    if (!submitted) {
        m_error = tr("The fee increase could not be prepared. Try again.");
        m_state = Failed;
        publish();
        return attempt;
    }
    if (m_attempt_id == attempt && m_state == Preparing) {
        return publish() ? attempt : 0;
    }
    return attempt;
}

void BumpTransactionModel::publishPreparation(quint64 attempt, quint64 revision,
                                              std::optional<walletbump::Preparation> value, std::exception_ptr error)
{
    if (attempt != m_attempt_id || m_closed) return;
    if (revision != m_view_revision) {
        m_state = Idle;
        publish();
        return;
    }
    const auto prep = value.value_or(walletbump::Preparation{});
    if (error || prep.error != walletbump::Error::None || !prep.review) {
        const auto code = error ? walletbump::Error::Uncertain : prep.error;
        m_error = prep.message.isEmpty() ? ErrorMessage(code) : prep.message;
        m_state = code == walletbump::Error::Uncertain ? Uncertain : Failed;
        m_review.reset();
        publish();
        return;
    }
    if (!m_opening || !m_opening->available()) {
        m_review.reset();
        m_state = Closed;
        publish();
        return;
    }
    m_review = prep.review;
    refreshFeeDisplay();
    m_old_txid = m_review->old_txid;
    m_state = NeedsConfirmation;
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
    if (m_closed || busy() || m_state != NeedsConfirmation || !m_review || !m_opening || !m_opening->available() || !m_task) {
        return 0;
    }

    const auto previous_commit = m_commit_id;
    const auto attempt = m_attempt_id;
    const auto commit = m_commit_id + 1;
    const auto revision = m_view_revision;
    auto secret = std::make_shared<std::optional<SecureString>>(std::move(passphrase));
    const auto review = m_review;
    const auto bump_services = m_bump_services;
    const QPointer<BumpTransactionModel> observer{this};
    m_commit_id = commit;
    m_needs_unlock = false;
    m_error.clear();
    m_unlock_error.clear();
    m_state = Committing;

    const bool started = m_task->tryRun(
        [opening = m_opening, review_copy = review, secret = std::move(secret),
         captured = std::move(captured), bump_services]() mutable -> walletbump::Commit {
            return opening->withWallet([&](interfaces::Wallet& wallet) {
                return walletbump::Execute(wallet, *review_copy, std::move(*secret), captured, bump_services);
            });
        },
        [this, attempt, commit, revision](walletbump::Commit value) {
            publishCommit(attempt, commit, revision, std::move(value), {});
        },
        [this, attempt, commit, revision](std::exception_ptr error) {
            publishCommit(attempt, commit, revision, std::nullopt, std::move(error));
        });
    if (!observer) return 0;
    if (!started) {
        m_commit_id = previous_commit;
        m_error = tr("The fee increase could not be sent. Try again.");
        m_state = Failed;
        m_review.reset();
        publish();
        return 0;
    }
    if (m_attempt_id == attempt && m_commit_id == commit && m_state == Committing) {
        publish();
    }
    return commit;
}

void BumpTransactionModel::publishCommit(quint64 attempt, quint64 commit, quint64 revision,
                                         std::optional<walletbump::Commit> value, std::exception_ptr error)
{
    if (attempt != m_attempt_id || commit != m_commit_id || m_closed || revision != m_view_revision) return;
    auto commit_value = value.value_or(walletbump::Commit{});
    if (error) commit_value.error = walletbump::Error::Uncertain;
    m_commit_result = commit_value;
    m_state = commit_value.committed ? Succeeded
        : commit_value.error == walletbump::Error::NeedsUnlock || commit_value.error == walletbump::Error::IncorrectPassphrase ? NeedsConfirmation
        : commit_value.error == walletbump::Error::Ineligible || commit_value.error == walletbump::Error::Unavailable || commit_value.error == walletbump::Error::Policy ? NeedsRevalidation
        : commit_value.error == walletbump::Error::Uncertain || commit_value.error == walletbump::Error::Commit || commit_value.error == walletbump::Error::RelockFailed || error ? Uncertain
        : Failed;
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
    if (!canRecheckOutcome() || !m_task) return 0;
    const auto commit_result = *commitResult();
    const auto attempt = m_attempt_id, commit = m_commit_id, check_id = ++m_check_id;
    const bool submitted = m_task->tryRun(
        [opening = m_opening, commit_result]() -> walletbump::Commit {
            return opening->withWallet([&](interfaces::Wallet& wallet) {
                return walletbump::ObserveOutcome(wallet, commit_result);
            });
        },
        [this, attempt, commit, check_id](walletbump::Commit value) {
            publishStatus(attempt, commit, check_id, std::move(value), {});
        },
        [this, attempt, commit, check_id](std::exception_ptr error) {
            publishStatus(attempt, commit, check_id, std::nullopt, std::move(error));
        });
    if (!submitted) {
        m_error = tr("The transaction status could not be checked, so it is not known yet.");
        publish();
        return 0;
    }
    m_rechecking = true;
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

void BumpTransactionModel::reset()
{
    if (m_closed || m_state == Committing || m_rechecking || m_state == Uncertain) return;
    ++m_view_revision;
    m_review.reset();
    clearDisplay();
    m_state = busy() ? Discarding : Idle;
    publish();
}
