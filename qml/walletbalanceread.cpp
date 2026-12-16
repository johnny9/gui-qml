// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/walletbalanceread.h>

#include <qml/walletopening.h>

#include <interfaces/wallet.h>
#include <uint256.h>

namespace walletbalance {
Reader::Read WalletRead(std::weak_ptr<walletopening::Session> opening)
{
    return [opening = std::move(opening)] {
        const auto session = opening.lock();
        if (!session) return Result{Status::Unavailable, {}};
        const auto read = session->readOnStrand([](interfaces::Wallet& wallet) {
            interfaces::WalletBalances balances;
            uint256 observed_block;
            if (!wallet.tryGetBalances(balances, observed_block)) return Result{Status::Busy, {}};
            return Result{Status::Ready, Snapshot{balances.balance, observed_block.ToString()}};
        });
        return read ? *read : Result{Status::Unavailable, {}};
    };
}
} // namespace walletbalance
