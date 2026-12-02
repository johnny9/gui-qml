// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_TEST_MOCKS_WALLETSESSION_H
#define BITCOIN_QML_TEST_MOCKS_WALLETSESSION_H

#include <qml/executor.h>
#include <qml/walletopening.h>

inline walletopening::Session::Queues WalletSessionQueues(execution::Executor& executor, execution::Executor& cleanup_queue,
                                                          walletsigning::ExternalSignFn external_signer = {})
{
    auto core = std::make_shared<execution::SerialQueue>(executor.makeWalletStrand());
    auto outcomes = std::make_shared<execution::SerialQueue>(executor.makeControlStrand());
    auto cleanup = std::make_shared<execution::SerialQueue>(cleanup_queue.makeUtilityStrand());
    auto native_cleanup = std::make_shared<execution::SerialQueue>(cleanup_queue.makeCleanupStrand());
    auto signer = std::make_shared<execution::SerialQueue>(executor.makeSignerStrand());
    return {cleanup, [core, outcomes](auto done) {
        core->close();
        core->whenDrained([outcomes, done = std::move(done)] {
            outcomes->close();
            outcomes->whenDrained(done);
        });
    }, core, outcomes, native_cleanup, signer, std::move(external_signer)};
}

inline std::shared_ptr<walletopening::Session> MakeWalletSession(execution::Executor& executor,
    walletopening::Session::Notify notify, walletopening::NativeEvents events = {},
    walletsigning::ExternalSignFn external_signer = {})
{
    return std::make_shared<walletopening::Session>(
        std::make_shared<std::atomic_bool>(false), std::move(notify), walletopening::Session::Preferences{},
        std::chrono::steady_clock::now, nullptr, std::move(events),
        WalletSessionQueues(executor, executor, std::move(external_signer)));
}

#endif // BITCOIN_QML_TEST_MOCKS_WALLETSESSION_H
