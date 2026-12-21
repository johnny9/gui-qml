// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_ASYNCTASK_H
#define BITCOIN_QML_ASYNCTASK_H

#include <qml/execution.h>
#include <qml/executor.h>
#include <qml/guithread.h>

#include <atomic>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>

namespace execution {

/** GUI-thread-only single-flight async task handle.
 *
 * All coordination state stays exclusively on the GUI thread — zero mutexes,
 * zero QObject, zero revision counters. Inputs and outputs cross by value.
 *
 * Three scheduling modes:
 * - tryRun():  one-shot effect; refuses while busy; once accepted, work()
 *              always runs to completion even after close() or discard().
 * - replace(): latest-wins query; discards an in-flight query, flips its
 *              cancel flag, and overwrites the single follow-up slot.
 * - refresh(): backend refresh; lets an undiscarded active query publish,
 *              then runs at most one follow-up so bursts never starve the UI.
 */
class AsyncTask final
{
public:
    using PostWorker = std::function<bool(std::function<void()>)>;

    explicit AsyncTask(std::shared_ptr<WorkerQueue> queue,
                       std::function<void()> on_busy_changed = {},
                       guithread::Post post_gui = {})
        : AsyncTask(
              [queue = std::move(queue)](std::function<void()> fn) {
                  return queue && queue->post(std::move(fn));
              },
              std::move(on_busy_changed),
              std::move(post_gui))
    {
    }

    explicit AsyncTask(PostWorker post_worker,
                       std::function<void()> on_busy_changed = {},
                       guithread::Post post_gui = {})
        : m_post_worker(std::move(post_worker)),
          m_on_busy_changed(std::move(on_busy_changed)),
          m_post_gui(post_gui ? std::move(post_gui) : guithread::QueuedPost())
    {
    }

    ~AsyncTask()
    {
        m_on_busy_changed = {};
        close();
    }

    AsyncTask(const AsyncTask&) = delete;
    AsyncTask& operator=(const AsyncTask&) = delete;

    bool busy() const { return !m_closed && ((m_running && !m_discarded) || bool(m_next)); }
    bool closed() const { return m_closed; }

    template <typename Work, typename Done, typename Failed = std::function<void(std::exception_ptr)>>
    bool tryRun(Work work, Done on_done, Failed on_failed = {})
    {
        if (m_closed || m_running || m_next) return false;
        auto run = makeRun(std::move(work), std::move(on_done), std::move(on_failed), /*committed=*/true);
        if (m_launching && m_in_callback) {
            m_next = std::move(run);
            return true;
        }
        return pumpLaunch(std::move(run), /*report_first_failure=*/false);
    }

    template <typename Work, typename Done, typename Failed = std::function<void(std::exception_ptr)>>
    bool replace(Work work, Done on_done, Failed on_failed = {})
    {
        if (m_closed || m_committed) return false;
        auto run = makeRun(std::move(work), std::move(on_done), std::move(on_failed), /*committed=*/false);
        if (m_running || m_in_callback) {
            const bool was_busy = busy();
            if (m_running) {
                m_discarded = true;
                if (auto active = m_active.lock()) active->cancel.store(true, std::memory_order_release);
            }
            m_next = std::move(run);
            if (!m_in_callback && !m_launching && was_busy != busy()) notifyBusy();
            return true;
        }
        return pumpLaunch(std::move(run), /*report_first_failure=*/false);
    }

    template <typename Work, typename Done, typename Failed = std::function<void(std::exception_ptr)>>
    bool refresh(Work work, Done on_done, Failed on_failed = {})
    {
        if (m_closed || m_committed) return false;
        auto run = makeRun(std::move(work), std::move(on_done), std::move(on_failed), /*committed=*/false);
        if (m_running || m_in_callback) {
            const bool was_busy = busy();
            m_next = std::move(run);
            if (!m_in_callback && !m_launching && was_busy != busy()) notifyBusy();
            return true;
        }
        return pumpLaunch(std::move(run), /*report_first_failure=*/false);
    }

    void discard()
    {
        if (m_closed) return;
        const bool was_busy = busy();
        if (m_running) {
            m_discarded = true;
            if (auto active = m_active.lock()) active->cancel.store(true, std::memory_order_release);
        }
        m_next.reset();
        if (!m_in_callback && !m_launching && was_busy != busy()) notifyBusy();
    }

    void close()
    {
        if (m_closed) return;
        const bool was_busy = busy();
        m_closed = true;
        m_discarded = true;
        if (auto active = m_active.lock()) active->cancel.store(true, std::memory_order_release);
        m_active.reset();
        m_next.reset();
        if (!m_in_callback && !m_launching && was_busy != busy()) notifyBusy();
    }

private:
    struct Run {
        bool committed{false};
        bool skipped{false};
        std::atomic_bool cancel{false};
        std::exception_ptr error;
        virtual ~Run() = default;
        virtual void execute() = 0;
        virtual void deliver() = 0;
        virtual void fail(std::exception_ptr) = 0;
    };

