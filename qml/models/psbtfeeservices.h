// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_MODELS_PSBTFEESERVICES_H
#define BITCOIN_QML_MODELS_PSBTFEESERVICES_H

#include <qml/execution.h>
#include <qml/models/psbtfee.h>
#include <qml/psbtpolicy.h>
#include <qml/offguideleter.h>

#include <atomic>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>

namespace execution { class WorkerQueue; }
namespace interfaces { class Node; }
namespace psbtwork { struct Snapshot; }
namespace walletopening { class Session; }
namespace psbtfee {
using Lookup = std::function<std::optional<CTxOut>(const COutPoint&)>;
struct Services {
    Lookup lookup;
    std::function<void(std::function<void()>)> post;
    psbtpolicy::Read policy{};
    std::shared_ptr<execution::WorkerQueue> core{}, utility{};
    execution::OffGuiDelete off_gui_delete{};
    psbtpolicy::Read wallet_policy{};
};
struct Resolution {
    std::shared_ptr<const Analysis> proof;
    bool complete{false};
    bool failed{false};
    std::shared_ptr<const psbtwork::Snapshot> analysis{};
    CTransactionRef transaction{};
    QString node_policy_status{};
};
class FeeRequest final {
public:
    struct Result {
        std::optional<Resolution> value;
        std::exception_ptr error;
    };
    explicit FeeRequest(std::function<void()> notify = {}) : m_notify(std::move(notify)) {}
    bool tryStart() { return !m_started.exchange(true); }
    std::optional<Result> result() const
    {
        std::lock_guard lock{m_mutex};
        return m_result;
    }
    void succeed(Resolution value)
    {
        {
            std::lock_guard lock{m_mutex};
            if (m_result) return;
            m_result = Result{std::move(value), {}};
        }
        if (m_notify) m_notify();
    }
    void fail(std::exception_ptr error)
    {
        {
            std::lock_guard lock{m_mutex};
            if (m_result) return;
            m_result = Result{std::nullopt, std::move(error)};
        }
        if (m_notify) m_notify();
    }
private:
    std::atomic_bool m_started{false};
    mutable std::mutex m_mutex;
    std::optional<Result> m_result;
    std::function<void()> m_notify;
};

/** Node must retain its application lifetime until the owning queues drain. */
Lookup NodeLookup(interfaces::Node* node);
Resolution Resolve(const PartiallySignedTransaction& document, const Analysis& seed, const Lookup& lookup,
                   const psbtpolicy::Read& policy = {});
execution::SubmitResult Request(const Services& services, std::shared_ptr<const PartiallySignedTransaction> document,
                             std::shared_ptr<const Analysis> seed, const std::shared_ptr<FeeRequest>& request,
                             const std::shared_ptr<walletopening::Session>& opening = {});
} // namespace psbtfee
#endif // BITCOIN_QML_MODELS_PSBTFEESERVICES_H
