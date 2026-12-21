// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#include <qml/models/walletvalidationmodel.h>
#include <qml/executor.h>
#include <qml/walletcreation.h>
#include <qml/guithread.h>
#include <interfaces/node.h>
#include <key_io.h>
#include <QCoreApplication>
#include <QFileInfo>
#include <QPointer>
#include <QUrl>
#include <stdexcept>
#include <utility>
WalletValidationModel::WalletValidationModel(interfaces::Node& node, guithread::Post post, QObject* parent,
    std::shared_ptr<std::atomic_bool> names_ready, std::shared_ptr<WalletNameList> manager,
    std::shared_ptr<std::atomic_bool> shutdown_gate, bool strict_name, Queues queues, walletcreation::HistoryStart history_start)
    : QObject(parent), m_node(node), m_names_ready(std::move(names_ready)), m_manager(std::move(manager)),
      m_post(std::move(post)), m_queues(std::move(queues)), m_history_start_read(std::move(history_start)),
      m_closed(std::move(shutdown_gate)), m_strict_name(strict_name)
{
    Q_ASSERT(m_queues.core && m_queues.outcomes);
    m_bridge = guithread::MakeGuiObject();
    if (!m_post) m_post = [bridge = m_bridge](auto turn) { QMetaObject::invokeMethod(bridge.get(), std::move(turn), Qt::QueuedConnection); };
    m_task = std::make_unique<execution::AsyncTask>(
        [core = m_queues.core](std::function<void()> fn) { return core && core->post(std::move(fn)); },
        std::function<void()>{},
        m_post);
    refresh();
}
WalletValidationModel::~WalletValidationModel() { close(); }
void WalletValidationModel::close() { m_closed = true; m_pending = false; m_ready = false; if (m_task) m_task->close(); m_task.reset(); m_manager.reset(); }
void WalletValidationModel::setName(const QString& value) { if (m_closed || m_name == value) return; m_name = value; const QPointer<WalletValidationModel> guard{this}; refresh(); if (guard) Q_EMIT inputChanged(); }
void WalletValidationModel::setXpub(const QString& value) { if (m_closed || m_xpub == value) return; m_xpub = value; const QPointer<WalletValidationModel> guard{this}; refresh(); if (guard) Q_EMIT inputChanged(); }
void WalletValidationModel::setAddressType(const QString& value) { if (m_closed || m_address_type == value) return; m_address_type = value; const QPointer<WalletValidationModel> guard{this}; refresh(); if (guard) Q_EMIT inputChanged(); }
void WalletValidationModel::setPath(const QString& value) { if (m_closed || m_path == value) return; m_path = value; const QPointer<WalletValidationModel> guard{this}; refresh(); if (guard) Q_EMIT inputChanged(); }
void WalletValidationModel::refresh()
{
    if (m_closed || !m_task) return;
    m_pending = true; m_ready = false; m_error.clear();
    const QPointer<WalletValidationModel> guard{this};
    auto work = [name = m_name, xpub = m_xpub, address_type = m_address_type, path = m_path,
                 node = &m_node, ready = m_names_ready, manager = m_manager, gate = m_closed.shared(),
                 strict = m_strict_name, history_start = m_history_start_read](const std::atomic_bool& cancelled) {
        if (cancelled.load(std::memory_order_acquire) || (gate && gate->load())) {
            throw execution::NotStarted{execution::NotStarted::Cause::Cancelled};
        }
        Result result;
        if (name.size() > 32768 || path.size() > 32768 || xpub.size() > walletcreation::MAX_WATCH_ONLY_IMPORT || address_type.size() > 16) {
            throw std::length_error("Wallet form input is too long");
        }
        walletcreation::Request request; request.submitted_name = name; request.encrypt = false; request.legacy_normalize = !strict;
        result.name_error = ready && !ready->load() ? QCoreApplication::translate("WalletCreationModel", "Wallets are still loading. Try again in a moment.")
            : walletcreation::Validate(request, walletcreation::ReadInfo(*node, request, manager)).error.message;
        // An extended public key, descriptors or listdescriptors JSON.
        result.watch_only = walletcreation::SummarizeWatchOnly(walletcreation::ParseWatchOnly(xpub, address_type));
        result.xpub_valid = result.watch_only.valid;
        // The node prunes and syncs, so this is read again with each check.
        if (history_start && result.watch_only.valid && result.watch_only.needs_birth_date) {
            result.history_start = history_start().value_or(-1);
        }
        const QUrl url(path);
        result.normalized_path = path.isEmpty() ? QString{} : QFileInfo(url.isLocalFile() ? url.toLocalFile() : path).absoluteFilePath();
        result.path_exists = !result.normalized_path.isEmpty() && QFileInfo::exists(result.normalized_path);
        return result;
    };
    const bool accepted = m_task->replace(
        std::move(work),
        [guard](Result result) { if (guard) guard->applyResult(std::move(result)); },
        [guard](std::exception_ptr) { if (guard) guard->applyFailure(); });
    if (!accepted) {
        applyFailure();
        return;
    }
    Q_EMIT changed();
}

void WalletValidationModel::applyResult(Result result)
{
    if (m_closed) return;
    m_pending = false; m_ready = true;
    m_error.clear();
    m_name_error = std::move(result.name_error);
    m_xpub_valid = result.xpub_valid;
    m_watch_only = std::move(result.watch_only);
    m_history_start = result.history_start;
    m_path_exists = result.path_exists;
    Q_EMIT changed();
}

void WalletValidationModel::applyFailure()
{
    if (m_closed) return;
    m_pending = false; m_ready = false;
    m_error = tr("Wallet form could not be checked.");
    m_name_error.clear();
    m_xpub_valid = false;
    m_watch_only = {};
    m_history_start = -1;
    m_path_exists = false;
    Q_EMIT changed();
}
