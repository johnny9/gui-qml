// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/wallethistoryrecoverycontroller.h>

#include <interfaces/handler.h>
#include <interfaces/node.h>
#include <interfaces/wallet.h>
#include <qml/backendexecutor.h>
#include <qml/models/walletunlock.h>
#include <qml/util.h>

#include <QMetaObject>
#include <QPointer>
#include <QScopeGuard>
#include <QThread>

#include <algorithm>
#include <atomic>
#include <exception>
#include <utility>

using wallet_history::Outcome;
using wallet_history::Phase;

namespace {
constexpr int RETRY_INTERVAL_MS{2000};
constexpr int COMPLETION_HIDE_MS{5000};

#ifdef BITCOIN_WALLET_HAS_HISTORY_RECOVERY_CONTROLLER
constexpr QLatin1StringView WALLET_RECOVERY_BRIDGE_NAME{"__walletRecoveryBridge"};

class WalletRecoveryBridge final : public QObject
{
public:
    WalletRecoveryBridge(std::weak_ptr<interfaces::Wallet> wallet_in, QObject* parent)
        : QObject(parent),
          wallet(std::move(wallet_in)),
          relock_on_finish(std::make_shared<std::atomic<bool>>(false))
    {
        setObjectName(WALLET_RECOVERY_BRIDGE_NAME);
    }

    std::weak_ptr<interfaces::Wallet> wallet;
    std::unique_ptr<interfaces::Handler> state_handler;
    std::shared_ptr<std::atomic<bool>> relock_on_finish;
    bool subscribed{false};
};

WalletRecoveryBridge* FindWalletBridge(QObject* owner)
{
    if (auto* child = owner->findChild<QObject*>(WALLET_RECOVERY_BRIDGE_NAME, Qt::FindDirectChildrenOnly)) {
        return static_cast<WalletRecoveryBridge*>(child);
    }
    return nullptr;
}

Phase MapPhase(interfaces::HistoryRecoveryPhase phase)
{
    switch (phase) {
    case interfaces::HistoryRecoveryPhase::Checking: return Phase::Checking;
    case interfaces::HistoryRecoveryPhase::WaitingForNode: return Phase::WaitingForNode;
    case interfaces::HistoryRecoveryPhase::WaitingForFilters: return Phase::WaitingForFilters;
    case interfaces::HistoryRecoveryPhase::WaitingForWallet: return Phase::WaitingForWallet;
    case interfaces::HistoryRecoveryPhase::Scanning: return Phase::Scanning;
    case interfaces::HistoryRecoveryPhase::Downloading: return Phase::Downloading;
    case interfaces::HistoryRecoveryPhase::Rescanning: return Phase::Rescanning;
    case interfaces::HistoryRecoveryPhase::Complete: return Phase::Complete;
    case interfaces::HistoryRecoveryPhase::Disabled: return Phase::Disabled;
    case interfaces::HistoryRecoveryPhase::Failed: return Phase::Failed;
    case interfaces::HistoryRecoveryPhase::Cancelled: return Phase::Cancelled;
    }
    return Phase::Failed;
}

wallet_history::Progress MapStateToProgress(const interfaces::HistoryRecoveryState& state)
{
    return wallet_history::Progress{
        .phase = MapPhase(state.phase),
        .current = state.current,
        .total = state.total,
        .scanned_blocks = state.scanned_blocks,
        .total_blocks = state.total_blocks,
        .matched_blocks = state.matched_blocks,
        .downloaded_blocks = state.downloaded_blocks,
        .rescanned_blocks = state.rescanned_blocks,
        .detail = state.error,
        .needs_unlock = state.needs_unlock,
    };
}

bool IsTerminalWalletState(const interfaces::HistoryRecoveryState& state)
{
    using WalletPhase = interfaces::HistoryRecoveryPhase;
    return !state.active &&
           (state.phase == WalletPhase::Complete ||
            state.phase == WalletPhase::Disabled ||
            state.phase == WalletPhase::Failed ||
            state.phase == WalletPhase::Cancelled);
}
#endif // BITCOIN_WALLET_HAS_HISTORY_RECOVERY_CONTROLLER
} // namespace

