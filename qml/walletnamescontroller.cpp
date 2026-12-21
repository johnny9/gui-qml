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
        m_services.utility, std::function<void()>{}, m_services.post);
    m_write_task = std::make_unique<execution::AsyncTask>(
        m_services.utility, std::function<void()>{}, m_services.post);
}

QString WalletNamesController::displayName(const QString& name) const
{
    if (!m_names) return walletidentity::Display(name);
    const auto found = m_names->names.find(name);
    return found != m_names->names.end() && !found->second.isEmpty() ? found->second : walletidentity::Display(name);
}

bool WalletNamesController::setDisplayName(const QString& name, const QString& display_name)
{
    if (m_closed || !m_write_task || m_write_task->busy() || !m_services.utility
        || name.size() > 32768 || display_name.size() > 32768) {
        return false;
    }
    const auto alias = display_name.trimmed();
    m_write_succeeded = false;
    m_write_error.clear();
    const QPointer<WalletNamesController> guard{this};
    const bool started = m_write_task->tryRun(
        [name, alias] {
            WriteResult result;
            QSettings settings;
            walletidentity::WriteAlias(settings, name, alias);
            settings.sync();
            result.saved = settings.status() == QSettings::NoError;
            if (!result.saved) result.error = tr("Wallet display name could not be saved.");
            return result;
        },
        [guard](WriteResult result) {
            if (guard) guard->publishWrite(std::move(result));
        },
        [guard](std::exception_ptr) {
            if (guard) guard->publishWrite({WalletNamesController::tr("The wallet name may not have been saved."), false});
        });
    if (!started) m_write_error = tr("The wallet name could not be saved. Try again.");
    Q_EMIT nameWriteChanged();
    return started;
}

void WalletNamesController::publishWrite(WriteResult result)
{
    if (m_closed) return;
    m_write_succeeded = result.saved;
    m_write_error = std::move(result.error);
    const QPointer<WalletNamesController> guard{this};
    if (m_write_succeeded) refresh();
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
    m_names = std::move(aliases);
    m_home_path = m_names->home;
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
    if (m_closed || locationPending()) return false;
    if (!wallet || wallet == m_services.empty_wallet) {
        setLocationError(tr("No wallet file is available to view."));
        return false;
    }
    if (!wallet->available()) return false;
    const auto opening = wallet->opening();
    if (!opening || !opening->available()) return false;
    const auto name = wallet->name();
    m_location_wallet = wallet;
    m_location_error.clear();
    m_location_task = std::make_unique<execution::AsyncTask>(
        opening->readPost(), std::function<void()>{}, m_services.post);
    const QPointer<WalletNamesController> guard{this};
    const bool started = m_location_task->tryRun(
        [opening, name, node = m_services.node]() -> std::optional<LocationResult> {
            return opening->readOnStrand([name, node](interfaces::Wallet&) {
                LocationResult value;
                QFileInfo path{name.isEmpty() ? QString::fromStdString(node->walletLoader().getWalletDir()) : name};
                if (!path.isAbsolute()) path = QFileInfo{QDir{QString::fromStdString(node->walletLoader().getWalletDir())}.filePath(name)};
                if (!path.exists()) { value.error = tr("Wallet file not found: %1").arg(path.absoluteFilePath()); return value; }
                value.path = path.isDir() ? path.absoluteFilePath() : path.absolutePath();
                return value;
            });
        },
        [guard](std::optional<LocationResult> result) {
            if (guard) guard->publishLocation(std::move(result));
        },
        [guard](std::exception_ptr) {
            if (guard) guard->publishLocation({});
        });
    if (!started) {
        m_location_task.reset();
        m_location_error = tr("Wallet location could not be checked.");
    }
    Q_EMIT locationChanged();
    return started;
}

void WalletNamesController::publishLocation(std::optional<LocationResult> result)
{
    m_location_task.reset();
    if (m_closed) return;
    m_location_error = result ? result->error : tr("Wallet location could not be checked.");
    const QPointer<WalletNamesController> guard{this};
    if (m_location_error.isEmpty() && m_location_wallet && m_location_wallet->available()) {
        if (!m_open_local_path(result->path)) {
            if (!guard) return;
            m_location_error = tr("Could not open wallet file location.");
        }
    } else if (m_location_error.isEmpty()) {
        m_location_error = tr("This wallet is closing.");
    }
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
    if (m_write_task) m_write_task->close();
    if (m_location_task) m_location_task->close();
    m_refresh_task.reset();
    m_write_task.reset();
    m_location_task.reset();
    m_names.reset();
    if (m_services.utility) m_services.utility->close();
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
