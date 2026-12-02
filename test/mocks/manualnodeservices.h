// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_TEST_MOCKS_MANUALNODESERVICES_H
#define BITCOIN_QML_TEST_MOCKS_MANUALNODESERVICES_H

#include <qml/models/nodemodel.h>
#include <qml/uiservices.h>
#include <test/mocks/manualscheduler.h>

#include <memory>
#include <utility>

// ManualScheduler paired with UiServices and NodeModel::Services for node-model tests.
class ManualNodeScheduler : public ManualScheduler
{
    const std::shared_ptr<execution::SerialQueue> m_cleanup =
        std::make_shared<execution::SerialQueue>(executor().makeUtilityStrand());
    UiServices m_diagnostics{{
        post(), [queue = m_cleanup](auto dispose) { return queue->post(std::move(dispose)); },
        {}, std::make_shared<execution::SerialQueue>(executor().makeUtilityStrand()),
    }};

public:
    using ManualScheduler::ManualScheduler;

    NodeModel::Services services()
    {
        NodeModel::Services ports;
        ports.post = post();
        ports.status_executor = &executor();
        ports.diagnostics = &m_diagnostics;
        ports.network_cleanup = m_diagnostics.valueCleanup();
        ports.schedule = [](auto, auto, auto) {};
        ports.cancel = [](auto) {};
        return ports;
    }
};

#endif // BITCOIN_QML_TEST_MOCKS_MANUALNODESERVICES_H
