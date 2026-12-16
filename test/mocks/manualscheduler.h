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
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <utility>

// Deterministic manual scheduler for unit tests. Supports stepping and
// draining by typed strand handle (SerialQueue / StrandId) or by physical
// lane (Queue / UtilityWorker), rejecting the next dispatch, and holding GUI
// publications independently of worker turns.
class ManualScheduler
{
    struct Entry {
        execution::StrandId strand;
        execution::Queue queue;
        execution::UtilityWorker worker;
        std::function<void()> turn;
    };

    static bool matchesLane(const Entry& entry, execution::Queue queue_kind,
                            std::optional<execution::UtilityWorker> worker)
    {
        if (entry.queue != queue_kind) return false;
        if (queue_kind != execution::Queue::Utility) return true;
        if (worker) return entry.worker == *worker;
        // Unqualified Queue::Utility steps Control/IO/Cleanup turns while
        // keeping UtilityWorker::Signer isolated unless explicitly requested.
        return entry.worker != execution::UtilityWorker::Signer;
    }

    mutable std::mutex m_mutex;
    std::deque<Entry> m_entries;
    std::deque<std::function<void()>> m_gui;
    size_t m_node_submissions{0};
    size_t m_core_submissions{0};
    size_t m_priority_submissions{0};
    size_t m_rpc_submissions{0};
    size_t m_utility_submissions{0};
    bool m_reject_any{false};
    std::optional<execution::Queue> m_reject_queue;
    std::optional<execution::StrandId> m_reject_strand;
    const std::function<void(execution::Queue)> m_before_dispatch;

public:
    using Turn = std::function<void()>;

    std::atomic_bool reject_core{false};
    std::atomic_bool reject_utility{false};

private:
    execution::Executor m_executor{execution::Executor::StrandDispatch{
        [this](execution::StrandId strand, execution::Queue queue_kind, execution::UtilityWorker worker, Turn turn) {
            if (m_before_dispatch) m_before_dispatch(queue_kind);
            std::lock_guard lock{m_mutex};
            switch (queue_kind) {
            case execution::Queue::Node: ++m_node_submissions; break;
            case execution::Queue::Core: ++m_core_submissions; break;
            case execution::Queue::Priority: ++m_priority_submissions; break;
            case execution::Queue::Rpc: ++m_rpc_submissions; break;
            case execution::Queue::Utility: ++m_utility_submissions; break;
            }
            if (std::exchange(m_reject_any, false)) return false;
            if (m_reject_strand && *m_reject_strand == strand) {
                m_reject_strand.reset();
                return false;
            }
            if (m_reject_queue && *m_reject_queue == queue_kind) {
                m_reject_queue.reset();
                return false;
            }
            if ((queue_kind == execution::Queue::Core || queue_kind == execution::Queue::Node) &&
                reject_core.exchange(false)) {
                return false;
            }
            if (queue_kind != execution::Queue::Core && queue_kind != execution::Queue::Node &&
                reject_utility.exchange(false)) {
                return false;
            }
            m_entries.push_back(Entry{strand, queue_kind, worker, std::move(turn)});
            return true;
        }}};

    const guithread::Post m_post = [this](Turn turn) {
        std::lock_guard lock{m_mutex};
        m_gui.push_back(std::move(turn));
    };

public:
    // Convenience strands for unit tests that need a single primary + outcome pair.
    execution::SerialQueue node = m_executor.makeQueue(execution::Queue::Node);
    execution::SerialQueue core = m_executor.makeQueue(execution::Queue::Core);
    execution::SerialQueue outcomes = m_executor.makeQueue(execution::Queue::Utility);

    explicit ManualScheduler(std::function<void(execution::Queue)> before_dispatch = {})
        : m_before_dispatch(std::move(before_dispatch))
    {
    }

    ~ManualScheduler() { drain(); }

    execution::Executor& executor() { return m_executor; }
    const guithread::Post& post() const { return m_post; }

    void rejectNext()
    {
        std::lock_guard lock{m_mutex};
        m_reject_any = true;
    }

    void rejectNext(execution::Queue queue_kind)
    {
        std::lock_guard lock{m_mutex};
        m_reject_queue = queue_kind;
    }

    void rejectNext(execution::StrandId strand)
    {
        std::lock_guard lock{m_mutex};
        m_reject_strand = strand;
    }

    void rejectNext(const execution::SerialQueue& queue) { rejectNext(queue.id()); }

