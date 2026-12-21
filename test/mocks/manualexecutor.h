// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_TEST_MOCKS_MANUALEXECUTOR_H
#define BITCOIN_QML_TEST_MOCKS_MANUALEXECUTOR_H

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
// draining by typed strand handle (WorkerQueue / StrandId) or by physical
// worker group (WorkerKind), rejecting the next dispatch, and holding GUI
// publications independently of worker turns.
class ManualExecutor
{
    struct Entry {
        execution::StrandId strand;
        execution::WorkerKind kind;
        std::function<void()> turn;
    };

    mutable std::mutex m_mutex;
    std::deque<Entry> m_entries;
    std::deque<std::function<void()>> m_gui;
    size_t m_node_submissions{0};
    size_t m_pool_submissions{0};
    size_t m_priority_submissions{0};
    size_t m_control_submissions{0};
    bool m_reject_any{false};
    std::optional<execution::WorkerKind> m_reject_kind;
    std::optional<execution::StrandId> m_reject_strand;
    const std::function<void(execution::WorkerKind)> m_before_dispatch;

public:
    using Turn = std::function<void()>;

    std::atomic_bool reject_core{false};
    std::atomic_bool reject_utility{false};

private:
    execution::Executor m_executor{execution::Executor::StrandDispatch{
        [this](execution::StrandId strand, execution::WorkerKind kind, Turn turn) {
            if (m_before_dispatch) m_before_dispatch(kind);
            std::lock_guard lock{m_mutex};
            switch (kind) {
            case execution::WorkerKind::Node: ++m_node_submissions; break;
            case execution::WorkerKind::Pool: ++m_pool_submissions; break;
            case execution::WorkerKind::Priority: ++m_priority_submissions; break;
            case execution::WorkerKind::Control: ++m_control_submissions; break;
            }
            if (std::exchange(m_reject_any, false)) return false;
            if (m_reject_strand && *m_reject_strand == strand) {
                m_reject_strand.reset();
                return false;
            }
            if (m_reject_kind && *m_reject_kind == kind) {
                m_reject_kind.reset();
                return false;
            }
            if ((kind == execution::WorkerKind::Pool || kind == execution::WorkerKind::Node) &&
                reject_core.exchange(false)) {
                return false;
            }
            if ((kind == execution::WorkerKind::Control || kind == execution::WorkerKind::Priority) &&
                reject_utility.exchange(false)) {
                return false;
            }
            m_entries.push_back(Entry{strand, kind, std::move(turn)});
            return true;
        }}};

    const guithread::Post m_post = [this](Turn turn) {
        std::lock_guard lock{m_mutex};
        m_gui.push_back(std::move(turn));
    };

public:
    // Convenience strands for unit tests that need a single primary + outcome pair.
    execution::WorkerQueue node = m_executor.makeQueue(execution::WorkerKind::Node);
    execution::WorkerQueue core = m_executor.makeQueue(execution::WorkerKind::Pool);
    execution::WorkerQueue outcomes = m_executor.makeQueue(execution::WorkerKind::Control);

    explicit ManualExecutor(std::function<void(execution::WorkerKind)> before_dispatch = {})
        : m_before_dispatch(std::move(before_dispatch))
    {
    }

    ~ManualExecutor() { drain(); }

    execution::Executor& executor() { return m_executor; }
    const guithread::Post& post() const { return m_post; }

    void rejectNext()
    {
        std::lock_guard lock{m_mutex};
        m_reject_any = true;
    }

    void rejectNext(execution::WorkerKind kind)
    {
        std::lock_guard lock{m_mutex};
        m_reject_kind = kind;
    }

    void rejectNext(execution::StrandId strand)
    {
        std::lock_guard lock{m_mutex};
        m_reject_strand = strand;
    }

    void rejectNext(const execution::WorkerQueue& queue) { rejectNext(queue.id()); }

    bool hasWork(execution::StrandId strand) const
    {
        std::lock_guard lock{m_mutex};
        return std::any_of(m_entries.begin(), m_entries.end(),
                           [&](const Entry& entry) { return entry.strand == strand; });
    }
    bool hasWork(const execution::WorkerQueue& queue) const { return hasWork(queue.id()); }

    bool hasWork(execution::WorkerKind kind) const
    {
        std::lock_guard lock{m_mutex};
        return std::any_of(m_entries.begin(), m_entries.end(),
                           [&](const Entry& entry) { return entry.kind == kind; });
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
    Turn take(const execution::WorkerQueue& queue) { return take(queue.id()); }

    Turn take(execution::WorkerKind kind)
    {
        std::lock_guard lock{m_mutex};
        const auto found = std::find_if(m_entries.begin(), m_entries.end(),
                                        [&](const Entry& entry) { return entry.kind == kind; });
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
    bool step(const execution::WorkerQueue& queue) { return step(queue.id()); }

    bool step(execution::WorkerKind kind)
    {
        auto turn = take(kind);
        if (!turn) return false;
        turn();
        return true;
    }

    bool stepExcept(execution::StrandId held)
    {
        Turn turn;
        {
            std::lock_guard lock{m_mutex};
            const auto found = std::find_if(m_entries.begin(), m_entries.end(),
                                            [&](const Entry& entry) { return entry.strand != held; });
            if (found == m_entries.end()) return false;
            turn = std::move(found->turn);
            m_entries.erase(found);
        }
        turn();
        return true;
    }
    bool stepExcept(const execution::WorkerQueue& held) { return stepExcept(held.id()); }

    void drain(execution::StrandId strand)
    {
        while (step(strand)) {}
    }
    void drain(const execution::WorkerQueue& queue) { drain(queue.id()); }

    void drain()
    {
        while (step(execution::WorkerKind::Node) || step(execution::WorkerKind::Pool) ||
               step(execution::WorkerKind::Priority) || step(execution::WorkerKind::Control)) {}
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

    size_t submissions(execution::WorkerKind kind) const
    {
        std::lock_guard lock{m_mutex};
        switch (kind) {
        case execution::WorkerKind::Node: return m_node_submissions;
        case execution::WorkerKind::Pool: return m_pool_submissions;
        case execution::WorkerKind::Priority: return m_priority_submissions;
        case execution::WorkerKind::Control: return m_control_submissions;
        }
        return 0;
    }

    size_t coreSubmissions() const
    {
        std::lock_guard lock{m_mutex};
        return m_pool_submissions + m_node_submissions;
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

inline bool DrainManualNodeTurns(ManualExecutor& env)
{
    return env.settle(32);
}

#endif // BITCOIN_QML_TEST_MOCKS_MANUALEXECUTOR_H
