// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#include <qml/models/requestimageexportoperation.h>
#include <qml/guithread.h>

#include <QPointer>
#include <QUuid>

#include <utility>

namespace {
RequestImageExportError::Code FileError(backup::Error error)
{
    switch (error) {
    case backup::Error::None: return RequestImageExportError::None;
    case backup::Error::InvalidPath: return RequestImageExportError::InvalidPath;
    case backup::Error::Inspection: return RequestImageExportError::Inspection;
    case backup::Error::UnsupportedTarget: return RequestImageExportError::UnsupportedTarget;
    case backup::Error::WalletFile: return RequestImageExportError::WalletFile;
    case backup::Error::Staging: case backup::Error::CoreBackup: return RequestImageExportError::Encoding;
    case backup::Error::Changed: return RequestImageExportError::Changed;
    case backup::Error::Install: return RequestImageExportError::Install;
    case backup::Error::Unknown: return RequestImageExportError::Unknown;
    case backup::Error::Transport: return RequestImageExportError::Rejected;
    }
    return RequestImageExportError::Unknown;
}
} // namespace

RequestImageExportOperation::RequestImageExportOperation(int64_t id, requestshare::Services services,
    std::shared_ptr<requestshare::View> view, std::optional<requestshare::Source> expected, QObject* parent)
    : FileSaveOperation(parent),
      m_id(QUuid::createUuid().toString(QUuid::WithoutBraces)),
      m_request_id(id),
      m_services(std::move(services)),
      m_post(guithread::ReliablePost(m_services.post)),
      m_view(std::move(view)),
      m_view_id(m_view ? m_view->view_id.load() : 0),
      m_input_revision(m_view && m_view->input_counter ? m_view->input_counter->load() : 0),
      m_expected(std::move(expected))
{
    m_result.operationId = m_id;
    m_result.requestId = QString::number(m_request_id);
    if (m_services.work_queue) {
        m_work_task = std::make_unique<execution::AsyncTask>(m_services.work_queue, std::function<void()>{}, m_post);
    }
    if (auto io = m_services.ioQueue()) {
        m_io_task = std::make_unique<execution::AsyncTask>(std::move(io), std::function<void()>{}, m_post);
    }

    auto hold = m_services.hold ? m_services.hold() : nullptr;
    if (m_services.hold && !hold) { finish(RequestImageExportError::Rejected); return; }
    if (!m_view || m_view->interest.load() != requestshare::View::Interest::Active || m_view->view_id.load() != m_view_id) {
        finish(RequestImageExportError::Source, requestshare::Error::Inactive);
        return;
    }
    if (m_expected && m_expected->error != requestshare::Error::None) {
        finish(RequestImageExportError::Source, m_expected->error);
        return;
    }
    if (!m_view->active(m_view_id, m_input_revision)) {
        finish(RequestImageExportError::Source, requestshare::Error::Inactive);
        return;
    }
    if (m_expected && (!m_expected->current || !m_expected->current())) {
        finish(RequestImageExportError::Source, requestshare::Error::Changed);
        return;
    }
    if (!m_services.read || !m_services.files || !m_services.files->inspect || !m_services.files->write ||
        !m_services.render || !m_work_task || !m_io_task) {
        finish(RequestImageExportError::Rejected);
        return;
    }

    m_reading = true;
    const QPointer<RequestImageExportOperation> observer{this};
    const auto post = m_post;
    const auto submitted = m_services.read(m_request_id, [observer, post, hold](requestshare::Source source) mutable {
        hold.reset();
        post([observer, source = std::move(source)]() mutable {
            if (observer) observer->onRead(std::move(source));
        });
    });
    if (!submitted) {
        m_reading = false;
        finish(RequestImageExportError::Rejected);
    }
}

RequestImageExportOperation::~RequestImageExportOperation()
{
    m_cancelled = true;
    if (m_share_request) m_share_request->revoke();
    if (m_work_task) m_work_task->close();
    if (m_io_task) m_io_task->close();
}

bool RequestImageExportOperation::workerActive() const
{
    return m_reading || (m_work_task && m_work_task->busy()) || (m_io_task && m_io_task->busy());
}

void RequestImageExportOperation::finish(RequestImageExportError::Code error, requestshare::Error source_error,
                                         bool written, bool unknown)
{
    if (m_result.present) return;
    const bool started = m_share_request && m_share_request->accepted();
    m_error = error;
    m_source_error = source_error;
    m_result.present = true;
    m_result.accepted = started;
    m_result.written = written;
    m_result.outcomeKnown = !unknown;
    m_phase = unknown ? OutcomeUnknown
        : written ? Completed
        : error == RequestImageExportError::Cancelled ? Cancelled : Failed;
    Q_EMIT changed();
}

