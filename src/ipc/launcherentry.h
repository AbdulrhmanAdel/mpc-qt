#ifndef IPCLAUNCHERENTRY_H
#define IPCLAUNCHERENTRY_H
#ifdef QT_DBUS_LIB

#include <QObject>
#include "manager.h"

// Shows the playback position as a progress bar on the task manager / dock
// icon, the way the Windows taskbar button does.  Uses the de-facto standard
// com.canonical.Unity.LauncherEntry D-Bus signal, understood by KDE Plasma,
// Dash to Dock, Plank, Latte Dock, Ubuntu Dock and others.
class LauncherEntry : public QObject
{
    Q_OBJECT
public:
    explicit LauncherEntry(QObject *parent = nullptr);
    ~LauncherEntry() override;

public slots:
    void manager_timeChanged(double time, double length);
    void manager_stateChanged(PlaybackManager::PlaybackState state, bool isPlaybackPaused);

private:
    void update();
    void send(double progress, bool visible);

    PlaybackManager::PlaybackState state_ = PlaybackManager::StoppedState;
    double time_ = 0;
    double length_ = 0;

    // Last values sent, so we only talk to the bus when something changed
    double sentProgress_ = -1;
    bool sentVisible_ = false;
};

#endif // QT_DBUS_LIB
#endif // IPCLAUNCHERENTRY_H
