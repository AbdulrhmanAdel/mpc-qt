#include "subtitledownloader.h"
#include "storage.h"

#include <QDialogButtonBox>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPushButton>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QTimer>
#include <QTreeWidget>
#include <QUrlQuery>
#include <QVBoxLayout>
#include <algorithm>
#include <utility>

static constexpr char userAgent[] = "MPC HC v1.0";   // matches the OpenSubtitles consumer name
static constexpr char apiKeyHelpUrl[] = "https://www.opensubtitles.com/consumers";

// Baked in at build time from the fork's OPENSUBTITLES_API_KEY secret,
// so nobody has to enter a key (like MPC-HC ships its own).
#ifndef MPCHC_OPENSUBTITLES_KEY
#define MPCHC_OPENSUBTITLES_KEY ""
#endif
static constexpr char builtinApiKey[] = MPCHC_OPENSUBTITLES_KEY;

namespace {
enum Column { ColLanguage, ColRelease, ColDownloads, ColMatch, ColHearingImpaired, ColState };

struct Result {
    QString language;
    QString release;
    QString fileName;
    int fileId = 0;
    int downloads = 0;
    bool hashMatch = false;
    bool hearingImpaired = false;
};

// Server message from a JSON error body, or Qt's description.
QString replyError(QNetworkReply *reply, const QByteArray &body)
{
    QJsonObject obj = QJsonDocument::fromJson(body).object();
    QString msg = obj.value("message").toString();
    if (msg.isEmpty())
        msg = obj.value("errors").toArray().at(0).toString();
    if (msg.isEmpty())
        msg = reply->errorString();
    int code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    return code ? QString("%1 (HTTP %2)").arg(msg).arg(code) : msg;
}
}

QHash<QString, QSet<int>> SubtitleDownloadDialog::sessionLoaded;

SubtitleDownloadDialog::SubtitleDownloadDialog(const QUrl &videoFile, QWidget *parent)
    : QDialog(parent), videoFile(videoFile)
{
    setWindowTitle(tr("Download Subtitles - OpenSubtitles.com"));
    resize(860, 440);

    net = new QNetworkAccessManager(this);

    queryEdit = new QLineEdit(this);
    languagesEdit = new QLineEdit(this);
    languagesEdit->setPlaceholderText("ar,en");
    languagesEdit->setToolTip(tr("Comma separated language codes, e.g. ar,en"));
    languagesEdit->setMaximumWidth(110);
    searchButton = new QPushButton(tr("Search"), this);

    auto *top = new QHBoxLayout;
    top->addWidget(new QLabel(tr("Search:"), this));
    top->addWidget(queryEdit, 1);
    top->addWidget(new QLabel(tr("Languages:"), this));
    top->addWidget(languagesEdit);
    top->addWidget(searchButton);

    results = new QTreeWidget(this);
    results->setRootIsDecorated(false);
    results->setAlternatingRowColors(true);
    results->setUniformRowHeights(true);
    results->setHeaderLabels({ tr("Language"), tr("Release"), tr("Downloads"),
                               tr("Hash match"), tr("HI"), tr("State") });
    results->header()->setStretchLastSection(false);
    results->header()->setSectionResizeMode(ColRelease, QHeaderView::Stretch);
    results->header()->setSectionResizeMode(ColLanguage, QHeaderView::ResizeToContents);
    results->header()->setSectionResizeMode(ColDownloads, QHeaderView::ResizeToContents);
    results->header()->setSectionResizeMode(ColMatch, QHeaderView::ResizeToContents);
    results->header()->setSectionResizeMode(ColHearingImpaired, QHeaderView::ResizeToContents);
    results->header()->setSectionResizeMode(ColState, QHeaderView::ResizeToContents);

    status = new QLabel(this);
    status->setTextFormat(Qt::RichText);
    status->setOpenExternalLinks(true);
    auto *accountButton = new QPushButton(tr("Account..."), this);
    loadButton = new QPushButton(tr("Load"), this);
    loadButton->setToolTip(tr("Download to a temporary folder and load it (double-click a row does the same)"));
    loadButton->setEnabled(false);
    loadButton->setDefault(true);
    saveButton = new QPushButton(tr("Save beside video"), this);
    saveButton->setToolTip(tr("Save the selected subtitle next to the video so it loads automatically next time"));
    saveButton->setEnabled(false);
    auto *closeButton = new QPushButton(tr("Close"), this);

    auto *bottom = new QHBoxLayout;
    bottom->addWidget(status, 1);
    bottom->addWidget(accountButton);
    bottom->addWidget(loadButton);
    bottom->addWidget(saveButton);
    bottom->addWidget(closeButton);

    auto *layout = new QVBoxLayout(this);
    layout->addLayout(top);
    layout->addWidget(results, 1);
    layout->addLayout(bottom);

    connect(searchButton, &QPushButton::clicked, this, &SubtitleDownloadDialog::search);
    connect(queryEdit, &QLineEdit::returnPressed, this, &SubtitleDownloadDialog::search);
    connect(languagesEdit, &QLineEdit::returnPressed, this, &SubtitleDownloadDialog::search);
    connect(loadButton, &QPushButton::clicked, this, &SubtitleDownloadDialog::loadSelected);
    connect(saveButton, &QPushButton::clicked, this, &SubtitleDownloadDialog::saveSelected);
    connect(accountButton, &QPushButton::clicked, this, &SubtitleDownloadDialog::editAccount);
    connect(closeButton, &QPushButton::clicked, this, &QDialog::reject);
    connect(results, &QTreeWidget::itemDoubleClicked, this, &SubtitleDownloadDialog::loadSelected);
    connect(results, &QTreeWidget::itemSelectionChanged, this, [this]() {
        bool any = !results->selectedItems().isEmpty();
        loadButton->setEnabled(any);
        saveButton->setEnabled(any);
    });

    loadAccount();
    QString localPath = videoFile.toLocalFile();
    loadedIds = sessionLoaded.value(localPath);
    videoHash = movieHash(localPath);
    queryEdit->setText(cleanQuery(QFileInfo(localPath).completeBaseName()));

    if (apiKey.isEmpty()) {
        status->setText(tr("Set your free OpenSubtitles API key with <b>Account...</b> "
                           "(<a href=\"%1\">get one here</a>)").arg(QLatin1String(apiKeyHelpUrl)));
    } else {
        QTimer::singleShot(0, this, &SubtitleDownloadDialog::search);
    }
}

