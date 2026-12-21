// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#ifndef BITCOIN_QML_MODELS_REQUESTIMAGEEXPORTOPERATION_H
#define BITCOIN_QML_MODELS_REQUESTIMAGEEXPORTOPERATION_H

#include <qml/asynctask.h>
#include <qml/models/backupstate.h>
#include <qml/models/filesaveoperation.h>
#include <qml/requestsharing.h>

#include <QImage>
#include <QObject>
#include <QUrl>

#include <memory>
#include <optional>

class RequestImageExportError {
    Q_GADGET
public:
    enum Code { None, Source, Rejected, InvalidPath, Inspection, UnsupportedTarget, WalletFile, Encoding, Changed, Install, Unknown, Cancelled, Chooser };
    Q_ENUM(Code)
};

namespace requestimageexport {
struct Services {
    std::function<backup::Proposal(const QUrl&)> inspect;
    // Native only. The caller must call Request::acceptWork immediately before the
    // final installation, after encoding and target-version validation.
    std::function<backup::WriteResult(const backup::Proposal&, bool, const QImage&, const std::shared_ptr<requestshare::Request>&)> write;
};
} // namespace requestimageexport

//! What one QR image export ended with.
struct RequestImageExportResult {
    QString operationId, requestId, finalPath;
    bool present{false}, accepted{false}, written{false}, outcomeKnown{true};
};

class RequestImageExportOperation final : public FileSaveOperation
{
    Q_OBJECT
    //! The operation waits for the view to choose a file.
    Q_PROPERTY(bool choosing READ choosing NOTIFY changed)
public:
    enum Phase { Checking, Preparing, Choosing, Inspecting, Confirming, Writing, Cancelling, Completed, Failed, OutcomeUnknown, Cancelled };
    Q_ENUM(Phase)
    RequestImageExportOperation(int64_t id, requestshare::Services services, std::shared_ptr<requestshare::View> view,
        std::optional<requestshare::Source> expected = {}, QObject* parent = nullptr);
    ~RequestImageExportOperation() override;
    QString operationId() const { return m_id; }
    Phase phase() const { return m_phase; }
    bool busy() const override { return m_phase < Completed; }
    bool choosing() const { return m_phase == Choosing; }
    bool confirmationRequired() const override { return m_phase == Confirming; }
    bool replacing() const override { return m_target.exists; }
    QString finalPath() const override { return m_result.finalPath; }
    bool saved() const override { return m_phase == Completed; }
    RequestImageExportError::Code errorCode() const { return m_error; }
    QString error() const override;
    RequestImageExportResult result() const { return m_result; }
    Q_INVOKABLE bool choose(const QUrl& destination);
    bool confirm() override;
    bool cancel() override;
    Q_INVOKABLE void chooserFailed();
Q_SIGNALS:
    void commandRejected(const QString& command);
private:
    void onRead(requestshare::Source source);
    void onRendered(QImage image);
    void onInspected(backup::Proposal proposal);
    bool startWrite();
    void onWritten(backup::WriteResult result, const std::shared_ptr<requestshare::Request>& share_request);
    void finish(RequestImageExportError::Code error, requestshare::Error source_error = requestshare::Error::None,
                bool written = false, bool unknown = false);
    bool workerActive() const;

    const QString m_id;
    const int64_t m_request_id;
    requestshare::Services m_services;
    guithread::Post m_post;
    const std::shared_ptr<requestshare::View> m_view;
    const uint64_t m_view_id;
    const uint64_t m_input_revision;
    std::optional<requestshare::Source> m_expected;
    std::unique_ptr<execution::AsyncTask> m_work_task;
    std::unique_ptr<execution::AsyncTask> m_io_task;
    backup::Snapshot m_policy;
    backup::Proposal m_target;
    QImage m_image;
    std::shared_ptr<requestshare::Request> m_share_request;
    Phase m_phase{Checking};
    RequestImageExportError::Code m_error{RequestImageExportError::None};
    requestshare::Error m_source_error{requestshare::Error::None};
    RequestImageExportResult m_result;
    bool m_reading{false};
    bool m_cancelled{false};
};

#endif // BITCOIN_QML_MODELS_REQUESTIMAGEEXPORTOPERATION_H
