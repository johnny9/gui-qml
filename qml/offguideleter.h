// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_OFFGUIDELETER_H
#define BITCOIN_QML_OFFGUIDELETER_H

#include <qml/executor.h>

#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <tuple>
#include <type_traits>
#include <utility>

namespace execution {

// Reserves an off-GUI deletion slot. Use only for native/Core handles (which
// can block on Core locks or IPC in their destructor) and large unbounded
// buffers or snapshots whose destruction would hitch the GUI thread.
// Small plain UI values should live and die directly on the GUI thread.
using OffGuiDelete = std::function<std::shared_ptr<void>(std::function<void()>)>;

// Keeps a Utility WorkerQueue open until every reserved native handle or large
// buffer has been deleted on that worker thread.
class OffGuiDeleter : public std::enable_shared_from_this<OffGuiDeleter>
{
public:
    explicit OffGuiDeleter(std::shared_ptr<WorkerQueue> queue);

    std::shared_ptr<void> hold(std::function<void()> on_delete);
    OffGuiDelete reserve();
    // Count of dropped objects whose off-GUI deletion has not finished yet.
    size_t pending() const;
    void close(std::function<void()> done);

private:
    struct Hold;
    void enqueueDeletion();
    void finishDeletion();

    const std::shared_ptr<WorkerQueue> m_queue;
    mutable std::mutex m_mutex;
    size_t m_held{0};
    size_t m_pending{0};
    bool m_closed{false};
};

namespace detail {
template <typename T>
bool IsEmptyForDrop(const T& value)
{
    if constexpr (std::is_pointer_v<T> || requires(const T& v) { static_cast<bool>(v); }) {
        return !value;
    } else if constexpr (requires(const T& v) { v.empty(); }) {
        return value.empty();
    } else if constexpr (requires(const T& v) { v.isEmpty(); }) {
        return value.isEmpty();
    } else {
        return false;
    }
}

template <typename... Ts>
bool IsEmptyForDrop(const std::tuple<Ts...>& value)
{
    return std::apply([](const auto&... elems) { return (... && IsEmptyForDrop(elems)); }, value);
}
} // namespace detail

// Best-effort fire-and-forget drop onto a Pool WorkerQueue for genuinely large
// unbounded buffers/snapshots (logs, console rows, activity/coin snapshots,
// large PSBTs/images). Never reserves slots or calls std::terminate(); if the
// queue is null or already closed during shutdown, the value drops inline.
template <typename T>
void DropOffGui(const std::shared_ptr<WorkerQueue>& pool, T value)
{
    if (detail::IsEmptyForDrop(value)) return;
    if (!pool) return;
    auto box = std::make_shared<T>(std::move(value));
    pool->post([box = std::move(box)]() mutable { box.reset(); });
}

// Allocate an object whose smart pointer deletes it on the OffGuiDeleter's
// worker thread instead of the GUI thread. Gives the object its own control
// block so shared_from_this() and every external reference keep the same
// deletion reservation alive.
template <typename T, typename Factory>
std::shared_ptr<T> DeleteOffGui(const OffGuiDelete& reserve, Factory&& factory)
{
    if (!reserve) return {};
    struct Storage { std::unique_ptr<T> value; };
    auto storage = std::make_shared<Storage>();
    auto hold_guard = reserve([storage] { storage->value.reset(); });
    if (!hold_guard) return {};
    auto value = std::forward<Factory>(factory)();
    if (!value) return {};
    return std::shared_ptr<T>{value.release(),
        [storage = std::move(storage), hold_guard = std::move(hold_guard)](T* disposed) mutable {
            storage->value.reset(disposed);
            hold_guard.reset();
            storage.reset();
        }};
}

} // namespace execution

#endif // BITCOIN_QML_OFFGUIDELETER_H
