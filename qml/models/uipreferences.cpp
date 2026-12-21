// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/models/uipreferences.h>
#include <qml/windowgeometry.h>

#include <QCoreApplication>
#include <QFile>
#include <QGuiApplication>
#include <QQmlContext>
#include <QQmlEngine>
#include <QScopeGuard>
#include <QScreen>
#include <QWindow>

#include <array>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <utility>

namespace {
const QStringList& Allowed(const QString& group)
{
    static const QStringList direction{QStringLiteral("inbound"), QStringLiteral("outbound")};
    static const QStringList connection{QStringLiteral("full-relay"), QStringLiteral("block-relay"), QStringLiteral("manual")};
    // Every network a peer can be on has a choice, so ticking networks never
    // hides a peer that matches none of them (#1113).
    static const QStringList network{
        QStringLiteral("ipv4"), QStringLiteral("ipv6"), QStringLiteral("onion"),
        QStringLiteral("i2p"), QStringLiteral("cjdns"), QStringLiteral("unroutable")};
    static const QStringList transport{QStringLiteral("v1"), QStringLiteral("v2")}, none;
    if (group == QStringLiteral("direction")) return direction;
    if (group == QStringLiteral("connectionType")) return connection;
    if (group == QStringLiteral("network")) return network;
    if (group == QStringLiteral("transport")) return transport;
    return none;
}

QStringList Decode(const QString& literal, const QString& group)
{
    const auto& allowed = Allowed(group);
    QStringList result;
    for (const auto& item : literal.split(QLatin1Char(','))) {
        if (!allowed.contains(item) || result.contains(item)) continue;
        result << item;
        if (group == QStringLiteral("direction")) break;
    }
    return result.size() == allowed.size() ? QStringList{} : result;
}

bool ValidSort(const QString& key)
{
    return key == QStringLiteral("nodeId") || key == QStringLiteral("address") || key == QStringLiteral("connectionType")
        || key == QStringLiteral("subversion") || key == QStringLiteral("sent") || key == QStringLiteral("received");
}

bool ValidScale(int value) { return value == 300 || value == 3600 || value == 43200 || value == 86400; }

std::unique_ptr<QSettings> Open(const UiPreferencesNamespace& id)
{
    if (!id.file.isEmpty()) return std::make_unique<QSettings>(id.file, QSettings::IniFormat);
    return std::make_unique<QSettings>(id.format, id.scope, id.organization, id.application);
}

std::optional<QByteArray> ReadFileBytes(const QString& path)
{
    if (path.isEmpty()) return std::nullopt;
    QFile file{path};
    if (!file.open(QIODevice::ReadOnly)) return std::nullopt;
    return file.readAll();
}

UiPreferencesValues Read(QSettings& settings)
{
    UiPreferencesValues value;
    value.dark = settings.value(QStringLiteral("dark"), value.dark).toBool();
    const auto size = settings.value(QStringLiteral("blockclocksize"), value.blockclocksize).toDouble();
    if (std::isfinite(size) && size > 0 && size <= 1) value.blockclocksize = size;
    for (const auto& item : {std::pair{"windowX", &value.windowX}, {"windowY", &value.windowY},
                             {"windowWidth", &value.windowWidth}, {"windowHeight", &value.windowHeight}}) {
        const auto scalar = settings.value(item.first, 0).toDouble();
        if (std::isfinite(scalar) && scalar >= std::numeric_limits<int>::min() && scalar <= std::numeric_limits<int>::max()) {
            *item.second = scalar;
        }
    }
    const auto grouping = settings.value(QStringLiteral("activityGrouping"), value.activityGrouping).toString();
    if (grouping == QStringLiteral("month") || grouping == QStringLiteral("day")) value.activityGrouping = grouping;
    const auto density = settings.value(QStringLiteral("activityDisplayDensity"), value.activityDisplayDensity).toString();
    if (density == QStringLiteral("comfortable") || density == QStringLiteral("compact")) value.activityDisplayDensity = density;
    const auto scale = settings.value(QStringLiteral("trafficGraphScale"), value.trafficGraphScale).toInt();
    if (ValidScale(scale)) value.trafficGraphScale = scale;
    const auto sort = settings.value(QStringLiteral("peerListSortBy"), value.peerListSortBy).toString();
    if (ValidSort(sort)) value.peerListSortBy = sort;
    value.peerListSortAscending = settings.value(QStringLiteral("peerListSortAscending"), true).toBool();
    value.peerDirectionFilters = Decode(settings.value(QStringLiteral("peerDirectionFilters")).toString(), QStringLiteral("direction"));
    value.peerConnectionTypeFilters = Decode(settings.value(QStringLiteral("peerConnectionTypeFilters")).toString(), QStringLiteral("connectionType"));
    value.peerNetworkFilters = Decode(settings.value(QStringLiteral("peerNetworkFilters")).toString(), QStringLiteral("network"));
    value.peerTransportFilters = Decode(settings.value(QStringLiteral("peerTransportFilters")).toString(), QStringLiteral("transport"));
    return value;
}

QVariant KeyValue(const UiPreferencesValues& value, const QString& key)
{
#define PREF_KEY(Name) if (key == QStringLiteral(#Name)) return value.Name;
    PREF_KEY(dark) PREF_KEY(blockclocksize) PREF_KEY(windowX) PREF_KEY(windowY) PREF_KEY(windowWidth) PREF_KEY(windowHeight)
    PREF_KEY(activityGrouping) PREF_KEY(activityDisplayDensity) PREF_KEY(trafficGraphScale) PREF_KEY(peerListSortBy) PREF_KEY(peerListSortAscending)
#undef PREF_KEY
    if (key == QStringLiteral("peerDirectionFilters")) return value.peerDirectionFilters.join(QLatin1Char(','));
    if (key == QStringLiteral("peerConnectionTypeFilters")) return value.peerConnectionTypeFilters.join(QLatin1Char(','));
    if (key == QStringLiteral("peerNetworkFilters")) return value.peerNetworkFilters.join(QLatin1Char(','));
    if (key == QStringLiteral("peerTransportFilters")) return value.peerTransportFilters.join(QLatin1Char(','));
    throw std::invalid_argument("Unknown UI preference");
}

QStringList& Filters(UiPreferencesValues& values, const QString& group)
{
    if (group == QStringLiteral("direction")) return values.peerDirectionFilters;
    if (group == QStringLiteral("connectionType")) return values.peerConnectionTypeFilters;
    if (group == QStringLiteral("network")) return values.peerNetworkFilters;
    if (group == QStringLiteral("transport")) return values.peerTransportFilters;
    throw std::invalid_argument("Unknown peer filter group");
}

QString FilterKey(const QString& group)
{
    if (group == QStringLiteral("direction")) return QStringLiteral("peerDirectionFilters");
    if (group == QStringLiteral("connectionType")) return QStringLiteral("peerConnectionTypeFilters");
    if (group == QStringLiteral("network")) return QStringLiteral("peerNetworkFilters");
    if (group == QStringLiteral("transport")) return QStringLiteral("peerTransportFilters");
    return {};
}
} // namespace

