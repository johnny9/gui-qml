// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/executor.h>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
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

std::atomic<uint64_t> g_next_strand_id{0};
thread_local const void* g_current_serial_queue{nullptr};

bool ValidDomain(Domain domain) noexcept
{
    switch (domain) {
    case Domain::Node:
    case Domain::Control:
    case Domain::Wallet:
    case Domain::Rpc:
    case Domain::Signer:
    case Domain::Utility:
    case Domain::Cleanup:
        return true;
    }
    return false;
}

class DedicatedWorker
{
public:
    DedicatedWorker() : m_thread([this] { run(); }) {}
    ~DedicatedWorker()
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
            callback = {};
        }
    }

    std::mutex m_mutex;
    std::condition_variable m_ready;
    std::deque<Callback> m_tasks;
    bool m_closed{false};
    std::thread m_thread;
};

class ElasticPool
{
    struct WorkerSlot {
        std::thread thread;
    };

public:
    ElasticPool(size_t warm_floor, std::chrono::milliseconds idle_timeout)
        : m_warm_floor(warm_floor), m_idle_timeout(idle_timeout) {}

    ~ElasticPool() { stopAndJoin(); }

    bool post(Callback callback)
    {
        std::vector<std::shared_ptr<WorkerSlot>> retired;
        {
            std::lock_guard lock{m_mutex};
            if (m_closed) return false;
            if (m_tasks.size() + 1 > m_idle_workers) {
                auto slot = std::make_shared<WorkerSlot>();
                m_workers.push_back(slot);
                try {
                    m_tasks.push_back(std::move(callback));
                    try {
                        slot->thread = std::thread([this, slot] { run(slot); });
                    } catch (...) {
                        m_tasks.pop_back();
                        throw;
                    }
                } catch (...) {
                    m_workers.pop_back();
                    throw;
                }
                ++m_live_workers;
            } else {
                m_tasks.push_back(std::move(callback));
                m_ready.notify_one();
            }
            retired.swap(m_retired);
        }
        joinRetired(std::move(retired));
        return true;
    }

    size_t liveWorkerCount() const
    {
        std::lock_guard lock{m_mutex};
        return m_live_workers;
    }

    void stopAndJoin()
    {
        std::vector<std::shared_ptr<WorkerSlot>> to_join;
        {
            std::lock_guard lock{m_mutex};
            if (m_closed && m_workers.empty() && m_retired.empty()) return;
            m_closed = true;
            to_join.reserve(m_workers.size() + m_retired.size());
            for (auto& w : m_workers) to_join.push_back(std::move(w));
            for (auto& w : m_retired) to_join.push_back(std::move(w));
            m_workers.clear();
            m_retired.clear();
        }
        m_ready.notify_all();
        joinRetired(std::move(to_join));
    }

private:
    static void joinRetired(std::vector<std::shared_ptr<WorkerSlot>> slots)
    {
        for (auto& slot : slots) {
            if (slot && slot->thread.joinable()) slot->thread.join();
        }
    }

    // Requires m_mutex.
    void retireLocked(const std::shared_ptr<WorkerSlot>& slot)
    {
        assert(m_live_workers > 0);
        --m_live_workers;
        if (m_closed) return;
        const auto it = std::find(m_workers.begin(), m_workers.end(), slot);
        if (it != m_workers.end()) {
            m_retired.push_back(std::move(*it));
            m_workers.erase(it);
        }
    }

    void run(std::shared_ptr<WorkerSlot> slot)
    {
        for (;;) {
            Callback callback;
            {
                std::unique_lock lock{m_mutex};
                while (m_tasks.empty()) {
                    if (m_closed) {
                        retireLocked(slot);
                        return;
                    }
                    ++m_idle_workers;
                    if (m_live_workers <= m_warm_floor || m_idle_timeout <= std::chrono::milliseconds::zero()) {
                        m_ready.wait(lock, [this] { return m_closed || !m_tasks.empty(); });
                        --m_idle_workers;
                    } else {
                        const bool woke = m_ready.wait_for(lock, m_idle_timeout, [this] {
                            return m_closed || !m_tasks.empty() || m_live_workers <= m_warm_floor;
                        });
                        --m_idle_workers;
                        if (!woke && m_tasks.empty() && !m_closed && m_live_workers > m_warm_floor) {
                            retireLocked(slot);
                            return;
                        }
                    }
                }
                callback.swap(m_tasks.front());
                m_tasks.pop_front();
            }
            callback();
            callback = {};
        }
    }

