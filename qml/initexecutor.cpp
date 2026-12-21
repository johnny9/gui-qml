// Copyright (c) 2014-2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#include <qml/initexecutor.h>
#ifdef ENABLE_TEST_AUTOMATION
#include <common/args.h>
#endif
#include <interfaces/handler.h>
#include <node/interface_ui.h>
#include <util/exception.h>

#include <QPointer>

#include <cstring>
#include <optional>
#include <stdexcept>
#include <utility>

namespace {
QString PrepareRunawayException(std::exception_ptr error, const std::shared_ptr<std::atomic_bool>& loss) noexcept
{
    QString message;
    try {
        try {
            std::rethrow_exception(error);
        } catch (const std::exception& e) {
            PrintExceptionContinue(&e, "Runaway exception");
            const auto* text = e.what();
            const auto size = std::strlen(text);
            constexpr size_t MAX_BYTES{4 * 1024 * 1024};
            if (size > MAX_BYTES) {
                if (loss) *loss = true;
                message = QString::fromUtf8(text, 16384) + QStringLiteral(" ")
                    + QObject::tr("[complete fatal diagnostic exceeds available capacity; check the node log]");
            } else {
                message = QString::fromUtf8(text, static_cast<qsizetype>(size));
            }
        } catch (...) {
            PrintExceptionContinue(nullptr, "Runaway exception");
            message = QObject::tr("Unknown exception");
        }
    } catch (...) {
        if (loss) *loss = true;
        message = QObject::tr("The fatal error diagnostic could not be prepared.");
    }
    return message;
}
} // namespace

struct QmlInitExecutor::State {
    interfaces::Node& node;
    std::shared_ptr<execution::WorkerQueue> node_queue;
    std::shared_ptr<execution::WorkerQueue> priority_queue;
    SubscriptionFactory subscribe;
    std::unique_ptr<interfaces::Handler> subscription;
    std::shared_ptr<std::atomic_bool> diagnostic_loss;
    StartupOutcomePort outcome;
    ShutdownOutcomePort shutdown_outcome;
    std::shared_ptr<std::atomic_bool> lifecycle_failed;
    std::shared_ptr<std::atomic_bool> closed;
    guithread::Post post;
    std::atomic_bool init_threw{false};
    std::atomic_bool interrupted{false};
    std::atomic_bool shutdown_requested{false};
    std::atomic_bool shutdown_dispatched{false};

    void record(StartupOutcome value) noexcept
    {
        try {
            if (outcome) outcome(value);
        } catch (...) {
            if (diagnostic_loss) *diagnostic_loss = true;
        }
    }

    void recordExit(int status) noexcept
    {
        try {
            if (shutdown_outcome) shutdown_outcome(status);
        } catch (...) {
            if (diagnostic_loss) *diagnostic_loss = true;
        }
    }

    void closeSubscription()
    {
        subscription.reset();
        subscribe = {};
    }

    static bool postShutdown(const std::shared_ptr<State>& state, const QPointer<QmlInitExecutor>& observer)
    {
        if (state->shutdown_dispatched.exchange(true)) return true;
        return state->node_queue->post([state, observer] {
            std::optional<QString> runaway_msg;
            try {
                if (state->init_threw.load()) {
                    state->closeSubscription();
                    return;
                }
#ifdef ENABLE_TEST_AUTOMATION
                if (gArgs.IsArgSet("-test-automation")
                    && gArgs.GetArg("-test-fatal-exception", "") == "shutdown") {
                    throw std::runtime_error("Test fatal exception before shutdown");
                }
#endif
                state->closeSubscription();
                state->node.appShutdown();
                const int status = state->node.getExitStatus();
                state->recordExit(status);
                state->post([observer] { if (observer) observer->onShutdownComplete(); });
            } catch (...) {
                state->lifecycle_failed->store(true);
                state->closed->store(true);
                runaway_msg = PrepareRunawayException(std::current_exception(), state->diagnostic_loss);
            }
            if (runaway_msg) {
                state->post([observer, msg = std::move(*runaway_msg)] {
                    if (observer) observer->handleRunawayException(msg);
                });
            }
        });
    }
};

QmlInitExecutor::QmlInitExecutor(interfaces::Node& node, execution::Executor& executor,
                                 SubscriptionFactory subscribe,
                                 std::shared_ptr<std::atomic_bool> diagnostic_loss,
                                 StartupOutcomePort outcome,
                                 ShutdownOutcomePort shutdown_outcome,
                                 std::shared_ptr<std::atomic_bool> lifecycle_failed,
                                 guithread::Post post)
    : QmlInitExecutor(node,
                      std::make_shared<execution::WorkerQueue>(executor.makeQueue(execution::WorkerKind::Node)),
                      std::make_shared<execution::WorkerQueue>(executor.makeQueue(execution::WorkerKind::Priority)),
                      std::move(subscribe), std::move(diagnostic_loss), std::move(outcome),
                      std::move(shutdown_outcome), std::move(lifecycle_failed), std::move(post))
{
}

