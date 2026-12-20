// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/executor.h>

#include <qml/execution.h>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <condition_variable>
#include <deque>
#include <list>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace execution {
namespace {
using Callback = std::function<void()>;

class Worker
{
public:
    Worker() : m_thread([this] { run(); }) {}
    ~Worker()
    {
        close();
        join();
    }

    bool post(Callback callback)
    {
        {
            std::lock_guard lock{m_mutex};
            if (m_closed) return false;
            m_tasks.push_back(std::move(callback));
        }
        m_ready.notify_one();
        return true;
    }

    void close()
    {
        {
            std::lock_guard lock{m_mutex};
            m_closed = true;
        }
        m_ready.notify_one();
    }

    void join()
    {
        if (m_thread.joinable()) m_thread.join();
    }

private:
    void run()
    {
        for (;;) {
            Callback callback;
            {
                std::unique_lock lock{m_mutex};
                m_ready.wait(lock, [this] { return m_closed || !m_tasks.empty(); });
                if (m_tasks.empty()) return;
                callback.swap(m_tasks.front());
                m_tasks.pop_front();
            }
            callback();
        }
    }

    std::mutex m_mutex;
    std::condition_variable m_ready;
    std::deque<Callback> m_tasks;
    bool m_closed{false};
    std::thread m_thread;
};

// Elastic worker pool for blocking strands (wallets, pre-session wallet
// loads/creations/imports, per-wallet cleanup, rpc, signer, file I/O).
// Grows to one thread per concurrently runnable strand so no blocked strand
// can starve another; idle threads above the warm floor exit after timeout
// and are always joined (never detached).
class BlockingPool
{
public:
    BlockingPool(size_t min_threads, std::chrono::milliseconds idle_timeout)
        : m_min_threads(min_threads), m_idle_timeout(idle_timeout)
    {
        std::lock_guard lock{m_mutex};
        for (size_t i{0}; i < m_min_threads; ++i) {
            spawnLocked();
        }
    }

    ~BlockingPool()
    {
        close();
        join();
    }

    bool post(Callback callback)
    {
        std::vector<std::thread> to_join;
        bool posted{true};
        {
            std::lock_guard lock{m_mutex};
            if (m_closed) return false;
            m_tasks.push_back(std::move(callback));
            if (m_available < m_tasks.size()) {
                to_join.swap(m_finished);
                try {
                    spawnLocked();
                } catch (...) {
                    if (m_live == 0) {
                        m_tasks.pop_back();
                        posted = false;
                    }
                }
            }
        }
        if (posted) m_ready.notify_one();
        for (auto& thread : to_join) {
            if (thread.joinable()) thread.join();
        }
        return posted;
    }

    void close()
    {
        {
            std::lock_guard lock{m_mutex};
            m_closed = true;
        }
        m_ready.notify_all();
    }

    void join()
    {
        std::vector<std::thread> threads;
        {
            std::lock_guard lock{m_mutex};
            assert(m_closed);
            threads.swap(m_finished);
            for (auto& thread : m_threads) {
                threads.push_back(std::move(thread));
            }
            m_threads.clear();
        }
        for (auto& thread : threads) {
            if (thread.joinable()) thread.join();
        }
    }

private:
    void spawnLocked()
    {
        auto slot = m_threads.emplace(m_threads.end());
        ++m_live;
        ++m_available;
        try {
            *slot = std::thread([this, slot] { run(slot); });
        } catch (...) {
            --m_available;
            --m_live;
            m_threads.erase(slot);
            throw;
        }
    }

    void run(std::list<std::thread>::iterator self)
    {
        std::unique_lock lock{m_mutex};
        for (;;) {
            if (m_tasks.empty() && !m_closed) {
                if (m_live > m_min_threads) {
                    m_ready.wait_for(lock, m_idle_timeout, [this] { return m_closed || !m_tasks.empty(); });
                } else {
                    m_ready.wait(lock, [this] { return m_closed || !m_tasks.empty(); });
                }
            }
            if (m_tasks.empty()) {
                if (m_closed) {
                    --m_available;
                    --m_live;
                    return;
                }
                if (m_live > m_min_threads) {
                    --m_available;
                    --m_live;
                    m_finished.push_back(std::move(*self));
                    m_threads.erase(self);
                    return;
                }
                continue;
            }
            Callback callback;
            callback.swap(m_tasks.front());
            m_tasks.pop_front();
            --m_available;
            lock.unlock();
            callback();
            callback = {};
            lock.lock();
            ++m_available;
        }
    }

    const size_t m_min_threads;
    const std::chrono::milliseconds m_idle_timeout;
    std::mutex m_mutex;
    std::condition_variable m_ready;
    std::deque<Callback> m_tasks;
    std::list<std::thread> m_threads;
    std::vector<std::thread> m_finished;
    size_t m_live{0};
    size_t m_available{0};
    bool m_closed{false};
};

struct Workers {
    Worker node;
    Worker priority;
    Worker control;
    BlockingPool pool;

