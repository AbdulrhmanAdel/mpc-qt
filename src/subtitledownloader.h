#ifndef SUBTITLEDOWNLOADER_H
#define SUBTITLEDOWNLOADER_H
// K-Lite / MPC-HC style "Subtitle Database -> Download" dialog backed by the
// OpenSubtitles.com REST API.  Account details (API key, optional login) are
// kept in <config>/opensubtitles.json.

#include <QDialog>
#include <QUrl>
#include <QJsonObject>
#include <QHash>
#include <QSet>
#include <functional>

class QNetworkAccessManager;
class QNetworkReply;
class QNetworkRequest;
class QLineEdit;
class QTreeWidget;
class QTreeWidgetItem;
class QLabel;
class QPushButton;

class SubtitleDownloadDialog : public QDialog {
    Q_OBJECT
public:
    explicit SubtitleDownloadDialog(const QUrl &videoFile, QWidget *parent = nullptr);

    // OpenSubtitles "moviehash": file size + 64-bit LE word sums of the
    // first and last 64 KiB.  Empty string if the file can't be read.
    static QString movieHash(const QString &path);
    // Turns "Movie.Name.2014.720p.BluRay.x264" into "Movie Name 2014"
    static QString cleanQuery(const QString &baseName);

signals:
    void subtitleDownloaded(QUrl subtitleFile);

private slots:
    void search();
    void loadSelected();    // double-click / Load: download to a temp folder and load
    void saveSelected();    // Save beside video
    void editAccount();

private:
    QNetworkRequest makeRequest(const QUrl &url) const;
    void login(std::function<void()> then);
    enum class Action { Load, Save };
    void fetchSubtitle(int fileId, const QString &language, Action action);
    void loadTemp(int fileId);
    void saveBesideVideo(int fileId, const QString &language);
    void markRow(int fileId, const QString &state);
    void restoreStates();   // Downloaded / Saved / Loaded after reopening the dialog
    QString tempFolder() const;
    void setBusy(bool busy, const QString &message);
    void loadAccount();
    void saveAccount();
    QString accountPath() const;

    QUrl videoFile;
    QString videoHash;
    QNetworkAccessManager *net = nullptr;

    QString apiKey, username, password, token;
    QString baseHost = "api.opensubtitles.com";

    QLineEdit *queryEdit = nullptr;
    QLineEdit *languagesEdit = nullptr;
    QTreeWidget *results = nullptr;
    QLabel *status = nullptr;
    QPushButton *searchButton = nullptr;
    QPushButton *loadButton = nullptr;
    QPushButton *saveButton = nullptr;

    QHash<int, QString> tempFiles;   // file_id -> downloaded copy in tempFolder()
    bool fallbackTried = false;      // retried with the cleaned-up title
    QSet<int> loadedIds;             // already loaded into the player (this session)
    static QHash<QString, QSet<int>> sessionLoaded;   // video path -> loaded file ids
};

#endif // SUBTITLEDOWNLOADER_H