    bool hasWork(execution::StrandId strand) const
    {
        std::lock_guard lock{m_mutex};
        return std::any_of(m_entries.begin(), m_entries.end(),
                           [&](const Entry& entry) { return entry.strand == strand; });
    }
    bool hasWork(const execution::SerialQueue& queue) const { return hasWork(queue.id()); }

    bool hasWork(execution::Queue queue_kind,
                 std::optional<execution::UtilityWorker> worker = std::nullopt) const
    {
        std::lock_guard lock{m_mutex};
        return std::any_of(m_entries.begin(), m_entries.end(), [&](const Entry& entry) {
            return matchesLane(entry, queue_kind, worker);
        });
    }

    Turn take(execution::StrandId strand)
    {
        std::lock_guard lock{m_mutex};
        const auto found = std::find_if(m_entries.begin(), m_entries.end(),
                                        [&](const Entry& entry) { return entry.strand == strand; });
        if (found == m_entries.end()) return {};
        auto turn = std::move(found->turn);
        m_entries.erase(found);
        return turn;
    }
    Turn take(const execution::SerialQueue& queue) { return take(queue.id()); }

    Turn take(execution::Queue queue_kind,
              std::optional<execution::UtilityWorker> worker = std::nullopt)
    {
        std::lock_guard lock{m_mutex};
        const auto found = std::find_if(m_entries.begin(), m_entries.end(), [&](const Entry& entry) {
            return matchesLane(entry, queue_kind, worker);
        });
        if (found == m_entries.end()) return {};
        auto turn = std::move(found->turn);
        m_entries.erase(found);
        return turn;
    }

    bool step(execution::StrandId strand)
    {
        auto turn = take(strand);
        if (!turn) return false;
        turn();
        return true;
    }
    bool step(const execution::SerialQueue& queue) { return step(queue.id()); }

    bool step(execution::Queue queue_kind,
              std::optional<execution::UtilityWorker> worker = std::nullopt)
    {
        auto turn = take(queue_kind, worker);
        if (!turn) return false;
        turn();
        return true;
    }

    void drain(execution::StrandId strand)
    {
        while (step(strand)) {}
    }
    void drain(const execution::SerialQueue& queue) { drain(queue.id()); }

    void drain()
    {
        while (step(execution::Queue::Node) || step(execution::Queue::Core) ||
               step(execution::Queue::Priority) || step(execution::Queue::Rpc) ||
               step(execution::Queue::Utility) ||
               step(execution::Queue::Utility, execution::UtilityWorker::Signer)) {}
    }

    size_t queuedCount() const
    {
        std::lock_guard lock{m_mutex};
        return m_entries.size();
    }

    bool turnsIdle() const
    {
        std::lock_guard lock{m_mutex};
        return m_entries.empty();
    }

    bool quiescent() const { return turnsIdle(); }

    size_t submissions(execution::Queue queue_kind) const
    {
        std::lock_guard lock{m_mutex};
        switch (queue_kind) {
        case execution::Queue::Node: return m_node_submissions;
        case execution::Queue::Core: return m_core_submissions;
        case execution::Queue::Priority: return m_priority_submissions;
        case execution::Queue::Rpc: return m_rpc_submissions;
        case execution::Queue::Utility: return m_utility_submissions;
        }
        return 0;
    }

    size_t coreSubmissions() const
    {
        std::lock_guard lock{m_mutex};
        return m_core_submissions + m_node_submissions;
    }

    bool publicationsIdle() const
    {
        std::lock_guard lock{m_mutex};
        return m_gui.empty();
    }

    bool publishNext()
    {
        Turn turn;
        {
            std::lock_guard lock{m_mutex};
            if (m_gui.empty()) return false;
            turn = std::move(m_gui.front());
            m_gui.pop_front();
        }
        turn();
        return true;
    }

    void publishAll()
    {
        while (publishNext()) {}
    }

    Turn takePublicationBack()
    {
        std::lock_guard lock{m_mutex};
        if (m_gui.empty()) return {};
        auto turn = std::move(m_gui.back());
        m_gui.pop_back();
        return turn;
    }

    bool settle(int max_rounds = 64)
    {
        for (int round = 0; round < max_rounds; ++round) {
            if (turnsIdle() && publicationsIdle()) return true;
            drain();
            publishAll();
        }
        return turnsIdle() && publicationsIdle();
    }
};

inline bool DrainManualNodeTurns(ManualScheduler& env)
{
    return env.settle(32);
}

#endif // BITCOIN_QML_TEST_MOCKS_MANUALSCHEDULER_H
