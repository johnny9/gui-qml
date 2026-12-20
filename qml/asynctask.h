// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_ASYNCTASK_H
#define BITCOIN_QML_ASYNCTASK_H

#include <qml/execution.h>
#include <qml/executor.h>
#include <qml/guithread.h>

#include <atomic>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>

namespace execution {

/** GUI-thread-only single-flight async task handle.
 *
 * All coordination state (running, discarded, queued follow-up, closed) stays
 * exclusively on the GUI thread — zero mutexes, zero QObject, zero revision
 * counters. Inputs and outputs cross threads by value.
 *
 * Three scheduling modes:
 * - tryRun():  one-shot effect; refuses while busy; once accepted, work()
 *              always runs to completion on the worker even after close() or
 *              discard() (commit boundary).
 * - replace(): latest-wins query; discards an in-flight query, flips its
 *              optional cancel flag, and overwrites the single follow-up slot.
 * - refresh(): external backend refresh; lets an undiscarded active query
 *              publish, then runs at most one follow-up so bursts never starve
 *              the UI.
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
        Job job = makeJob(std::move(work), std::move(on_done), std::move(on_failed), /*committed=*/true);
        if (m_launching && m_in_callback) {
            m_next.emplace(std::move(job));
            return true;
        }
        return pumpLaunch(std::move(job), /*report_first_failure=*/false);
    }

    template <typename Work, typename Done, typename Failed = std::function<void(std::exception_ptr)>>
    bool replace(Work work, Done on_done, Failed on_failed = {})
    {
        if (m_closed || m_committed) return false;
        Job job = makeJob(std::move(work), std::move(on_done), std::move(on_failed), /*committed=*/false);
        if (m_running || m_in_callback) {
            const bool was_busy = busy();
            if (m_running) {
                m_discarded = true;
                if (m_active_cancel) m_active_cancel->store(true, std::memory_order_release);
            }
            m_next.emplace(std::move(job));
            if (!m_in_callback && !m_launching && was_busy != busy()) notifyBusy();
            return true;
        }
        return pumpLaunch(std::move(job), /*report_first_failure=*/false);
    }

    template <typename Work, typename Done, typename Failed = std::function<void(std::exception_ptr)>>
    bool refresh(Work work, Done on_done, Failed on_failed = {})
    {
        if (m_closed || m_committed) return false;
        Job job = makeJob(std::move(work), std::move(on_done), std::move(on_failed), /*committed=*/false);
        if (m_running || m_in_callback) {
            const bool was_busy = busy();
            // Preserve m_discarded: if an earlier replace() discarded the
            // active run, a subsequent refresh() must not un-discard it.
            m_next.emplace(std::move(job));
            if (!m_in_callback && !m_launching && was_busy != busy()) notifyBusy();
            return true;
        }
        return pumpLaunch(std::move(job), /*report_first_failure=*/false);
    }

    void discard()
    {
        if (m_closed) return;
        const bool was_busy = busy();
        if (m_running) {
            m_discarded = true;
            if (m_active_cancel) m_active_cancel->store(true, std::memory_order_release);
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
        if (m_active_cancel) m_active_cancel->store(true, std::memory_order_release);
        m_next.reset();
        if (!m_in_callback && !m_launching && was_busy != busy()) notifyBusy();
    }

private:
    struct Job {
        bool committed{false};
        std::function<void(std::shared_ptr<std::atomic_bool>,
                           std::function<void(bool skipped, std::function<void()> deliver)>)>
            run_worker;
        std::function<void(std::exception_ptr)> on_failed;
    };

    template <typename Work, typename Done, typename Failed>
    static Job makeJob(Work work, Done on_done, Failed on_failed, bool committed)
    {
        constexpr bool takes_cancel = std::is_invocable_v<Work&, const std::atomic_bool&>;
        using Result = std::conditional_t<
            takes_cancel,
            std::invoke_result<Work&, const std::atomic_bool&>,
            std::invoke_result<Work&>>::type;

        std::function<void(std::exception_ptr)> failed_fn;
        if constexpr (std::is_convertible_v<Failed, bool>) {
            if (on_failed) failed_fn = std::move(on_failed);
        } else {
            failed_fn = std::move(on_failed);
        }

        auto work_box = std::make_shared<std::decay_t<Work>>(std::move(work));
        auto done_box = std::make_shared<std::decay_t<Done>>(std::move(on_done));

        Job job;
        job.committed = committed;
        job.on_failed = failed_fn;
        job.run_worker = [work_box = std::move(work_box),
                          done_box = std::move(done_box),
                          failed = std::move(failed_fn),
                          committed](
                             std::shared_ptr<std::atomic_bool> cancel,
                             std::function<void(bool skipped, std::function<void()> deliver)> finish) mutable {
            if (!committed && cancel->load(std::memory_order_acquire)) {
                finish(true, {});
                return;
            }
            std::exception_ptr err;
            if constexpr (std::is_void_v<Result>) {
                try {
                    if constexpr (takes_cancel) (*work_box)(*cancel);
                    else (*work_box)();
                } catch (...) {
                    err = std::current_exception();
                }
                work_box.reset();
                finish(false, [done_box = std::move(done_box), failed = std::move(failed), err]() mutable {
                    if (err) {
                        if (failed) failed(err);
                    } else {
                        if constexpr (std::is_convertible_v<std::decay_t<Done>, bool>) {
                            if (*done_box) (*done_box)();
                        } else {
                            (*done_box)();
                        }
                    }
                });
            } else {
                auto value_box = std::make_shared<std::optional<Result>>();
                try {
                    if constexpr (takes_cancel) value_box->emplace((*work_box)(*cancel));
                    else value_box->emplace((*work_box)());
                } catch (...) {
                    err = std::current_exception();
                }
                work_box.reset();
                finish(false, [done_box = std::move(done_box),
                               failed = std::move(failed),
                               value_box = std::move(value_box),
                               err]() mutable {
                    if (err) {
                        if (failed) failed(err);
                    } else if (*value_box) {
                        if constexpr (std::is_convertible_v<std::decay_t<Done>, bool>) {
                            if (*done_box) (*done_box)(std::move(**value_box));
                        } else {
                            (*done_box)(std::move(**value_box));
                        }
                    }
                });
            }
        };
        return job;
    }

    void notifyBusy()
    {
        if (m_on_busy_changed) m_on_busy_changed();
    }

    bool pumpLaunch(Job first, bool report_first_failure)
    {
        const std::weak_ptr<int> alive = m_alive;
        const bool was_busy = busy();
        const bool outer = !m_launching;
        if (outer) m_launching = true;

        bool first_accepted = true;
        bool is_first = true;
        std::optional<Job> current{std::move(first)};

        while (current) {
            Job job = std::move(*current);
            current.reset();

            const uint64_t token = ++m_next_token;
            auto cancel = std::make_shared<std::atomic_bool>(false);
            m_running = true;
            m_active_token = token;
            m_committed = job.committed;
            m_discarded = false;
            m_active_cancel = cancel;

            auto on_failed = job.on_failed;
            auto run_worker = std::move(job.run_worker);
            auto post_gui = m_post_gui;

            bool accepted = false;
            if (m_post_worker) {
                accepted = m_post_worker(
                    [this, alive, token, cancel, post_gui = std::move(post_gui),
                     run_worker = std::move(run_worker)]() mutable {
                        run_worker(cancel, [this, alive, token, post_gui](bool skipped, std::function<void()> deliver) mutable {
                            post_gui([this, alive, token, skipped, deliver = std::move(deliver)]() mutable {
                                if (alive.expired()) return;
                                onFinished(token, skipped, std::move(deliver));
                            });
                        });
                    });
            }

            if (alive.expired()) return is_first ? accepted : true;

            if (!accepted && m_running && m_active_token == token) {
                m_running = false;
                m_committed = false;
                m_discarded = false;
                m_active_cancel.reset();
                const bool should_report = !is_first || report_first_failure;
                if (is_first) first_accepted = false;
                if (should_report && !m_closed && on_failed) {
                    m_in_callback = true;
                    try {
                        on_failed(std::make_exception_ptr(NotStarted{NotStarted::Cause::Transport}));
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
            current.emplace(std::move(*m_next));
            m_next.reset();
        }

        if (outer) {
            m_launching = false;
            if (!m_in_callback && was_busy != busy()) notifyBusy();
        }
        return first_accepted;
    }

    void onFinished(uint64_t token, bool skipped, std::function<void()> deliver)
    {
        if (m_closed || !m_running || m_active_token != token) return;
        const std::weak_ptr<int> alive = m_alive;
        const bool was_busy = busy();
        const bool should_deliver = !skipped && !m_discarded && bool(deliver);

        m_running = false;
        m_committed = false;
        m_discarded = false;
        m_active_cancel.reset();

        if (should_deliver) {
            m_in_callback = true;
            try {
                deliver();
            } catch (...) {
                if (!alive.expired()) m_in_callback = false;
                throw;
            }
            if (alive.expired()) return;
            m_in_callback = false;
        }

        if (m_closed) {
            if (!m_launching && was_busy != busy()) notifyBusy();
            return;
        }

        if (!m_launching && !m_running && m_next) {
            Job next = std::move(*m_next);
            m_next.reset();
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
    std::shared_ptr<std::atomic_bool> m_active_cancel;
    std::optional<Job> m_next;
    uint64_t m_next_token{0};
    uint64_t m_active_token{0};
    bool m_running{false};
    bool m_committed{false};
    bool m_discarded{false};
    bool m_in_callback{false};
    bool m_launching{false};
    bool m_closed{false};
};

} // namespace execution

#endif // BITCOIN_QML_ASYNCTASK_H
