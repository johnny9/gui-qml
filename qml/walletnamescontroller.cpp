// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/walletnamescontroller.h>

#include <qml/executor.h>
#include <qml/models/walletmodel.h>
#include <qml/walletidentity.h>

#include <interfaces/node.h>
#include <interfaces/wallet.h>

#include <stdexcept>

#include <QDesktopServices>
#include <QDir>
#include <QFileInfo>
#include <QSettings>

WalletNamesController::WalletNamesController(Services services, QObject* parent)
    : QObject(parent), m_services(std::move(services)),
      m_home_path(qEnvironmentVariable("HOME")),
      m_open_local_path([](const QString& path) { return QDesktopServices::openUrl(QUrl::fromLocalFile(path)); })
{
    m_refresh_task = std::make_unique<execution::AsyncTask>(
        [utility = m_services.utility](std::function<void()> fn) { return utility && utility->post(std::move(fn)); },
        std::function<void()>{},
        m_services.post);
}

QString WalletNamesController::displayName(const QString& name) const
{
    if (!m_names) return walletidentity::Display(name);
    const auto found = m_names->names.find(name);
    return found != m_names->names.end() && !found->second.isEmpty() ? found->second : walletidentity::Display(name);
}

bool WalletNamesController::setDisplayName(const QString& name, const QString& display_name)
{
    if (m_closed || m_write_pending || !m_services.utility || name.size() > 32768 || display_name.size() > 32768) return false;
    const auto alias = display_name.trimmed();
    const auto id = ++m_write_id;
    m_write_pending = true; m_write_error.clear();
    auto write_status = std::make_shared<WriteStatus>(); m_write_status = write_status;
    const QPointer<WalletNamesController> guard{this};
    const auto post = m_services.post;
    const bool started = m_services.utility->post([name, alias, write_status, guard, id, post] {
        WriteResult result;
        bool failed{false};
        try {
            QSettings settings;
            walletidentity::WriteAlias(settings, name, alias);
            settings.sync();
            result.saved = settings.status() == QSettings::NoError;
            if (!result.saved) result.error = tr("Wallet display name could not be saved.");
        } catch (...) {
            failed = true;
        }
        {
            std::lock_guard lock{write_status->mutex};
            write_status->ready = true;
            write_status->saved = !failed && result.saved;
            write_status->error = failed ? WalletNamesController::tr("The wallet name may not have been saved.") : result.error;
        }
        post([guard, id] { if (guard) guard->publishWrite(id); });
    });
    if (!started) { m_write_pending = false; m_write_error = tr("The wallet name could not be saved. Try again."); }
    Q_EMIT nameWriteChanged(); return started;
}

bool WalletNamesController::nameWriteSucceeded() const
{
    if (!m_write_status) return false;
    std::lock_guard lock{m_write_status->mutex}; return m_write_status->ready && m_write_status->saved;
}

QString WalletNamesController::nameWriteError() const
{
    if (m_write_status) { std::lock_guard lock{m_write_status->mutex}; if (m_write_status->ready) return m_write_status->error; }
    return m_write_error;
}

void WalletNamesController::publishWrite(quint64 id)
{
    if (m_closed || id != m_write_id || !m_write_pending) return;
    m_write_pending = false; m_write_error = nameWriteError();
    const QPointer<WalletNamesController> guard{this};
    if (nameWriteSucceeded()) refresh();
    if (guard) Q_EMIT nameWriteChanged();
}

void WalletNamesController::refresh()
{
    if (m_closed || !m_refresh_task) return;
    const QPointer<WalletNamesController> guard{this};
    m_refresh_task->refresh(
        [] {
            auto result = std::make_shared<Aliases>();
            QSettings settings;
            result->names = walletidentity::ReadAliases(settings);
            if (settings.status() != QSettings::NoError) throw std::runtime_error("Wallet aliases could not be read");
            result->home = QDir::homePath();
            return std::shared_ptr<const Aliases>{std::move(result)};
        },
        [guard](std::shared_ptr<const Aliases> aliases) {
            if (guard) guard->publishAliases(std::move(aliases));
        },
        [guard](std::exception_ptr) {
            if (guard && !guard->m_closed) Q_EMIT guard->namesChanged();
        });
}