QmlInitExecutor::QmlInitExecutor(interfaces::Node& node,
                                 std::shared_ptr<execution::WorkerQueue> node_queue,
                                 std::shared_ptr<execution::WorkerQueue> priority_queue,
                                 SubscriptionFactory subscribe,
                                 std::shared_ptr<std::atomic_bool> diagnostic_loss,
                                 StartupOutcomePort outcome,
                                 ShutdownOutcomePort shutdown_outcome,
                                 std::shared_ptr<std::atomic_bool> lifecycle_failed,
                                 guithread::Post post)
{
    if (!node_queue || !priority_queue) {
        throw std::invalid_argument{"Missing node lifecycle worker queues"};
    }
    m_state = std::shared_ptr<State>(new State{
        node,
        std::move(node_queue),
        std::move(priority_queue),
        std::move(subscribe),
        {},
        std::move(diagnostic_loss),
        std::move(outcome),
        std::move(shutdown_outcome),
        lifecycle_failed ? std::move(lifecycle_failed) : std::make_shared<std::atomic_bool>(false),
        m_closed,
        guithread::ReliablePost(post ? std::move(post) : guithread::QueuedPost()),
    });
}

QmlInitExecutor::~QmlInitExecutor()
{
    m_closed_requested = true;
    m_closed->store(true);
    if (auto state = std::exchange(m_state, {})) {
        state->node_queue->post([state] { state->closeSubscription(); });
        state->node_queue->close();
        state->priority_queue->close();
    }
}

void QmlInitExecutor::close()
{
    m_closed_requested = true;
    m_closed->store(true);
    publishAcceptingRequests();
}

void QmlInitExecutor::setPhase(nodelifecycle::Phase phase)
{
    if (m_phase == phase) return;
    m_phase = phase;
    Q_EMIT phaseChanged();
}

void QmlInitExecutor::publishAcceptingRequests()
{
    const bool open = acceptingRequests();
    if (m_accepting_snapshot == open) return;
    m_accepting_snapshot = open;
    Q_EMIT acceptingRequestsChanged();
}

void QmlInitExecutor::initialize()
{
    if (m_initialize_requested || !acceptingRequests() || !m_state) return;
    m_initialize_requested = true;
    const QPointer<QmlInitExecutor> observer{this};
    setPhase(nodelifecycle::Phase::Initializing);
    if (!observer || !m_state) return;

    const auto state = m_state;
    const bool accepted = state->node_queue->post([state, observer] {
        std::optional<QString> runaway_msg;
        try {
            InitializationOutcome result;
            if (state->closed->load()) {
                result.cancelled = true;
                state->record(StartupOutcome::Cancelled);
                state->post([observer, result] { if (observer) observer->onInitialized(result); });
                return;
            }
            const auto error_seen = std::make_shared<std::atomic_bool>(false);
            auto error_handler = state->node.handleMessageBox([error_seen](const bilingual_str&, unsigned int style) {
                if (style & CClientUIInterface::ICON_ERROR) *error_seen = true;
            });
            if (!error_handler && state->diagnostic_loss) *state->diagnostic_loss = true;
            result.attempted = true;
            result.success = state->node.appInitMain(&result.tip);
#ifdef ENABLE_TEST_AUTOMATION
            if (result.success && gArgs.IsArgSet("-test-automation")
                && gArgs.GetArg("-test-fatal-exception", "") == "initialize") {
                throw std::runtime_error("Test fatal exception after initialization");
            }
#endif
            if (result.success && state->subscribe && !state->closed->load() && !state->node.shutdownRequested()) {
                auto subscribe_once = std::exchange(state->subscribe, {});
                state->subscription = subscribe_once();
            }
            result.initial_block_download = result.success && state->node.isInitialBlockDownload();
            result.shutdown_requested = state->node.shutdownRequested();
            result.cancelled = (result.shutdown_requested || state->closed->load()) && !(error_seen->load() && !result.success);
            if (!result.success && !result.cancelled) {
                state->lifecycle_failed->store(true);
                state->closed->store(true);
            }
            state->record(result.cancelled ? StartupOutcome::Cancelled
                                           : result.success ? StartupOutcome::Ready : StartupOutcome::Failed);
            state->post([observer, result] { if (observer) observer->onInitialized(result); });
        } catch (...) {
            state->init_threw.store(true);
            state->closeSubscription();
            state->lifecycle_failed->store(true);
            state->closed->store(true);
            state->record(StartupOutcome::Uncertain);
            runaway_msg = PrepareRunawayException(std::current_exception(), state->diagnostic_loss);
        }
        if (runaway_msg) {
            state->post([observer, msg = std::move(*runaway_msg)] {
                if (observer) observer->handleRunawayException(msg);
            });
        }
    });
    if (!accepted) diagnosticTransportFailed();
}

void QmlInitExecutor::interrupt()
{
    if (m_interrupt_requested || m_shutdown_requested || m_runaway_exception) return;
    m_interrupt_requested = true;
    const QPointer<QmlInitExecutor> observer{this};
    close();
    if (!observer) return;
    setPhase(nodelifecycle::Phase::Stopping);
    if (!observer) return;
    dispatchInterrupt();
}