UiPreferencesNamespace UiPreferencesNamespace::Capture()
{
    UiPreferencesNamespace id;
    id.organization = QCoreApplication::organizationName();
#ifdef Q_OS_MACOS
    if (!QCoreApplication::organizationDomain().isEmpty()) id.organization = QCoreApplication::organizationDomain();
#endif
    id.application = QCoreApplication::applicationName();
    id.format = QSettings::defaultFormat();
    return id;
}

struct UiPreferencesStore::Result {
    UiPreferencesValues values;
    preferences::WatchPaths watch;
    QString error;
    bool loaded{false};
    bool unchanged{false};
    bool external_change{false};
};

struct UiPreferencesStore::FileSnapshot {
    bool valid{false};
    std::optional<QByteArray> bytes;
};

UiPreferencesStore::UiPreferencesStore(execution::Executor* executor, execution::WorkerKind queue_kind,
                                       guithread::Post post, UiPreferencesNamespace id, QObject* parent,
                                       std::shared_ptr<execution::WorkerQueue> shared_effects)
    : QObject(parent),
      m_owns_effects(!shared_effects),
      m_effects(shared_effects
                    ? std::move(shared_effects)
                    : (executor
                           ? std::make_shared<execution::WorkerQueue>(executor->makeQueue(queue_kind))
                           : throw std::invalid_argument("UI preferences require the shared application executor"))),
      m_post(guithread::ReliablePost(std::move(post))),
      m_identity(std::make_shared<UiPreferencesNamespace>(std::move(id))),
      m_file_snapshot(std::make_shared<FileSnapshot>())
{
}

