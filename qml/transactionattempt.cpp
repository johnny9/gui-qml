// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/transactionattempt.h>
#include <qml/walletprepare.h>

#include <limits>
#include <utility>

namespace transactionattempt {

StartError ValidateStart(const StartInput& input)
{
    if (!input.current_state.session_open) return StartError::Closed;
    if (!input.draft_current || !input.draft || input.draft->state != senddraft::State::Ready ||
        !input.draft->all_valid || input.draft->pending_count || input.draft->duplicate_destinations ||
        !input.draft->amount_total_valid) {
        return StartError::InvalidDraft;
    }
    if (input.selection_needs_refresh) return StartError::SelectionNeedsRefresh;
    if (input.manual_selection && !input.has_selected_coins) return StartError::ManualSelectionEmpty;
    if (input.custom_fee_enabled && !input.custom_fee_rate_valid) return StartError::CustomFeeInvalid;
    return StartError::None;
}

StartError ValidateReplacement(const CurrentState& current_state, const QString& original_txid)
{
    if (!current_state.session_open) return StartError::Closed;
    if (original_txid.size() != 64) return StartError::InvalidDraft;
    return StartError::None;
}

Phase ResolutionPhase(walletprepare::Error outcome)
{
    if (outcome == walletprepare::Error::NeedsUnlock) return Phase::NeedsUnlock;
    if (outcome == walletprepare::Error::RelockFailed || outcome == walletprepare::Error::SweepUnknown) return Phase::Uncertain;
    return Phase::Failed;
}

AttemptId Preparation::begin(SessionId session, ReviewId current_review, std::uint64_t requested_id)
{
    if (m_phase == Phase::Closed || m_id == std::numeric_limits<std::uint64_t>::max()) return {};
    if (requested_id == 0) requested_id = m_id + 1;
    if (requested_id <= m_id) return {};
    m_id = requested_id;
    m_attempt_id = {m_id, m_intent_revision, std::move(session), current_review};
    m_phase = Phase::Preparing;
    return m_attempt_id;
}

void Preparation::draftChanged()
{
    if (m_intent_revision == std::numeric_limits<std::uint64_t>::max()) return;
    draftChanged(m_intent_revision + 1);
}

void Preparation::draftChanged(std::uint64_t revision)
{
    if (revision <= m_intent_revision) return;
    m_intent_revision = revision;
    if (m_phase == Phase::Reviewing && m_candidate_revision != m_intent_revision) {
        m_phase = Phase::NeedsRevalidation;
    }
}

void Preparation::reviewReplaced(ReviewId current_review)
{
    if (m_phase == Phase::Reviewing && m_candidate && m_candidate_review != current_review) {
        m_phase = Phase::NeedsRevalidation;
    }
}

Transition Preparation::assessPending(const AttemptId& attempt_id, CurrentState current_state)
{
    if (m_phase != Phase::Preparing || attempt_id.id == 0 || attempt_id != m_attempt_id) return Transition::Ignored;
    if (!current_state.session_open) return Transition::Ignored;
    if (attempt_id.intent_revision != m_intent_revision || attempt_id.session != current_state.session ||
        attempt_id.prior_review != current_state.review) {
        m_phase = Phase::NeedsRevalidation;
        return Transition::Stale;
    }
    return Transition::Accepted;
}

Transition Preparation::assess(const AttemptId& attempt_id, CurrentState current_state)
{
    return assessPending(attempt_id, current_state);
}

Transition Preparation::install(const AttemptId& attempt_id, CurrentState current_state,
                                std::shared_ptr<const walletreview::Snapshot> candidate,
                                ReviewId installed_review)
{
    const auto result = assessPending(attempt_id, current_state);
    if (result != Transition::Accepted) return result;
    if (!candidate) {
        m_phase = Phase::Failed;
        return Transition::Ignored;
    }
    m_candidate = std::move(candidate);
    m_candidate_revision = attempt_id.intent_revision;
    m_candidate_review = installed_review;
    m_phase = Phase::Reviewing;
    return Transition::Accepted;
}

Transition Preparation::fail(const AttemptId& attempt_id, CurrentState current_state, Phase outcome)
{
    const auto result = assessPending(attempt_id, current_state);
    if (result != Transition::Accepted) return result;
    if (outcome != Phase::NeedsUnlock && outcome != Phase::Failed && outcome != Phase::Uncertain) return Transition::Ignored;
    m_phase = outcome;
    return Transition::Accepted;
}

Transition Preparation::reject(const AttemptId& attempt_id, Phase outcome)
{
    if (m_phase != Phase::Preparing || attempt_id.id == 0 || attempt_id != m_attempt_id) return Transition::Ignored;
    if (outcome == Phase::Preparing || outcome == Phase::Reviewing || outcome == Phase::Idle) return Transition::Ignored;
    m_phase = outcome;
    return Transition::Accepted;
}

Transition Preparation::discard(const AttemptId& attempt_id, Phase outcome)
{
    if (m_phase != Phase::Reviewing || attempt_id.id == 0 || attempt_id != m_attempt_id ||
        (outcome != Phase::Failed && outcome != Phase::Uncertain)) return Transition::Ignored;
    m_candidate.reset();
    m_candidate_revision = 0;
    m_candidate_review = 0;
    m_phase = outcome;
    return Transition::Accepted;
}

Transition Preparation::advance(const AttemptId& attempt_id, CurrentState current_state, Phase expected, Phase outcome)
{
    if (attempt_id.id == 0 || attempt_id != m_attempt_id || m_phase != expected
        || current_state.session != attempt_id.session || (expected != Phase::Submitting && !current_state.session_open)
        || current_state.review != m_candidate_review) return Transition::Ignored;
    const bool allowed =
        (expected == Phase::Reviewing && (outcome == Phase::Submitting || outcome == Phase::NeedsRevalidation || outcome == Phase::Failed || outcome == Phase::Uncertain))
        || (expected == Phase::NeedsUnlock && (outcome == Phase::Submitting || outcome == Phase::NeedsRevalidation || outcome == Phase::Failed))
        || (expected == Phase::Submitting && (outcome == Phase::Settled || outcome == Phase::NeedsUnlock || outcome == Phase::NeedsRevalidation || outcome == Phase::Failed || outcome == Phase::Uncertain));
    if (!allowed) return Transition::Ignored;
    m_phase = outcome;
    if (outcome == Phase::NeedsRevalidation || outcome == Phase::Failed) {
        m_candidate.reset();
        m_candidate_revision = 0;
        m_candidate_review = 0;
    }
    return Transition::Accepted;
}

void Preparation::close()
{
    m_candidate.reset();
    m_candidate_revision = 0;
    m_candidate_review = 0;
    m_attempt_id = {};
    m_phase = Phase::Closed;
}

bool Preparation::candidateCurrent(ReviewId review) const
{
    return m_phase != Phase::Closed && m_candidate &&
        m_candidate_revision == m_intent_revision && m_candidate_review == review;
}

} // namespace transactionattempt
