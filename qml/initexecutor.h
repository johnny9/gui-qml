// Copyright (c) 2014-2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#ifndef BITCOIN_QML_INITEXECUTOR_H
#define BITCOIN_QML_INITEXECUTOR_H

#include <interfaces/node.h>
#include <qml/executor.h>
#include <qml/guithread.h>
#include <qml/nodelifecycle.h>

#include <QObject>
#include <QString>

#include <atomic>
#include <functional>
#include <memory>
#include <optional>

namespace interfaces { class Handler; }

/** Runs Core node initialization, interruption, and shutdown on shared
 * Executor WorkerQueues (Node for init/shutdown, Priority for interrupt). */
class QmlInitExecutor : public QObject
{
    Q_OBJECT
    Q_PROPERTY(nodelifecycle::Phase phase READ phase NOTIFY phaseChanged)

public:
    struct InitializationOutcome {
        bool attempted{false}, success{false}, cancelled{false};
        bool initial_block_download{false}, shutdown_requested{false};
        interfaces::BlockAndHeaderTipInfo tip{};
    };

    enum class StartupOutcome { Ready, Failed, Cancelled, Uncertain };
    using StartupOutcomePort = std::function<void(StartupOutcome)>;
    using ShutdownOutcomePort = std::function<void(int)>;
    using SubscriptionFactory = std::function<std::unique_ptr<interfaces::Handler>()>;

    QmlInitExecutor(interfaces::Node& node, execution::Executor& executor,
                    SubscriptionFactory subscribe = {},
                    std::shared_ptr<std::atomic_bool> diagnostic_loss = {},
                    StartupOutcomePort outcome = {},
                    ShutdownOutcomePort shutdown_outcome = {},
                    std::shared_ptr<std::atomic_bool> lifecycle_failed = {},
                    guithread::Post post = {});

    QmlInitExecutor(interfaces::Node& node,
                    std::shared_ptr<execution::WorkerQueue> node_queue,
                    std::shared_ptr<execution::WorkerQueue> priority_queue,
                    SubscriptionFactory subscribe = {},
                    std::shared_ptr<std::atomic_bool> diagnostic_loss = {},
                    StartupOutcomePort outcome = {},
                    ShutdownOutcomePort shutdown_outcome = {},
                    std::shared_ptr<std::atomic_bool> lifecycle_failed = {},
                    guithread::Post post = {});

    ~QmlInitExecutor() override;

    nodelifecycle::Phase phase() const { return m_phase; }
    bool acceptingRequests() const { return !m_closed->load(); }
    std::shared_ptr<const std::atomic_bool> closedFlag() const { return m_closed; }
    const std::optional<InitializationOutcome>& initializationOutcome() const { return m_initialization; }
    bool initializationAttempted() const { return m_initialization && m_initialization->attempted; }
    bool initializationSucceeded() const { return m_initialization && m_initialization->success; }
    bool initializationCancelled() const { return m_initialization && m_initialization->cancelled; }

public Q_SLOTS:
    void close();
    void initialize();
    void interrupt();
    void shutdown();

Q_SIGNALS:
    void initializeResult(bool success, interfaces::BlockAndHeaderTipInfo tip_info,
                          bool initial_block_download, bool shutdown_requested);
    void interruptResult();
    void shutdownResult();
    void runawayException(const QString& message);
    void phaseChanged();
    void acceptingRequestsChanged();

private:
    struct State;

    void setPhase(nodelifecycle::Phase phase);
    void publishAcceptingRequests();
    void dispatchInterrupt();
    void dispatchShutdown();
    void onInitialized(InitializationOutcome result);
    void onInterrupted();
    void onShutdownComplete();
    void handleRunawayException(const QString& message);
    void diagnosticTransportFailed();

    std::shared_ptr<State> m_state;
    const std::shared_ptr<std::atomic_bool> m_closed{std::make_shared<std::atomic_bool>(false)};
    nodelifecycle::Phase m_phase{nodelifecycle::Phase::Constructed};
    std::optional<InitializationOutcome> m_initialization;
    bool m_initialize_requested{false};
    bool m_closed_requested{false};
    bool m_interrupt_requested{false};
    bool m_interrupted{false};
    bool m_shutdown_requested{false};
    bool m_shutdown_dispatched{false};
    bool m_shutdown_result_emitted{false};
    bool m_runaway_exception{false};
    bool m_accepting_snapshot{true};
};

#endif // BITCOIN_QML_INITEXECUTOR_H