WalletHistoryRecoveryController::WalletHistoryRecoveryController(
    interfaces::Node* node, std::weak_ptr<interfaces::Wallet> wallet,
    const QString& wallet_name, QObject* parent)
    : WalletHistoryRecoveryController(
#ifdef BITCOIN_WALLET_HAS_HISTORY_RECOVERY_CONTROLLER
          Work{},
#else
          node && node->context() ? Work{[node, wallet, name = wallet_name.toStdString()](
              const std::shared_ptr<wallet_history::Control>& control, std::optional<SecureString> passphrase) {
              const auto handle = wallet.lock();
              if (!handle || control->cancelled.load()) return wallet_history::Result{Outcome::Cancelled, {}};
              bool relock{false};
              if (passphrase) {
                  const auto unlocked = TryUnlockWithPassphrase(*handle, *passphrase);
                  passphrase.reset();
                  if (unlocked == WalletUnlockResult::IncorrectPassphrase) {
                      control->update({Phase::WaitingForWallet, 0, 0, 0, 0, 0, 0, 0, {}, true});
                      return wallet_history::Result{Outcome::Failed, "The wallet password is incorrect."};
                  }
                  relock = unlocked == WalletUnlockResult::UnlockedNowRelockRequired;
              }
              WalletRelockGuard guard{*handle, [] {}, relock};
              control->wallet_unlocked = !handle->isLocked();
              return wallet_history::Recover(*node, *handle, name, control);
          }} : Work{},
#endif
          parent)
{
#ifdef BITCOIN_WALLET_HAS_HISTORY_RECOVERY_CONTROLLER
    (void)wallet_name;
    if (node && node->context()) {
        new WalletRecoveryBridge(std::move(wallet), this);
    }
#else
    m_node = (node && node->context()) ? node : nullptr;
#endif
}

WalletHistoryRecoveryController::WalletHistoryRecoveryController(Work work, QObject* parent)
    : QObject(parent), m_work(std::move(work))
{
    setObjectName(QStringLiteral("walletHistoryRecoveryController"));
    m_notification_bridge = std::shared_ptr<QObject>{new QObject, [](QObject* object) {
        if (QThread::currentThread() == object->thread()) delete object;
        else object->deleteLater();
    }};
    m_published = computePublished();
    m_retry_timer.setSingleShot(true);
    m_retry_timer.setInterval(RETRY_INTERVAL_MS);
    connect(&m_retry_timer, &QTimer::timeout, this, [this] { run(); });
    m_completion_timer.setSingleShot(true);
    m_completion_timer.setInterval(COMPLETION_HIDE_MS);
    connect(&m_completion_timer, &QTimer::timeout, this, [this] {
        m_hide_complete = true;
        publish();
    });
}

WalletHistoryRecoveryController::~WalletHistoryRecoveryController()
{
    shutdown();
}