    template <typename Work, typename Done, typename Failed>
    static std::shared_ptr<Run> makeRun(Work work, Done on_done, Failed on_failed, bool committed)
    {
        constexpr bool takes_cancel = std::is_invocable_v<Work&, const std::atomic_bool&>;
        using Result = std::conditional_t<
            takes_cancel,
            std::invoke_result<Work&, const std::atomic_bool&>,
            std::invoke_result<Work&>>::type;
        using Stored = std::conditional_t<std::is_void_v<Result>, std::monostate, Result>;

        struct Concrete final : Run {
            std::optional<std::decay_t<Work>> work;
            std::decay_t<Done> done;
            std::decay_t<Failed> failed;
            std::optional<Stored> value;

            Concrete(Work w, Done d, Failed f, bool c)
                : work(std::move(w)), done(std::move(d)), failed(std::move(f))
            {
                committed = c;
            }

            void execute() override
            {
                if (!committed && cancel.load(std::memory_order_acquire)) {
                    skipped = true;
                    work.reset();
                    return;
                }
                try {
                    if constexpr (std::is_void_v<Result>) {
                        if constexpr (takes_cancel) (*work)(cancel);
                        else (*work)();
                        value.emplace();
                    } else if constexpr (takes_cancel) {
                        value.emplace((*work)(cancel));
                    } else {
                        value.emplace((*work)());
                    }
                } catch (...) {
                    error = std::current_exception();
                }
                work.reset();
            }

            void deliver() override
            {
                if (error) {
                    fail(error);
                } else if constexpr (std::is_void_v<Result>) {
                    if constexpr (requires(const Done& f) { static_cast<bool>(f); }) {
                        if (done) done();
                    } else {
                        done();
                    }
                } else if (value) {
                    if constexpr (requires(const Done& f) { static_cast<bool>(f); }) {
                        if (done) done(std::move(*value));
                    } else {
                        done(std::move(*value));
                    }
                }
            }

            void fail(std::exception_ptr err) override
            {
                if constexpr (requires(const Failed& f) { static_cast<bool>(f); }) {
                    if (failed) failed(std::move(err));
                } else {
                    failed(std::move(err));
                }
            }
        };

        return std::make_shared<Concrete>(std::move(work), std::move(on_done), std::move(on_failed), committed);
    }

    void notifyBusy()
    {
        if (m_on_busy_changed) m_on_busy_changed();
    }

    bool pumpLaunch(std::shared_ptr<Run> current, bool report_first_failure)
    {
        const std::weak_ptr<int> alive = m_alive;
        const bool was_busy = busy();
        const bool outer = !m_launching;
        if (outer) m_launching = true;

        bool first_accepted = true;
        bool is_first = true;

        while (current) {
            auto run = std::move(current);
            m_running = true;
            m_active = run;
            m_committed = run->committed;
            m_discarded = false;

            auto post_gui = m_post_gui;
            bool accepted = false;
            if (m_post_worker) {
                accepted = m_post_worker([this, alive, run, post_gui = std::move(post_gui)]() mutable {
                    run->execute();
                    post_gui([this, alive, run = std::move(run)]() mutable {
                        if (alive.expired()) return;
                        onFinished(std::move(run));
                    });
                });
            }

            if (alive.expired()) return is_first ? accepted : true;

            if (!accepted && m_running && m_active.lock() == run) {
                m_running = false;
                m_active.reset();
                m_committed = false;
                m_discarded = false;
                if (is_first) first_accepted = false;
                if ((!is_first || report_first_failure) && !m_closed) {
                    m_in_callback = true;
                    try {
                        run->fail(std::make_exception_ptr(NotStarted{NotStarted::Cause::Transport}));
                    } catch (...) {
                        if (!alive.expired()) m_in_callback = false;
                        if (outer && !alive.expired()) m_launching = false;
                        throw;
                    }
                    if (alive.expired()) return true;
                    m_in_callback = false;
                }
            }

            is_first = false;
            if (m_running || m_closed || !m_next) break;
            current = std::move(m_next);
        }

        if (outer) {
            m_launching = false;
            if (!m_in_callback && was_busy != busy()) notifyBusy();
        }
        return first_accepted;
    }

    void onFinished(std::shared_ptr<Run> run)
    {
        if (m_closed || !m_running || m_active.lock() != run) return;
        const std::weak_ptr<int> alive = m_alive;
        const bool was_busy = busy();
        const bool should_deliver = !run->skipped && !m_discarded;

        m_running = false;
        m_active.reset();
        m_committed = false;
        m_discarded = false;

        if (should_deliver) {
            m_in_callback = true;
            try {
                run->deliver();
            } catch (...) {
                if (!alive.expired()) m_in_callback = false;
                throw;
            }
            if (alive.expired()) return;
            m_in_callback = false;
        }
        run.reset();

        if (!m_closed && !m_launching && !m_running && m_next) {
            auto next = std::move(m_next);
            m_launching = true;
            pumpLaunch(std::move(next), /*report_first_failure=*/true);
            if (alive.expired()) return;
            m_launching = false;
        }

        if (!m_launching && was_busy != busy()) notifyBusy();
    }

    PostWorker m_post_worker;
    std::function<void()> m_on_busy_changed;
    guithread::Post m_post_gui;
    std::shared_ptr<int> m_alive{std::make_shared<int>(0)};
    std::weak_ptr<Run> m_active;
    std::shared_ptr<Run> m_next;
    bool m_running{false};
    bool m_committed{false};
    bool m_discarded{false};
    bool m_in_callback{false};
    bool m_launching{false};
    bool m_closed{false};
};

} // namespace execution

#endif // BITCOIN_QML_ASYNCTASK_H