QString SubtitleDownloadDialog::movieHash(const QString &path)
{
    constexpr qint64 chunk = 65536;
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return {};
    qint64 size = f.size();
    if (size < chunk)
        return {};

    auto sumChunk = [](const QByteArray &data) {
        quint64 sum = 0;
        const uchar *p = reinterpret_cast<const uchar *>(data.constData());
        for (qint64 i = 0; i + 8 <= data.size(); i += 8) {
            quint64 word = 0;
            for (int b = 7; b >= 0; b--)
                word = (word << 8) | p[i + b];
            sum += word;
        }
        return sum;
    };

    quint64 hash = quint64(size);
    hash += sumChunk(f.read(chunk));
    if (!f.seek(size - chunk))
        return {};
    hash += sumChunk(f.read(chunk));
    return QString("%1").arg(hash, 16, 16, QChar('0'));
}

QString SubtitleDownloadDialog::cleanQuery(const QString &baseName)
{
    static const QRegularExpression splitter("[ ._\\[\\]()]+");
    static const QRegularExpression year("^(19|20)\\d{2}$");
    static const QRegularExpression episode("^[Ss]\\d{1,2}[Ee]\\d{1,3}$");
    static const QRegularExpression junk(
        "^(\\d{3,4}p|bluray|blu-ray|brrip|bdrip|webrip|web|web-dl|webdl|hdtv|hdrip|dvdrip|"
        "x264|x265|h264|h265|hevc|avc|10bit|8bit|remastered|proper|repack|extended|"
        "unrated|nf|amzn|dsnp|hmax|6ch|2ch|aac|ac3|ddp?5|dts|esubs?|hindi|english|dual|"
        "multi|subs?|moviesmod|moviesverse|moviesheist)$",
        QRegularExpression::CaseInsensitiveOption);

    QStringList kept;
    const QStringList tokens = baseName.split(splitter, Qt::SkipEmptyParts);
    for (const QString &t : tokens) {
        if (!kept.isEmpty() && (year.match(t).hasMatch() || episode.match(t).hasMatch())) {
            kept << t;
            break;
        }
        if (junk.match(t).hasMatch() || t.contains('-'))
            break;
        kept << t;
    }
    return kept.isEmpty() ? baseName : kept.join(' ');
}