void WalletHistoryRecoveryController::start()
{
#ifdef BITCOIN_WALLET_HAS_HISTORY_RECOVERY_CONTROLLER
    if (auto* bridge = FindWalletBridge(this)) {
        Q_ASSERT(QThread::currentThread() == thread());
        if (m_started || m_stopping) return;
        m_started = true;

        const auto handle = bridge->wallet.lock();
        if (!handle) {
            m_progress.phase = Phase::Disabled;
            publish();
            return;
        }

        const QPointer<WalletHistoryRecoveryController> self{this};
        const auto notif_bridge = m_notification_bridge;
        const auto relock_flag = bridge->relock_on_finish;
        const auto weak_wallet = bridge->wallet;

        auto apply_wallet_state = [this, relock_flag, weak_wallet](const interfaces::HistoryRecoveryState& state) {
            if (m_stopping) return;
            if (m_cancelled && state.phase != interfaces::HistoryRecoveryPhase::Cancelled && state.active) {
                return;
            }
            const bool was_running{m_running};
            const Phase prev_phase{m_progress.phase};
            m_progress = MapStateToProgress(state);
            m_running = state.active;
            m_error = QString::fromStdString(state.error);
            if (m_progress.phase == Phase::Complete && prev_phase != Phase::Complete) {
                m_hide_complete = false;
                m_completion_timer.start();
            } else if (m_progress.phase != Phase::Complete) {
                m_hide_complete = false;
                m_completion_timer.stop();
            }
            if (IsTerminalWalletState(state) && relock_flag->exchange(false, std::memory_order_acq_rel)) {
                if (const auto w = weak_wallet.lock()) {
                    w->lock();
                }
            }
            const bool became_finished{
                (was_running && !m_running) ||
                (prev_phase != m_progress.phase && IsTerminalWalletState(state))};
            const QPointer<WalletHistoryRecoveryController> guard{this};
            publish();
            if (guard && became_finished) Q_EMIT finished();
        };

        bridge->state_handler = handle->handleHistoryRecoveryChanged(
            [self, notif_bridge, relock_flag, weak_wallet, apply_wallet_state](const interfaces::HistoryRecoveryState& state) {
                // Relock before notifying QML so Complete is never observed while unlocked.
                if (IsTerminalWalletState(state) && relock_flag->exchange(false, std::memory_order_acq_rel)) {
                    if (const auto w = weak_wallet.lock()) {
                        w->lock();
                    }
                }
                QMetaObject::invokeMethod(notif_bridge.get(), [self, state, apply_wallet_state] {
                    if (self) apply_wallet_state(state);
                }, Qt::QueuedConnection);
            });
        bridge->subscribed = true;

        const auto current{handle->getHistoryRecoveryState()};
        if (current.started) {
            apply_wallet_state(current);
        } else {
            m_progress = {};
            m_progress.phase = Phase::Checking;
            m_running = true;
            publish();
            handle->startHistoryRecovery();
        }
        return;
    }
#endif // BITCOIN_WALLET_HAS_HISTORY_RECOVERY_CONTROLLER

    if (m_started || m_stopping || !m_work) return;
    m_started = true;
    if (m_node && !m_block_tip_handler) {
        m_block_tip_handler = std::make_shared<std::unique_ptr<interfaces::Handler>>();
        const QPointer<WalletHistoryRecoveryController> self{this};
        const auto bridge = m_notification_bridge;
        auto tip_pending = std::make_shared<std::atomic<bool>>(false);
        *m_block_tip_handler = m_node->handleNotifyBlockTip(
            [self, bridge, tip_pending](SynchronizationState, interfaces::BlockTip, double) {
                if (!tip_pending->exchange(true, std::memory_order_acq_rel)) {
                    QMetaObject::invokeMethod(bridge.get(), [self, tip_pending] {
                        tip_pending->store(false, std::memory_order_release);
                        if (self) self->onNodeBlockTipChanged();
                    }, Qt::QueuedConnection);
                }
            });
    }
    run();
}

void WalletHistoryRecoveryController::onNodeBlockTipChanged()
{
    if (m_stopping || m_cancelled) return;
    if (m_running) {
        if (m_control) m_control->notify();
        return;
    }
    const State current{state()};
    if (current == State::WaitingForNode || current == State::WaitingForFilters) {
        if (m_tip_wakeup_pending) return;
        m_tip_wakeup_pending = true;
        m_retry_timer.stop();
        const QPointer<WalletHistoryRecoveryController> self{this};
        QMetaObject::invokeMethod(this, [self] {
            if (!self) return;
            self->m_tip_wakeup_pending = false;
            if (!self->m_stopping && !self->m_cancelled && !self->m_running) {
                self->run();
            }
        }, Qt::QueuedConnection);
    }
}

