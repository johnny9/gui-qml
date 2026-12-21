// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#ifndef BITCOIN_QML_MODELS_REQUESTSHARINGMODEL_H
#define BITCOIN_QML_MODELS_REQUESTSHARINGMODEL_H

#include <qml/asynctask.h>
#include <qml/models/requestimageexportoperation.h>
#include <qml/requestsharing.h>

#include <QImage>
#include <QJSValue>
#include <QObject>
#include <QPointer>
#include <QUrl>

#include <atomic>
#include <memory>
#include <optional>

class QQmlEngine;

class ShareResult {
    Q_GADGET
    Q_PROPERTY(QString requestId MEMBER requestId)
    Q_PROPERTY(bool present MEMBER present)
    Q_PROPERTY(bool accepted MEMBER accepted)
    Q_PROPERTY(bool performed MEMBER performed)
    Q_PROPERTY(bool outcomeKnown MEMBER outcomeKnown)
public:
    QString operationId, requestId;
    bool present{false}, accepted{false}, performed{false}, outcomeKnown{true};
};
Q_DECLARE_METATYPE(ShareResult)

/** One clipboard share operation. All operation state lives on the GUI thread;
 * off-GUI source reads and QR rendering deliver back through AsyncTask / post. */
class ShareOperation final : public QObject
{
    Q_OBJECT
    Q_PROPERTY(Phase phase READ phase NOTIFY changed)
    Q_PROPERTY(bool busy READ busy NOTIFY changed)
    Q_PROPERTY(bool outcomeKnown READ outcomeKnown NOTIFY changed)
    Q_PROPERTY(SharingError::Code error READ error NOTIFY changed)
    Q_PROPERTY(QString errorText READ errorText NOTIFY changed)
    Q_PROPERTY(ShareResult result READ result NOTIFY changed)
public:
    enum Phase { Checking, Preparing, Authorizing, Delivering, Cancelling, Completed, Failed, OutcomeUnknown, Cancelled };
    Q_ENUM(Phase)
    ShareOperation(requestshare::Kind kind, int64_t request_id, requestshare::Services services,
                   std::shared_ptr<requestshare::View> view, std::optional<requestshare::Source> expected = {},
                   QImage cached_image = {}, QObject* parent = nullptr);
    ~ShareOperation() override;
    QString operationId() const { return m_id; }
    Phase phase() const { return m_phase; }
    bool busy() const { return m_phase < Completed; }
    bool outcomeKnown() const { return m_result.outcomeKnown; }
    SharingError::Code error() const { return m_error; }
    QString errorText() const { return requestshare::ErrorText(m_error); }
    ShareResult result() const { return m_result; }
    Q_INVOKABLE void cancel();
Q_SIGNALS:
    void changed();
private:
    void onRead(requestshare::Source source);
    void authorizeAndDeliver(requestshare::Source source, QImage image);
    void finish(requestshare::Delivery outcome, requestshare::Error failure, bool performed = false);

    const QString m_id;
    const requestshare::Kind m_kind;
    const int64_t m_request_id;
    requestshare::Services m_services;
    guithread::Post m_post;
    const std::shared_ptr<requestshare::View> m_view;
    const uint64_t m_view_id;
    const uint64_t m_input_revision;
    std::optional<requestshare::Source> m_expected;
    QImage m_cached_image;
    std::unique_ptr<execution::AsyncTask> m_render_task;
    std::shared_ptr<requestshare::Request> m_share_request;
    Phase m_phase{Checking};
    SharingError::Code m_error{SharingError::Code::None};
    ShareResult m_result;
    bool m_cancelled{false};
};

class RequestSharingModel final : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QString requestId READ requestId CONSTANT)
    Q_PROPERTY(State phase READ phase NOTIFY changed)
    Q_PROPERTY(bool active READ active WRITE setActive NOTIFY changed)
    Q_PROPERTY(bool canCopyUri READ canCopyUri NOTIFY changed)
    Q_PROPERTY(bool canCopyQr READ canCopyQr NOTIFY changed)
    Q_PROPERTY(bool canExportQr READ canExportQr NOTIFY changed)
    Q_PROPERTY(QString disabledReason READ disabledReason NOTIFY changed)
    Q_PROPERTY(SharingError::Code error READ error NOTIFY changed)
    Q_PROPERTY(bool addressUsed READ addressUsed NOTIFY changed)
    Q_PROPERTY(QString paymentUri READ paymentUri NOTIFY changed)
    Q_PROPERTY(QImage image READ image NOTIFY changed)
    Q_PROPERTY(ShareOperation* lastOperation READ lastOperation NOTIFY changed)
    //! The latest QR image export; this model owns it.
    Q_PROPERTY(RequestImageExportOperation* qrExport READ qrExport NOTIFY qrExportChanged)
public:
    enum State { Inactive, Active, Closed };
    Q_ENUM(State)
    RequestSharingModel(int64_t id, requestshare::Services services, std::shared_ptr<std::atomic_bool> input = {},
                        QObject* parent = nullptr, std::shared_ptr<std::atomic<uint64_t>> input_counter = {});
    ~RequestSharingModel() override;
    QString requestId() const { return QString::number(m_request_id); }
    State phase() const;
    bool active() const;
    bool canCopyUri() const;
    bool canCopyQr() const;
    bool canExportQr() const { return canCopyQr(); }
    QString disabledReason() const;
    SharingError::Code error() const;
    bool addressUsed() const { return error() == requestshare::Error::Used; }
    QString paymentUri() const;
    QImage image() const;
    ShareOperation* lastOperation() const { return m_last; }
    RequestImageExportOperation* qrExport() const { return m_qr_export; }
    void setActive(bool active);
    Q_INVOKABLE ShareOperation* copyUri();
    Q_INVOKABLE ShareOperation* copyQr();
    //! Starts a QR image export, replacing a finished one. Going inactive
    //! cancels it while it can still be cancelled.
    Q_INVOKABLE RequestImageExportOperation* beginQrExport();
    void refresh();
    Q_INVOKABLE void close();
Q_SIGNALS:
    void changed();
    void qrExportChanged();
    void commandRejected(const QString& command, const QString& error);
private:
    struct Cache;
    ShareOperation* copy(requestshare::Kind kind);
    void onReadDone(requestshare::Source source, uint64_t view_id);
    void publish(std::shared_ptr<const Cache> cache, uint64_t view_id);

    const int64_t m_request_id;
    requestshare::Services m_services;
    const std::shared_ptr<requestshare::View> m_view;
    std::unique_ptr<execution::AsyncTask> m_render_task;
    std::shared_ptr<const Cache> m_cache;
    QPointer<ShareOperation> m_last;
    QPointer<RequestImageExportOperation> m_qr_export;
    QPointer<QQmlEngine> m_gui_engine;
    QJSValue m_last_script;
    bool m_refresh_pending{false}, m_refresh_again{false};
};

#endif // BITCOIN_QML_MODELS_REQUESTSHARINGMODEL_H