QString SubtitleDownloadDialog::accountPath() const
{
    return Storage::fetchConfigPath() + "/opensubtitles.json";
}

void SubtitleDownloadDialog::loadAccount()
{
    QFile f(accountPath());
    QJsonObject obj;
    if (f.open(QIODevice::ReadOnly))
        obj = QJsonDocument::fromJson(f.readAll()).object();
    apiKey = obj.value("apiKey").toString();
    if (apiKey.isEmpty())
        apiKey = QString::fromLatin1(builtinApiKey);
    username = obj.value("username").toString();
    password = obj.value("password").toString();
    languagesEdit->setText(obj.value("languages").toString("ar,en"));
}

void SubtitleDownloadDialog::saveAccount()
{
    QJsonObject obj;
    // Don't copy the built-in key into the user's file
    obj["apiKey"] = apiKey == QLatin1String(builtinApiKey) ? QString() : apiKey;
    obj["username"] = username;
    obj["password"] = password;
    obj["languages"] = languagesEdit->text().trimmed();
    QDir().mkpath(QFileInfo(accountPath()).absolutePath());
    QFile f(accountPath());
    if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        f.write(QJsonDocument(obj).toJson());
        f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    }
}

void SubtitleDownloadDialog::editAccount()
{
    QDialog d(this);
    d.setWindowTitle(tr("OpenSubtitles.com Account"));
    const bool builtin = apiKey == QLatin1String(builtinApiKey) && !apiKey.isEmpty();
    auto *keyEdit = new QLineEdit(builtin ? QString() : apiKey, &d);
    if (qstrlen(builtinApiKey) > 0)
        keyEdit->setPlaceholderText(tr("Built-in key (leave empty)"));
    auto *userEdit = new QLineEdit(username, &d);
    auto *passEdit = new QLineEdit(password, &d);
    passEdit->setEchoMode(QLineEdit::Password);
    keyEdit->setMinimumWidth(320);
    auto *help = new QLabel(tr("Free API key: <a href=\"%1\">%1</a><br>"
                               "Username and password are optional, but logging in "
                               "raises the daily download limit.").arg(QLatin1String(apiKeyHelpUrl)), &d);
    help->setOpenExternalLinks(true);
    help->setWordWrap(true);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &d);
    connect(buttons, &QDialogButtonBox::accepted, &d, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &d, &QDialog::reject);
    auto *form = new QFormLayout(&d);
    form->addRow(tr("API key:"), keyEdit);
    form->addRow(tr("Username:"), userEdit);
    form->addRow(tr("Password:"), passEdit);
    form->addRow(help);
    form->addRow(buttons);
    if (d.exec() != QDialog::Accepted)
        return;
    apiKey = keyEdit->text().trimmed();
    if (apiKey.isEmpty())
        apiKey = QString::fromLatin1(builtinApiKey);
    username = userEdit->text().trimmed();
    password = passEdit->text();
    token.clear();
    baseHost = "api.opensubtitles.com";
    saveAccount();
    status->setText(apiKey.isEmpty() ? tr("No API key set.") : tr("Account saved."));
}

QNetworkRequest SubtitleDownloadDialog::makeRequest(const QUrl &url) const
{
    QNetworkRequest req(url);
    req.setRawHeader("Api-Key", apiKey.toUtf8());
    req.setRawHeader("User-Agent", userAgent);
    req.setRawHeader("Accept", "application/json");
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    if (!token.isEmpty())
        req.setRawHeader("Authorization", "Bearer " + token.toUtf8());
    return req;
}

void SubtitleDownloadDialog::setBusy(bool busy, const QString &message)
{
    searchButton->setEnabled(!busy);
    bool any = !busy && !results->selectedItems().isEmpty();
    loadButton->setEnabled(any);
    saveButton->setEnabled(any);
    status->setText(message.toHtmlEscaped());
    if (busy)
        setCursor(Qt::BusyCursor);
    else
        unsetCursor();
}

