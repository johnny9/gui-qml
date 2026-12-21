// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#include <qml/models/requestsharingmodel.h>
#include <qml/guithread.h>

#include <QQmlEngine>
#include <QUuid>

#include <utility>

namespace {
bool Current(const requestshare::Source& source)
{
    try { return source.current && source.current(); }
    catch (...) { return false; }
}
bool ValidQrImage(const QImage& image)
{
    return !image.isNull() && image.width() > 1 && image.width() == image.height() && image.width() <= 736;
}
} // namespace

ShareOperation::ShareOperation(requestshare::Kind kind, int64_t request_id, requestshare::Services services,
    std::shared_ptr<requestshare::View> view, std::optional<requestshare::Source> expected, QImage cached_image, QObject* parent)
    : QObject(parent),
      m_id(QUuid::createUuid().toString(QUuid::WithoutBraces)),
      m_kind(kind),
      m_request_id(request_id),
      m_services(std::move(services)),
      m_post(guithread::ReliablePost(m_services.post)),
      m_view(std::move(view)),
      m_view_id(m_view ? m_view->view_id.load() : 0),
      m_input_revision(m_view && m_view->input_counter ? m_view->input_counter->load() : 0),
      m_expected(std::move(expected)),
      m_cached_image(std::move(cached_image))
{
    m_result.operationId = m_id;
    m_result.requestId = QString::number(m_request_id);
    if (m_services.work_queue) {
        m_render_task = std::make_unique<execution::AsyncTask>(m_services.work_queue, std::function<void()>{}, m_post);
    }

    auto hold = m_services.hold ? m_services.hold() : nullptr;
    if (m_services.hold && !hold) { finish(requestshare::Delivery::Failed, requestshare::Error::Rejected); return; }
    if (!m_view || m_view->interest.load() != requestshare::View::Interest::Active || m_view->view_id.load() != m_view_id) {
        finish(requestshare::Delivery::Failed, requestshare::Error::Inactive);
        return;
    }
    if (m_expected && m_expected->error != requestshare::Error::None) {
        finish(requestshare::Delivery::Failed, m_expected->error);
        return;
    }
    if (!m_view->active(m_view_id, m_input_revision)) {
        finish(requestshare::Delivery::Failed, requestshare::Error::Inactive);
        return;
    }
    if (m_expected && (!m_expected->current || !m_expected->current())) {
        finish(requestshare::Delivery::Failed, requestshare::Error::Changed);
        return;
    }
    if (!m_services.read || !m_services.deliver || (m_kind == requestshare::Kind::Qr && !m_services.render)) {
        finish(requestshare::Delivery::Failed, requestshare::Error::Rejected);
        return;
    }

    const QPointer<ShareOperation> observer{this};
    const auto post = m_post;
    // Hold only the worker read, never the queued GUI callback.
    const auto submitted = m_services.read(m_request_id, [observer, post, hold](requestshare::Source source) mutable {
        hold.reset();
        post([observer, source = std::move(source)]() mutable {
            if (observer) observer->onRead(std::move(source));
        });
    });
    if (!submitted) finish(requestshare::Delivery::Failed, requestshare::Error::Rejected);
}

ShareOperation::~ShareOperation()
{
    m_cancelled = true;
    if (m_share_request) m_share_request->revoke();
    if (m_render_task) m_render_task->close();
}