    explicit Workers(Executor::Config config)
        : pool(config.min_pool_threads, config.pool_idle_timeout) {}

    bool post(Queue queue_kind, UtilityWorker utility, Callback callback)
    {
        switch (queue_kind) {
        case Queue::Node: return node.post(std::move(callback));
        case Queue::Priority: return priority.post(std::move(callback));
        case Queue::Core:
        case Queue::Rpc:
            return pool.post(std::move(callback));
        case Queue::Utility:
            switch (utility) {
            case UtilityWorker::Control: return control.post(std::move(callback));
            case UtilityWorker::IO:
            case UtilityWorker::Signer:
            case UtilityWorker::Cleanup:
                return pool.post(std::move(callback));
            }
            return false;
        }
        return false;
    }

    void stopAndJoin()
    {
        node.close();
        priority.close();
        control.close();
        pool.close();
        node.join();
        priority.join();
        control.join();
        pool.join();
    }
};
} // namespace

struct WorkerQueue::State : std::enable_shared_from_this<WorkerQueue::State> {
    State(Executor::StrandDispatch dispatch, StrandId strand_id, Queue queue_kind, UtilityWorker utility)
        : dispatch(std::move(dispatch)), strand_id(strand_id), queue_kind(queue_kind), utility(utility) {}

    void run()
    {
        {
            std::lock_guard lock{mutex};
            pending_start = nullptr;
        }
        changed.notify_all();

        for (;;) {
            Callback task;
            std::vector<Callback> ready;
            {
                std::lock_guard lock{mutex};
                if (tasks.empty()) {
                    active = false;
                    ready = takeListeners();
                } else {
                    task.swap(tasks.front());
                    tasks.pop_front();
                }
            }
            if (!task) {
                changed.notify_all();
                notify(std::move(ready));
                return;
            }
            // Destroy captures before the next idle check, outside the mutex.
            task();
            task = {};
            {
                std::lock_guard lock{mutex};
                if (tasks.empty()) continue;
            }
            // An inline dispatcher resumes this loop without growing the stack.
            static thread_local State* posting{};
            auto* previous = std::exchange(posting, this);
            bool accepted{};
            try {
                accepted = dispatch(strand_id, queue_kind, utility, [self = shared_from_this()] {
                    if (posting == self.get()) posting = nullptr;
                    else self->run();
                });
            } catch (...) {
                // Already accepted work still needs to run on rejection.
            }
            const bool ran_inline = !std::exchange(posting, previous);
            if (accepted && !ran_inline) return;
        }
    }

    void notify(std::vector<Callback> ready)
    {
        if (ready.empty()) return;
        // Drain callbacks always deliver on Control so file I/O or blocked
        // strands never delay queue drain notifications.
        const auto deliver = [ready = std::move(ready)] {
            for (const auto& callback : ready) callback();
        };
        bool accepted{false};
        try {
            accepted = dispatch(strand_id, Queue::Utility, UtilityWorker::Control, deliver);
        } catch (...) {
            // A transport failure still leaves this drain result deliverable.
        }
        if (!accepted) deliver();
    }

    // Requires mutex. A rejected task's captures may themselves post work.
    std::vector<Callback> takeListeners()
    {
        std::vector<Callback> ready;
        if (closed && !active && disposing == 0 && reservations == 0) ready.swap(listeners);
        return ready;
    }

    bool post(Callback task, bool reserved = false)
    {
        if (!task) return false;
        const char attempt{};
        {
            std::unique_lock lock{mutex};
            // Do not accept a second task until dispatch accepts the first.
            // run() releases the wait before invoking work for inline dispatch.
            changed.wait(lock, [this, reserved] { return (!reserved && closed) || !pending_start; });
            if (closed && !reserved) return false;
            if (reserved) --reservations;
            tasks.push_back(std::move(task));
            if (active) return true;
            active = true;
            pending_start = &attempt;
        }

        bool accepted{false};
        try {
            accepted = dispatch(strand_id, queue_kind, utility, [self = shared_from_this()] { self->run(); });
        } catch (...) {
            // A failed submission follows the same rollback as rejection.
        }
        if (accepted) {
            {
                std::lock_guard lock{mutex};
                if (pending_start == &attempt) pending_start = nullptr;
            }
            changed.notify_all();
            return true;
        }

        {
            std::lock_guard lock{mutex};
            task = std::move(tasks.front());
            tasks.pop_front();
            active = false;
            pending_start = nullptr;
            ++disposing;
        }
        changed.notify_all();
        task = {};

        std::vector<Callback> ready;
        {
            std::lock_guard lock{mutex};
            --disposing;
            ready = takeListeners();
        }
        changed.notify_all();
        notify(std::move(ready));
        return false;
    }

    void close()
    {
        std::vector<Callback> ready;
        {
            std::lock_guard lock{mutex};
            closed = true;
            ready = takeListeners();
        }
        changed.notify_all();
        notify(std::move(ready));
    }