UiPreferencesStore::~UiPreferencesStore() { close(); }

void UiPreferencesStore::start()
{
    if (!m_closed && !m_ready && !m_pending) {
        m_refresh_requested = false;
        m_watch_refresh_requested = false;
        load();
    }
}

void UiPreferencesStore::retry()
{
    if (!m_closed && !m_pending) {
        m_refresh_requested = false;
        m_watch_refresh_requested = false;
        load();
    }
}

void UiPreferencesStore::refresh()
{
    if (m_closed) return;
    m_refresh_requested = true;
    finishRefresh();
}

void UiPreferencesStore::refreshFromWatch()
{
    if (m_closed) return;
    m_watch_refresh_requested = true;
    finishRefresh();
}

void UiPreferencesStore::finishRefresh()
{
    if (m_closed || m_pending || m_loading || (!m_refresh_requested && !m_watch_refresh_requested)) return;
    const bool explicit_refresh = std::exchange(m_refresh_requested, false);
    const bool check_external = std::exchange(m_watch_refresh_requested, false);
    load(/*skip_if_unchanged=*/check_external && !explicit_refresh, check_external);
}

void UiPreferencesStore::load(bool skip_if_unchanged, bool check_external)
{
    if (m_loading) return;
    m_loading = true;
    const QPointer<UiPreferencesStore> observer{this};
    const auto loading = qScopeGuard([observer] { if (observer) observer->m_loading = false; });
    const auto operation_id = ++m_next_id;
    ++m_pending;
    const bool accepted = submit(operation_id, /*is_write=*/false,
        [identity = m_identity, snapshot = m_file_snapshot, skip_if_unchanged, check_external](Result& result) {
            auto settings = Open(*identity);
            const auto current_bytes = ReadFileBytes(settings->fileName());
            const bool file_changed = !snapshot->valid || current_bytes != snapshot->bytes;
            if (skip_if_unchanged && !file_changed) {
                result.unchanged = true;
                result.loaded = true;
                return;
            }
            settings->sync();
            if (settings->status() != QSettings::NoError) throw std::runtime_error("Unable to read UI preferences");
            result.values = Read(*settings);
            result.watch = preferences::Paths(*settings);
            result.loaded = true;
            result.external_change = check_external && file_changed;
            snapshot->valid = true;
            snapshot->bytes = ReadFileBytes(settings->fileName());
        });
    if (observer && !m_closed && (accepted || m_ready)) Q_EMIT stateChanged();
}

bool UiPreferencesStore::write(QStringList keys, Mutation mutation)
{
    if (m_closed || !m_ready) return false;
    const auto operation_id = ++m_next_id;
    ++m_pending;
    const QPointer<UiPreferencesStore> observer{this};
    const bool accepted = submit(operation_id, /*is_write=*/true,
        [identity = m_identity, snapshot = m_file_snapshot, keys = std::move(keys), mutation = std::move(mutation)](Result& result) {
            auto settings = Open(*identity);
            settings->sync();
            if (settings->status() != QSettings::NoError) throw std::runtime_error("Unable to read UI preferences before saving");
            auto candidate = Read(*settings);
            const auto baseline = candidate;
            mutation(candidate);
            for (const auto& key : keys) settings->setValue(key, KeyValue(candidate, key));
            settings->sync();
            if (settings->status() != QSettings::NoError) {
                result.error = QObject::tr("Display preferences may not have been saved.");
                result.values = baseline;
            } else {
                result.values = std::move(candidate);
            }
            result.watch = preferences::Paths(*settings);
            result.loaded = true;
            snapshot->valid = true;
            snapshot->bytes = ReadFileBytes(settings->fileName());
        });
    if (accepted) ++m_write_count;
    if (observer && !m_closed) Q_EMIT stateChanged();
    return accepted;
}