void ShareOperation::onRead(requestshare::Source source)
{
    if (m_result.present) return;
    if (m_cancelled) { finish(requestshare::Delivery::Failed, requestshare::Error::Cancelled); return; }
    if (source.error != requestshare::Error::None) { finish(requestshare::Delivery::Failed, source.error); return; }
    if (!source.opening || source.request_id != m_request_id || source.record_revision == 0) {
        finish(requestshare::Delivery::Failed, requestshare::Error::Changed);
        return;
    }
    if (m_expected && (m_expected->opening != source.opening || m_expected->request_id != source.request_id ||
        m_expected->record_revision != source.record_revision || m_expected->payload != source.payload)) {
        finish(requestshare::Delivery::Failed, requestshare::Error::Changed);
        return;
    }
    if (source.payload.isEmpty() || !source.current) {
        finish(requestshare::Delivery::Failed, requestshare::Error::Missing);
        return;
    }
    if (source.payload.size() > 16'384) {
        finish(requestshare::Delivery::Failed, requestshare::Error::Oversize);
        return;
    }
    m_result.requestId = QString::number(source.request_id);
    if (m_kind == requestshare::Kind::Uri) {
        authorizeAndDeliver(std::move(source), {});
        return;
    }
    if (!m_cached_image.isNull() && m_expected &&
        m_expected->record_revision == source.record_revision &&
        m_expected->payload == source.payload) {
        authorizeAndDeliver(std::move(source), std::move(m_cached_image));
        return;
    }
    auto hold = m_services.hold ? m_services.hold() : nullptr;
    if (!m_render_task || (m_services.hold && !hold)) {
        finish(requestshare::Delivery::Failed, requestshare::Error::Rejected);
        return;
    }
    m_phase = Preparing;
    const QPointer<ShareOperation> observer{this};
    Q_EMIT changed();
    if (!observer || m_result.present) return;
    if (m_cancelled) { finish(requestshare::Delivery::Failed, requestshare::Error::Cancelled); return; }

    const auto payload = source.payload;
    const auto render = m_services.render;
    const bool started = m_render_task->tryRun(
        [render, payload, hold] { return render(payload); },
        [this, source = std::move(source)](QImage image) mutable {
            if (m_result.present) return;
            if (m_cancelled) { finish(requestshare::Delivery::Failed, requestshare::Error::Cancelled); return; }
            if (!ValidQrImage(image)) { finish(requestshare::Delivery::Failed, requestshare::Error::QrEncoding); return; }
            authorizeAndDeliver(std::move(source), std::move(image));
        },
        [this](std::exception_ptr) {
            if (!m_result.present) finish(requestshare::Delivery::Failed, requestshare::Error::QrEncoding);
        });
    if (!started && observer && !m_result.present) {
        finish(requestshare::Delivery::Failed, requestshare::Error::Rejected);
    }
}

void ShareOperation::authorizeAndDeliver(requestshare::Source source, QImage image)
{
    if (m_result.present) return;
    m_share_request = std::make_shared<requestshare::Request>(source, m_view, m_view_id, m_input_revision);
    if (m_cancelled) m_share_request->revoke();
    if (!m_share_request->acceptWork()) {
        finish(requestshare::Delivery::Failed, m_cancelled ? requestshare::Error::Cancelled : requestshare::Error::Changed);
        return;
    }
    m_phase = Delivering;
    m_result.accepted = true;
    const QPointer<ShareOperation> observer{this};
    Q_EMIT changed();
    if (!observer || m_result.present) return;
    try {
        const auto outcome = m_services.deliver(m_kind, source.payload, image);
        finish(outcome,
            outcome == requestshare::Delivery::Accepted ? requestshare::Error::None
                : outcome == requestshare::Delivery::Unknown ? requestshare::Error::Unknown
                : requestshare::Error::Native,
            outcome == requestshare::Delivery::Accepted);
    } catch (...) {
        finish(requestshare::Delivery::Unknown, requestshare::Error::Unknown);
    }
}

void ShareOperation::finish(requestshare::Delivery outcome, requestshare::Error failure, bool performed)
{
    if (m_result.present) return;
    m_result.present = true;
    m_result.accepted = m_share_request && m_share_request->accepted();
    m_result.performed = performed;
    m_result.outcomeKnown = outcome != requestshare::Delivery::Unknown;
    m_error = failure;
    if (outcome == requestshare::Delivery::Unknown) m_phase = OutcomeUnknown;
    else if (performed) m_phase = Completed;
    else if (failure == requestshare::Error::Cancelled) m_phase = Cancelled;
    else m_phase = Failed;
    Q_EMIT changed();
}

