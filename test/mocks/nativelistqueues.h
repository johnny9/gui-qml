// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_TEST_MOCKS_NATIVELISTQUEUES_H
#define BITCOIN_QML_TEST_MOCKS_NATIVELISTQUEUES_H

#include <qml/executor.h>
#include <qml/nativelistmodel.h>
#include <qml/offguideleter.h>

inline NativeListModel::Queues NativeListQueues(execution::Executor& executor)
{
    auto core = std::make_shared<execution::SerialQueue>(executor.makeQueue(execution::Queue::Core));
    auto utility = std::make_shared<execution::SerialQueue>(executor.makeQueue(execution::Queue::Utility));
    auto deleter = std::make_shared<execution::OffGuiDeleter>(
        std::make_shared<execution::SerialQueue>(executor.makeQueue(execution::Queue::Utility)));
    return {core, utility, deleter->reserve()};
}

#endif // BITCOIN_QML_TEST_MOCKS_NATIVELISTQUEUES_H