void WalletNamesController::publishAliases(std::shared_ptr<const Aliases> aliases)
{
    if (m_closed) return;
    if (!aliases) { Q_EMIT namesChanged(); return; }
    m_names = std::move(aliases); m_home_path = m_names->home;
    applyAliases();
}

void WalletNamesController::applyAliases()
{
    if (m_closed || !m_services.next_wallet) return;
    const QPointer<WalletNamesController> guard{this};
    WalletModel* cursor{nullptr};
    while (auto* wallet = m_services.next_wallet(cursor)) {
        cursor = wallet;
        apply(wallet);
        if (!guard || m_closed) return;
    }
    Q_EMIT namesChanged();
}

void WalletNamesController::apply(WalletModel* wallet) const
{
    if (wallet) wallet->setDisplayName(displayName(wallet->name()));
}

bool WalletNamesController::openLocation(WalletModel* wallet)
{
    if (m_closed || m_location_pending) return false;
    if (!wallet || wallet == m_services.empty_wallet) {
        setLocationError(tr("No wallet file is available to view."));
        return false;
    }
    if (!wallet->available()) return false;
    const auto opening = wallet->opening();
    const auto action = opening->startAction(); if (!action) return false;
    const auto name = wallet->name();
    const auto id = ++m_location_id;
    m_location_wallet = wallet; m_location_pending = true; m_location_error.clear();
    const QPointer<WalletNamesController> guard{this};
    const auto post = m_services.post;
    const bool started = opening->actionPost(action)([opening, name, node = m_services.node, guard, id, post] {
        std::optional<LocationResult> result;
        try {
            result = opening->withWallet([name, node](interfaces::Wallet&) {
                LocationResult value;
                QFileInfo path{name.isEmpty() ? QString::fromStdString(node->walletLoader().getWalletDir()) : name};
                if (!path.isAbsolute()) path = QFileInfo{QDir{QString::fromStdString(node->walletLoader().getWalletDir())}.filePath(name)};
                if (!path.exists()) { value.error = tr("Wallet file not found: %1").arg(path.absoluteFilePath()); return value; }
                value.path = path.isDir() ? path.absoluteFilePath() : path.absolutePath();
                return value;
            });
        } catch (...) {}
        post([guard, id, result = std::move(result)]() mutable {
            if (guard) guard->publishLocation(id, std::move(result));
        });
    });
    if (!started) { m_location_pending = false; m_location_error = tr("Wallet location could not be checked."); }
    Q_EMIT locationChanged(); return started;
}

void WalletNamesController::publishLocation(quint64 id, std::optional<LocationResult> result)
{
    if (m_closed || id != m_location_id || !m_location_pending) return;
    m_location_pending = false;
    m_location_error = result ? result->error : tr("Wallet location could not be checked.");
    const QPointer<WalletNamesController> guard{this};
    if (m_location_error.isEmpty() && m_location_wallet && m_location_wallet->available()) {
        if (!m_open_local_path(result->path)) { if (!guard) return; m_location_error = tr("Could not open wallet file location."); }
    } else if (m_location_error.isEmpty()) m_location_error = tr("This wallet is closing.");
    if (guard) Q_EMIT locationChanged();
}

void WalletNamesController::clearLocationError() { setLocationError({}); }

void WalletNamesController::setLocationError(const QString& error)
{
    if (m_location_error == error) return;
    m_location_error = error;
    Q_EMIT locationChanged();
}

void WalletNamesController::close()
{
    if (m_closed) return;
    m_closed = true;
    if (m_refresh_task) m_refresh_task->close();
    m_refresh_task.reset(); m_names.reset();
    m_write_pending = false;
    m_location_pending = false;
    if (m_services.utility) {
        m_services.utility->close();
        if (m_services.outcomes) {
            m_services.utility->whenDrained([outcomes = m_services.outcomes] { outcomes->close(); });
        }
    } else if (m_services.outcomes) {
        m_services.outcomes->close();
    }
}

QUrl WalletNamesController::fileUrlInFolder(const QUrl& folder, const QString& file_name) const
{
    // QDir::filePath joins strings; QUrl::fromLocalFile keeps Windows drive paths valid.
    return QUrl::fromLocalFile(QDir(folder.toLocalFile()).filePath(file_name));
}

QUrl WalletNamesController::folderUrlOfFile(const QUrl& file) const
{
    if (!file.isLocalFile()) return {};
    return file.adjusted(QUrl::RemoveFilename | QUrl::StripTrailingSlash);
}