    const size_t m_warm_floor;
    const std::chrono::milliseconds m_idle_timeout;
    mutable std::mutex m_mutex;
    std::condition_variable m_ready;
    std::deque<Callback> m_tasks;
    std::list<std::shared_ptr<WorkerSlot>> m_workers;
    std::vector<std::shared_ptr<WorkerSlot>> m_retired;
    size_t m_live_workers{0};
    size_t m_idle_workers{0};
    bool m_closed{false};
};

struct Workers {
    DedicatedWorker node;
    DedicatedWorker control;
    ElasticPool pool;

    explicit Workers(const Executor::Config& config)
        : pool(config.pool_warm_floor, config.pool_idle_timeout) {}

    bool post(Domain domain, Callback callback)
    {
        switch (domain) {
        case Domain::Node: return node.post(std::move(callback));
        case Domain::Control: return control.post(std::move(callback));
        case Domain::Wallet:
        case Domain::Rpc:
        case Domain::Signer:
        case Domain::Utility:
        case Domain::Cleanup:
            return pool.post(std::move(callback));
        }
        return false;
    }

    void stopAndJoin()
    {
        node.close();
        node.join();
        pool.stopAndJoin();
        control.close();
        control.join();
    }
};
} // namespace

struct SerialQueue::State : std::enable_shared_from_this<SerialQueue::State> {
    State(Executor::DomainDispatch dispatch, Domain domain, uint64_t id)
        : dispatch(std::move(dispatch)), domain(domain), id(id) {}