void WalletHistoryRecoveryController::run(std::optional<SecureString> passphrase)
{
    Q_ASSERT(QThread::currentThread() == thread());
    if (m_running || m_stopping || m_cancelled || !m_work) return;
    if (!m_executor) {
        m_executor = std::make_unique<BackendExecutor>();
        m_executor->setObjectName(QStringLiteral("wallet-history-recovery"));
        m_drained = false;
        connect(m_executor.get(), &BackendExecutor::drained, this, [this] {
            m_running = false;
            m_drained = true;
            const QPointer<WalletHistoryRecoveryController> guard{this};
            publish();
            if (guard) Q_EMIT drained();
        });
    }

    auto control = std::make_shared<wallet_history::Control>();
    auto pending = std::make_shared<std::atomic<bool>>(false);
    const QPointer<WalletHistoryRecoveryController> self{this};
    const auto bridge = m_notification_bridge;
    const std::weak_ptr<wallet_history::Control> weak_control{control};
    control->setOnProgress([self, bridge, weak_control, pending]() {
        if (!pending->exchange(true, std::memory_order_acq_rel)) {
            QMetaObject::invokeMethod(bridge.get(), [self, weak_control, pending] {
                pending->store(false, std::memory_order_release);
                if (self) {
                    if (const auto locked = weak_control.lock()) {
                        self->applyProgress(locked);
                    }
                }
            }, Qt::QueuedConnection);
        }
    });

    m_control = std::move(control);
    m_running = true;
    m_error.clear();
    m_hide_complete = false;
    m_completion_timer.stop();
    if (m_progress.phase == Phase::Failed || m_progress.phase == Phase::Cancelled) m_progress = {};

    const auto completion = std::make_shared<std::promise<void>>();
    m_completion = completion->get_future().share();
    const QPointer<WalletHistoryRecoveryController> guard{this};
    publish();
    if (!guard || m_stopping || m_cancelled) {
        m_running = false;
        if (m_control) m_control->cancel();
        completion->set_value();
        if (guard) publish();
        return;
    }

    const bool submitted = m_executor->submit(this, [work = m_work, control = m_control, completion, passphrase = std::move(passphrase)]() mutable {
        const auto finished = qScopeGuard([&] { completion->set_value(); });
        return work(control, std::move(passphrase));
    }, [this, control = m_control](wallet_history::Result result) {
        if (control != m_control) return;
        complete(std::move(result));
    }, [this, control = m_control](std::exception_ptr exception) {
        if (control != m_control) return;
        QString error{tr("Wallet history recovery failed.")};
        try {
            std::rethrow_exception(exception);
        } catch (const std::exception& e) {
            error = QString::fromUtf8(e.what());
        } catch (...) {
        }
        complete({Outcome::Failed, error.toStdString()});
    });
    if (!submitted) {
        m_running = false;
        completion->set_value();
        if (!m_stopping) {
            m_progress.phase = Phase::Failed;
            m_error = tr("Wallet history recovery could not start.");
            publish();
        }
    }
}

void WalletHistoryRecoveryController::applyProgress(const std::shared_ptr<wallet_history::Control>& control)
{
    if (m_stopping || m_cancelled || !m_running || control != m_control) return;
    m_progress = control->snapshot();
    publish();
}

void WalletHistoryRecoveryController::complete(wallet_history::Result result)
{
    if (m_stopping) return;
    if (m_control) {
        m_control->setOnProgress({});
        m_progress = m_control->snapshot();
    }
    m_running = false;
    if (m_cancelled || result.outcome == Outcome::Cancelled) {
        m_progress.phase = Phase::Cancelled;
    } else {
        switch (result.outcome) {
        case Outcome::Complete:
            m_progress.phase = Phase::Complete;
            m_progress.current = 1;
            m_progress.total = 1;
            m_progress.needs_unlock = false;
            m_completion_timer.start();
            break;
        case Outcome::Disabled:
            m_progress.phase = Phase::Disabled;
            break;
        case Outcome::Retry:
            m_retry_timer.start();
            break;
        case Outcome::Failed:
            m_progress.phase = Phase::Failed;
            m_error = QString::fromStdString(result.error);
            break;
        case Outcome::Cancelled:
            break;
        }
    }
    const QPointer<WalletHistoryRecoveryController> guard{this};
    publish();
    if (guard) Q_EMIT finished();
}