void ShareOperation::cancel()
{
    if (m_result.present || std::exchange(m_cancelled, true)) return;
    if (m_share_request) m_share_request->revoke();
    if (m_render_task) m_render_task->close();
    finish(requestshare::Delivery::Failed, requestshare::Error::Cancelled);
}

struct RequestSharingModel::Cache {
    requestshare::Source source;
    QImage image;
    requestshare::Error qr_error{requestshare::Error::None};
};

RequestSharingModel::RequestSharingModel(int64_t id, requestshare::Services services, std::shared_ptr<std::atomic_bool> input,
    QObject* parent, std::shared_ptr<std::atomic<uint64_t>> input_counter)
    : QObject(parent), m_request_id(id), m_services(std::move(services)), m_view(std::make_shared<requestshare::View>())
{
    if (parent) m_gui_engine = qmlEngine(parent);
    m_services.post = guithread::ReliablePost(std::move(m_services.post));
    m_view->input = std::move(input);
    m_view->input_counter = std::move(input_counter);
    if (m_services.work_queue) {
        m_render_task = std::make_unique<execution::AsyncTask>(m_services.work_queue, std::function<void()>{}, m_services.post);
    }
}

RequestSharingModel::~RequestSharingModel()
{
    m_view->close();
    if (m_render_task) m_render_task->close();
}

RequestSharingModel::State RequestSharingModel::phase() const { return static_cast<State>(m_view->interest.load()); }
bool RequestSharingModel::active() const { return phase() == Active; }

SharingError::Code RequestSharingModel::error() const
{
    if (phase() == Closed) return requestshare::Error::Closed;
    if (phase() != Active) return requestshare::Error::Inactive;
    if (m_cache && m_cache->source.error != requestshare::Error::None) return m_cache->source.error;
    if (!m_view->active(m_view->view_id.load())) return requestshare::Error::Inactive;
    if (!m_cache) return requestshare::Error::Rejected;
    if (!Current(m_cache->source)) return requestshare::Error::Changed;
    return m_cache->qr_error;
}

bool RequestSharingModel::canCopyUri() const
{
    return m_cache && m_view->active(m_view->view_id.load()) && m_cache->source.error == requestshare::Error::None &&
        !m_cache->source.payload.isEmpty() && Current(m_cache->source);
}

bool RequestSharingModel::canCopyQr() const { return canCopyUri() && m_cache->qr_error == requestshare::Error::None && !m_cache->image.isNull(); }
QString RequestSharingModel::disabledReason() const { return requestshare::ErrorText(error()); }
QString RequestSharingModel::paymentUri() const { return m_cache ? m_cache->source.payload : QString{}; }
QImage RequestSharingModel::image() const { return canCopyQr() ? m_cache->image : QImage{}; }

void RequestSharingModel::setActive(bool enabled)
{
    const auto old = phase();
    if (!enabled && m_qr_export && m_qr_export->busy()) m_qr_export->cancel();
    if (!m_view->setActive(enabled) || old == phase()) return;
    if (enabled) refresh();
    Q_EMIT changed();
}

void RequestSharingModel::refresh()
{
    if (phase() == Closed || !active()) return;
    if (m_refresh_pending) { m_refresh_again = true; return; }
    m_refresh_pending = true;
    const auto view_id = m_view->view_id.load();
    const QPointer<RequestSharingModel> observer{this};
    const auto post = m_services.post;
    if (!m_services.read) {
        auto cache = std::make_shared<Cache>();
        cache->source.error = requestshare::Error::Rejected;
        post([observer, cache = std::move(cache), view_id] { if (observer) observer->publish(cache, view_id); });
        return;
    }
    const auto submitted = m_services.read(m_request_id, [observer, post, view_id](requestshare::Source source) mutable {
        post([observer, source = std::move(source), view_id]() mutable {
            if (observer) observer->onReadDone(std::move(source), view_id);
        });
    });
    if (!submitted) {
        auto cache = std::make_shared<Cache>();
        cache->source.error = requestshare::Error::Rejected;
        post([observer, cache = std::move(cache), view_id] { if (observer) observer->publish(cache, view_id); });
    }
}

