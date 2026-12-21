// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_WALLETBALANCEREAD_H
#define BITCOIN_QML_WALLETBALANCEREAD_H

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace walletopening { class Session; }
namespace walletbalance {
enum class Status { Ready, Busy, Unavailable, Failed, Rejected, Closed };
struct Snapshot {
    int64_t trusted{0};
    std::string observed_block;
};
struct Result {
    Status status{Status::Unavailable};
    std::optional<Snapshot> snapshot;
};
using Read = std::function<Result()>;
Read WalletRead(std::weak_ptr<walletopening::Session> opening);
} // namespace walletbalance

#endif // BITCOIN_QML_WALLETBALANCEREAD_H