void WalletHistoryRecoveryController::cancel()
{
    if (m_stopping || !incomplete()) return;
    m_cancelled = true;
    m_retry_timer.stop();
#ifdef BITCOIN_WALLET_HAS_HISTORY_RECOVERY_CONTROLLER
    if (auto* bridge = FindWalletBridge(this)) {
        if (const auto handle = bridge->wallet.lock()) {
            handle->cancelHistoryRecovery();
            if (!m_running && bridge->relock_on_finish->exchange(false, std::memory_order_acq_rel)) {
                handle->lock();
            }
        }
        m_progress.phase = Phase::Cancelled;
        m_error.clear();
        publish();
        return;
    }
#endif
    if (m_control) m_control->cancel();
    m_progress.phase = Phase::Cancelled;
    m_error.clear();
    publish();
}

void WalletHistoryRecoveryController::retry()
{
    if (m_stopping || m_running) return;
#ifdef BITCOIN_WALLET_HAS_HISTORY_RECOVERY_CONTROLLER
    if (auto* bridge = FindWalletBridge(this)) {
        if (!bridge->subscribed) {
            m_cancelled = false;
            start();
            return;
        }
        m_started = true;
        m_cancelled = false;
        m_error.clear();
        m_hide_complete = false;
        m_completion_timer.stop();
        if (const auto handle = bridge->wallet.lock()) {
            handle->retryHistoryRecovery();
        }
        return;
    }
#endif
    m_started = true;
    m_cancelled = false;
    m_retry_timer.stop();
    run();
}

void WalletHistoryRecoveryController::unlockAndRetry(const QString& passphrase)
{
    if (m_stopping || m_running || !needsUnlock()) return;
#ifdef BITCOIN_WALLET_HAS_HISTORY_RECOVERY_CONTROLLER
    if (auto* bridge = FindWalletBridge(this)) {
        m_cancelled = false;
        m_error.clear();
        if (!m_executor) {
            m_executor = std::make_unique<BackendExecutor>();
            m_executor->setObjectName(QStringLiteral("wallet-history-unlock"));
            m_drained = false;
            connect(m_executor.get(), &BackendExecutor::drained, this, [this] {
                m_running = false;
                m_drained = true;
                const QPointer<WalletHistoryRecoveryController> guard{this};
                publish();
                if (guard) Q_EMIT drained();
            });
        }

        const auto completion = std::make_shared<std::promise<void>>();
        m_completion = completion->get_future().share();
        SecureString secure_pass = QmlUtil::SecureStringFromQString(passphrase);
        const auto weak_wallet = bridge->wallet;
        const auto relock_flag = bridge->relock_on_finish;
        const bool submitted = m_executor->submit(this, [weak_wallet, relock_flag, completion, secure_pass = std::move(secure_pass)]() mutable -> bool {
            const auto finished = qScopeGuard([&] { completion->set_value(); });
            const auto handle = weak_wallet.lock();
            if (!handle) return false;
            const bool was_locked{handle->isLocked()};
            if (was_locked) {
                relock_flag->store(true, std::memory_order_release);
            }
            const auto unlocked = TryUnlockWithPassphrase(*handle, secure_pass);
            if (unlocked == WalletUnlockResult::IncorrectPassphrase) {
                if (was_locked) relock_flag->store(false, std::memory_order_release);
                return false;
            }
            if (unlocked != WalletUnlockResult::UnlockedNowRelockRequired) {
                relock_flag->store(false, std::memory_order_release);
            }
            handle->retryHistoryRecovery();
            return true;
        }, [this](bool unlocked) {
            if (m_stopping || unlocked) return;
            m_progress.phase = Phase::Failed;
            m_progress.needs_unlock = true;
            m_error = tr("The wallet password is incorrect.");
            const QPointer<WalletHistoryRecoveryController> guard{this};
            publish();
            if (guard) Q_EMIT finished();
        }, [this](std::exception_ptr) {
            if (m_stopping) return;
            m_progress.phase = Phase::Failed;
            m_progress.needs_unlock = true;
            m_error = tr("Wallet unlock failed.");
            const QPointer<WalletHistoryRecoveryController> guard{this};
            publish();
            if (guard) Q_EMIT finished();
        });
        if (!submitted) {
            completion->set_value();
        }
        return;
    }
#endif
    m_cancelled = false;
    m_retry_timer.stop();
    run(QmlUtil::SecureStringFromQString(passphrase));
}

