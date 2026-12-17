// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_WALLETHISTORYRECOVERYBACKEND_H
#define BITCOIN_QML_WALLETHISTORYRECOVERYBACKEND_H

#include <blockfilter.h>
#include <serialize.h>
#include <univalue.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

class CScript;
namespace interfaces {
class Node;
class Wallet;
}

namespace wallet_history {
enum class Phase {
    Checking,
    WaitingForNode,
    WaitingForFilters,
    WaitingForWallet,
    Scanning,
    Downloading,
    Rescanning,
    Complete,
    Disabled,
    Failed,
    Cancelled,
};

struct Progress {
    Phase phase{Phase::Checking};
    int current{0};
    int total{0};
    int scanned_blocks{0};
    int total_blocks{0};
    int matched_blocks{0};
    int downloaded_blocks{0};
    int rescanned_blocks{0};
    std::string detail{};
    bool needs_unlock{false};

    bool operator==(const Progress&) const = default;
};

struct Checkpoint {
    uint32_t version{1};
    int height{-1};
    std::string block_hash{};
    std::string script_set_hash{};

    SERIALIZE_METHODS(Checkpoint, obj)
    {
        READWRITE(obj.version, obj.height, obj.block_hash, obj.script_set_hash);
    }

    bool operator==(const Checkpoint&) const = default;
};

struct Control {
    std::atomic<bool> cancelled{false};
    mutable std::mutex mutex;
    mutable std::condition_variable cv;
    uint64_t wake_generation{0};
    Progress progress;
    std::function<void()> on_progress;
    bool wallet_unlocked{false};

    void update(Progress value);
    void setOnProgress(std::function<void()> callback);
    void cancel();
    void notify();
    bool waitFor(std::chrono::milliseconds duration) const;
    Progress snapshot() const;
};

enum class Outcome {
    Complete,
    Disabled,
    Retry,
    Failed,
    Cancelled,
};

struct Result {
    Outcome outcome;
    std::string error;
};

struct Backend {
    std::function<UniValue(const std::string&, const UniValue&, const std::string&)> rpc;
    std::function<bool(int, int, std::vector<BlockFilter>&)> read_filters;
    std::function<std::vector<CScript>()> read_scripts;
    // Optional fast-path hooks. When unset, Recover falls back to RPC calls.
    std::function<std::optional<bool>(const std::string&)> is_block_available;
    std::function<std::optional<std::string>(int)> block_hash_at_height;
    std::function<std::optional<Checkpoint>()> read_checkpoint;
    std::function<bool(const Checkpoint&)> write_checkpoint;
};

std::string ComputeScriptSetHash(const GCSFilter::ElementSet& scripts);

Result Recover(const Backend& backend, const std::string& wallet_name, const std::shared_ptr<Control>& control);
Result Recover(interfaces::Node& node, interfaces::Wallet& wallet, const std::string& wallet_name, const std::shared_ptr<Control>& control);
} // namespace wallet_history

#endif // BITCOIN_QML_WALLETHISTORYRECOVERYBACKEND_H
