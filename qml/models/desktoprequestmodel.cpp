// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#include <qml/models/desktoprequestmodel.h>
#include <bitcoin-build-config.h> // IWYU pragma: keep
#ifdef ENABLE_WALLET
#include <qml/models/bitcoinurimodel.h>
#endif

#include <QCoreApplication>
#include <QDir>
#include <QFileOpenEvent>
#include <QStringList>
#include <QUrl>

#include <utility>

DesktopRequestModel::DesktopRequestModel(bool wallet_enabled, QObject* parent)
    : QObject(parent), m_wallet_enabled(wallet_enabled)
{
}

DesktopRequestModel::~DesktopRequestModel()
{
    if (QCoreApplication::instance()) QCoreApplication::instance()->removeEventFilter(this);
    close();
}

DesktopRequestModel::State DesktopRequestModel::state() const
{
    if (m_closed) return State::Stopped;
#ifdef ENABLE_WALLET
    const bool has_receiver = m_wallet_enabled && !m_factory.isNull();
#else
    const bool has_receiver = false;
#endif
    return (m_ready && (!m_wallet_enabled || has_receiver)) ? State::Ready : State::WaitingReady;
}

bool DesktopRequestModel::canInspect() const
{
#ifdef ENABLE_WALLET
    return !m_closed && m_ready && m_wallet_enabled && !m_factory.isNull()
        && !m_pending.empty() && !hasPendingRequest();
#else
    return false;
#endif
}

bool DesktopRequestModel::canDismiss() const
{
    return !m_closed && (!m_pending.empty() || !m_error.isEmpty());
}

QString DesktopRequestModel::error() const
{
    if (m_closed) return {};
    if (!m_error.isEmpty()) return m_error;
    if (!m_wallet_enabled && !m_pending.empty()) {
        return tr("Wallet support is unavailable. The request remains unapplied.");
    }
    return {};
}

bool DesktopRequestModel::hasPendingRequest() const
{
#ifdef ENABLE_WALLET
    return !m_inspection.isNull();
#else
    return false;
#endif
}

bool DesktopRequestModel::pendingRequestLoading() const
{
#ifdef ENABLE_WALLET
    return m_inspection && m_inspection->pending();
#else
    return false;
#endif
}

bool DesktopRequestModel::canContinue() const
{
#ifdef ENABLE_WALLET
    return !m_closed && m_inspection && !m_inspection->pending()
        && m_inspection->state() == PaymentImportOperation::State::Inspecting;
#else
    return false;
#endif
}

QString DesktopRequestModel::pendingRequestText() const
{
#ifdef ENABLE_WALLET
    if (m_inspection) {
        if (!m_inspection->error().isEmpty()) return m_inspection->error();
        if (m_inspection->pending()) return tr("Inspecting the desktop request…");
        if (m_inspection->sourceKind() == PaymentImportOperation::SourceKind::PaymentSource) {
            QStringList fields{m_inspection->address()};
            if (!m_inspection->publicLabel().isEmpty()) fields.push_back(m_inspection->publicLabel());
            if (m_inspection->hasAmount()) {
                fields.push_back(tr("Amount: %1 satoshis").arg(QString::number(m_inspection->amount())));
            }
            if (!m_inspection->message().isEmpty()) fields.push_back(m_inspection->message());
            return fields.join(QLatin1Char('\n'));
        }
        if (m_inspection->sourceKind() == PaymentImportOperation::SourceKind::PsbtSource) {
            return tr("A transaction is ready for inspection in a wallet.");
        }
    }
#endif
    return {};
}

size_t DesktopRequestModel::pendingBytes() const
{
    size_t total{0};
    for (const auto& item : m_pending) {
        total += static_cast<size_t>(item.value.size()) * sizeof(QChar);
    }
    return total;
}

bool DesktopRequestModel::enqueue(std::vector<desktoprequest::Input> inputs)
{
    if (m_closed || inputs.empty()) return false;
    size_t incoming_bytes{0};
    for (const auto& input : inputs) {
        if (input.value.isEmpty() || input.value.size() > desktoprequest::MAX_INPUT_CHARS) {
            m_error = tr("The desktop request is invalid.");
            Q_EMIT changed();
            return false;
        }
        incoming_bytes += static_cast<size_t>(input.value.size()) * sizeof(QChar);
    }
    if (m_pending.size() + inputs.size() > desktoprequest::MAX_PENDING
        || pendingBytes() + incoming_bytes > desktoprequest::MAX_PENDING_BYTES) {
        m_error = tr("The desktop request queue is full.");
        Q_EMIT changed();
        return false;
    }

    m_error.clear();
    for (auto& input : inputs) m_pending.push_back(std::move(input));
    const QPointer<DesktopRequestModel> self{this};
    Q_EMIT changed();
    if (!self || m_closed) return true;
    Q_EMIT requestAttention();
    if (self && !m_closed) maybeStartInspection();
    return true;
}

std::vector<desktoprequest::Input> DesktopRequestModel::pendingInputs() const
{
    return {m_pending.begin(), m_pending.end()};
}

void DesktopRequestModel::installFileOpenHandler()
{
    if (!m_closed && QCoreApplication::instance()) QCoreApplication::instance()->installEventFilter(this);
}

