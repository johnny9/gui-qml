// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_TEST_MOCKS_WALLETMODELSERVICES_H
#define BITCOIN_QML_TEST_MOCKS_WALLETMODELSERVICES_H

#include <qml/executor.h>
#include <qml/guithread.h>
#include <qml/models/psbtqmlmodel.h>
#include <qml/models/walletmodel.h>
#include <qml/offguideleter.h>
#include <test/mocks/testexecutor.h>

#include <memory>
#include <utility>

inline WalletModel::Services WalletServices(execution::Executor& executor)
{
    WalletModel::Services services;
    services.core = std::make_shared<execution::WorkerQueue>(executor.makeQueue(execution::Queue::Core));
    services.outcomes = std::make_shared<execution::WorkerQueue>(executor.makeQueue(execution::Queue::Utility));
    services.cleanup = std::make_shared<execution::WorkerQueue>(executor.makeQueue(execution::Queue::Utility));
    services.native_cleanup = std::make_shared<execution::WorkerQueue>(
        executor.makeQueue(execution::Queue::Utility, execution::UtilityWorker::Cleanup));
    services.io = std::make_shared<execution::WorkerQueue>(
        executor.makeQueue(execution::Queue::Utility, execution::UtilityWorker::IO));
    return services;
}

inline WalletModel::SharedWallet WalletWithQueues(walletopening::Source source, execution::Executor& executor,
                                        walletopening::Session::Preferences preferences = {}, QString name = {})
{
    WalletModel::SharedWallet wallet{std::move(source), std::move(name), std::move(preferences)};
    wallet.services = WalletServices(executor);
    return wallet;
}

inline WalletModel::SharedWallet WalletWithQueues(std::unique_ptr<interfaces::Wallet> source, execution::Executor& executor,
                                        walletopening::Session::Preferences preferences = {}, QString name = {})
{
    return WalletWithQueues(walletopening::Source{std::move(source)}, executor, std::move(preferences), std::move(name));
}

namespace testutil {

struct DetachedWalletOwner {
    OwnedExecutor owned;
    std::shared_ptr<execution::OffGuiDeleter> detached_deleter;

    WalletModel::Services detachedServices()
    {
        auto services = WalletServices(owned.executor);
        detached_deleter = std::make_shared<execution::OffGuiDeleter>(services.cleanup);
        services.shutdown = [core = services.core, outcomes = services.outcomes, io = services.io, deleter = detached_deleter](auto done) {
            deleter->close([core, outcomes, io, done = std::move(done)]() mutable {
                auto close_outcomes = [outcomes, done = std::move(done)]() mutable {
                    outcomes->close();
                    outcomes->whenDrained(std::move(done));
                };
                if (io && io != outcomes) {
                    io->close();
                    io->whenDrained([core, close_outcomes = std::move(close_outcomes)]() mutable {
                        core->close();
                        core->whenDrained(std::move(close_outcomes));
                    });
                } else {
                    core->close();
                    core->whenDrained(std::move(close_outcomes));
                }
            });
        };
        return services;
    }

    WalletModel::SharedWallet withQueues(WalletModel::SharedWallet wallet)
    {
        if (!wallet.services.core) wallet.services = WalletServices(owned.executor);
        return wallet;
    }
};

class StandaloneWalletModel : private DetachedWalletOwner, public WalletModel
{
public:
    explicit StandaloneWalletModel(QObject* parent = nullptr)
        : WalletModel(nullptr, detachedServices(), parent)
    {
        setPsbtOffGuiDelete(detached_deleter->reserve());
    }
    explicit StandaloneWalletModel(interfaces::Node* node, QObject* parent = nullptr)
        : WalletModel(node, detachedServices(), parent)
    {
        setPsbtOffGuiDelete(detached_deleter->reserve());
    }
    explicit StandaloneWalletModel(std::unique_ptr<interfaces::Wallet> wallet, interfaces::Node* node = nullptr,
                                   FeeReadServices fee_services = {}, psbtfee::Services psbt_services = {},
                                   backup::Services backup_services = {}, QObject* parent = nullptr)
        : StandaloneWalletModel(walletopening::Source{std::move(wallet)}, node,
                                std::move(fee_services), std::move(psbt_services), std::move(backup_services), parent)
    {
    }
    explicit StandaloneWalletModel(walletopening::Source wallet, interfaces::Node* node = nullptr,
                                   FeeReadServices fee_services = {}, psbtfee::Services psbt_services = {},
                                   backup::Services backup_services = {}, QObject* parent = nullptr)
        : WalletModel(withQueues(WalletModel::SharedWallet{std::move(wallet)}), node,
                      std::move(fee_services), std::move(psbt_services), std::move(backup_services), parent)
    {
    }
    explicit StandaloneWalletModel(WalletModel::SharedWallet wallet, interfaces::Node* node = nullptr,
                                   FeeReadServices fee_services = {}, psbtfee::Services psbt_services = {},
                                   backup::Services backup_services = {}, QObject* parent = nullptr)
        : WalletModel(withQueues(std::move(wallet)), node,
                      std::move(fee_services), std::move(psbt_services), std::move(backup_services), parent)
    {
    }
};

struct OwnedPsbtServices {
    OwnedExecutor owned;
    std::shared_ptr<execution::WorkerQueue> core{
        std::make_shared<execution::WorkerQueue>(owned.executor.makeQueue(execution::Queue::Core))};
    std::shared_ptr<execution::WorkerQueue> utility{
        std::make_shared<execution::WorkerQueue>(owned.executor.makeQueue(execution::Queue::Utility))};
    std::shared_ptr<execution::OffGuiDeleter> deleter{
        std::make_shared<execution::OffGuiDeleter>(owned.makeUtilityQueue())};

    ~OwnedPsbtServices()
    {
        deleter->close([core = core, utility = utility] {
            core->close();
            core->whenDrained([utility] { utility->close(); });
        });
    }

    psbtfee::Services services() const
    {
        return psbtfee::Services{{}, guithread::QueuedPost(), {}, core, utility, deleter->reserve()};
    }
};

class StandalonePsbtModel : private OwnedPsbtServices, public PsbtQmlModel
{
public:
    explicit StandalonePsbtModel(bool wallet_expected, interfaces::Node* node, QObject* parent = nullptr)
        : PsbtQmlModel(wallet_expected, node, parent)
    {
        setFeeServices(services());
    }
    ~StandalonePsbtModel() override { close(); }
};

} // namespace testutil

#endif // BITCOIN_QML_TEST_MOCKS_WALLETMODELSERVICES_H
