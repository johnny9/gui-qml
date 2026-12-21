// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_TEST_MOCKS_MANUALNODESERVICES_H
#define BITCOIN_QML_TEST_MOCKS_MANUALNODESERVICES_H

#include <qml/models/nodemodel.h>
#include <qml/uiservices.h>
#include <test/mocks/manualexecutor.h>

#include <memory>

// ManualExecutor paired with UiServices for NodeModel unit tests.
class ManualNodeServices : public ManualExecutor
{
    const std::shared_ptr<execution::WorkerQueue> m_cleanup =
        std::make_shared<execution::WorkerQueue>(executor().makeQueue(execution::WorkerKind::Control));
    UiServices m_diagnostics{{
        post(),
        std::make_shared<execution::WorkerQueue>(executor().makeQueue(execution::WorkerKind::Control)),
        m_cleanup,
    }};

public:
    using ManualExecutor::ManualExecutor;

    NodeModel::Services services()
    {
        NodeModel::Services ports;
        ports.post = post();
        ports.status_executor = &executor();
        ports.diagnostics = &m_diagnostics;
        ports.network_cleanup = m_diagnostics.offGuiDelete();
        ports.schedule = [](auto, auto, auto) {};
        ports.cancel = [](auto) {};
        return ports;
    }
};

#endif // BITCOIN_QML_TEST_MOCKS_MANUALNODESERVICES_H
