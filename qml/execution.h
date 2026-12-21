// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_EXECUTION_H
#define BITCOIN_QML_EXECUTION_H

#include <exception>
#include <optional>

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
} // namespace execution

#endif // BITCOIN_QML_EXECUTION_H