    bool hasQueuedTasksLocked() const noexcept { return !action_tasks.empty() || !read_tasks.empty(); }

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
                if (!action_tasks.empty()) {
                    task.swap(action_tasks.front());
                    action_tasks.pop_front();
                } else if (!read_tasks.empty()) {
                    task.swap(read_tasks.front());
                    read_tasks.pop_front();
                } else {
                    active = false;
                    ready = takeListeners();
                }
            }
            if (!task) {
                changed.notify_all();
                notify(std::move(ready));
                return;
            }
            // Destroy captures before the next idle check, outside the mutex.
            {
                const auto* previous_queue = std::exchange(g_current_serial_queue, this);
                struct ResetQueue {
                    const void* previous;
                    ~ResetQueue() { g_current_serial_queue = previous; }
                } reset_queue{previous_queue};
                task();
                task = {};
            }
            {
                std::lock_guard lock{mutex};
                if (!hasQueuedTasksLocked()) continue;
            }
            // An inline dispatcher resumes this loop without growing the stack.
            static thread_local State* posting{};
            auto* previous = std::exchange(posting, this);
            bool accepted{};
            try {
                accepted = dispatch(domain, id, [self = shared_from_this()] {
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
        // An idle queue can finish while some other queue is holding its worker.
        auto shared_ready = std::make_shared<std::vector<Callback>>(std::move(ready));
        const auto deliver = [shared_ready] {
            auto callbacks = std::exchange(*shared_ready, {});
            for (const auto& callback : callbacks) callback();
        };
        bool accepted{false};
        try {
            accepted = dispatch(Domain::Control, id, deliver);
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

    bool post(WorkClass work_class, Callback task, bool reserved = false)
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
            auto& bucket = work_class == WorkClass::Action ? action_tasks : read_tasks;
            bucket.push_back(std::move(task));
            if (active) return true;
            active = true;
            pending_start = &attempt;
        }

        bool accepted{false};
        try {
            accepted = dispatch(domain, id, [self = shared_from_this()] { self->run(); });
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
            auto& bucket = work_class == WorkClass::Action ? action_tasks : read_tasks;
            task = std::move(bucket.front());
            bucket.pop_front();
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

    const Executor::DomainDispatch dispatch;
    const Domain domain;
    const uint64_t id;
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<Callback> action_tasks;
    std::deque<Callback> read_tasks;
    std::vector<Callback> listeners;
    bool closed{false};
    bool active{false};
    const char* pending_start{nullptr};
    unsigned disposing{0};
    size_t reservations{0};
};

SerialQueue::SerialQueue(std::shared_ptr<State> state) : m_state(std::move(state)) {}

bool SerialQueue::post(Callback task)
{
    return post(WorkClass::Action, std::move(task));
}

bool SerialQueue::post(WorkClass work_class, Callback task)
{
    const auto state = m_state;
    return state && state->post(work_class, std::move(task));
}

Domain SerialQueue::domain() const noexcept
{
    return m_state ? m_state->domain : Domain::Utility;
}

uint64_t SerialQueue::id() const noexcept
{
    return m_state ? m_state->id : 0;
}

bool SerialQueue::isCurrentThread() const noexcept
{
    return m_state && g_current_serial_queue == m_state.get();
}

bool SerialQueue::reserveCleanup()
{
    const auto state = m_state;
    if (!state) return false;
    std::lock_guard lock{state->mutex};
    if (state->closed) return false;
    ++state->reservations;
    return true;
}

void SerialQueue::cancelReservedCleanup()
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

bool SerialQueue::postReservedCleanup(Callback cleanup)
{
    return m_state->post(WorkClass::Action, std::move(cleanup), true);
}

void SerialQueue::close()
{
    if (const auto state = m_state) state->close();
}

void SerialQueue::whenDrained(Callback done)
{
    if (const auto state = m_state) state->whenDrained(std::move(done));
}

struct Executor::State {
    std::shared_ptr<Workers> workers;
    DomainDispatch dispatch;
    std::mutex mutex;
    bool stopped{false};
    std::vector<std::weak_ptr<SerialQueue::State>> queues;
};

namespace {
Executor::DomainDispatch WrapDispatch(Executor::DomainDispatch dispatch)
{
    return [dispatch = std::move(dispatch)](Domain domain, uint64_t strand_id, Callback task) {
        struct Turn {
            std::atomic_flag claimed{};
            Callback task;
        };
        auto turn = std::make_shared<Turn>();
        turn->task = std::move(task);
        try {
            if (dispatch(domain, strand_id, [turn] {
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
} // namespace

Executor::Executor(Config config) : m_state(std::make_unique<State>())
{
    m_state->workers = std::make_shared<Workers>(config);
    m_state->dispatch = [workers = m_state->workers](Domain domain, uint64_t, Callback callback) {
        return workers->post(domain, std::move(callback));
    };
}

Executor::Executor(DomainDispatch dispatch) : m_state(std::make_unique<State>())
{
    m_state->dispatch = WrapDispatch(std::move(dispatch));
}

Executor::~Executor() { stopAndJoin(); }

SerialQueue Executor::makeNodeStrand() { return makeQueue(Domain::Node); }
SerialQueue Executor::makeControlStrand() { return makeQueue(Domain::Control); }
SerialQueue Executor::makeWalletStrand() { return makeQueue(Domain::Wallet); }
SerialQueue Executor::makeRpcStrand() { return makeQueue(Domain::Rpc); }
SerialQueue Executor::makeSignerStrand() { return makeQueue(Domain::Signer); }
SerialQueue Executor::makeUtilityStrand() { return makeQueue(Domain::Utility); }
SerialQueue Executor::makeCleanupStrand() { return makeQueue(Domain::Cleanup); }

SerialQueue Executor::makeQueue(Domain domain)
{
    const uint64_t id = g_next_strand_id.fetch_add(1, std::memory_order_relaxed) + 1;
    if (!ValidDomain(domain)) {
        auto queue = std::make_shared<SerialQueue::State>(m_state->dispatch, Domain::Utility, id);
        queue->close();
        return SerialQueue{std::move(queue)};
    }
    auto queue = std::make_shared<SerialQueue::State>(m_state->dispatch, domain, id);
    std::lock_guard lock{m_state->mutex};
    if (m_state->stopped) queue->close();
    else {
        std::erase_if(m_state->queues, [](const auto& entry) { return entry.expired(); });
        m_state->queues.push_back(queue);
    }
    return SerialQueue{std::move(queue)};
}

size_t Executor::poolWorkerCount() const
{
    return m_state->workers ? m_state->workers->pool.liveWorkerCount() : 0;
}

void Executor::stopAndJoin()
{
    std::vector<std::weak_ptr<SerialQueue::State>> queues;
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
    m_state->workers->stopAndJoin();
}

} // namespace execution
