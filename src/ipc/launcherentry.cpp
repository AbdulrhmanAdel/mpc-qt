#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusServiceWatcher>
#include <QDateTime>
#include <QGuiApplication>
#include <QVariantMap>
#include <algorithm>
#include <cmath>
#include "ipc/launcherentry.h"

static constexpr char objectPath[] = "/io/github/mpc_hc/mpc_hc";
static constexpr char interfaceName[] = "com.canonical.Unity.LauncherEntry";
// Our own key, ignored by taskbars, which skip the ones they don't know
static constexpr char claimKey[] = "x-mpc-hc-claim-time";

LauncherEntry::LauncherEntry(QObject *parent) : QObject(parent)
{
    QDBusConnection bus = QDBusConnection::sessionBus();

    // Hear the other players' updates (and our own, which bus_update skips)
    bus.connect(QString(), objectPath, interfaceName, "Update", this,
                SLOT(bus_update(QString,QVariantMap,QDBusMessage)));

    // Notices when the player showing its progress quits or crashes
    ownerWatcher_ = new QDBusServiceWatcher(this);
    ownerWatcher_->setConnection(bus);
    ownerWatcher_->setWatchMode(QDBusServiceWatcher::WatchForUnregistration);
    connect(ownerWatcher_, &QDBusServiceWatcher::serviceUnregistered,
            this, &LauncherEntry::owner_unregistered);
}

LauncherEntry::~LauncherEntry()
{
    // Don't leave a stale bar on the icon after we're gone; this also tells
    // another player that is playing to show its own progress
    if (sentVisible_)
        send(0, false);
}

void LauncherEntry::manager_timeChanged(double time, double length)
{
    time_ = time;
    length_ = length;
    update();
}

void LauncherEntry::manager_stateChanged(PlaybackManager::PlaybackState state,
                                         bool isPlaybackPaused)
{
    Q_UNUSED(isPlaybackPaused)
    bool wasActive = isActive();
    state_ = state;
    // The player that starts playing takes the bar, like the focused window does
    if (!wasActive && isActive())
        claim();
    else
        update();
}

void LauncherEntry::claim()
{
    if (!isActive())
        return;
    claimTime_ = QDateTime::currentMSecsSinceEpoch();
    yielded_ = false;
    ownerWatcher_->setWatchedServices({});
    resend();
}

bool LauncherEntry::isActive() const
{
    switch (state_) {
    case PlaybackManager::PlayingState:
    case PlaybackManager::BufferingState:
        return true;
    default:
        return false;
    }
}

void LauncherEntry::update()
{
    // Another player owns the bar; it hands it back when it stops showing it
    if (yielded_)
        return;

    // Streams with no known length can't show meaningful progress
    bool visible = isActive() && length_ > 0;
    double progress = 0;
    if (visible)
        progress = std::clamp(time_ / length_, 0.0, 1.0);

    // A change below 0.1% isn't visible on any taskbar; skip the bus traffic
    if (visible == sentVisible_
            && (!visible || std::abs(progress - sentProgress_) < 0.001))
        return;

    send(progress, visible);
}

// Send our state even if it hasn't changed, as someone else's may be showing
void LauncherEntry::resend()
{
    sentVisible_ = false;
    sentProgress_ = -1;
    update();
}

void LauncherEntry::send(double progress, bool visible)
{
    sentProgress_ = progress;
    sentVisible_ = visible;

    QString uri = appUri();
    if (uri.isEmpty())
        return;

    QVariantMap properties;
    properties.insert("progress", progress);
    properties.insert("progress-visible", visible);
    properties.insert(claimKey, claimTime_);

    QDBusMessage signal = QDBusMessage::createSignal(objectPath, interfaceName, "Update");
    signal << uri << properties;
    QDBusConnection::sessionBus().send(signal);
}

QString LauncherEntry::appUri() const
{
    QString desktopFile = QGuiApplication::desktopFileName();
    if (desktopFile.isEmpty())
        return QString();
    if (!desktopFile.endsWith(".desktop"))
        desktopFile.append(".desktop");
    return QString("application://") + desktopFile;
}

void LauncherEntry::bus_update(const QString &appUri, const QVariantMap &properties,
                               const QDBusMessage &message)
{
    QString sender = message.service();
    QString self = QDBusConnection::sessionBus().baseService();
    if (sender.isEmpty() || sender == self)
        return;
    if (appUri != this->appUri() || !properties.contains("progress-visible"))
        return;

    if (properties.value("progress-visible").toBool()) {
        // An older claim (such as an update sent before it saw ours, or ours
        // isn't on the bar yet as the length isn't known): it stands aside
        // once it sees our progress
        qint64 theirClaim = properties.value(claimKey).toLongLong();
        if (isActive() && (theirClaim < claimTime_
                             || (theirClaim == claimTime_ && self < sender)))
            return;
        // Another player now shows its progress: stand aside without hiding
        // the bar, which would tell it the bar is free
        yielded_ = true;
        sentVisible_ = false;
        sentProgress_ = -1;
        ownerWatcher_->setWatchedServices({ sender });
    } else if (yielded_ && ownerWatcher_->watchedServices().contains(sender)) {
        // The owner paused, stopped or quit: show ours if we're playing
        yielded_ = false;
        ownerWatcher_->setWatchedServices({});
        resend();
    }
}

void LauncherEntry::owner_unregistered(const QString &service)
{
    Q_UNUSED(service)
    // The owner crashed or quit without a word; the taskbar dropped its bar
    ownerWatcher_->setWatchedServices({});
    if (!yielded_)
        return;
    yielded_ = false;
    resend();
}