void SubtitleDownloadDialog::login(std::function<void()> then)
{
    setBusy(true, tr("Logging in..."));
    QJsonObject body { { "username", username }, { "password", password } };
    QNetworkReply *reply = net->post(
        makeRequest(QUrl("https://api.opensubtitles.com/api/v1/login")),
        QJsonDocument(body).toJson(QJsonDocument::Compact));
    connect(reply, &QNetworkReply::finished, this, [this, reply, then]() {
        reply->deleteLater();
        QByteArray data = reply->readAll();
        if (reply->error() != QNetworkReply::NoError) {
            // Carry on without a token; anonymous downloads still work (with a lower limit)
            setBusy(false, tr("Login failed: %1").arg(replyError(reply, data)));
            username.clear();
            then();
            return;
        }
        QJsonObject obj = QJsonDocument::fromJson(data).object();
        token = obj.value("token").toString();
        QString host = obj.value("base_url").toString();
        host.remove("https://").remove("http://");
        if (!host.isEmpty())
            baseHost = host.section('/', 0, 0);
        then();
    });
}

void SubtitleDownloadDialog::search()
{
    if (apiKey.isEmpty()) {
        editAccount();
        if (apiKey.isEmpty())
            return;
    }
    if (!username.isEmpty() && token.isEmpty()) {
        login([this]() { search(); });
        return;
    }

    // The API wants lowercase, alphabetically ordered parameters
    QStringList langs = languagesEdit->text().toLower()
            .split(QRegularExpression("[ ,;]+"), Qt::SkipEmptyParts);
    langs.removeDuplicates();
    langs.sort();
    QString query = queryEdit->text().trimmed().toLower();

    QUrlQuery q;
    if (!langs.isEmpty())
        q.addQueryItem("languages", langs.join(','));
    if (!videoHash.isEmpty())
        q.addQueryItem("moviehash", videoHash);
    if (!query.isEmpty())
        q.addQueryItem("query", query);
    if (q.isEmpty()) {
        status->setText(tr("Nothing to search for."));
        return;
    }
    QUrl url(QString("https://%1/api/v1/subtitles").arg(baseHost));
    url.setQuery(q.query(QUrl::FullyEncoded), QUrl::StrictMode);

    saveAccount();
    results->clear();
    setBusy(true, tr("Searching..."));
    QNetworkReply *reply = net->get(makeRequest(url));
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply->deleteLater();
        QByteArray data = reply->readAll();
        if (reply->error() != QNetworkReply::NoError) {
            setBusy(false, tr("Search failed: %1").arg(replyError(reply, data)));
            return;
        }

        QList<Result> found;
        const QJsonArray items = QJsonDocument::fromJson(data).object().value("data").toArray();
        for (const QJsonValue &v : items) {
            QJsonObject a = v.toObject().value("attributes").toObject();
            QJsonArray files = a.value("files").toArray();
            if (files.isEmpty())
                continue;
            QJsonObject file = files.first().toObject();
            Result r;
            r.language = a.value("language").toString();
            r.release = a.value("release").toString();
            r.fileName = file.value("file_name").toString();
            r.fileId = file.value("file_id").toInt();
            r.downloads = a.value("download_count").toInt();
            r.hashMatch = a.value("moviehash_match").toBool();
            r.hearingImpaired = a.value("hearing_impaired").toBool();
            if (r.release.isEmpty())
                r.release = r.fileName;
            found << r;
        }
        std::stable_sort(found.begin(), found.end(), [](const Result &x, const Result &y) {
            if (x.hashMatch != y.hashMatch)
                return x.hashMatch;
            return x.downloads > y.downloads;
        });

        for (const Result &r : std::as_const(found)) {
            auto *item = new QTreeWidgetItem(results);
            item->setText(ColLanguage, r.language.toUpper());
            item->setText(ColRelease, r.release);
            item->setToolTip(ColRelease, r.fileName);
            item->setText(ColDownloads, QString::number(r.downloads));
            item->setTextAlignment(ColDownloads, Qt::AlignRight | Qt::AlignVCenter);
            item->setText(ColMatch, r.hashMatch ? tr("Yes") : QString());
            item->setText(ColHearingImpaired, r.hearingImpaired ? tr("Yes") : QString());
            item->setData(0, Qt::UserRole, r.fileId);
            item->setData(0, Qt::UserRole + 1, r.language);
        }
        restoreStates();
        if (results->topLevelItemCount() > 0)
            results->setCurrentItem(results->topLevelItem(0));
        setBusy(false, found.isEmpty() ? tr("No subtitles found.")
                                       : tr("%n subtitle(s) found.", "", int(found.size())));
    });
}