bool UiPreferencesStore::submit(quint64 operation_id, bool is_write, std::function<void(Result&)> effect)
{
    const QPointer<UiPreferencesStore> observer{this};
    const auto deliver = [observer, post = m_post, operation_id, is_write](std::optional<Result> result) {
        post([observer, operation_id, is_write, result = std::move(result)]() mutable {
            if (!observer || observer->m_closed) return;
            if (result) observer->publish(std::move(*result), operation_id);
            else observer->failed(operation_id, is_write);
        });
    };
    if (m_effects->post([effect = std::move(effect), deliver]() mutable {
            std::optional<Result> result;
            try {
                Result output;
                effect(output);
                result = std::move(output);
            } catch (...) {
            }
            deliver(std::move(result));
        })) {
        return true;
    }

    if (observer && !m_closed) {
        if (!m_ready && !is_write) failed(operation_id, /*is_write=*/false, /*start_rejected=*/true);
        else deliver(std::nullopt);
    }
    return false;
}

void UiPreferencesStore::failed(quint64 operation_id, bool is_write, bool start_rejected)
{
    if (m_pending > 0) --m_pending;
    if (operation_id == m_next_id) {
        if (is_write) {
            m_error = tr("UI preferences write was rejected.");
        } else {
            m_error = start_rejected ? tr("Preferences could not be read.") : tr("Unable to read UI preferences.");
        }
    }
    if (!m_closed) Q_EMIT stateChanged();
}

void UiPreferencesStore::publish(Result result, quint64 operation_id)
{
    if (m_pending > 0) --m_pending;
    const bool emit_external = result.external_change;
    if (!result.unchanged && operation_id >= m_applied_id) {
        m_applied_id = operation_id;
        m_values = std::move(result.values);
        m_ready = result.loaded;
        m_watch.update(result.watch);
        if (operation_id == m_next_id) m_error = std::move(result.error);
    }
    const QPointer<UiPreferencesStore> guard{this};
    if (guard && !m_closed) Q_EMIT stateChanged();
    if (guard && !m_closed && emit_external) Q_EMIT externalPreferencesChanged();
    if (guard && !m_closed) finishRefresh();
}

void UiPreferencesStore::close()
{
    if (m_closed) return;
    m_watch.stop();
    m_closed = true;
    m_pending = 0;
    if (m_owns_effects) m_effects->close();
    m_identity.reset();
}

void UiPreferencesStore::whenDrained(std::function<void()> done)
{
    close();
    if (!done) return;
    m_effects->whenDrained([post = m_post, done = std::move(done)] { post(done); });
}

bool UiPreferencesStore::rejectWrite(QString error)
{
    if (m_closed) return false;
    m_error = std::move(error);
    Q_EMIT stateChanged();
    return false;
}

void AppPreferences::componentComplete()
{
    if (auto* context = qmlContext(this)) {
        configure(qobject_cast<UiPreferencesStore*>(
            context->contextProperty(QStringLiteral("uiPreferencesStore")).value<QObject*>()));
    }
}

void AppPreferences::configure(UiPreferencesStore* store)
{
    if (m_store || !store) return;
    if (!store->isClosed()) {
        m_store = store;
        connect(store, &UiPreferencesStore::stateChanged, this, [this] {
            if (m_store && !m_store->isClosed()) Q_EMIT changed();
        });
    }
    Q_EMIT changed();
}