bool DesktopRequestModel::eventFilter(QObject*, QEvent* event)
{
    if (event->type() != QEvent::FileOpen) return false;
    if (m_closed) return true;
    const auto& open = *static_cast<QFileOpenEvent*>(event);
    desktoprequest::Input input;
    input.origin = desktoprequest::Origin::FileOpen;
    bool valid{false};
    const QString file = open.file();
    if (!file.isEmpty()) {
        if (QDir::isAbsolutePath(file)) {
            input.kind = desktoprequest::Kind::File;
            input.value = file;
            valid = true;
        }
    } else if (open.url().isValid()) {
        if (open.url().scheme().compare(QLatin1String{"bitcoin"}, Qt::CaseInsensitive) == 0) {
            input.kind = desktoprequest::Kind::Text;
            input.value = open.url().toString(QUrl::FullyEncoded);
            valid = !input.value.isEmpty();
        } else if (open.url().isLocalFile()) {
            const QString local = open.url().toLocalFile();
            if (QDir::isAbsolutePath(local)) {
                input.kind = desktoprequest::Kind::File;
                input.value = local;
                valid = true;
            }
        }
    }
    if (!valid) {
        m_error = tr("The request could not be opened. Try opening it again.");
        Q_EMIT changed();
        return true;
    }
    if (!enqueue({std::move(input)}) && !m_closed && m_error.isEmpty()) {
        m_error = tr("The request could not be opened. Try opening it again.");
        Q_EMIT changed();
    }
    return true;
}

void DesktopRequestModel::setWalletEnabled(bool enabled)
{
    if (m_closed || m_wallet_enabled == enabled) return;
    m_wallet_enabled = enabled;
    const QPointer<DesktopRequestModel> self{this};
    Q_EMIT changed();
    if (self && !m_closed) maybeStartInspection();
}

void DesktopRequestModel::setReady(bool ready)
{
    const bool next = ready && !m_closed;
    if (m_ready == next) return;
    m_ready = next;
    const QPointer<DesktopRequestModel> self{this};
    Q_EMIT changed();
    if (self && !m_closed && m_ready) maybeStartInspection();
}

void DesktopRequestModel::close()
{
    if (std::exchange(m_closed, true)) return;
    m_ready = false;
    m_pending.clear();
    m_error.clear();
#ifdef ENABLE_WALLET
    if (m_inspection) m_inspection->close();
#endif
    Q_EMIT changed();
}

void DesktopRequestModel::inspectNext()
{
    if (!canInspect()) return;
    maybeStartInspection();
}

void DesktopRequestModel::dismiss()
{
    if (!canDismiss()) return;
    m_error.clear();
    if (!m_pending.empty()) m_pending.pop_front();
    Q_EMIT changed();
}

void DesktopRequestModel::maybeStartInspection()
{
#ifdef ENABLE_WALLET
    if (m_closed || !m_ready || !m_wallet_enabled || !m_factory || m_inspection || m_pending.empty()) return;
    const auto next = std::move(m_pending.front());
    m_pending.pop_front();
    const paymentimport::Input input{
        next.kind == desktoprequest::Kind::File ? paymentimport::Input::Kind::File : paymentimport::Input::Kind::Text,
        next.value,
    };
    auto* operation = m_factory->requestImport(input, nullptr, nullptr, this);
    if (!operation) {
        m_pending.push_front(next);
        m_error = tr("The request cannot be opened right now. It is kept for later.");
        Q_EMIT changed();
        return;
    }
    m_error.clear();
    m_inspection = operation;
    connect(operation, &PaymentImportOperation::changed, this, &DesktopRequestModel::pendingRequestChanged);
    connect(operation, &QObject::destroyed, this, [this, operation] {
        if (m_inspection != operation) return;
        m_inspection = nullptr;
        const QPointer<DesktopRequestModel> self{this};
        Q_EMIT pendingRequestChanged();
        if (self && !m_closed) Q_EMIT changed();
        if (self && !m_closed) maybeStartInspection();
    });
    const QPointer<DesktopRequestModel> self{this};
    Q_EMIT pendingRequestChanged();
    if (self && !m_closed) Q_EMIT changed();
#endif
}

#ifdef ENABLE_WALLET
void DesktopRequestModel::setFactory(BitcoinUriModel* factory)
{
    if (m_closed || m_factory || !factory || !m_wallet_enabled) return;
    m_factory = factory;
    const QPointer<DesktopRequestModel> self{this};
    Q_EMIT changed();
    if (self && !m_closed) maybeStartInspection();
}

PaymentImportOperation* DesktopRequestModel::takePendingRequest(QObject* receiver)
{
    if (m_closed || !receiver || !m_inspection) return nullptr;
    const QPointer<DesktopRequestModel> self{this};
    const QPointer<PaymentImportOperation> operation{m_inspection};
    m_inspection = nullptr;
    disconnect(operation, nullptr, this, nullptr);
    operation->setParent(receiver);
    if (self) {
        Q_EMIT pendingRequestChanged();
        if (self && !m_closed) Q_EMIT changed();
        if (self && !m_closed) maybeStartInspection();
    }
    return operation;
}

void DesktopRequestModel::closePendingRequest()
{
    const QPointer<DesktopRequestModel> self{this};
    const QPointer<PaymentImportOperation> operation{m_inspection};
    m_inspection = nullptr;
    if (operation) {
        disconnect(operation, nullptr, this, nullptr);
        operation->cancel();
        if (operation) operation->deleteLater();
    }
    if (self) {
        Q_EMIT pendingRequestChanged();
        if (self && !m_closed) Q_EMIT changed();
        if (self && !m_closed) maybeStartInspection();
    }
}
#else
void DesktopRequestModel::closePendingRequest() {}
#endif