void RequestImageExportOperation::onRead(requestshare::Source source)
{
    m_reading = false;
    if (m_result.present) return;
    if (m_cancelled) { finish(RequestImageExportError::Cancelled); return; }
    if (!source.opening || source.request_id != m_request_id || source.record_revision == 0) {
        finish(RequestImageExportError::Source, requestshare::Error::Changed);
        return;
    }
    if (m_expected && (m_expected->opening != source.opening || m_expected->request_id != source.request_id ||
        m_expected->record_revision != source.record_revision || m_expected->payload != source.payload)) {
        finish(RequestImageExportError::Source, requestshare::Error::Changed);
        return;
    }
    if (source.error != requestshare::Error::None || source.payload.isEmpty() || !source.current) {
        finish(RequestImageExportError::Source,
            source.error == requestshare::Error::None ? requestshare::Error::Missing : source.error);
        return;
    }
    if (source.payload.size() > 16'384) {
        finish(RequestImageExportError::Source, requestshare::Error::Oversize);
        return;
    }
    auto hold = m_services.hold ? m_services.hold() : nullptr;
    if (m_services.hold && !hold) { finish(RequestImageExportError::Rejected); return; }

    m_share_request = std::make_shared<requestshare::Request>(source, m_view, m_view_id, m_input_revision);
    m_result.requestId = QString::number(source.request_id);
    m_phase = Preparing;
    const QPointer<RequestImageExportOperation> observer{this};
    Q_EMIT changed();
    if (!observer || m_result.present) return;
    if (m_cancelled) { finish(RequestImageExportError::Cancelled); return; }

    const auto payload = std::move(source.payload);
    const auto render = m_services.render;
    const bool started = m_work_task->tryRun(
        [render, payload, hold] { return render(payload); },
        [this](QImage image) { onRendered(std::move(image)); },
        [this](std::exception_ptr) {
            if (!m_result.present) finish(m_cancelled ? RequestImageExportError::Cancelled : RequestImageExportError::Rejected);
        });
    if (!started && observer && !m_result.present) finish(RequestImageExportError::Rejected);
}

void RequestImageExportOperation::onRendered(QImage image)
{
    if (m_result.present) return;
    if (m_cancelled) { finish(RequestImageExportError::Cancelled); return; }
    if (image.isNull() || image.width() <= 1 || image.width() != image.height() || image.width() > 736) {
        finish(RequestImageExportError::Source, requestshare::Error::QrEncoding);
        return;
    }
    m_image = std::move(image);
    m_phase = Choosing;
    Q_EMIT changed();
}

QString RequestImageExportOperation::error() const
{
    switch (m_error) {
    case RequestImageExportError::None: return {};
    case RequestImageExportError::Source: return requestshare::ErrorText(m_source_error);
    case RequestImageExportError::Rejected: return tr("The image could not be saved. Try again.");
    case RequestImageExportError::InvalidPath: return tr("Choose a valid local PNG destination.");
    case RequestImageExportError::Inspection: return tr("The image destination could not be inspected.");
    case RequestImageExportError::UnsupportedTarget: return tr("Choose a regular file as the image destination.");
    case RequestImageExportError::WalletFile: return tr("Choose a file that is not a wallet.");
    case RequestImageExportError::Encoding: return tr("The QR image could not be written in that directory.");
    case RequestImageExportError::Changed: return tr("The destination changed. Choose the image location again.");
    case RequestImageExportError::Install: return tr("The image could not be installed. Check the destination before retrying.");
    case RequestImageExportError::Unknown: return requestshare::ErrorText(requestshare::Error::Unknown);
    case RequestImageExportError::Cancelled: return tr("The image export was cancelled.");
    case RequestImageExportError::Chooser: return tr("The file chooser could not be opened.");
    }
    return {};
}

bool RequestImageExportOperation::choose(const QUrl& destination)
{
    if (destination.toString().size() > 32'768) {
        Q_EMIT commandRejected(QStringLiteral("choose"));
        return false;
    }
    if (m_phase != Choosing || workerActive()) return false;
    auto hold = m_services.hold ? m_services.hold() : nullptr;
    if (!m_io_task || (m_services.hold && !hold)) {
        finish(RequestImageExportError::Rejected);
        return false;
    }
    m_policy = backup::Advance(m_policy, backup::Event::Start).snapshot;
    m_phase = Inspecting;
    const auto inspect = m_services.files->inspect;
    const bool started = m_io_task->tryRun(
        [inspect, destination, hold] { return inspect(destination); },
        [this](backup::Proposal proposal) { onInspected(std::move(proposal)); },
        [this](std::exception_ptr) {
            if (!m_result.present) finish(m_cancelled ? RequestImageExportError::Cancelled : RequestImageExportError::Rejected);
        });
    if (!started) {
        finish(RequestImageExportError::Rejected);
        return false;
    }
    Q_EMIT changed();
    return true;
}