void RequestSharingModel::onReadDone(requestshare::Source source, uint64_t view_id)
{
    if (phase() == Closed) { m_refresh_pending = false; return; }
    auto cache = std::make_shared<Cache>();
    cache->source = std::move(source);
    if (cache->source.error != requestshare::Error::None) { publish(std::move(cache), view_id); return; }
    if (!cache->source.opening || cache->source.request_id != m_request_id || cache->source.record_revision == 0) {
        cache->source.error = requestshare::Error::Changed;
        publish(std::move(cache), view_id);
        return;
    }
    if (cache->source.payload.isEmpty()) { cache->source.error = requestshare::Error::Missing; publish(std::move(cache), view_id); return; }
    if (cache->source.payload.size() > 16'384) { cache->source.error = requestshare::Error::Oversize; publish(std::move(cache), view_id); return; }
    if (!m_render_task) { cache->qr_error = requestshare::Error::Rejected; publish(std::move(cache), view_id); return; }

    const auto render = m_services.render;
    const auto payload = cache->source.payload;
    const bool started = m_render_task->replace(
        [render, payload] { return render ? render(payload) : QImage{}; },
        [this, cache, view_id](QImage image) mutable {
            if (ValidQrImage(image)) cache->image = std::move(image);
            else cache->qr_error = requestshare::Error::QrEncoding;
            publish(std::move(cache), view_id);
        },
        [this, cache, view_id](std::exception_ptr) mutable {
            cache->qr_error = requestshare::Error::QrEncoding;
            publish(std::move(cache), view_id);
        });
    if (!started) {
        cache->qr_error = requestshare::Error::Rejected;
        publish(std::move(cache), view_id);
    }
}

void RequestSharingModel::publish(std::shared_ptr<const Cache> cache, uint64_t view_id)
{
    m_refresh_pending = false;
    if (phase() == Closed) return;
    if (m_view->view_id.load() == view_id) m_cache = std::move(cache);
    const bool again = std::exchange(m_refresh_again, false) || view_id != m_view->view_id.load();
    const QPointer<RequestSharingModel> guard{this};
    Q_EMIT changed();
    if (guard && again && active()) refresh();
}

ShareOperation* RequestSharingModel::copy(requestshare::Kind kind)
{
    requestshare::Source expected;
    QImage cached_image;
    if (m_cache) {
        expected = m_cache->source;
        if (kind == requestshare::Kind::Qr && m_cache->qr_error == requestshare::Error::None) {
            cached_image = m_cache->image;
        }
    } else {
        expected.error = requestshare::Error::Rejected;
    }
    const auto operation = new ShareOperation(kind, m_request_id, m_services, m_view, std::move(expected), std::move(cached_image));
    QQmlEngine::setObjectOwnership(operation, QQmlEngine::JavaScriptOwnership);
    m_last = operation;
    if (auto* engine = m_gui_engine ? m_gui_engine.data() : qmlEngine(this)) m_last_script = engine->newQObject(operation);
    else m_last_script = {};
    const QPointer<ShareOperation> op_ref{operation};
    Q_EMIT changed();
    return op_ref;
}

ShareOperation* RequestSharingModel::copyUri() { return copy(requestshare::Kind::Uri); }
ShareOperation* RequestSharingModel::copyQr() { return copy(requestshare::Kind::Qr); }

RequestImageExportOperation* RequestSharingModel::beginQrExport()
{
    requestshare::Source expected;
    if (m_cache) expected = m_cache->source;
    else expected.error = requestshare::Error::Rejected;
    if (m_qr_export) {
        if (m_qr_export->busy()) m_qr_export->cancel();
        m_qr_export->deleteLater();
    }
    const auto operation = new RequestImageExportOperation(m_request_id, m_services, m_view, std::move(expected));
    operation->setParent(this);
    m_qr_export = operation;
    Q_EMIT qrExportChanged();
    return operation;
}

void RequestSharingModel::close()
{
    if (phase() == Closed) return;
    m_view->close();
    if (m_render_task) m_render_task->close();
    m_cache.reset();
    m_last_script = {};
    Q_EMIT changed();
}
