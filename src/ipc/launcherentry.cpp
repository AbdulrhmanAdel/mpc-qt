#include <QDBusConnection>
#include <QDBusMessage>
#include <QGuiApplication>
#include <QVariantMap>
#include <algorithm>
#include <cmath>
#include "ipc/launcherentry.h"

LauncherEntry::LauncherEntry(QObject *parent) : QObject(parent)
{
}

LauncherEntry::~LauncherEntry()
{
    // Don't leave a stale bar on the icon after we're gone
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
    state_ = state;
    update();
}

void LauncherEntry::update()
{
    bool active = false;
    switch (state_) {
    case PlaybackManager::PlayingState:
    case PlaybackManager::BufferingState:
        active = true;
        break;
    default:
        break;
    }

    // Streams with no known length can't show meaningful progress
    bool visible = active && length_ > 0;
    double progress = 0;
    if (visible)
        progress = std::clamp(time_ / length_, 0.0, 1.0);

    // A change below 0.1% isn't visible on any taskbar; skip the bus traffic
    if (visible == sentVisible_
            && (!visible || std::abs(progress - sentProgress_) < 0.001))
        return;

    send(progress, visible);
}

void LauncherEntry::send(double progress, bool visible)
{
    sentProgress_ = progress;
    sentVisible_ = visible;

    QString desktopFile = QGuiApplication::desktopFileName();
    if (desktopFile.isEmpty())
        return;
    if (!desktopFile.endsWith(".desktop"))
        desktopFile.append(".desktop");

    QVariantMap properties;
    properties.insert("progress", progress);
    properties.insert("progress-visible", visible);

    QDBusMessage signal = QDBusMessage::createSignal(
                "/io/github/mpc_hc/mpc_hc",
                "com.canonical.Unity.LauncherEntry",
                "Update");
    signal << QString("application://") + desktopFile << properties;
    QDBusConnection::sessionBus().send(signal);
}
