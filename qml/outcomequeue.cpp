// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/outcomequeue.h>

#include <cassert>
#include <exception>
#include <utility>

namespace execution {

OutcomeQueue::OutcomeQueue(std::shared_ptr<SerialQueue> queue)
    : m_queue(std::move(queue))
{
    assert(m_queue);
}

struct OutcomeQueue::Delivery {
    std::shared_ptr<OutcomeQueue> owner;
    std::function<void()> deliver;

    ~Delivery()
    {
        if (!owner) return;
        if (!owner->m_queue->postReservedCleanup([owner = owner, deliver = std::move(deliver)]() mutable {
            try { deliver(); } catch (...) {}
            deliver = {};
            owner->release();
        })) std::terminate();
    }
};

std::shared_ptr<void> OutcomeQueue::reserve(std::function<void()> deliver)
{
    auto delivery = std::make_shared<Delivery>();
    delivery->deliver = std::move(deliver);
    std::lock_guard lock{m_mutex};
    if (m_closed || !m_queue->reserveCleanup()) return {};
    delivery->owner = shared_from_this();
    ++m_in_flight;
    return delivery;
}

SubmitResult OutcomeQueue::post(SerialQueue& worker, std::shared_ptr<Task> task)
{
    if (!task) return {Rejection::Invalid};
    auto completed = std::make_shared<std::shared_ptr<Task>>();
    auto delivery = std::static_pointer_cast<Delivery>(reserve([completed] {
        if (auto outcome = std::move(*completed)) outcome->deliver();
    }));
    if (!delivery) return {Rejection::Closed};
    const bool accepted = worker.post([task = std::move(task), completed, delivery]() mutable {
        task->execute();
        *completed = std::move(task);
    });
    if (!accepted) {
        // Worker never ran. Consume the unused reservation even if the
        // dispatcher also refuses Utility work.
        delivery->owner.reset();
        m_queue->cancelReservedCleanup();
        release();
        return {Rejection::Transport};
    }
    return {Rejection::None};
}

SubmitResult OutcomeQueue::postUtility(std::shared_ptr<Task> task)
{
    if (!task) return {Rejection::Invalid};
    {
        std::lock_guard lock{m_mutex};
        if (m_closed) return {Rejection::Closed};
        ++m_in_flight;
    }
    const bool accepted = m_queue->post([self = shared_from_this(), task = std::move(task)]() mutable {
        try {
            task->execute();
            task->deliver();
        } catch (...) {}
        task.reset();
        self->release();
    });
    if (!accepted) {
        release();
        return {Rejection::Transport};
    }
    return {Rejection::None};
}

void OutcomeQueue::release()
{
    bool drained;
    {
        std::lock_guard lock{m_mutex};
        drained = --m_in_flight == 0 && m_closed;
    }
    if (drained) m_queue->close();
}

void OutcomeQueue::close(std::function<void()> done)
{
    bool drained;
    {
        std::lock_guard lock{m_mutex};
        m_closed = true;
        drained = m_in_flight == 0;
    }
    if (drained) m_queue->close();
    m_queue->whenDrained(std::move(done));
}

void OutcomeQueue::whenDrained(std::function<void()> done)
{
    m_queue->whenDrained(std::move(done));
}

} // namespace execution
