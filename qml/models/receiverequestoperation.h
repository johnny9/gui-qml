// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_MODELS_RECEIVEREQUESTOPERATION_H
#define BITCOIN_QML_MODELS_RECEIVEREQUESTOPERATION_H

#include <qml/guithread.h>
#include <qml/walletrequests.h>

#include <QObject>

/** UI of one command's retained outcome. This object owns neither a
 * wallet nor an Action hold. Losing its view cannot cancel or retarget a write.
 * QML owns returned objects; native callers own and delete their snapshots. */
class ReceiveRequestOperation : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool pending READ pending NOTIFY changed)
    Q_PROPERTY(bool requestSaved READ requestSaved NOTIFY changed)
    Q_PROPERTY(QString requestId READ requestId NOTIFY changed)
    Q_PROPERTY(Error error READ error NOTIFY changed)
    Q_PROPERTY(QString errorText READ errorText NOTIFY changed)
public:
    enum class Error { None, Loading, Checking, Invalid, Missing, Changed, Paid, IdExhausted, NeedsUnlock,
                       Rejected, Closed, Persistence, LabelPersistence, Partial, Uncertain, Unsupported, AlreadySaved,
                       IncorrectPassphrase, AddressCreation, ReservationPersistence, PreferencePersistence,
                       TypeUnavailable };
    Q_ENUM(Error)
    explicit ReceiveRequestOperation(QObject* parent = nullptr) : QObject(parent) {}
    void start(const std::shared_ptr<walletrequests::Store>& store, walletrequests::Command command,
               guithread::Post post);
    bool pending() const { return !m_result; }
    bool requestSaved() const { return m_result && m_result->request_saved; }
    bool erased() const { return m_result && m_result->erased; }
    bool labelSaved() const { return m_result && m_result->label_saved; }
    QString requestId() const { return m_result && m_result->id > 0 ? QString::number(m_result->id) : QString{}; }
    Error error() const {
        if (!m_result) return Error::None;
        using Code = walletrequests::Error;
        // Compatibility consumers keep their prompt category. The typed
        // receive owner exposes the exact locked-attempt failure separately.
        switch (m_result->error) {
        case Code::None: return Error::None;
        case Code::Loading: return Error::Loading;
        case Code::Checking: return Error::Checking;
        case Code::Invalid: return Error::Invalid;
        case Code::Missing: return Error::Missing;
        case Code::Changed: return Error::Changed;
        case Code::Paid: return Error::Paid;
        case Code::IdExhausted: return Error::IdExhausted;
        case Code::NeedsUnlock:
        case Code::LockedAttemptFailed: return Error::NeedsUnlock;
        case Code::Rejected: return Error::Rejected;
        case Code::Closed: return Error::Closed;
        case Code::Persistence: return Error::Persistence;
        case Code::LabelPersistence: return Error::LabelPersistence;
        case Code::Partial: return Error::Partial;
        case Code::Uncertain: return Error::Uncertain;
        case Code::Unsupported: return Error::Unsupported;
        case Code::AlreadySaved: return Error::AlreadySaved;
        case Code::IncorrectPassphrase: return Error::IncorrectPassphrase;
        case Code::AddressCreation: return Error::AddressCreation;
        case Code::ReservationPersistence: return Error::ReservationPersistence;
        case Code::PreferencePersistence: return Error::PreferencePersistence;
        case Code::TypeUnavailable: return Error::TypeUnavailable;
        }
        return Error::Uncertain;
    }
    QString errorText() const;
    bool addressReady() const { return m_result && m_result->address && m_result->address->persisted && (error() == Error::None || error() == Error::PreferencePersistence); }
    static QString ErrorText(walletrequests::Error error, bool request_saved = false);
    const std::optional<walletrequests::Result>& result() const { return m_result; }
Q_SIGNALS:
    void changed();
private:
    void consume();
    bool m_started{false};
    std::shared_ptr<walletrequests::Operation> m_operation;
    std::optional<walletrequests::Result> m_result;
};

#endif // BITCOIN_QML_MODELS_RECEIVEREQUESTOPERATION_H
