// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#ifndef BITCOIN_QML_MODELS_DESKTOPREQUESTMODEL_H
#define BITCOIN_QML_MODELS_DESKTOPREQUESTMODEL_H

#include <bitcoin-build-config.h> // IWYU pragma: keep
#include <qml/desktoprequestargs.h>

#include <QObject>
#include <QPointer>
#include <QString>

#include <deque>
#include <vector>

#ifdef ENABLE_WALLET
#include <qml/models/paymentimportoperation.h>
class BitcoinUriModel;
#endif

/** GUI-thread mailbox for payment requests arriving from command-line arguments,
 * OS FileOpen events, or a secondary instance via desktoprequest::Server. */
class DesktopRequestModel final : public QObject
{
    Q_OBJECT
    Q_PROPERTY(State state READ state NOTIFY changed)
    Q_PROPERTY(int pendingCount READ pendingCount NOTIFY changed)
    Q_PROPERTY(bool canInspect READ canInspect NOTIFY changed)
    Q_PROPERTY(bool canDismiss READ canDismiss NOTIFY changed)
    Q_PROPERTY(QString error READ error NOTIFY changed)
    Q_PROPERTY(bool hasPendingRequest READ hasPendingRequest NOTIFY pendingRequestChanged)
    Q_PROPERTY(bool pendingRequestLoading READ pendingRequestLoading NOTIFY pendingRequestChanged)
    Q_PROPERTY(bool canContinue READ canContinue NOTIFY pendingRequestChanged)
    Q_PROPERTY(QString pendingRequestText READ pendingRequestText NOTIFY pendingRequestChanged)
#ifdef ENABLE_WALLET
    Q_PROPERTY(PaymentImportOperation* pendingRequest READ pendingRequest NOTIFY pendingRequestChanged)
#endif

public:
    enum class State { WaitingReady, Ready, Stopping, Stopped };
    Q_ENUM(State)

    explicit DesktopRequestModel(bool wallet_enabled, QObject* parent = nullptr);
    ~DesktopRequestModel() override;

    State state() const;
    int pendingCount() const { return static_cast<int>(m_pending.size()); }
    bool canInspect() const;
    bool canDismiss() const;
    QString error() const;
    bool hasPendingRequest() const;
    bool pendingRequestLoading() const;
    bool canContinue() const;
    QString pendingRequestText() const;

    bool enqueue(std::vector<desktoprequest::Input> inputs);
    std::vector<desktoprequest::Input> pendingInputs() const;
    void installFileOpenHandler();
    void setWalletEnabled(bool enabled);
    void setReady(bool ready);
    void close();

#ifdef ENABLE_WALLET
    void setFactory(BitcoinUriModel* factory);
    PaymentImportOperation* pendingRequest() const { return m_inspection; }
    Q_INVOKABLE PaymentImportOperation* takePendingRequest(QObject* receiver);
#endif
    Q_INVOKABLE void closePendingRequest();
    Q_INVOKABLE void inspectNext();
    Q_INVOKABLE void dismiss();

Q_SIGNALS:
    void changed();
    void pendingRequestChanged();
    void requestAttention();

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void maybeStartInspection();
    size_t pendingBytes() const;

    bool m_wallet_enabled{false};
    bool m_ready{false};
    bool m_closed{false};
    std::deque<desktoprequest::Input> m_pending;
    QString m_error;
#ifdef ENABLE_WALLET
    QPointer<BitcoinUriModel> m_factory;
    QPointer<PaymentImportOperation> m_inspection;
#endif
};

#endif // BITCOIN_QML_MODELS_DESKTOPREQUESTMODEL_H
