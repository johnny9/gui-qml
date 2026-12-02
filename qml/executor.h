// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_EXECUTOR_H
#define BITCOIN_QML_EXECUTOR_H

#include <qml/execution.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <utility>

namespace execution {
class Executor;

class SerialQueue
{
public:
    SerialQueue(SerialQueue&&) noexcept = default;
    SerialQueue& operator=(SerialQueue&&) noexcept = default;
    SerialQueue(const SerialQueue&) = delete;
    SerialQueue& operator=(const SerialQueue&) = delete;

    bool post(std::function<void()> task);
    bool post(WorkClass work_class, std::function<void()> task);
    void close();
    // If Control dispatch is unavailable, the callback runs inline.
    void whenDrained(std::function<void()> done);

    Domain domain() const noexcept;
    uint64_t id() const noexcept;
    bool isCurrentThread() const noexcept;

private:
    friend class Executor;
    friend class ValueCleanupQueue;
    bool reserveCleanup();
    void cancelReservedCleanup();
    bool postReservedCleanup(std::function<void()> cleanup);
    struct State;
    explicit SerialQueue(std::shared_ptr<State> state);
    std::shared_ptr<State> m_state;
};

class Executor
{
public:
    struct Config {
        size_t pool_warm_floor{2};
        std::chrono::milliseconds pool_idle_timeout{std::chrono::seconds{45}};
    };

    // An accepted dispatch must run the callback exactly once. A rejected
    // dispatch or transport exception must leave it uncalled. The callback
    // may also run inline. Callbacks handle their own failures.
    using DomainDispatch = std::function<bool(Domain, uint64_t, std::function<void()>)>;

    explicit Executor(Config config);
    explicit Executor(DomainDispatch dispatch);
    ~Executor();

    Executor(const Executor&) = delete;
    Executor& operator=(const Executor&) = delete;

    SerialQueue makeNodeStrand();
    SerialQueue makeControlStrand();
    SerialQueue makeWalletStrand();
    SerialQueue makeRpcStrand();
    SerialQueue makeSignerStrand();
    SerialQueue makeUtilityStrand();
    SerialQueue makeCleanupStrand();

    SerialQueue makeQueue(Domain domain);

    size_t poolWorkerCount() const;

    // Call from outside executor work and drain callbacks, one caller at a time.
    // The app finishes feature cleanup before closing the remaining queues.
    void stopAndJoin();

private:
    struct State;
    std::unique_ptr<State> m_state;
};

} // namespace execution

#endif // BITCOIN_QML_EXECUTOR_H
