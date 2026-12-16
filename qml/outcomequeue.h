// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_OUTCOMEQUEUE_H
#define BITCOIN_QML_OUTCOMEQUEUE_H

#include <qml/execution.h>
#include <qml/executor.h>

#include <functional>
#include <memory>
#include <mutex>

namespace execution {

// Executes tasks on a worker SerialQueue (such as Core or Rpc) and guarantees
// that each accepted task delivers its outcome on this Utility SerialQueue,
// even if close() is called while execution is in flight.
class OutcomeQueue : public std::enable_shared_from_this<OutcomeQueue>
{
public:
    explicit OutcomeQueue(std::shared_ptr<SerialQueue> queue);

    SubmitResult post(SerialQueue& worker, std::shared_ptr<Task> task);
    SubmitResult postUtility(std::shared_ptr<Task> task);
    std::shared_ptr<void> reserve(std::function<void()> deliver);
    void close(std::function<void()> done);
    void whenDrained(std::function<void()> done);

private:
    struct Delivery;
    void release();

    const std::shared_ptr<SerialQueue> m_queue;
    std::mutex m_mutex;
    size_t m_in_flight{0};
    bool m_closed{false};
};

} // namespace execution

#endif // BITCOIN_QML_OUTCOMEQUEUE_H