void SubtitleDownloadDialog::loadSelected()
{
    QTreeWidgetItem *item = results->currentItem();
    if (!item)
        return;
    int fileId = item->data(0, Qt::UserRole).toInt();
    if (tempFiles.contains(fileId) && QFile::exists(tempFiles.value(fileId)))
        loadTemp(fileId);
    else
        fetchSubtitle(fileId, item->data(0, Qt::UserRole + 1).toString(), Action::Load);
}

void SubtitleDownloadDialog::saveSelected()
{
    QTreeWidgetItem *item = results->currentItem();
    if (!item)
        return;
    int fileId = item->data(0, Qt::UserRole).toInt();
    QString language = item->data(0, Qt::UserRole + 1).toString();
    if (tempFiles.contains(fileId) && QFile::exists(tempFiles.value(fileId)))
        saveBesideVideo(fileId, language);
    else
        fetchSubtitle(fileId, language, Action::Save);
}

QString SubtitleDownloadDialog::tempFolder() const
{
    return QDir::tempPath() + "/mpc-hc-subtitles";
}

void SubtitleDownloadDialog::restoreStates()
{
    QFileInfo video(videoFile.toLocalFile());
    const QString base = video.completeBaseName() + ".";

    // Temp copies are named <video>.<lang>.<file_id>.<ext>
    QDir temp(tempFolder());
    const QStringList tempNames = temp.entryList(QDir::Files);
    QHash<int, QString> found;
    for (const QString &name : tempNames) {
        if (!name.startsWith(base))
            continue;
        QStringList parts = name.mid(base.size()).split('.');
        bool ok = false;
        int id = parts.size() >= 3 ? parts.at(parts.size() - 2).toInt(&ok) : 0;
        if (ok)
            found.insert(id, temp.absoluteFilePath(name));
    }

    // Copies saved next to the video (or in the fallback folder)
    QStringList savedPaths;
    for (const QString &dir : { video.absolutePath(), Storage::fetchConfigPath() + "/subtitles" }) {
        QDir d(dir);
        for (const QString &name : d.entryList(QDir::Files))
            if (name.startsWith(base) && name != video.fileName())
                savedPaths << d.absoluteFilePath(name);
    }
    auto isSaved = [&savedPaths](const QString &tempPath) {
        QFile t(tempPath);
        if (!t.open(QIODevice::ReadOnly))
            return false;
        const QByteArray data = t.readAll();
        for (const QString &p : savedPaths) {
            QFile f(p);
            if (f.size() == data.size() && f.open(QIODevice::ReadOnly) && f.readAll() == data)
                return true;
        }
        return false;
    };

    for (int i = 0; i < results->topLevelItemCount(); i++) {
        int id = results->topLevelItem(i)->data(0, Qt::UserRole).toInt();
        if (!found.contains(id))
            continue;
        tempFiles.insert(id, found.value(id));
        if (isSaved(found.value(id)))
            markRow(id, tr("Saved"));
        else if (loadedIds.contains(id))
            markRow(id, tr("Loaded"));
        else
            markRow(id, tr("Downloaded"));
    }
}

void SubtitleDownloadDialog::markRow(int fileId, const QString &state)
{
    for (int i = 0; i < results->topLevelItemCount(); i++) {
        QTreeWidgetItem *item = results->topLevelItem(i);
        if (item->data(0, Qt::UserRole).toInt() == fileId)
            item->setText(ColState, state);
    }
}

