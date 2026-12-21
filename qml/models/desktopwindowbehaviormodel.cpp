// Copyright (c) 2021-2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/models/desktopwindowbehaviormodel.h>
#include <qml/executor.h>
#include <qml/settingsnamespace.h>

#include <QPointer>
#include <QSettings>

#include <stdexcept>
#include <utility>

DesktopWindowBehaviorModel::DesktopWindowBehaviorModel(bool desktop_platform, guithread::Post post, Store store, QObject* parent,
                                                       std::shared_ptr<execution::WorkerQueue> utility, bool owns_queue,
                                                       bool watch_files)
    : QObject(parent),
      m_post(guithread::ReliablePost(std::move(post))),
      m_store(std::move(store)),
      m_utility(std::move(utility)),
      m_owns_utility(owns_queue),
      m_watch_files(watch_files),
      m_desktop_platform(desktop_platform)
{
    if (!m_utility) throw std::invalid_argument("DesktopWindowBehaviorModel requires a utility queue");
    const bool public_store = !m_store.read && !m_store.write && !m_store.write_fields;
    const auto identity = UiPreferencesNamespace::Capture();
    const auto open = [identity] { return OpenPreferences(identity); };
    if (!m_store.read) {
        m_store.read = [open] {
            const auto owner = open();
            QSettings& settings = *owner;
            settings.sync();
            Values values{
                !settings.value(KEY_HIDE_TRAY_ICON, false).toBool(),
                settings.value(KEY_MINIMIZE_TO_TRAY, false).toBool(),
                settings.value(KEY_MINIMIZE_ON_CLOSE, false).toBool()};
            if (!values.show_tray && values.minimize_tray) {
                values.minimize_tray = false;
                settings.setValue(KEY_MINIMIZE_TO_TRAY, false);
                settings.sync();
            }
            if (settings.status() != QSettings::NoError) throw std::runtime_error("Desktop preferences could not be read");
            return values;
        };
    }
    if (!m_store.write && !m_store.write_fields) {
        m_store.write_fields = [open](Values values, unsigned fields) {
            const auto owner = open();
            QSettings& settings = *owner;
            settings.sync();
            if (settings.status() != QSettings::NoError) throw std::runtime_error("Desktop preferences could not be read before saving");
            if (fields & 1) settings.setValue(KEY_HIDE_TRAY_ICON, !values.show_tray);
            if (fields & 2) settings.setValue(KEY_MINIMIZE_TO_TRAY, values.minimize_tray);
            if (fields & 4) settings.setValue(KEY_MINIMIZE_ON_CLOSE, values.minimize_close);
            settings.sync();
            if (settings.status() != QSettings::NoError) throw std::runtime_error("Desktop preferences could not be saved");
            return Values{
                !settings.value(KEY_HIDE_TRAY_ICON, false).toBool(),
                settings.value(KEY_MINIMIZE_TO_TRAY, false).toBool(),
                settings.value(KEY_MINIMIZE_ON_CLOSE, false).toBool()};
        };
    }
    if (!m_store.watch_paths) {
        m_store.watch_paths = [public_store, open, watch_files] {
            if (!public_store || !watch_files) return preferences::WatchPaths{};
            const auto settings = open();
            return preferences::Paths(*settings);
        };
    }
    if (!desktop_platform) apply({false, false, false});
    submit({}, true);
}

DesktopWindowBehaviorModel::~DesktopWindowBehaviorModel() { close(); }

void DesktopWindowBehaviorModel::retryPersistence()
{
    if (m_stopping || m_pending > 0) return;
    refreshSettings();
}

void DesktopWindowBehaviorModel::refreshSettings()
{
    if (m_stopping) return;
    m_refresh_requested = true;
    finishRefresh();
}

void DesktopWindowBehaviorModel::finishRefresh()
{
    if (m_stopping || m_pending > 0 || !m_refresh_requested) return;
    m_refresh_requested = false;
    submit({}, true);
}

void DesktopWindowBehaviorModel::close()
{
    if (std::exchange(m_stopping, true)) return;
    m_watch.stop();
    if (m_owns_utility) m_utility->close();
}

