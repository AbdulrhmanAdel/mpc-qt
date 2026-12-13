#ifndef IPCLAUNCHERENTRY_H
#define IPCLAUNCHERENTRY_H
#ifdef QT_DBUS_LIB

#include <QObject>
#include <QVariantMap>
#include "manager.h"

class QDBusMessage;
class QDBusServiceWatcher;

// Shows the playback position as a progress bar on the task manager / dock
// icon, the way the Windows taskbar button does.  Uses the de-facto standard
// com.canonical.Unity.LauncherEntry D-Bus signal, understood by KDE Plasma,
// Dash to Dock, Plank, Latte Dock, Ubuntu Dock and others.
//
// That signal is per app, not per window, so with several players open they
// take turns: the one that last started playing or was switched to shows its
// progress, and the others stay quiet until it pauses, stops or quits.  Each
// player hears the others' signals on the bus.  Signals carry when that player
// took the bar, so updates still on their way from the old owner don't make
// the new owner stand aside too.
class LauncherEntry : public QObject
{
    Q_OBJECT
public:
    explicit LauncherEntry(QObject *parent = nullptr);
    ~LauncherEntry() override;

public slots:
    void manager_timeChanged(double time, double length);
    void manager_stateChanged(PlaybackManager::PlaybackState state, bool isPlaybackPaused);
    // Take the bar from another player, if we have something to show
    void claim();

private slots:
    void bus_update(const QString &appUri, const QVariantMap &properties,
                    const QDBusMessage &message);
    void owner_unregistered(const QString &service);

private:
    bool isActive() const;
    void update();
    void resend();
    void send(double progress, bool visible);
    QString appUri() const;

    PlaybackManager::PlaybackState state_ = PlaybackManager::StoppedState;
    double time_ = 0;
    double length_ = 0;

    // Last values sent, so we only talk to the bus when something changed
    double sentProgress_ = -1;
    bool sentVisible_ = false;

    // Another player is showing its progress; we keep quiet until it's done
    bool yielded_ = false;
    // When we took the bar (ms since epoch), sent along to settle races
    qint64 claimTime_ = 0;
    QDBusServiceWatcher *ownerWatcher_ = nullptr;
};

#endif // QT_DBUS_LIB
#endif // IPCLAUNCHERENTRY_H
