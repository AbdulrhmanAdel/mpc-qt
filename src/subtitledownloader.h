#ifndef SUBTITLEDOWNLOADER_H
#define SUBTITLEDOWNLOADER_H
// K-Lite / MPC-HC style "Subtitle Database -> Download" dialog backed by the
// OpenSubtitles.com and SubSource.net REST APIs.  Both are searched together and
// ranked in one list; a provider without an API key is skipped.  Account details
// (API keys, optional OpenSubtitles login) are kept in <config>/opensubtitles.json.

#include <QDialog>
#include <QUrl>
#include <QJsonObject>
#include <QHash>
#include <QSet>
#include <QStringList>
#include <functional>

class QNetworkAccessManager;
class QNetworkReply;
class QNetworkRequest;
class QLineEdit;
class QTreeWidget;
class QTreeWidgetItem;
class QLabel;
class QCheckBox;
class QPushButton;
#include <QUrlQuery>

struct SubtitleResult {
    QString key;           // unique per provider: "<file_id>" or "ss<subtitleId>"
    QString provider;
    QString language;
    QString release;
    QStringList fileNames; // names to score against the video; the best one counts
    QString movieName;
    int year = -1, season = -1, episode = -1;   // what the provider says
    int downloads = 0;
    bool hashMatch = false;
    bool hearingImpaired = false;
    int langRank = 0;      // position in the user's language list (ar,en -> ar first)
    int score = 0;         // MPC-HC style match score against the video file name
};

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
    void searchOpenSubtitles(const QString &query);
    void searchSubSourceMovie(const QString &query);
    void searchSubSource(int movieId, const QString &movieName, int year);
    void providerFailed(const QString &provider, const QString &error);
    void requestDone();     // shows the results once every request has answered
    void showResults();
    QNetworkRequest makeSubSourceRequest(const QString &path, const QUrlQuery &query = {}) const;
    void fetchSubtitle(const QString &key, const QString &language, Action action);
    void fetchOpenSubtitles(const QString &key, const QString &language, Action action);
    void fetchSubSource(const QString &key, const QString &language, Action action);
    bool storeTemp(const QString &key, const QString &language, QString suffix,
                   const QByteArray &data);
    void finishDownload(const QString &key, const QString &language, Action action);
    void loadTemp(const QString &key);
    void saveBesideVideo(const QString &key, const QString &language);
    void markRow(const QString &key, const QString &state);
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
    QString subsourceKey;
    QString baseHost = "api.opensubtitles.com";

    QLineEdit *queryEdit = nullptr;
    QLineEdit *languagesEdit = nullptr;
    QTreeWidget *results = nullptr;
    QLabel *status = nullptr;
    QPushButton *searchButton = nullptr;
    QPushButton *loadButton = nullptr;
    QCheckBox *autoLoadCheck = nullptr;   // load the best match right after searching
    QPushButton *saveButton = nullptr;

    // The running search
    int searchId = 0;              // replies of an older search are ignored
    int pendingRequests = 0;
    QStringList langOrder;         // the user's preference order
    QList<SubtitleResult> openSubtitlesFound, subSourceFound;
    QStringList searchErrors;
    QString searchNote;            // errors and skipped providers of the last search

    QHash<QString, QString> tempFiles;   // result key -> downloaded copy in tempFolder()
    bool fallbackTried = false;      // retried with the cleaned-up title
    QSet<QString> loadedIds;         // already loaded into the player (this session)
    static QHash<QString, QSet<QString>> sessionLoaded;   // video path -> loaded keys
};

#endif // SUBTITLEDOWNLOADER_H