bool DesktopWindowBehaviorModel::submit(Values values, bool load, unsigned fields)
{
    if (m_stopping) return false;
    const auto id = ++m_latest_id;
    const QPointer<DesktopWindowBehaviorModel> observer{this};
    const bool started = m_utility->post([store = m_store, values, load, fields, post = m_post, observer, id] {
        std::optional<Result> result;
        try {
            const auto watch = store.watch_paths();
            Values actual;
            if (load) actual = store.read();
            else if (store.write_fields) actual = store.write_fields(values, fields);
            else {
                store.write(values);
                actual = values;
            }
            result = Result{actual, watch};
        } catch (...) {
        }
        post([observer, id, load, result = std::move(result)]() mutable {
            if (observer && !observer->m_stopping) observer->publish(id, load, std::move(result));
        });
    });
    if (!started) {
        m_error = tr("Desktop preferences could not be saved. Try again.");
        Q_EMIT settingsStateChanged();
        return false;
    }
    ++m_pending;
    m_error.clear();
    const QPointer<DesktopWindowBehaviorModel> guard{this};
    if (!load) apply(values);
    if (guard) Q_EMIT settingsStateChanged();
    return true;
}

void DesktopWindowBehaviorModel::publish(quint64 id, bool load, std::optional<Result> result)
{
    if (m_pending > 0) --m_pending;
    const QPointer<DesktopWindowBehaviorModel> guard{this};
    if (id == m_latest_id) {
        if (!result) {
            m_error = load ? tr("Desktop preferences could not be read.") : tr("Desktop preferences could not be saved.");
        } else {
            m_error.clear();
            if (m_watch_files) m_watch.update(result->watch);
            if (load) m_ready = true;
            apply(m_desktop_platform ? result->values : Values{false, false, false});
        }
    }
    if (guard) Q_EMIT settingsStateChanged();
    if (guard && !m_stopping) finishRefresh();
}

void DesktopWindowBehaviorModel::apply(Values values)
{
    values.minimize_tray = values.minimize_tray && values.show_tray;
    const auto revision = m_latest_id;
    const QPointer<DesktopWindowBehaviorModel> guard{this};
    const bool show_changed = m_show_tray_icon != values.show_tray;
    const bool tray_changed = m_minimize_to_tray != values.minimize_tray;
    const bool close_changed = m_minimize_on_close != values.minimize_close;
    m_show_tray_icon = values.show_tray;
    m_minimize_to_tray = values.minimize_tray;
    m_minimize_on_close = values.minimize_close;
    if (tray_changed) Q_EMIT minimizeToTrayChanged(m_minimize_to_tray);
    if (!guard || m_stopping || revision != m_latest_id) return;
    if (show_changed) Q_EMIT showTrayIconChanged(m_show_tray_icon);
    if (!guard || m_stopping || revision != m_latest_id) return;
    if (close_changed) Q_EMIT minimizeOnCloseChanged(m_minimize_on_close);
}

void DesktopWindowBehaviorModel::setShowTrayIcon(bool show)
{
    if (!m_ready || !m_desktop_platform || m_show_tray_icon == show) return;
    submit({show, show && m_minimize_to_tray, m_minimize_on_close}, false, show ? 1 : 3);
}

void DesktopWindowBehaviorModel::setMinimizeToTray(bool minimize)
{
    if (!m_ready || !m_desktop_platform || (!m_show_tray_icon && minimize) || m_minimize_to_tray == minimize) return;
    submit({m_show_tray_icon, minimize, m_minimize_on_close}, false, 2);
}

void DesktopWindowBehaviorModel::setMinimizeOnClose(bool minimize)
{
    if (!m_ready || !m_desktop_platform || m_minimize_on_close == minimize) return;
    submit({m_show_tray_icon, m_minimize_to_tray, minimize}, false, 4);
}

bool DesktopWindowBehaviorModel::shouldHideToTrayOnMinimize() const
{
    return m_desktop_platform && m_show_tray_icon && m_minimize_to_tray;
}

bool DesktopWindowBehaviorModel::shouldMinimizeWindowOnClose() const
{
    return m_desktop_platform && m_minimize_on_close;
}
