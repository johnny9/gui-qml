// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_TRANSACTIONATTEMPT_H
#define BITCOIN_QML_TRANSACTIONATTEMPT_H

#include <qml/senddraft.h>
#include <qml/walletopeningstate.h>
#include <qml/walletreview.h>

#include <QString>
#include <cstdint>
#include <memory>

namespace walletprepare { enum class Error; }

namespace transactionattempt {

using SessionId = walletopening::Opening;
using ReviewId = std::uint64_t;

enum class Phase {
    Idle,
    Preparing,
    NeedsUnlock,
    Reviewing,
    NeedsRevalidation,
    Submitting,
    Settled,
    Failed,
    Closed,
    Uncertain,
};

struct AttemptId {
    std::uint64_t id{0};
    std::uint64_t intent_revision{0};
    SessionId session{};
    ReviewId prior_review{0};
    friend bool operator==(const AttemptId&, const AttemptId&) = default;
};

struct CurrentState {
    SessionId session{};
    ReviewId review{0};
    bool session_open{false};
};

enum class Transition { Accepted, Stale, Ignored };

enum class StartError {
    None,
    Closed,
    InvalidDraft,
    SelectionNeedsRefresh,
    ManualSelectionEmpty,
    CustomFeeInvalid,
};

struct StartInput {
    CurrentState current_state{};
    std::shared_ptr<const senddraft::Snapshot> draft;
    bool draft_current{false};
    bool selection_needs_refresh{false};
    bool manual_selection{false};
    bool has_selected_coins{false};
    bool custom_fee_enabled{false};
    bool custom_fee_rate_valid{false};
};

StartError ValidateStart(const StartInput& input);
StartError ValidateReplacement(const CurrentState& current_state, const QString& original_txid);
Phase ResolutionPhase(walletprepare::Error outcome);

// Deterministic Prepare -> Review -> NeedsRevalidation state owned directly on
// the GUI thread. Callers run wallet work off-GUI and report outcomes back here.
class Preparation
{
public:
    AttemptId begin(SessionId session, ReviewId current_review, std::uint64_t requested_id = 0);
    void draftChanged();
    void draftChanged(std::uint64_t revision);
    void reviewReplaced(ReviewId current_review);
    Transition assess(const AttemptId& attempt_id, CurrentState current_state);
    Transition install(const AttemptId& attempt_id, CurrentState current_state,
                       std::shared_ptr<const walletreview::Snapshot> candidate,
                       ReviewId installed_review);
    Transition fail(const AttemptId& attempt_id, CurrentState current_state, Phase outcome);
    Transition reject(const AttemptId& attempt_id, Phase outcome);
    Transition discard(const AttemptId& attempt_id, Phase outcome);
    Transition advance(const AttemptId& attempt_id, CurrentState current_state, Phase expected, Phase outcome);
    void close();

    Phase phase() const { return m_phase; }
    std::uint64_t id() const { return m_id; }
    std::uint64_t editVersion() const { return m_intent_revision; }
    const AttemptId& attemptId() const { return m_attempt_id; }
    const std::shared_ptr<const walletreview::Snapshot>& candidate() const { return m_candidate; }
    ReviewId candidateReview() const { return m_candidate_review; }
    bool candidateCurrent(ReviewId review) const;

private:
    Transition assessPending(const AttemptId& attempt_id, CurrentState current_state);

    Phase m_phase{Phase::Idle};
    std::uint64_t m_id{0};
    std::uint64_t m_intent_revision{0};
    AttemptId m_attempt_id{};
    std::uint64_t m_candidate_revision{0};
    ReviewId m_candidate_review{0};
    std::shared_ptr<const walletreview::Snapshot> m_candidate;
};

} // namespace transactionattempt

#endif // BITCOIN_QML_TRANSACTIONATTEMPT_H