void RequestImageExportOperation::onInspected(backup::Proposal proposal)
{
    if (m_result.present) return;
    if (m_cancelled) { finish(RequestImageExportError::Cancelled); return; }
    const auto decision = backup::Advance(m_policy, backup::Event::Inspected, proposal);
    m_policy = decision.snapshot;
    if (m_policy.phase == backup::Phase::Failed) {
        finish(FileError(m_policy.error));
        return;
    }
    m_target = std::move(proposal);
    m_result.finalPath = QString::fromUtf8(m_target.path.data(), static_cast<qsizetype>(m_target.path.size()));
    if (m_policy.phase == backup::Phase::AwaitingConfirmation) {
        m_phase = Confirming;
        Q_EMIT changed();
    } else {
        startWrite();
    }
}

bool RequestImageExportOperation::confirm()
{
    if (m_phase != Confirming || workerActive()) return false;
    const auto decision = backup::Advance(m_policy, backup::Event::Approve);
    if (!decision.accepted) {
        finish(RequestImageExportError::Rejected);
        return false;
    }
    m_policy = decision.snapshot;
    return startWrite();
}

bool RequestImageExportOperation::startWrite()
{
    if (m_result.present) return false;
    if (m_cancelled) { finish(RequestImageExportError::Cancelled); return false; }
    const auto decision = backup::Advance(m_policy, backup::Event::StartWrite);
    if (!decision.accepted) { finish(RequestImageExportError::Rejected); return false; }
    auto hold = m_services.hold ? m_services.hold() : nullptr;
    if (!m_io_task || (m_services.hold && !hold)) { finish(RequestImageExportError::Rejected); return false; }
    m_policy = decision.snapshot;
    m_phase = Writing;
    const auto writer = m_services.files->write;
    const auto target = m_policy.target;
    const bool approved = m_policy.destination_approved;
    const auto pixels = m_image;
    const auto share_request = m_share_request;
    const bool started = m_io_task->tryRun(
        [writer, target, approved, pixels, share_request, hold] {
            return writer(target, approved, pixels, share_request);
        },
        [this, share_request](backup::WriteResult result) { onWritten(std::move(result), share_request); },
        [this](std::exception_ptr failure) {
            if (m_result.present) return;
            try { std::rethrow_exception(failure); }
            catch (const execution::NotStarted&) { finish(RequestImageExportError::Rejected); return; }
            catch (...) {}
            // A thrown native writer can have installed a file.
            finish(RequestImageExportError::Unknown, requestshare::Error::None, false, true);
        });
    if (!started) {
        finish(RequestImageExportError::Rejected);
        return false;
    }
    Q_EMIT changed();
    return true;
}

void RequestImageExportOperation::onWritten(backup::WriteResult result, const std::shared_ptr<requestshare::Request>& share_request)
{
    if (m_result.present) return;
    m_policy = backup::Advance(m_policy, backup::Event::Written, {}, result).snapshot;
    if (result.error == backup::Error::None) {
        if (!share_request || !share_request->accepted()) {
            finish(RequestImageExportError::Unknown, requestshare::Error::None, false, true);
            return;
        }
        finish(RequestImageExportError::None, requestshare::Error::None, true);
        return;
    }
    if (m_cancelled && (!share_request || !share_request->accepted())) {
        finish(RequestImageExportError::Cancelled);
        return;
    }
    if (share_request && !share_request->accepted() && !share_request->current() && result.error == backup::Error::Changed) {
        finish(RequestImageExportError::Source, requestshare::Error::Changed);
        return;
    }
    finish(FileError(result.error), requestshare::Error::None, false, result.error == backup::Error::Unknown);
}

bool RequestImageExportOperation::cancel()
{
    if (m_result.present || std::exchange(m_cancelled, true)) return false;
    if (m_share_request) m_share_request->revoke();
    if (workerActive()) {
        m_phase = Cancelling;
        Q_EMIT changed();
    } else {
        finish(RequestImageExportError::Cancelled);
    }
    return true;
}

void RequestImageExportOperation::chooserFailed()
{
    if (m_phase != Choosing) return;
    finish(RequestImageExportError::Chooser);
}
