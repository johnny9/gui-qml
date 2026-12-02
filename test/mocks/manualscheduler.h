// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_TEST_MOCKS_MANUALSCHEDULER_H
#define BITCOIN_QML_TEST_MOCKS_MANUALSCHEDULER_H

#include <qml/execution.h>
#include <qml/executor.h>
#include <qml/guithread.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>

// Deterministic scheduler for unit and QML tests. Holds worker dispatch and
// GUI delivery independently, allowing callers to step or drain individual
// SerialQueue strands or execution domains, and to inject dispatch rejections
// without real-thread timing.
class ManualScheduler
{
public:
    using Turn = std::function<void()>;
    using Domain = execution::Domain;

private:
    struct PendingTurn {
        Domain domain;
        uint64_t strand_id;
        Turn turn;
    };

    struct State {
        explicit State(std::function<void(Domain)> before) : before_dispatch(std::move(before)) {}

        mutable std::mutex mutex;
        const std::function<void(Domain)> before_dispatch;
        std::map<Domain, size_t> submissions;
        std::optional<Domain> reject_domain;
        std::optional<uint64_t> reject_strand;
        std::atomic_bool reject_core{false};
        std::deque<PendingTurn> pending;
        std::deque<Turn> gui;
    };

    std::shared_ptr<State> m_state;

    execution::Executor m_executor{[state = m_state](Domain domain, uint64_t strand_id, Turn turn) {
        if (state->before_dispatch) state->before_dispatch(domain);
        std::lock_guard lock{state->mutex};
        ++state->submissions[domain];
        if (state->reject_strand && *state->reject_strand == strand_id) {
            state->reject_strand.reset();
            return false;
        }
        if (state->reject_domain && *state->reject_domain == domain) {
            state->reject_domain.reset();
            return false;
        }
        if ((domain == Domain::Node || domain == Domain::Wallet) && state->reject_core.exchange(false)) {
            return false;
        }
        state->pending.push_back({domain, strand_id, std::move(turn)});
        return true;
    }};

    const guithread::Post m_post = [state = m_state](Turn turn) {
        std::lock_guard lock{state->mutex};
        state->gui.push_back(std::move(turn));
    };

    bool hasWorkStrand(uint64_t strand_id) const
    {
        std::lock_guard lock{m_state->mutex};
        return std::any_of(m_state->pending.begin(), m_state->pending.end(),
            [strand_id](const PendingTurn& item) { return item.strand_id == strand_id; });
    }

    bool stepStrand(uint64_t strand_id)
    {
        Turn turn;
        {
            std::lock_guard lock{m_state->mutex};
            const auto it = std::find_if(m_state->pending.begin(), m_state->pending.end(),
                [strand_id](const PendingTurn& item) { return item.strand_id == strand_id; });
            if (it == m_state->pending.end()) return false;
            turn = std::move(it->turn);
            m_state->pending.erase(it);
        }
        turn();
        return true;
    }

public:
    std::atomic_bool& reject_core;
    execution::SerialQueue core;
    execution::SerialQueue outcomes;

    ManualScheduler() : ManualScheduler(std::function<void(Domain)>{}) {}
    explicit ManualScheduler(std::function<void(Domain)> before_dispatch)
        : m_state(std::make_shared<State>(std::move(before_dispatch))),
          reject_core(m_state->reject_core),
          core(m_executor.makeWalletStrand()),
          outcomes(m_executor.makeControlStrand()) {}

    ~ManualScheduler()
    {
        drain();
        std::deque<Turn> leftover_gui;
        {
            std::lock_guard lock{m_state->mutex};
            leftover_gui.swap(m_state->gui);
        }
        leftover_gui.clear();
        drain();
    }

    execution::Executor& executor() { return m_executor; }
    const guithread::Post& post() const { return m_post; }

    // --- Per-strand operations ---
    void rejectNext(const execution::SerialQueue& queue)
    {
        std::lock_guard lock{m_state->mutex};
        m_state->reject_strand = queue.id();
    }
    bool hasWork(const execution::SerialQueue& queue) const { return hasWorkStrand(queue.id()); }
    bool step(const execution::SerialQueue& queue) { return stepStrand(queue.id()); }
    void drain(const execution::SerialQueue& queue) { while (step(queue)) {} }

    // --- Per-domain operations ---
    void rejectNext(Domain domain)
    {
        std::lock_guard lock{m_state->mutex};
        m_state->reject_domain = domain;
    }
    bool hasWork(Domain domain) const
    {
        std::lock_guard lock{m_state->mutex};
        return std::any_of(m_state->pending.begin(), m_state->pending.end(),
            [domain](const PendingTurn& item) { return item.domain == domain; });
    }
    Turn take(Domain domain)
    {
        std::lock_guard lock{m_state->mutex};
        const auto it = std::find_if(m_state->pending.begin(), m_state->pending.end(),
            [domain](const PendingTurn& item) { return item.domain == domain; });
        if (it == m_state->pending.end()) return {};
        auto turn = std::move(it->turn);
        m_state->pending.erase(it);
        return turn;
    }
    bool step(Domain domain)
    {
        auto turn = take(domain);
        if (!turn) return false;
        turn();
        return true;
    }

    // --- Global stepping / draining / inspection ---
    void drain()
    {
        while (step(Domain::Node) || step(Domain::Wallet) || step(Domain::Control) ||
               step(Domain::Rpc) || step(Domain::Utility) || step(Domain::Signer) ||
               step(Domain::Cleanup)) {}
    }
    bool drainAll()
    {
        for (int turn = 0; turn < 32; ++turn) {
            if (turnsIdle() && publicationsIdle()) return true;
            drain();
            publishAll();
        }
        return turnsIdle() && publicationsIdle();
    }

    size_t queuedCount() const
    {
        std::lock_guard lock{m_state->mutex};
        return m_state->pending.size();
    }
    bool turnsIdle() const
    {
        std::lock_guard lock{m_state->mutex};
        return m_state->pending.empty();
    }
    bool quiescent() const { return turnsIdle(); }

    size_t submissions(Domain domain) const
    {
        std::lock_guard lock{m_state->mutex};
        const auto it = m_state->submissions.find(domain);
        return it == m_state->submissions.end() ? 0 : it->second;
    }
    size_t coreSubmissions() const
    {
        std::lock_guard lock{m_state->mutex};
        size_t total{0};
        if (const auto it = m_state->submissions.find(Domain::Node); it != m_state->submissions.end()) total += it->second;
        if (const auto it = m_state->submissions.find(Domain::Wallet); it != m_state->submissions.end()) total += it->second;
        return total;
    }

    // --- GUI post queue ---
    bool publicationsIdle() const
    {
        std::lock_guard lock{m_state->mutex};
        return m_state->gui.empty();
    }
    void publishAll()
    {
        for (;;) {
            Turn turn;
            {
                std::lock_guard lock{m_state->mutex};
                if (m_state->gui.empty()) return;
                turn = std::move(m_state->gui.front());
                m_state->gui.pop_front();
            }
            turn();
        }
    }
    Turn takePublicationBack()
    {
        std::lock_guard lock{m_state->mutex};
        if (m_state->gui.empty()) return {};
        auto turn = std::move(m_state->gui.back());
        m_state->gui.pop_back();
        return turn;
    }
};

inline bool DrainManualNodeTurns(ManualScheduler& env)
{
    return env.drainAll();
}

#endif // BITCOIN_QML_TEST_MOCKS_MANUALSCHEDULER_H
