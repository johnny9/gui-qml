// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/models/paymentrequestdeletecontroller.h>

PaymentRequestDeleteController::PaymentRequestDeleteController(QObject* parent) : QObject(parent) {}

void PaymentRequestDeleteController::setReceive(WalletReceiveModel* receive)
{
    if (m_receive == receive) return;
    reset();
    m_receive = receive;
    Q_EMIT receiveChanged();
}

bool PaymentRequestDeleteController::request(const QString& id)
{
    // A question or delete already active stays the one on screen.
    if (m_asking || m_busy) return false;
    if (!m_receive) return refuse(tr("Payment requests are not available."));
    QString reason;
    if (!m_receive->canDeleteRequest(id, &reason)) {
        return refuse(reason.isEmpty() ? tr("This payment request could not be deleted. Try again.") : reason);
    }
    m_error.clear();
    m_pending_id = id;
    m_asking = true;
    Q_EMIT changed();
    return true;
}

void PaymentRequestDeleteController::confirm()
{
    if (!m_asking || !m_receive) return;
    const QString id = m_pending_id;
    const quint64 generation = ++m_generation;
    m_asking = false;
    m_busy = true;
    m_error.clear();
    Q_EMIT changed();
    const QPointer<PaymentRequestDeleteController> guard{this};
    const bool started = m_receive->eraseRequest(id, [guard, id, generation](const RequestSaveResult& result) {
        if (!guard || guard->m_generation != generation) return;
        guard->m_busy = false;
        guard->m_pending_id.clear();
        if (result.erased) {
            guard->m_error.clear();
            Q_EMIT guard->changed();
            if (guard) Q_EMIT guard->deleted(id);
            return;
        }
        guard->m_error = !result.errorText.isEmpty()
            ? result.errorText
            : tr("This payment request could not be deleted. Try again.");
        Q_EMIT guard->changed();
    });
    if (!guard || m_generation != generation) return;
    if (!started) {
        m_busy = false;
        m_pending_id.clear();
        const QString reason = m_receive ? m_receive->error().message : QString{};
        m_error = reason.isEmpty() ? tr("This payment request could not be deleted. Try again.") : reason;
        Q_EMIT changed();
    }
}

void PaymentRequestDeleteController::cancel()
{
    if (!m_asking) return;
    m_asking = false;
    m_pending_id.clear();
    Q_EMIT changed();
}

bool PaymentRequestDeleteController::refuse(QString reason)
{
    m_error = std::move(reason);
    Q_EMIT changed();
    return false;
}

void PaymentRequestDeleteController::dismiss()
{
    if (!failed()) return;
    m_error.clear();
    Q_EMIT changed();
}

void PaymentRequestDeleteController::reset()
{
    const bool had_state = m_asking || m_busy || !m_error.isEmpty() || !m_pending_id.isEmpty();
    ++m_generation;
    m_asking = false;
    m_busy = false;
    m_pending_id.clear();
    m_error.clear();
    if (had_state) Q_EMIT changed();
}
