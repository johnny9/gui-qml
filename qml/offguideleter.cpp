// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/offguideleter.h>

#include <cassert>
#include <exception>

namespace execution {

OffGuiDeleter::OffGuiDeleter(std::shared_ptr<SerialQueue> queue)
    : m_queue(std::move(queue))
{
    assert(m_queue);
}

struct OffGuiDeleter::Hold {
    std::shared_ptr<OffGuiDeleter> owner;
    std::function<void()> on_delete;

    ~Hold()
    {
        if (!owner) return;
        owner->enqueueDeletion();
        if (!owner->m_queue->postReservedCleanup([owner = owner, on_delete = std::move(on_delete)]() mutable {
            try { on_delete(); } catch (...) {}
            on_delete = {};
            owner->finishDeletion();
        })) std::terminate();
    }
};

std::shared_ptr<void> OffGuiDeleter::hold(std::function<void()> on_delete)
{
    auto guard = std::make_shared<Hold>();
    guard->on_delete = std::move(on_delete);
    std::lock_guard lock{m_mutex};
    if (m_closed || !m_queue->reserveCleanup()) return {};
    guard->owner = shared_from_this();
    ++m_held;
    return guard;
}

OffGuiDelete OffGuiDeleter::reserve()
{
    return [self = shared_from_this()](std::function<void()> on_delete) {
        return self->hold(std::move(on_delete));
    };
}

size_t OffGuiDeleter::pending() const
{
    std::lock_guard lock{m_mutex};
    return m_pending;
}

void OffGuiDeleter::enqueueDeletion()
{
    std::lock_guard lock{m_mutex};
    ++m_pending;
}

void OffGuiDeleter::finishDeletion()
{
    bool drained;
    {
        std::lock_guard lock{m_mutex};
        assert(m_pending > 0);
        --m_pending;
        drained = --m_held == 0 && m_closed;
    }
    if (drained) m_queue->close();
}

void OffGuiDeleter::close(std::function<void()> done)
{
    bool drained;
    {
        std::lock_guard lock{m_mutex};
        m_closed = true;
        drained = m_held == 0;
    }
    if (drained) m_queue->close();
    m_queue->whenDrained(std::move(done));
}

} // namespace execution
