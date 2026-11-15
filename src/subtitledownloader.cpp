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
enum Column { ColLanguage, ColRelease, ColScore, ColDownloads, ColMatch, ColHearingImpaired, ColState };

struct Result {
    QString language;
    QString release;
    QString fileName;
    QString movieName;     // feature_details/movie_name
    int year = -1, season = -1, episode = -1;   // feature_details
    int fileId = 0;
    int downloads = 0;
    bool hashMatch = false;
    bool hearingImpaired = false;
    int langRank = 0;      // position in the user's language list (ar,en -> ar first)
    int score = 0;         // MPC-HC style match score against the video file name
};

// ---------------------------------------------------------------------------
// Port of MPC-HC's subtitle ranking (src/mpc-hc/SubtitlesProviders.cpp):
// the video and subtitle file names are split into title / year / SxxEyy /
// resolution / format / codecs / release group, and compared field by field.
#define DEAD "[-\\[('*:;.,_ /!@#$%?)\\]]"
#define TAG(expr) "(?<![^-\\[('*:;.,_ /!@#$%?)\\]])(" expr ")(?![^-\\[('*:;.,_ /!@#$%?)\\]])"

struct NameInfo {
    QString title, title2, resolution, format, audioCodec, videoCodec, releaseGroup;
    int year = -1, season = -1, episode = -1;
};

QString normalizeTitle(QString t)
{
    // MPC-HC NormalizeString: drop " and ", turn !?&: into spaces, remove '
    static const QRegularExpression dead(DEAD "+");
    t = t.replace(dead, " ").toLower();
    t.replace(QRegularExpression(" and "), " ");
    t.replace(QRegularExpression(" *[!?&:] *"), " ");
    t.remove('\'');
    return t.simplified();
}

QString normalizeTag(QString t)
{
    return t.toLower().remove(QRegularExpression("[-._ ]"));
}

NameInfo parseName(QString name)
{
    static const QRegularExpression ext("\\.(srt|ass|ssa|sub|idx|vtt|smi|txt)$",
                                        QRegularExpression::CaseInsensitiveOption);
    name.remove(ext);
    const auto ci = QRegularExpression::CaseInsensitiveOption;
    static const QRegularExpression reYear(TAG("(?:19|20)\\d{2}"), ci);
    static const QRegularExpression reSE(TAG("S(\\d{1,2})E(\\d{1,3})|(\\d{1,2})x(\\d{1,3})"), ci);
    static const QRegularExpression reRes(TAG("(?:360|480|576|720|1080|2160)[pi]?"), ci);
    static const QRegularExpression reFormat(TAG(
        "HD-?Rip|HD-?DVD(?:-?Rip)?|HD-?TV|PD-?TV|DVTV|DVB(?:-?Rip)?|TV-?Rip|B[DR]Rip|Blu-?Ray"
        "|DVD-?(?:Rip|ivX)?|VIDEO-TS|DVD-?SCR|SCREENER|WEB-?DL|WEB-?Rip|VHS|CAM|TS"), ci);
    static const QRegularExpression reAudio(TAG("AC3|DTS(?:[-._ ]?ES)?|He-AAC|AAC-He|AAC"), ci);
    static const QRegularExpression reVideo(TAG("XviD|DivX|DVDivX|[hx][-._ ]?26[45]|HEVC|AV1|Rv10|Mpeg2"), ci);
    static const QRegularExpression reWord("[^-\\[('*:;.,_ /!@#$%?)\\]]+");

    NameInfo info;
    int titleEnd = int(name.size());
    int afterIdEnd = -1;   // end of year/SxxEyy, where title2 may start
    int firstTag = int(name.size());
    int lastTagEnd = -1;

    QRegularExpressionMatch m = reSE.match(name);
    if (m.hasMatch()) {
        info.season = (m.captured(2).isEmpty() ? m.captured(4) : m.captured(2)).toInt();
        info.episode = (m.captured(3).isEmpty() ? m.captured(5) : m.captured(3)).toInt();
        titleEnd = qMin(titleEnd, int(m.capturedStart(1)));
        afterIdEnd = qMax(afterIdEnd, int(m.capturedEnd(1)));
    }
    // a year at the very start is part of the title (e.g. "2012.2009.720p")
    QRegularExpressionMatchIterator years = reYear.globalMatch(name);
    while (years.hasNext()) {
        QRegularExpressionMatch y = years.next();
        if (y.capturedStart(1) == 0)
            continue;
        info.year = y.captured(1).toInt();
        titleEnd = qMin(titleEnd, int(y.capturedStart(1)));
        afterIdEnd = qMax(afterIdEnd, int(y.capturedEnd(1)));
        break;
    }
    auto tag = [&](const QRegularExpression &re, QString &out) {
        QRegularExpressionMatch t = re.match(name);
        if (!t.hasMatch())
            return;
        out = normalizeTag(t.captured(1));
        firstTag = qMin(firstTag, int(t.capturedStart(1)));
        lastTagEnd = qMax(lastTagEnd, int(t.capturedEnd(1)));
    };
    tag(reRes, info.resolution);
    tag(reFormat, info.format);
    tag(reAudio, info.audioCodec);
    tag(reVideo, info.videoCodec);

    titleEnd = qMin(titleEnd, firstTag);
    info.title = normalizeTitle(name.left(titleEnd));
    if (afterIdEnd >= 0 && firstTag > afterIdEnd)
        info.title2 = normalizeTitle(name.mid(afterIdEnd, firstTag - afterIdEnd));
    // release group: the word right after the run of tags (usually "-GROUP")
    if (lastTagEnd >= 0) {
        QRegularExpressionMatchIterator words = reWord.globalMatch(name, lastTagEnd);
        static const QRegularExpression ignore(
            "^(?:\\d{1,2}bit|\\d(?:\\.\\d)?ch|5\\.1|ddp?5|atmos|hdr|10bit|proper|repack|extended|"
            "remastered|internal|limited|uncut|unrated|dual|multi|esubs?|nf|amzn|dsnp|hmax|atvp)$",
            QRegularExpression::CaseInsensitiveOption);
        while (words.hasNext()) {
            QString w = words.next().captured(0);
            if (reRes.match(w).hasMatch() || reFormat.match(w).hasMatch()
                    || reAudio.match(w).hasMatch() || reVideo.match(w).hasMatch()
                    || ignore.match(w).hasMatch())
                continue;
            info.releaseGroup = w.toLower();
            break;
        }
    }
    return info;
}