void QmlInitExecutor::shutdown()
{
    if (m_shutdown_requested || m_runaway_exception) return;
    m_shutdown_requested = true;
    const QPointer<QmlInitExecutor> observer{this};
    close();
    if (!observer) return;
    if (m_state) m_state->shutdown_requested.store(true);
    if (!m_interrupt_requested) {
        m_interrupt_requested = true;
        setPhase(nodelifecycle::Phase::Stopping);
        if (!observer) return;
        dispatchInterrupt();
        return;
    }
    if (m_interrupted || (m_state && m_state->interrupted.load())) dispatchShutdown();
}

void QmlInitExecutor::dispatchInterrupt()
{
    if (!m_state) {
        diagnosticTransportFailed();
        return;
    }
    const QPointer<QmlInitExecutor> observer{this};
    const auto state = m_state;
    const bool accepted = state->priority_queue->post([state, observer] {
        std::optional<QString> runaway_msg;
        try {
            state->node.startShutdown();
#ifdef ENABLE_TEST_AUTOMATION
            if (gArgs.IsArgSet("-test-automation")
                && gArgs.GetArg("-test-fatal-exception", "") == "interrupt") {
                throw std::runtime_error("Test fatal exception during interruption");
            }
#endif
            state->interrupted.store(true);
            state->post([observer] { if (observer) observer->onInterrupted(); });
            if (state->shutdown_requested.load()) {
                if (!State::postShutdown(state, observer)) {
                    state->lifecycle_failed->store(true);
                    state->closed->store(true);
                    const QString msg = QObject::tr("The node action could not start.");
                    state->post([observer, msg] { if (observer) observer->handleRunawayException(msg); });
                }
            }
        } catch (...) {
            state->lifecycle_failed->store(true);
            state->closed->store(true);
            runaway_msg = PrepareRunawayException(std::current_exception(), state->diagnostic_loss);
        }
        if (runaway_msg) {
            state->post([observer, msg = std::move(*runaway_msg)] {
                if (observer) observer->handleRunawayException(msg);
            });
        }
    });
    if (!accepted) diagnosticTransportFailed();
}

void QmlInitExecutor::dispatchShutdown()
{
    if (m_shutdown_dispatched || m_runaway_exception) return;
    if (!m_state) {
        diagnosticTransportFailed();
        return;
    }
    m_shutdown_dispatched = true;
    const QPointer<QmlInitExecutor> observer{this};
    if (!State::postShutdown(m_state, observer)) diagnosticTransportFailed();
}

void QmlInitExecutor::onInitialized(InitializationOutcome result)
{
    if (m_runaway_exception) return;
    const QPointer<QmlInitExecutor> observer{this};
    m_initialization = result;
    const bool stopping_before = m_closed_requested || m_interrupt_requested || m_shutdown_requested;
    if (!stopping_before) {
        if (result.cancelled) {
            m_closed->store(true);
            setPhase(nodelifecycle::Phase::Stopping);
        } else if (result.success) {
            setPhase(nodelifecycle::Phase::Ready);
        } else {
            m_closed->store(true);
            setPhase(nodelifecycle::Phase::StartupFailed);
        }
        if (!observer) return;
        publishAcceptingRequests();
        if (!observer) return;
    }
    const bool stopping = !acceptingRequests() || m_phase != nodelifecycle::Phase::Ready;
    Q_EMIT initializeResult(result.success && !stopping, result.tip, result.initial_block_download,
                            result.shutdown_requested || stopping);
}

void QmlInitExecutor::onInterrupted()
{
    if (m_runaway_exception || m_interrupted) return;
    m_interrupted = true;
    const QPointer<QmlInitExecutor> observer{this};
    setPhase(nodelifecycle::Phase::Draining);
    if (!observer) return;
    Q_EMIT interruptResult();
    if (!observer) return;
    if (m_shutdown_requested) dispatchShutdown();
}

void QmlInitExecutor::onShutdownComplete()
{
    if (m_runaway_exception || m_shutdown_result_emitted) return;
    m_shutdown_result_emitted = true;
    const QPointer<QmlInitExecutor> observer{this};
    m_closed->store(true);
    if (auto state = std::exchange(m_state, {})) {
        state->node_queue->close();
        state->priority_queue->close();
    }
    setPhase(nodelifecycle::Phase::Stopped);
    if (!observer) return;
    publishAcceptingRequests();
    if (observer) Q_EMIT shutdownResult();
}

void QmlInitExecutor::handleRunawayException(const QString& message)
{
    if (m_runaway_exception) return;
    m_runaway_exception = true;
    m_closed->store(true);
    if (auto state = std::exchange(m_state, {})) {
        state->node_queue->post([state] { state->closeSubscription(); });
        state->node_queue->close();
        state->priority_queue->close();
    }
    const QPointer<QmlInitExecutor> observer{this};
    setPhase(nodelifecycle::Phase::Fatal);
    if (!observer) return;
    publishAcceptingRequests();
    if (observer) Q_EMIT runawayException(message);
}

void QmlInitExecutor::diagnosticTransportFailed()
{
    if (m_state) m_state->lifecycle_failed->store(true);
    handleRunawayException(tr("The node action could not start."));
}
