// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/transactionattempt.h>
#include <qml/executor.h>
#include <qml/walletprepare.h>
#include <test/mocks/manualexecutor.h>

#include <QSemaphore>
#include <QThread>
#include <QtTest/QtTest>

#include <atomic>

namespace {
walletopening::Opening NewOpening()
{
    return std::make_shared<const walletopening::Identity>();
}
std::shared_ptr<const senddraft::Snapshot> NewReadyDraft()
{
    auto draft = std::make_shared<senddraft::Snapshot>();
    draft->state = senddraft::State::Ready;
    draft->all_valid = true;
    return draft;
}
} // namespace

class TransactionAttemptTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void exactPreparationInstallsImmutableReview()
    {
        transactionattempt::Preparation attempt;
        const auto opening = NewOpening();
        const auto attempt_id = attempt.begin(opening, 11);
        QVERIFY(attempt_id.id != 0);
        QVERIFY(attempt.phase() == transactionattempt::Phase::Preparing);

        auto review = std::make_shared<const walletreview::Snapshot>();
        const auto installed = attempt.install(attempt_id, {opening, 11, true}, review, 12);
        QVERIFY(installed == transactionattempt::Transition::Accepted);
        QVERIFY(attempt.phase() == transactionattempt::Phase::Reviewing);
        QVERIFY(attempt.candidate() == review);
        QCOMPARE(attempt.candidateReview(), transactionattempt::ReviewId{12});
        QVERIFY(attempt.candidateCurrent(12));
        QVERIFY(!attempt.candidateCurrent(11));
    }

    void editedIntentStalesHeldSuccessAndRequiresNewTicket()
    {
        transactionattempt::Preparation attempt;
        const auto opening = NewOpening();
        const auto first = attempt.begin(opening, 3);
        attempt.draftChanged();
        auto stale_review = std::make_shared<const walletreview::Snapshot>();

        QVERIFY(attempt.install(first, {opening, 3, true}, stale_review, 4) == transactionattempt::Transition::Stale);
        QVERIFY(attempt.phase() == transactionattempt::Phase::NeedsRevalidation);
        QVERIFY(!attempt.candidate());

        const auto next = attempt.begin(opening, 3);
        QVERIFY(next.id > first.id);
        QVERIFY(next.intent_revision > first.intent_revision);
        auto current_review = std::make_shared<const walletreview::Snapshot>();
        QVERIFY(attempt.install(next, {opening, 3, true}, current_review, 5) == transactionattempt::Transition::Accepted);
        QVERIFY(attempt.candidateCurrent(5));
    }

    void staleFailureCannotReplaceNewerPreparation()
    {
        transactionattempt::Preparation attempt;
        const auto opening = NewOpening();
        const auto older = attempt.begin(opening, 4);
        attempt.draftChanged();
        const auto newer = attempt.begin(opening, 4);
        QVERIFY(attempt.fail(older, {opening, 4, true}, transactionattempt::Phase::Failed) == transactionattempt::Transition::Ignored);
        QVERIFY(attempt.phase() == transactionattempt::Phase::Preparing);
        QVERIFY(attempt.fail(newer, {opening, 4, true}, transactionattempt::Phase::NeedsUnlock) == transactionattempt::Transition::Accepted);
        QVERIFY(attempt.phase() == transactionattempt::Phase::NeedsUnlock);
    }

    void changedSessionOrPriorReviewRejectsPublication()
    {
        transactionattempt::Preparation attempt;
        const auto opening = NewOpening();
        const auto other = NewOpening();
        const auto attempt_id = attempt.begin(opening, 21);
        QVERIFY(attempt.assess(attempt_id, {other, 21, true}) == transactionattempt::Transition::Stale);
        QVERIFY(attempt.phase() == transactionattempt::Phase::NeedsRevalidation);

        const auto successor = attempt.begin(opening, 21);
        QVERIFY(attempt.assess(successor, {opening, 22, true}) == transactionattempt::Transition::Stale);
        QVERIFY(attempt.phase() == transactionattempt::Phase::NeedsRevalidation);
    }

    void displayOnlyChangesDoNotInvalidateCandidate()
    {
        transactionattempt::Preparation attempt;
        const auto opening = NewOpening();
        const auto attempt_id = attempt.begin(opening, 8);
        auto review = std::make_shared<const walletreview::Snapshot>();
        QVERIFY(attempt.install(attempt_id, {opening, 8, true}, review, 9) == transactionattempt::Transition::Accepted);

        // Display-unit updates are presentation-only and deliberately do not
        // send an intent-change event or change the reviewed candidate identity.
        QVERIFY(attempt.assess(attempt_id, {opening, 8, true}) == transactionattempt::Transition::Ignored);
        QVERIFY(attempt.candidateCurrent(9));
        QVERIFY(attempt.phase() == transactionattempt::Phase::Reviewing);
    }

    void equivalentReprepareKeepsExistingCandidateCurrent()
    {
        transactionattempt::Preparation attempt;
        const auto opening = NewOpening();
        const auto first = attempt.begin(opening, 6);
        auto review = std::make_shared<const walletreview::Snapshot>();
        QVERIFY(attempt.install(first, {opening, 6, true}, review, 7) == transactionattempt::Transition::Accepted);

        const auto retry = attempt.begin(opening, 7);
        QVERIFY(retry.id > first.id);
        QVERIFY(attempt.phase() == transactionattempt::Phase::Preparing);
        QVERIFY(attempt.candidateCurrent(7));

        attempt.draftChanged();
        QVERIFY(!attempt.candidateCurrent(7));
    }

    void closeRetiresCandidateAndRejectsLateCompletion()
    {
        transactionattempt::Preparation attempt;
        const auto opening = NewOpening();
        const auto attempt_id = attempt.begin(opening, 2);
        auto review = std::make_shared<const walletreview::Snapshot>();
        QVERIFY(attempt.install(attempt_id, {opening, 2, true}, review, 3) == transactionattempt::Transition::Accepted);
        attempt.close();
        QVERIFY(attempt.phase() == transactionattempt::Phase::Closed);
        QVERIFY(!attempt.candidate());
        QVERIFY(attempt.install(attempt_id, {opening, 2, true}, review, 4) == transactionattempt::Transition::Ignored);
        QVERIFY(attempt.phase() == transactionattempt::Phase::Closed);
    }

    void validationChecksRejectInvalidAndStaleStartInputs()
    {
        const auto opening = NewOpening();
        transactionattempt::StartInput input;
        input.current_state = {opening, 4, true};
        input.draft = NewReadyDraft();
        input.draft_current = true;
        QCOMPARE(transactionattempt::ValidateStart(input), transactionattempt::StartError::None);

        auto closed = input;
        closed.current_state.session_open = false;
        QCOMPARE(transactionattempt::ValidateStart(closed), transactionattempt::StartError::Closed);

        auto invalid_draft = input;
        invalid_draft.draft_current = false;
        QCOMPARE(transactionattempt::ValidateStart(invalid_draft), transactionattempt::StartError::InvalidDraft);

        auto stale_coins = input;
        stale_coins.selection_needs_refresh = true;
        QCOMPARE(transactionattempt::ValidateStart(stale_coins), transactionattempt::StartError::SelectionNeedsRefresh);

        auto empty_manual = input;
        empty_manual.manual_selection = true;
        empty_manual.has_selected_coins = false;
        QCOMPARE(transactionattempt::ValidateStart(empty_manual), transactionattempt::StartError::ManualSelectionEmpty);

        auto bad_fee = input;
        bad_fee.custom_fee_enabled = true;
        bad_fee.custom_fee_rate_valid = false;
        QCOMPARE(transactionattempt::ValidateStart(bad_fee), transactionattempt::StartError::CustomFeeInvalid);

        QCOMPARE(transactionattempt::ValidateReplacement({opening, 0, true}, QString(64, QLatin1Char{'a'})),
                 transactionattempt::StartError::None);
        QCOMPARE(transactionattempt::ValidateReplacement({opening, 0, true}, QStringLiteral("short")),
                 transactionattempt::StartError::InvalidDraft);
        QCOMPARE(transactionattempt::ValidateReplacement({opening, 0, false}, QString(64, QLatin1Char{'a'})),
                 transactionattempt::StartError::Closed);
    }

    void replacementCandidateTransitionsTrackSubmissionAndInvalidation()
    {
        transactionattempt::Preparation attempt;
        const auto opening = NewOpening();
        const auto attempt_id = attempt.begin(opening, 0, 1);
        QVERIFY(attempt_id.id == 1);
        QCOMPARE(attempt.phase(), transactionattempt::Phase::Preparing);

        // Replaying an older or duplicate id is rejected without touching active state.
        QCOMPARE(attempt.begin(opening, 0, 1).id, std::uint64_t{0});
        QCOMPARE(attempt.attemptId(), attempt_id);

        auto candidate = std::make_shared<const walletreview::Snapshot>();
        QCOMPARE(attempt.install(attempt_id, {opening, 0, true}, candidate, 9), transactionattempt::Transition::Accepted);
        QCOMPARE(attempt.phase(), transactionattempt::Phase::Reviewing);
        QCOMPARE(attempt.candidate(), candidate);
        QCOMPARE(attempt.candidateReview(), transactionattempt::ReviewId{9});

        QCOMPARE(attempt.advance(attempt_id, {opening, 9, true}, transactionattempt::Phase::Reviewing,
                                 transactionattempt::Phase::Submitting),
                 transactionattempt::Transition::Accepted);
        QCOMPARE(attempt.phase(), transactionattempt::Phase::Submitting);
        QCOMPARE(attempt.candidate(), candidate);

        QCOMPARE(attempt.advance(attempt_id, {opening, 9, false}, transactionattempt::Phase::Submitting,
                                 transactionattempt::Phase::NeedsRevalidation),
                 transactionattempt::Transition::Accepted);
        QCOMPARE(attempt.phase(), transactionattempt::Phase::NeedsRevalidation);
        QVERIFY(!attempt.candidate());
        QVERIFY(!attempt.candidateCurrent(9));

        attempt.close();
        QCOMPARE(attempt.phase(), transactionattempt::Phase::Closed);
    }
};

#ifdef BITCOINQML_NO_TEST_MAIN
#include <test/qt_test_registry.h>
BITCOINQML_REGISTER_QT_TEST(TransactionAttemptTests)
#else
QTEST_MAIN(TransactionAttemptTests)
#endif
#include <test_transactionattempt.moc>
