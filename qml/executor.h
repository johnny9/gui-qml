// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_EXECUTOR_H
#define BITCOIN_QML_EXECUTOR_H

#include <chrono>
#ifndef Q_MOC_RUN
#include <compare>
#endif
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>

namespace execution {
enum class Queue;
enum class UtilityWorker { Control, IO, Signer, Cleanup };

class Executor;

class StrandId
{
public:
    constexpr StrandId() = default;
    constexpr explicit StrandId(uint64_t value) : m_value(value) {}
    constexpr uint64_t value() const { return m_value; }
    constexpr explicit operator bool() const { return m_value != 0; }
    friend constexpr bool operator==(StrandId, StrandId) = default;
    friend constexpr auto operator<=>(StrandId, StrandId) = default;

private:
    uint64_t m_value{0};
};

class WorkerQueue
{
public:
    WorkerQueue(WorkerQueue&&) noexcept = default;
    WorkerQueue& operator=(WorkerQueue&&) noexcept = default;
    WorkerQueue(const WorkerQueue&) = delete;

    StrandId id() const;
    bool post(std::function<void()> task);
    void close();
    // If Control dispatch is unavailable, the callback runs inline.
    void whenDrained(std::function<void()> done);
    // Reserve a delivery slot before crossing to another queue so an accepted
    // turn can still post its completion even if this queue closes in flight.
    bool reserveSlot();
    void cancelReservation();
    bool postReserved(std::function<void()> task);

private:
    friend class Executor;
    friend class OffGuiDeleter;
    friend class OutcomeQueue;
    struct State;
    explicit WorkerQueue(std::shared_ptr<State> state);
    std::shared_ptr<State> m_state;
};

class Executor
{
public:
    struct Config {
        size_t min_pool_threads{2};
        std::chrono::milliseconds pool_idle_timeout{std::chrono::seconds{30}};
    };

    // An accepted dispatch must run the callback exactly once. A rejected
    // dispatch or transport exception must leave it uncalled. The callback
    // may also run inline. Callbacks handle their own failures.
    using Dispatch = std::function<bool(Queue, UtilityWorker, std::function<void()>)>;
    using StrandDispatch = std::function<bool(StrandId, Queue, UtilityWorker, std::function<void()>)>;

    explicit Executor(Config);
    explicit Executor(Dispatch dispatch);
    explicit Executor(StrandDispatch dispatch);
    ~Executor();

    Executor(const Executor&) = delete;
    Executor& operator=(const Executor&) = delete;

    WorkerQueue makeQueue(Queue queue_kind, UtilityWorker utility = UtilityWorker::Control);

    // Call from outside executor work and drain callbacks, one caller at a time.
    // The app finishes feature cleanup before closing the remaining queues.
    void stopAndJoin();

private:
    struct State;
    std::unique_ptr<State> m_state;
};

} // namespace execution

#endif // BITCOIN_QML_EXECUTOR_H