void WalletHistoryRecoveryController::shutdown()
{
    if (m_stopping) return;
    m_stopping = true;
    m_retry_timer.stop();
    m_completion_timer.stop();
#ifdef BITCOIN_WALLET_HAS_HISTORY_RECOVERY_CONTROLLER
    if (auto* bridge = FindWalletBridge(this)) {
        if (bridge->state_handler) {
            bridge->state_handler->disconnect();
            bridge->state_handler.reset();
        }
        if (const auto handle = bridge->wallet.lock()) {
            if (m_running) {
                handle->cancelHistoryRecovery();
            }
            if (bridge->relock_on_finish->exchange(false, std::memory_order_acq_rel)) {
                handle->lock();
            }
        }
        if (m_executor) {
            m_executor->shutdown();
        } else {
            m_running = false;
            m_drained = true;
            const QPointer<WalletHistoryRecoveryController> guard{this};
            publish();
            if (guard) Q_EMIT drained();
        }
        return;
    }
#endif
    if (m_control) {
        m_control->setOnProgress({});
        m_control->cancel();
    }
    if (m_block_tip_handler) {
        auto handler_holder = std::move(m_block_tip_handler);
        if (m_executor) {
            m_executor->submit(this, [handler_holder = std::move(handler_holder)]() mutable {
                if (handler_holder && *handler_holder) {
                    (*handler_holder)->disconnect();
                    handler_holder->reset();
                }
            }, [] {});
        } else if (*handler_holder) {
            (*handler_holder)->disconnect();
            handler_holder->reset();
        }
    }
    if (m_executor) m_executor->shutdown();
}

WalletHistoryRecoveryController::State WalletHistoryRecoveryController::state() const
{
    if (!m_started) return State::Disabled;
    switch (m_progress.phase) {
    case Phase::Checking: return State::Checking;
    case Phase::WaitingForNode: return State::WaitingForNode;
    case Phase::WaitingForFilters: return State::WaitingForFilters;
    case Phase::WaitingForWallet: return State::WaitingForWallet;
    case Phase::Scanning: return State::Scanning;
    case Phase::Downloading: return State::Downloading;
    case Phase::Rescanning: return State::Rescanning;
    case Phase::Complete: return State::Complete;
    case Phase::Disabled: return State::Disabled;
    case Phase::Failed: return State::Error;
    case Phase::Cancelled: return State::Cancelled;
    }
    return State::Disabled;
}

QString WalletHistoryRecoveryController::stateName() const
{
    switch (state()) {
    case State::Checking: return QStringLiteral("checking");
    case State::WaitingForNode: return QStringLiteral("waiting-node");
    case State::WaitingForFilters: return QStringLiteral("waiting-filters");
    case State::WaitingForWallet: return QStringLiteral("waiting-wallet");
    case State::Scanning: return QStringLiteral("scanning");
    case State::Downloading: return QStringLiteral("downloading");
    case State::Rescanning: return QStringLiteral("rescanning");
    case State::Complete: return QStringLiteral("complete");
    case State::Disabled: return QStringLiteral("disabled");
    case State::Error: return QStringLiteral("error");
    case State::Cancelled: return QStringLiteral("cancelled");
    }
    return {};
}

bool WalletHistoryRecoveryController::enabled() const
{
    const State current{state()};
    return m_started && current != State::Disabled && current != State::Checking;
}

bool WalletHistoryRecoveryController::incomplete() const
{
    const State current{state()};
    return m_started && current != State::Disabled && current != State::Complete;
}

bool WalletHistoryRecoveryController::visible() const
{
    return m_started && state() != State::Disabled && !m_hide_complete;
}

bool WalletHistoryRecoveryController::indeterminate() const
{
    return m_progress.total <= 0 && state() != State::Complete;
}

bool WalletHistoryRecoveryController::canUnlock() const
{
    return needsUnlock() && incomplete() && state() != State::Cancelled;
}

bool WalletHistoryRecoveryController::canRetry() const
{
    const State current{state()};
    return (current == State::Error || current == State::Cancelled) && !canUnlock();
}

