// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_MODELS_PAYMENTREQUESTDELETECONTROLLER_H
#define BITCOIN_QML_MODELS_PAYMENTREQUESTDELETECONTROLLER_H

#include <qml/models/walletreceivemodel.h>

#include <QObject>
#include <QPointer>
#include <QString>

/** Deleting a saved payment request: the question that confirms it, the
 * direct erase command, and its outcome. */
class PaymentRequestDeleteController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(WalletReceiveModel* receive READ receive WRITE setReceive NOTIFY receiveChanged)
    //! True while asking for confirmation or running the delete.
    Q_PROPERTY(bool active READ active NOTIFY changed)
    //! The question waits for an answer.
    Q_PROPERTY(bool asking READ asking NOTIFY changed)
    //! The confirmed delete is running.
    Q_PROPERTY(bool busy READ busy NOTIFY changed)
    //! The delete was refused or failed; error says why.
    Q_PROPERTY(bool failed READ failed NOTIFY changed)
    Q_PROPERTY(QString error READ error NOTIFY changed)
public:
    explicit PaymentRequestDeleteController(QObject* parent = nullptr);
    ~PaymentRequestDeleteController() override = default;

    WalletReceiveModel* receive() const { return m_receive; }
    void setReceive(WalletReceiveModel* receive);
    bool active() const { return m_asking || m_busy; }
    bool asking() const { return m_asking; }
    bool busy() const { return m_busy; }
    bool failed() const { return !m_error.isEmpty(); }
    QString error() const { return m_error; }

    //! Asks whether to delete saved request \p id.
    Q_INVOKABLE bool request(const QString& id);
    //! Deletes the request the question is about.
    Q_INVOKABLE void confirm();
    //! Keeps the request.
    Q_INVOKABLE void cancel();
    //! Forgets a failed delete.
    Q_INVOKABLE void dismiss();
    //! Drops the question and a failed outcome: the view now shows something else.
    Q_INVOKABLE void reset();

Q_SIGNALS:
    void receiveChanged();
    void changed();
    //! Saved request \p id was deleted.
    void deleted(const QString& id);

private:
    bool refuse(QString reason);

    QPointer<WalletReceiveModel> m_receive;
    QString m_pending_id;
    QString m_error;
    bool m_asking{false};
    bool m_busy{false};
    quint64 m_generation{0};
};

#endif // BITCOIN_QML_MODELS_PAYMENTREQUESTDELETECONTROLLER_H
