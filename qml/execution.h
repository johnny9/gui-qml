// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_EXECUTION_H
#define BITCOIN_QML_EXECUTION_H

#include <exception>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>
#include <variant>

namespace execution {
enum class Rejection { None, Closed, Transport, Capacity, Invalid };
// Physical Executor worker groups:
// - Priority: dedicated priority thread (urgent interrupts, shutdown poll, console stop, runtime prompts).
// - Node: dedicated node thread (node, chain, peer/banlist, traffic, startup/onboarding).
// - Pool: elastic BlockingPool (per-wallet core/outcomes, settings, preferences, IO, signer, RPC, cleanup, view).
enum class WorkerKind { Priority, Node, Pool };
enum class WorkClass { Action, Read };
struct SubmitResult {
    Rejection rejection{Rejection::None};
    explicit operator bool() const { return rejection == Rejection::None; }
};
class NotStarted final : public std::exception
{
public:
    enum class Cause { Cancelled, Transport };
    explicit NotStarted(Cause value) : cause(value) {}
    const char* what() const noexcept override { return "Task did not start"; }
    const Cause cause;
};
/** Why a task did not start, or nothing when the error is absent or something else. */
inline std::optional<NotStarted::Cause> NotStartedCause(const std::exception_ptr& error) noexcept
{
    if (!error) return {};
    try { std::rethrow_exception(error); }
    catch (const NotStarted& stopped) { return stopped.cause; }
    catch (...) { return {}; }
}
/** Run \p work on a primary worker and deliver its value or exception to \p done
 * or \p failed on a secondary delivery queue via \p post_pair(run, deliver). */
template <typename PostPair, typename Work, typename Done, typename Failed>
SubmitResult RunOnPair(PostPair&& post_pair, Work work, Done done, Failed failed)
{
    using Result = std::invoke_result_t<Work&>;
    using Stored = std::conditional_t<std::is_void_v<Result>, std::monostate, Result>;
    struct State {
        std::optional<Work> work;
        Done done;
        Failed failed;
        std::optional<Stored> value;
        std::exception_ptr error;
    };
    auto state = std::make_shared<State>(State{std::move(work), std::move(done), std::move(failed), {}, {}});
    return post_pair(
        [state] {
            try {
                if constexpr (std::is_void_v<Result>) {
                    (*state->work)();
                    state->value.emplace();
                } else {
                    state->value.emplace((*state->work)());
                }
            } catch (...) {
                state->error = std::current_exception();
            }
            state->work.reset();
        },
        [state] {
            if (state->error) {
                if constexpr (requires(const Failed& f) { static_cast<bool>(f); }) {
                    if (state->failed) state->failed(state->error);
                } else {
                    state->failed(state->error);
                }
            } else if (state->value) {
                if constexpr (std::is_void_v<Result>) {
                    if constexpr (requires(const Done& f) { static_cast<bool>(f); }) {
                        if (state->done) state->done();
                    } else {
                        state->done();
                    }
                } else {
                    state->done(std::move(*state->value));
                }
            }
        });
}
} // namespace execution

#endif // BITCOIN_QML_EXECUTION_H