#define PREF_SET(Type, Name, Condition)                                                        \
    void AppPreferences::set_##Name(Type value)                                                \
    {                                                                                          \
        if (!m_store) return;                                                                  \
        m_store->write({QStringLiteral(#Name)}, [value](auto& values) {                        \
            if (!(Condition)) throw std::invalid_argument("Invalid UI preference");            \
            values.Name = value;                                                               \
        });                                                                                    \
    }
PREF_SET(bool, dark, true)
PREF_SET(double, blockclocksize, std::isfinite(value) && value > 0 && value <= 1)
PREF_SET(int, trafficGraphScale, ValidScale(value))
PREF_SET(bool, peerListSortAscending, true)
#undef PREF_SET

#define PREF_TEXT(Name, Condition)                                                             \
    void AppPreferences::set_##Name(QString value)                                             \
    {                                                                                          \
        if (!m_store) return;                                                                  \
        if (value.size() > 64) {                                                               \
            m_store->rejectWrite(tr("The preference value is too long."));                     \
            return;                                                                            \
        }                                                                                      \
        m_store->write({QStringLiteral(#Name)}, [value](auto& values) {                        \
            if (!(Condition)) throw std::invalid_argument("Invalid UI preference");            \
            values.Name = value;                                                               \
        });                                                                                    \
    }
PREF_TEXT(activityGrouping, value == QStringLiteral("day") || value == QStringLiteral("month"))
PREF_TEXT(activityDisplayDensity, value == QStringLiteral("comfortable") || value == QStringLiteral("compact"))
PREF_TEXT(peerListSortBy, ValidSort(value))
#undef PREF_TEXT

bool AppPreferences::restoreWindow(QWindow* window) const
{
    if (!ready() || !window) return false;
    std::array<QRect, 32> screens;
    size_t count{0};
    if (const auto* primary = QGuiApplication::primaryScreen()) screens[count++] = primary->availableGeometry();
    for (const auto* screen : QGuiApplication::screens()) {
        if (count == screens.size()) break;
        if (screen != QGuiApplication::primaryScreen()) screens[count++] = screen->availableGeometry();
    }
    const auto& stored = values();
    const QRectF saved{stored.windowX, stored.windowY, stored.windowWidth, stored.windowHeight};
    const auto restored = windowgeometry::Restore(saved, window->minimumSize(), std::span{screens.data(), count}, window->geometry());
    window->setGeometry(restored);
    return true;
}

bool AppPreferences::requestGeometry(double x, double y, double width, double height)
{
    if (!m_store) return false;
    return m_store->write(
        {QStringLiteral("windowX"), QStringLiteral("windowY"), QStringLiteral("windowWidth"), QStringLiteral("windowHeight")},
        [x, y, width, height](auto& values) {
            if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(width) || !std::isfinite(height)
                || width <= 0 || height <= 0 || width > std::numeric_limits<int>::max() || height > std::numeric_limits<int>::max()
                || x < std::numeric_limits<int>::min() || x > std::numeric_limits<int>::max()
                || y < std::numeric_limits<int>::min() || y > std::numeric_limits<int>::max()) {
                throw std::invalid_argument("Invalid window geometry");
            }
            values.windowX = x;
            values.windowY = y;
            values.windowWidth = width;
            values.windowHeight = height;
        });
}

bool AppPreferences::togglePeerFilter(QString group, QString id)
{
    if (!m_store) return false;
    if (group.size() > 32 || id.size() > 32) return m_store->rejectWrite(tr("The peer filter is invalid."));
    const auto key = FilterKey(group);
    if (key.isEmpty()) return m_store->rejectWrite(tr("The peer filter group is invalid."));
    return m_store->write({key}, [group, id](auto& values) {
        const auto& allowed = Allowed(group);
        if (!allowed.contains(id)) throw std::invalid_argument("Invalid peer filter");
        auto& selected = Filters(values, group);
        const bool had = selected.contains(id);
        if (group == QStringLiteral("direction")) {
            selected = had ? QStringList{} : QStringList{id};
            return;
        }
        if (had) selected.removeAll(id);
        else selected << id;
        if (selected.size() == allowed.size()) selected.clear();
    });
}

bool AppPreferences::clearPeerFilters()
{
    if (!m_store) return false;
    return m_store->write(
        {QStringLiteral("peerDirectionFilters"), QStringLiteral("peerConnectionTypeFilters"),
         QStringLiteral("peerNetworkFilters"), QStringLiteral("peerTransportFilters")},
        [](auto& values) {
            values.peerDirectionFilters.clear();
            values.peerConnectionTypeFilters.clear();
            values.peerNetworkFilters.clear();
            values.peerTransportFilters.clear();
        });
}

bool AppPreferences::clearPeerFilter(QString group)
{
    if (!m_store) return false;
    if (group.size() > 32) return m_store->rejectWrite(tr("The peer filter group is invalid."));
    const auto key = FilterKey(group);
    if (key.isEmpty()) return m_store->rejectWrite(tr("The peer filter group is invalid."));
    return m_store->write({key}, [group](auto& values) { Filters(values, group).clear(); });
}
