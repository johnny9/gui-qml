// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_WALLETHISTORYRECOVERYCONTROLLER_H
#define BITCOIN_QML_WALLETHISTORYRECOVERYCONTROLLER_H

#include <qml/wallethistoryrecoverybackend.h>
#include <support/allocators/secure.h>

#include <QObject>
#include <QString>
#include <QTimer>

#include <functional>
#include <future>
#include <memory>
#include <optional>

class BackendExecutor;
namespace interfaces {
class Handler;
class Node;
class Wallet;
}

class WalletHistoryRecoveryController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(State state READ state NOTIFY stateChanged)
    Q_PROPERTY(QString stateName READ stateName NOTIFY stateChanged)
    Q_PROPERTY(bool enabled READ enabled NOTIFY stateChanged)
    Q_PROPERTY(bool active READ active NOTIFY activeChanged)
    Q_PROPERTY(bool incomplete READ incomplete NOTIFY incompleteChanged)
    Q_PROPERTY(bool visible READ visible NOTIFY visibleChanged)
    Q_PROPERTY(bool indeterminate READ indeterminate NOTIFY progressChanged)
    Q_PROPERTY(bool needsUnlock READ needsUnlock NOTIFY needsUnlockChanged)
    Q_PROPERTY(bool canCancel READ canCancel NOTIFY actionsChanged)
    Q_PROPERTY(bool canRetry READ canRetry NOTIFY actionsChanged)
    Q_PROPERTY(bool canUnlock READ canUnlock NOTIFY actionsChanged)
    Q_PROPERTY(double progress READ progress NOTIFY progressChanged)
    Q_PROPERTY(int scannedBlocks READ scannedBlocks NOTIFY progressChanged)
    Q_PROPERTY(int totalBlocks READ totalBlocks NOTIFY progressChanged)
    Q_PROPERTY(int matchedBlocks READ matchedBlocks NOTIFY progressChanged)
    Q_PROPERTY(int downloadedBlocks READ downloadedBlocks NOTIFY progressChanged)
    Q_PROPERTY(int rescannedBlocks READ rescannedBlocks NOTIFY progressChanged)
    Q_PROPERTY(QString statusText READ statusText NOTIFY statusTextChanged)
    Q_PROPERTY(QString errorText READ errorText NOTIFY errorTextChanged)

public:
    enum class State {
        Disabled,
        Checking,
        WaitingForNode,
        WaitingForFilters,
        WaitingForWallet,
        Scanning,
        Downloading,
        Rescanning,
        Complete,
        Error,
        Cancelled,
    };
    Q_ENUM(State)

    using Work = std::function<wallet_history::Result(const std::shared_ptr<wallet_history::Control>&,
                                                     std::optional<SecureString>)>;
    WalletHistoryRecoveryController(interfaces::Node* node, std::weak_ptr<interfaces::Wallet> wallet,
                                    const QString& wallet_name, QObject* parent = nullptr);
    explicit WalletHistoryRecoveryController(Work work, QObject* parent = nullptr);
    ~WalletHistoryRecoveryController() override;

    void start();
    void shutdown();
    bool isDrained() const { return m_drained; }
    std::shared_future<void> completion() const { return m_completion; }
    State state() const;
    QString stateName() const;
    bool enabled() const;
    bool active() const { return m_running; }
    bool incomplete() const;
    bool visible() const;
    bool indeterminate() const;
    bool needsUnlock() const { return m_progress.needs_unlock; }
    bool canCancel() const;
    bool canRetry() const;
    bool canUnlock() const;
    double progress() const;
    int scannedBlocks() const { return m_progress.scanned_blocks; }
    int totalBlocks() const { return m_progress.total_blocks; }
    int matchedBlocks() const { return m_progress.matched_blocks; }
    int downloadedBlocks() const { return m_progress.downloaded_blocks; }
    int rescannedBlocks() const { return m_progress.rescanned_blocks; }
    QString statusText() const;
    QString errorText() const { return m_error; }

    Q_INVOKABLE void cancel();
    Q_INVOKABLE void retry();
    Q_INVOKABLE void unlockAndRetry(const QString& passphrase);

Q_SIGNALS:
    void stateChanged();
    void activeChanged();
    void incompleteChanged();
    void visibleChanged();
    void needsUnlockChanged();
    void actionsChanged();
    void progressChanged();
    void statusTextChanged();
    void errorTextChanged();
    void finished();
    void drained();

private:
    struct PublishedState {
        State state{State::Disabled};
        bool enabled{false};
        bool active{false};
        bool incomplete{false};
        bool visible{false};
        bool indeterminate{true};
        bool needs_unlock{false};
        bool can_cancel{false};
        bool can_retry{false};
        bool can_unlock{false};
        double progress{0.0};
        int scanned_blocks{0};
        int total_blocks{0};
        int matched_blocks{0};
        int downloaded_blocks{0};
        int rescanned_blocks{0};
        QString status_text{};
        QString error_text{};
    };

    void run(std::optional<SecureString> passphrase = std::nullopt);
    void applyProgress(const std::shared_ptr<wallet_history::Control>& control);
    void complete(wallet_history::Result result);
    void onNodeBlockTipChanged();
    void publish();
    PublishedState computePublished() const;

    Work m_work;
    interfaces::Node* m_node{nullptr};
    std::shared_ptr<QObject> m_notification_bridge;
    std::shared_ptr<std::unique_ptr<interfaces::Handler>> m_block_tip_handler;
    std::shared_future<void> m_completion;
    std::unique_ptr<BackendExecutor> m_executor;
    std::shared_ptr<wallet_history::Control> m_control;
    wallet_history::Progress m_progress;
    PublishedState m_published;
    QTimer m_retry_timer;
    QTimer m_completion_timer;
    QString m_error;
    bool m_started{false};
    bool m_running{false};
    bool m_cancelled{false};
    bool m_stopping{false};
    bool m_drained{true};
    bool m_hide_complete{false};
    bool m_tip_wakeup_pending{false};
};

#endif // BITCOIN_QML_WALLETHISTORYRECOVERYCONTROLLER_H