    void whenDrained(Callback done)
    {
        if (!done) return;
        {
            std::lock_guard lock{mutex};
            if (!closed || active || disposing != 0 || reservations != 0) {
                listeners.push_back(std::move(done));
                return;
            }
        }
        notify({std::move(done)});
    }

    void waitIdle()
    {
        std::unique_lock lock{mutex};
        changed.wait(lock, [this] { return !active && disposing == 0 && reservations == 0; });
    }

    const Executor::StrandDispatch dispatch;
    const StrandId strand_id;
    const Queue queue_kind;
    const UtilityWorker utility;
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<Callback> tasks;
    std::vector<Callback> listeners;
    bool closed{false};
    bool active{false};
    const char* pending_start{nullptr};
    unsigned disposing{0};
    size_t reservations{0};
};

WorkerQueue::WorkerQueue(std::shared_ptr<State> state) : m_state(std::move(state)) {}
StrandId WorkerQueue::id() const { return m_state ? m_state->strand_id : StrandId{}; }
bool WorkerQueue::post(Callback task)
{
    const auto state = m_state;
    return state && state->post(std::move(task));
}

bool WorkerQueue::reserveSlot()
{
    const auto state = m_state;
    if (!state) return false;
    std::lock_guard lock{state->mutex};
    if (state->closed) return false;
    ++state->reservations;
    return true;
}

void WorkerQueue::cancelReservation()
{
    const auto state = m_state;
    std::vector<Callback> ready;
    {
        std::lock_guard lock{state->mutex};
        assert(state->reservations > 0);
        --state->reservations;
        ready = state->takeListeners();
    }
    state->changed.notify_all();
    state->notify(std::move(ready));
}

bool WorkerQueue::postReserved(Callback task)
{
    return m_state->post(std::move(task), true);
}

void WorkerQueue::close()
{
    if (const auto state = m_state) state->close();
}
void WorkerQueue::whenDrained(Callback done)
{
    if (const auto state = m_state) state->whenDrained(std::move(done));
}

struct Executor::State {
    std::shared_ptr<Workers> workers;
    StrandDispatch dispatch;
    std::atomic<uint64_t> next_strand{0};
    std::mutex mutex;
    bool stopped{false};
    std::vector<std::weak_ptr<WorkerQueue::State>> queues;
};

Executor::Executor(Config config) : m_state(std::make_unique<State>())
{
    m_state->workers = std::make_shared<Workers>(config);
    m_state->dispatch = [workers = m_state->workers](StrandId, Queue queue_kind, UtilityWorker utility, Callback callback) {
        return workers->post(queue_kind, utility, std::move(callback));
    };
}

Executor::Executor(Dispatch dispatch)
    : Executor(StrandDispatch{[dispatch = std::move(dispatch)](StrandId, Queue queue_kind, UtilityWorker worker, Callback task) {
          return dispatch(queue_kind, worker, std::move(task));
      }})
{
}

Executor::Executor(StrandDispatch dispatch) : m_state(std::make_unique<State>())
{
    m_state->dispatch = [dispatch = std::move(dispatch)](StrandId strand_id, Queue queue_kind, UtilityWorker worker, Callback task) {
        struct Turn {
            std::atomic_flag claimed{};
            Callback task;
        };
        auto turn = std::make_shared<Turn>();
        turn->task = std::move(task);
        try {
            if (dispatch(strand_id, queue_kind, worker, [turn] {
                if (turn->claimed.test_and_set()) return;
                auto run = std::move(turn->task);
                run();
            })) return true;
        } catch (...) {}
        // A dispatcher may retain its callback before rejecting, or may
        // have already executed it inline. Only its first claim owns work.
        if (turn->claimed.test_and_set()) return true;
        turn->task = {};
        return false;
    };
}

Executor::~Executor() { stopAndJoin(); }

WorkerQueue Executor::makeQueue(Queue queue_kind, UtilityWorker utility)
{
    const StrandId strand_id{m_state->next_strand.fetch_add(1, std::memory_order_relaxed) + 1};
    auto queue = std::make_shared<WorkerQueue::State>(m_state->dispatch, strand_id, queue_kind, utility);
    std::lock_guard lock{m_state->mutex};
    if (m_state->stopped) queue->close();
    else {
        std::erase_if(m_state->queues, [](const auto& entry) { return entry.expired(); });
        m_state->queues.push_back(queue);
    }
    return WorkerQueue{std::move(queue)};
}

void Executor::stopAndJoin()
{
    std::vector<std::weak_ptr<WorkerQueue::State>> queues;
    {
        std::lock_guard lock{m_state->mutex};
        if (m_state->stopped) return;
        m_state->stopped = true;
        queues.swap(m_state->queues);
    }
    for (const auto& entry : queues) {
        if (const auto queue = entry.lock()) queue->close();
    }
    if (!m_state->workers) return;
    for (const auto& entry : queues) {
        if (const auto queue = entry.lock()) queue->waitIdle();
    }
    if (m_state->workers) m_state->workers->stopAndJoin();
}

} // namespace execution