int mpcScore(const NameInfo &video, const NameInfo &sub, const QString &movieName)
{
    auto same = [](const QString &a, const QString &b) { return !a.isEmpty() && a == b; };
    int score = 0;
    QString featureTitle = normalizeTitle(movieName);
    if (!video.title.isEmpty() && (video.title == sub.title || video.title == featureTitle))
        score += 3;
    else if (!video.title.isEmpty() || !featureTitle.isEmpty())
        score -= 3;
    score += (video.year != -1 && video.year == sub.year) ? 1 : 0;
    score += (video.season != -1 && video.season == sub.season) ? 2 : video.season > 0 ? -2 : 0;
    score += (video.episode != -1 && video.episode == sub.episode) ? 2 : video.episode > 0 ? -2 : 0;
    score += same(video.title2, sub.title2) ? 2 : 0;
    score += same(video.resolution, sub.resolution) ? 1 : 0;
    score += same(video.format, sub.format) ? 1 : 0;
    score += same(video.audioCodec, sub.audioCodec) ? 1 : 0;
    score += same(video.videoCodec, sub.videoCodec) ? 1 : 0;
    score += same(video.releaseGroup, sub.releaseGroup) ? 1 : 0;
    return score;
}
#undef TAG
#undef DEAD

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
    results->setHeaderLabels({ tr("Language"), tr("Release"), tr("Score"), tr("Downloads"),
                               tr("Hash match"), tr("HI"), tr("State") });
    results->header()->setStretchLastSection(false);
    results->header()->setSectionResizeMode(ColRelease, QHeaderView::Stretch);
    results->header()->setSectionResizeMode(ColLanguage, QHeaderView::ResizeToContents);
    results->header()->setSectionResizeMode(ColScore, QHeaderView::ResizeToContents);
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
    // Like MPC-HC: search with the full file name (OpenSubtitles matches release
    // names itself); the cleaned-up title is used as a fallback when nothing is found
    queryEdit->setText(QFileInfo(localPath).completeBaseName());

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
    const QStringList langOrder = langs;   // the user's preference order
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
    connect(reply, &QNetworkReply::finished, this, [this, reply, langOrder, query]() {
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
            QJsonObject feature = a.value("feature_details").toObject();
            r.movieName = feature.value("movie_name").toString();
            r.year = feature.value("year").toInt(-1);
            r.season = feature.value("season_number").toInt(-1);
            r.episode = feature.value("episode_number").toInt(-1);
            if (r.release.isEmpty())
                r.release = r.fileName;
            found << r;
        }
        if (found.isEmpty() && !fallbackTried) {
            // MPC-HC also retries when the file-name search finds nothing
            fallbackTried = true;
            QString clean = cleanQuery(QFileInfo(videoFile.toLocalFile()).completeBaseName());
            if (!clean.isEmpty() && clean.toLower() != query) {
                queryEdit->setText(clean);
                setBusy(false, QString());
                search();
                return;
            }
        }

        // MPC-HC order: language priority, then non-hearing-impaired first, then
        // its match score; equal entries keep the order OpenSubtitles returned
        const NameInfo video = parseName(QFileInfo(videoFile.toLocalFile()).completeBaseName());
        for (Result &r : found) {
            int rank = langOrder.indexOf(r.language.toLower());
            r.langRank = rank < 0 ? int(langOrder.size()) : rank;
            NameInfo sub = parseName(r.fileName.isEmpty() ? r.release : r.fileName);
            // feature details win over what the file name says (as in MPC-HC)
            if (r.year > 0) sub.year = r.year;
            if (r.season > 0) sub.season = r.season;
            if (r.episode > 0) sub.episode = r.episode;
            r.score = mpcScore(video, sub, r.movieName);
        }
        std::stable_sort(found.begin(), found.end(), [](const Result &x, const Result &y) {
            if (x.langRank != y.langRank)
                return x.langRank < y.langRank;
            if (x.hearingImpaired != y.hearingImpaired)
                return !x.hearingImpaired;
            return x.score > y.score;
        });

        for (const Result &r : std::as_const(found)) {
            auto *item = new QTreeWidgetItem(results);
            item->setText(ColLanguage, r.language.toUpper());
            item->setText(ColRelease, r.release);
            item->setToolTip(ColRelease, r.fileName);
            item->setText(ColScore, QString::number(r.score));
            item->setTextAlignment(ColScore, Qt::AlignRight | Qt::AlignVCenter);
            item->setToolTip(ColScore, tr("MPC-HC match score: title, year, season/episode, "
                                          "resolution, source, codecs and release group"));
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