bool WalletHistoryRecoveryController::canCancel() const
{
    const State current{state()};
    const bool retry_state{current == State::Error || current == State::Cancelled};
    return incomplete() && (!retry_state || canUnlock());
}

double WalletHistoryRecoveryController::progress() const
{
    if (state() == State::Complete) return 1.0;
    return m_progress.total > 0 ? std::clamp(double(m_progress.current) / m_progress.total, 0.0, 1.0) : 0.0;
}

QString WalletHistoryRecoveryController::statusText() const
{
    switch (state()) {
    case State::Checking: return tr("Checking wallet history…");
    case State::WaitingForNode: return tr("Waiting for the node to finish syncing…");
    case State::WaitingForFilters: return tr("Waiting for the block filter index…");
    case State::WaitingForWallet:
        return needsUnlock() ? tr("Unlock the wallet to recover its history.") : tr("Waiting for the wallet…");
    case State::Scanning: return tr("Searching wallet history: %1 of %2 blocks").arg(m_progress.current).arg(m_progress.total);
    case State::Downloading: return tr("Downloading wallet history: %1 of %2 blocks").arg(m_progress.current).arg(m_progress.total);
    case State::Rescanning: return tr("Recovering wallet transactions: %1 of %2 blocks").arg(m_progress.current).arg(m_progress.total);
    case State::Complete: return tr("Wallet history recovered");
    case State::Error: return tr("Wallet history is incomplete");
    case State::Cancelled: return m_running ? tr("Stopping wallet history recovery…") : tr("Wallet history recovery paused");
    case State::Disabled: return {};
    }
    return {};
}

WalletHistoryRecoveryController::PublishedState WalletHistoryRecoveryController::computePublished() const
{
    return {
        .state = state(),
        .enabled = enabled(),
        .active = active(),
        .incomplete = incomplete(),
        .visible = visible(),
        .indeterminate = indeterminate(),
        .needs_unlock = needsUnlock(),
        .can_cancel = canCancel(),
        .can_retry = canRetry(),
        .can_unlock = canUnlock(),
        .progress = progress(),
        .scanned_blocks = scannedBlocks(),
        .total_blocks = totalBlocks(),
        .matched_blocks = matchedBlocks(),
        .downloaded_blocks = downloadedBlocks(),
        .rescanned_blocks = rescannedBlocks(),
        .status_text = statusText(),
        .error_text = errorText(),
    };
}

void WalletHistoryRecoveryController::publish()
{
    const PublishedState prev{m_published};
    const PublishedState next{computePublished()};
    m_published = next;

    const QPointer<WalletHistoryRecoveryController> guard{this};
    if (prev.state != next.state || prev.enabled != next.enabled) {
        Q_EMIT stateChanged();
        if (!guard) return;
    }
    if (prev.active != next.active) {
        Q_EMIT activeChanged();
        if (!guard) return;
    }
    if (prev.incomplete != next.incomplete) {
        Q_EMIT incompleteChanged();
        if (!guard) return;
    }
    if (prev.visible != next.visible) {
        Q_EMIT visibleChanged();
        if (!guard) return;
    }
    if (prev.needs_unlock != next.needs_unlock) {
        Q_EMIT needsUnlockChanged();
        if (!guard) return;
    }
    if (prev.can_cancel != next.can_cancel || prev.can_retry != next.can_retry || prev.can_unlock != next.can_unlock) {
        Q_EMIT actionsChanged();
        if (!guard) return;
    }
    if (prev.progress != next.progress || prev.indeterminate != next.indeterminate ||
        prev.scanned_blocks != next.scanned_blocks || prev.total_blocks != next.total_blocks ||
        prev.matched_blocks != next.matched_blocks || prev.downloaded_blocks != next.downloaded_blocks ||
        prev.rescanned_blocks != next.rescanned_blocks) {
        Q_EMIT progressChanged();
        if (!guard) return;
    }
    if (prev.status_text != next.status_text) {
        Q_EMIT statusTextChanged();
        if (!guard) return;
    }
    if (prev.error_text != next.error_text) {
        Q_EMIT errorTextChanged();
    }
}
