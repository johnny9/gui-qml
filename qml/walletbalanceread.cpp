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
        Result out{Status::Unavailable, {}};
        if (!session->withWallet([&](interfaces::Wallet& handle) {
            interfaces::WalletBalances balances;
            uint256 observed_block;
            if (!handle.tryGetBalances(balances, observed_block)) {
                out = Result{Status::Busy, {}};
                return;
            }
            session->observeTipHash(observed_block);
            out = Result{Status::Ready, Snapshot{balances.balance, observed_block.ToString()}};
        })) {
            return Result{Status::Unavailable, {}};
        }
        return out;
    };
}
} // namespace walletbalance