void SubtitleDownloadDialog::fetchSubtitle(int fileId, const QString &language, Action action)
{
    setBusy(true, tr("Requesting download..."));
    QJsonObject body { { "file_id", fileId } };
    QNetworkReply *reply = net->post(
        makeRequest(QUrl(QString("https://%1/api/v1/download").arg(baseHost))),
        QJsonDocument(body).toJson(QJsonDocument::Compact));
    connect(reply, &QNetworkReply::finished, this, [this, reply, fileId, language, action]() {
        reply->deleteLater();
        QByteArray data = reply->readAll();
        if (reply->error() != QNetworkReply::NoError) {
            setBusy(false, tr("Download failed: %1").arg(replyError(reply, data)));
            return;
        }
        QJsonObject obj = QJsonDocument::fromJson(data).object();
        QUrl link(obj.value("link").toString());
        if (!link.isValid() || link.isEmpty()) {
            setBusy(false, tr("Download failed: %1").arg(obj.value("message").toString()));
            return;
        }
        QString fileName = obj.value("file_name").toString();
        int remaining = obj.value("remaining").toInt(-1);

        setBusy(true, tr("Downloading..."));
        QNetworkRequest req(link);
        req.setRawHeader("User-Agent", userAgent);
        QNetworkReply *file = net->get(req);
        connect(file, &QNetworkReply::finished, this,
                [this, file, fileId, language, action, fileName, remaining]() {
            file->deleteLater();
            QByteArray subs = file->readAll();
            if (file->error() != QNetworkReply::NoError || subs.isEmpty()) {
                setBusy(false, tr("Download failed: %1").arg(file->errorString()));
                return;
            }
            // Keep it in the temp folder; it only goes beside the video on Save
            QString lang = language.isEmpty() ? QString("und") : language;
            QString suffix = QFileInfo(fileName).suffix().toLower();
            if (suffix.isEmpty())
                suffix = "srt";
            QDir().mkpath(tempFolder());
            QString temp = QString("%1/%2.%3.%4.%5").arg(tempFolder(),
                    QFileInfo(videoFile.toLocalFile()).completeBaseName(), lang)
                    .arg(fileId).arg(suffix);
            QFile f(temp);
            if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)
                    || f.write(subs) != subs.size()) {
                setBusy(false, tr("Could not write %1").arg(temp));
                return;
            }
            f.close();
            tempFiles.insert(fileId, temp);

            if (action == Action::Load)
                loadTemp(fileId);
            else
                saveBesideVideo(fileId, language);
            if (remaining >= 0)
                status->setText(status->text() + " "
                                + tr("(%1 downloads left today)").arg(remaining));
        });
    });
}

void SubtitleDownloadDialog::loadTemp(int fileId)
{
    QString temp = tempFiles.value(fileId);
    if (!loadedIds.contains(fileId)) {
        emit subtitleDownloaded(QUrl::fromLocalFile(temp));
        loadedIds.insert(fileId);
        sessionLoaded[videoFile.toLocalFile()].insert(fileId);
    }
    markRow(fileId, tr("Loaded"));
    setBusy(false, tr("Loaded %1 (not saved; use Save beside video to keep it)")
                   .arg(QFileInfo(temp).fileName()));
}

void SubtitleDownloadDialog::saveBesideVideo(int fileId, const QString &language)
{
    QFile tempFile(tempFiles.value(fileId));
    if (!tempFile.open(QIODevice::ReadOnly)) {
        setBusy(false, tr("Could not read the downloaded subtitle."));
        return;
    }
    const QByteArray data = tempFile.readAll();
    QString lang = language.isEmpty() ? QString("und") : language;
    QString suffix = QFileInfo(tempFile.fileName()).suffix();
    QFileInfo video(videoFile.toLocalFile());

    auto writeTo = [&](const QString &dir) -> QString {
        QString base = dir + "/" + video.completeBaseName() + "." + lang;
        QString path = base + "." + suffix;
        for (int n = 2; QFile::exists(path); n++) {
            // Same subtitle saved before: reuse it instead of saving a copy
            QFile existing(path);
            if (existing.size() == data.size() && existing.open(QIODevice::ReadOnly)
                    && existing.readAll() == data)
                return path;
            path = QString("%1.%2.%3").arg(base).arg(n).arg(suffix);
        }
        QFile f(path);
        if (!f.open(QIODevice::WriteOnly))
            return {};
        if (f.write(data) != data.size())
            return {};
        return path;
    };

    QString path = writeTo(video.absolutePath());
    if (path.isEmpty()) {
        // Read-only media folder: keep it in the config folder instead
        QString fallback = Storage::fetchConfigPath() + "/subtitles";
        QDir().mkpath(fallback);
        path = writeTo(fallback);
    }
    if (path.isEmpty()) {
        setBusy(false, tr("Could not save the subtitle file."));
        return;
    }
    // Saved without trying it first: load the saved copy now
    if (!loadedIds.contains(fileId)) {
        emit subtitleDownloaded(QUrl::fromLocalFile(path));
        loadedIds.insert(fileId);
        sessionLoaded[videoFile.toLocalFile()].insert(fileId);
    }
    markRow(fileId, tr("Saved"));
    setBusy(false, tr("Saved %1").arg(QFileInfo(path).fileName()));
}
