#include "lyrics.hpp"

#include <qdiriterator.h>
#include <qfileinfo.h>
#include <qjsonarray.h>
#include <qnetworkcookiejar.h>
#include <qregularexpression.h>
#include <qsavefile.h>
#include <qset.h>
#include <qurlquery.h>

#include <opencc/opencc.h>

#include <algorithm>

#include "config/rootnodes.hpp"
#include "config/serviceconfig.hpp"
#include "config/userpaths.hpp"

namespace {

Q_LOGGING_CATEGORY(lcLyrics, "caelestia.lyrics", QtInfoMsg)

} // namespace

namespace caelestia::shell::services {

using Qt::StringLiterals::operator""_s;
using Qt::StringLiterals::operator""_ba;

namespace {

constexpr int k_loadDebounceMs = 50;
constexpr qreal k_indexFudge = 0.1;

[[nodiscard]] const QHash<QByteArray, QByteArray>& netEaseHeaders() {
    static const QHash<QByteArray, QByteArray> k_h = {
        { "User-Agent"_ba, "Mozilla/5.0 (X11; Linux x86_64; rv:120.0) Gecko/20100101 Firefox/120.0"_ba },
        { "Referer"_ba, "https://music.163.com/"_ba },
    };
    return k_h;
}

// Pear Desktop's API server plugin, which knows the YouTube video id of the playing track
const QString k_pearApi = u"http://127.0.0.1:26538"_s;
const QString k_pearClientId = u"caelestia-shell"_s;

[[nodiscard]] QUrl innertubeUrl(const QString& endpoint) {
    return QUrl(u"https://music.youtube.com/youtubei/v1/%1?prettyPrint=false"_s.arg(endpoint));
}

[[nodiscard]] QJsonObject innertubeContext(const QString& clientName, const QString& clientVersion) {
    return { { u"client"_s, QJsonObject{ { u"clientName"_s, clientName }, { u"clientVersion"_s, clientVersion } } } };
}

[[nodiscard]] const QHash<QByteArray, QByteArray>& youTubeHeaders() {
    static const QHash<QByteArray, QByteArray> k_h = {
        { "User-Agent"_ba, "Mozilla/5.0 (X11; Linux x86_64; rv:120.0) Gecko/20100101 Firefox/120.0"_ba },
    };
    return k_h;
}

[[nodiscard]] const QHash<QByteArray, QByteArray>& lrclibHeaders() {
    static const QHash<QByteArray, QByteArray> k_h = {
        { "User-Agent"_ba, "caelestia-shell (https://github.com/caelestia-dots/shell)"_ba },
    };
    return k_h;
}

[[nodiscard]] QString joinArtists(const QString& s) {
    return s.trimmed();
}

[[nodiscard]] QString sanitizeFilenamePart(const QString& s) {
    QString out;
    out.reserve(s.size());
    for (const QChar c : s) {
        if (c == u'/' || c == u'\0') {
            out.append(u'_');
        } else {
            out.append(c);
        }
    }
    return out;
}

[[nodiscard]] bool containsCi(const QString& haystack, const QString& needle) {
    return haystack.contains(needle, Qt::CaseInsensitive);
}

// Normalize matching metadata only; keep the original lyrics and displayed names.
[[nodiscard]] QString convertChinese(const QString& text, bool traditional) {
    struct Converter {
        explicit Converter(const char* config)
            : handle(opencc_open(config)) {}

        opencc_t handle;

        ~Converter() {
            if (handle != reinterpret_cast<opencc_t>(-1)) {
                opencc_close(handle);
            }
        }
    };

    static Converter toSimplified("t2s.json");
    static Converter toTraditional("s2tw.json");
    const auto& converter = traditional ? toTraditional : toSimplified;
    if (converter.handle == reinterpret_cast<opencc_t>(-1)) {
        return text;
    }
    const QByteArray utf8 = text.toUtf8();
    char* converted = opencc_convert_utf8(converter.handle, utf8.constData(), static_cast<size_t>(utf8.size()));
    if (!converted) {
        return text;
    }
    const QString result = QString::fromUtf8(converted);
    opencc_convert_utf8_free(converted);
    return result;
}

[[nodiscard]] QString simplifiedMetadata(const QString& text) {
    return convertChinese(text, false);
}

[[nodiscard]] QString metadataKey(const QString& text) {
    const QString normalized = simplifiedMetadata(text).normalized(QString::NormalizationForm_KC).toCaseFolded();
    QString result;
    for (const QChar c : normalized) {
        if (c.isLetterOrNumber() || c.isMark()) {
            result.append(c);
        }
    }
    return result;
}

// Player titles often carry suffixes like "(Ado)" or "[MV]" that lyrics providers don't have
[[nodiscard]] QString baseTitle(const QString& text) {
    static const QRegularExpression k_re(u"\\s*[(\\[（【][^)\\]）】]*[)\\]）】]"_s);
    const QString out = QString(text).remove(k_re).trimmed();
    return out.isEmpty() ? text : out;
}

[[nodiscard]] bool artistMatches(const QString& expected, const QString& actual) {
    const QString a = metadataKey(expected);
    const QString b = metadataKey(actual);
    if (a.isEmpty() || b.isEmpty()) {
        return false;
    }
    return a == b || (std::min(a.size(), b.size()) >= 3 && (a.contains(b) || b.contains(a)));
}

[[nodiscard]] bool containsKana(const QStringList& lines) {
    return std::ranges::any_of(lines, [](const QString& line) {
        return std::ranges::any_of(line, [](QChar c) {
            return c.unicode() >= 0x3040 && c.unicode() <= 0x30FF;
        });
    });
}

[[nodiscard]] QSet<QString> bigrams(const QString& key) {
    if (key.size() < 2) {
        return { key };
    }
    QSet<QString> out;
    for (qsizetype i = 0; i + 1 < key.size(); ++i) {
        out.insert(key.mid(i, 2));
    }
    return out;
}

[[nodiscard]] bool durationMatches(qreal expected, qreal actual) {
    return expected <= 0 || (qIsFinite(actual) && actual > 0 && qAbs(expected - actual) <= 10.0);
}

} // namespace

Lyrics::Lyrics(QObject* parent)
    : QObject(parent)
    , m_nam(new QNetworkAccessManager(this))
    , m_loadDebounce(new QTimer(this)) {
    m_loadDebounce->setSingleShot(true);
    m_loadDebounce->setInterval(k_loadDebounceMs);
    QObject::connect(m_loadDebounce, &QTimer::timeout, this, &Lyrics::doLoad);

    const auto* cfg = config::ConfigSingleton::instance();
    const auto* svcCfg = cfg->services();
    const auto* paths = cfg->paths();

    m_preferredBackend = svcCfg->lyricsBackend();

    QObject::connect(
        svcCfg, &config::ServiceConfig::lyricsBackendChanged, this, &Lyrics::onPreferredBackendConfigChanged);
    QObject::connect(paths, &config::UserPaths::lyricsDirChanged, this, &Lyrics::onLyricsDirChanged);

    loadLyricsMap();

    QFile token(pearTokenPath());
    if (token.open(QIODevice::ReadOnly)) {
        m_pearToken = QString::fromUtf8(token.readAll()).trimmed();
    }
}

QStringList Lyrics::lyrics() const {
    return m_lyrics;
}

QStringList Lyrics::romanizations() const {
    return m_romanizations;
}

QStringList Lyrics::translations() const {
    return m_translations;
}

bool Lyrics::hasRomanization() const {
    return m_hasRomanization;
}

bool Lyrics::hasTranslation() const {
    return m_hasTranslation;
}

LyricsBackend Lyrics::backend() const {
    return m_backend;
}

LyricsBackend Lyrics::preferredBackend() const {
    return m_preferredBackend;
}

void Lyrics::setPreferredBackend(LyricsBackend value) {
    if (m_preferredBackend == value) {
        return;
    }
    m_preferredBackend = value;
    emit preferredBackendChanged();

    config::ConfigSingleton::instance()->services()->set_lyricsBackend(value);

    scheduleLoad();
}

QList<LyricCandidate> Lyrics::lyricCandidates() const {
    return m_candidates;
}

LyricCandidate Lyrics::selectedCandidate() const {
    return m_selected;
}

void Lyrics::setSelectedCandidate(const LyricCandidate& value) {
    if (m_selected == value) {
        return;
    }
    m_selected = value;
    emit selectedCandidateChanged();

    if (!value.isValid()) {
        return;
    }

    const auto b = value.backend();
    setBackend(b);
    setLoading(true);

    cancelInFlight();
    const int reqId = newRequestId();

    if (b == LyricsBackend::LRCLIB || b == LyricsBackend::NetEase || b == LyricsBackend::YouTube) {
        const QString cached = readCachedLrc(b, value.id());
        if (!cached.isEmpty()) {
            const auto lines = parseLrc(cached);
            if (!lines.isEmpty()) {
                m_netEaseId = b == LyricsBackend::NetEase ? value.id() : QString();
                setLines(lines, b);
                setLoading(false);
                if (!m_settingFromPrefs) {
                    persistTrackPrefs();
                }
                return;
            }
        }
    }

    if (b == LyricsBackend::LRCLIB) {
        fetchLrclibById(value.id(), reqId);
    } else if (b == LyricsBackend::NetEase) {
        fetchNetEaseLyricsById(value.id(), reqId);
    } else if (b == LyricsBackend::YouTube) {
        fetchYouTubeLyrics(value.id(), reqId);
    } else if (b == LyricsBackend::Local) {
        // For local, the id is the file path. Read directly.
        QFile f(value.id());
        if (f.open(QIODevice::ReadOnly)) {
            const QString text = QString::fromUtf8(f.readAll());
            const auto lines = parseLrc(text);
            if (lines.isEmpty())
                setPlainLyrics(text, LyricsBackend::Local);
            else
                setLines(lines, LyricsBackend::Local);
            setLoading(false);
        } else {
            qCWarning(lcLyrics) << "selectedCandidate: cannot open local file" << value.id();
            setLoading(false);
        }
    }

    if (!m_settingFromPrefs) {
        persistTrackPrefs();
    }
}

bool Lyrics::loading() const {
    return m_loading;
}

bool Lyrics::hasLyrics() const {
    return m_hasLyrics;
}

bool Lyrics::synced() const {
    return m_synced;
}

qreal Lyrics::offset() const {
    return m_offset;
}

void Lyrics::setOffset(qreal value) {
    if (qFuzzyCompare(m_offset, value)) {
        return;
    }
    m_offset = value;
    emit offsetChanged();

    if (!m_settingFromPrefs) {
        persistTrackPrefs();
    }
}

QString Lyrics::trackArtist() const {
    return m_artist;
}

QString Lyrics::trackTitle() const {
    return m_title;
}

int Lyrics::indexForTime(qreal time) const {
    if (!m_synced || m_lines.isEmpty()) {
        return -1;
    }
    const qreal target = time - m_offset + k_indexFudge;
    qsizetype lo = 0;
    qsizetype hi = m_lines.size();
    while (lo < hi) {
        const qsizetype mid = lo + (hi - lo) / 2;
        if (m_lines.at(mid).time <= target) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return static_cast<int>(lo - 1);
}

qreal Lyrics::timeForIndex(int index) const {
    if (!m_synced || index < 0 || index >= m_lines.size()) {
        return -1.0;
    }
    return m_lines.at(index).time + m_offset;
}

void Lyrics::setTrack(const QString& artist, const QString& title, const QString& album, qreal duration) {
    const QString a = artist.trimmed();
    const QString t = title.trimmed();

    if (a == m_artist && t == m_title && album == m_album && qFuzzyCompare(duration + 1.0, m_duration + 1.0)) {
        return;
    }

    m_artist = a;
    m_title = t;
    m_album = album;
    m_duration = duration;
    emit trackChanged();

    scheduleLoad();
}

void Lyrics::clearTrack() {
    cancelInFlight();
    m_artist.clear();
    m_title.clear();
    m_album.clear();
    m_duration = 0.0;
    emit trackChanged();

    clearCandidates();
    clearLines();
    setLoading(false);
}

void Lyrics::refresh() {
    scheduleLoad();
}

void Lyrics::setBackend(LyricsBackend value) {
    if (m_backend == value) {
        return;
    }
    m_backend = value;
    emit backendChanged();
}

void Lyrics::setLoading(bool value) {
    if (m_loading == value) {
        return;
    }
    m_loading = value;
    emit loadingChanged();
}

void Lyrics::setLines(QVector<LyricLine> lines, LyricsBackend source, bool synced) {
    if (synced) {
        std::ranges::sort(lines, [](const LyricLine& a, const LyricLine& b) {
            return a.time < b.time;
        });
    }
    m_synced = synced;

    m_lines = std::move(lines);
    QStringList list;
    list.reserve(m_lines.size());
    for (const auto& l : std::as_const(m_lines)) {
        list.append(convertChinese(l.text, true));
    }
    m_lyrics = std::move(list);
    if (source != LyricsBackend::NetEase) {
        m_netEaseId.clear();
    }

    clearExtras();
    setBackend(source);
    emit lyricsChanged();

    const auto hasLyrics = !m_lines.isEmpty();
    if (hasLyrics != m_hasLyrics) {
        m_hasLyrics = hasLyrics;
        emit hasLyricsChanged();
    }

    loadExtras();
}

void Lyrics::setPlainLyrics(const QString& text, LyricsBackend source) {
    QVector<LyricLine> lines;
    const auto paragraphs = text.split(u'\n');
    for (const auto& paragraph : paragraphs) {
        lines.append({ -1.0, paragraph.trimmed() });
    }
    while (!lines.isEmpty() && lines.first().text.isEmpty()) {
        lines.removeFirst();
    }
    while (!lines.isEmpty() && lines.last().text.isEmpty()) {
        lines.removeLast();
    }
    setLines(std::move(lines), source, false);
}

void Lyrics::rememberPlainLyrics(const QJsonObject& candidate) {
    const QString text = candidate.value(u"plainLyrics"_s).toString();
    const qreal duration = candidate.value(u"duration"_s).toDouble();
    if (text.trimmed().isEmpty() || !titleMatches(candidate.value(u"trackName"_s).toString()) ||
        !artistMatchesTrack(candidate.value(u"artistName"_s).toString()) || !durationMatches(m_duration, duration)) {
        return;
    }
    const qreal score = (m_duration > 0 ? qAbs(m_duration - duration) : 0.0) +
                        (metadataKey(candidate.value(u"albumName"_s).toString()) == metadataKey(m_album) ? 0.0 : 1.0);
    if (!m_plainText.isEmpty() && score >= m_plainScore) {
        return;
    }
    m_plainText = text;
    m_plainScore = score;
    m_plainCandidate =
        LyricCandidate(LyricsBackend::LRCLIB, QString::number(static_cast<qint64>(candidate.value(u"id"_s).toDouble())),
            candidate.value(u"trackName"_s).toString(), candidate.value(u"artistName"_s).toString(),
            candidate.value(u"albumName"_s).toString(), duration);
}

void Lyrics::finishWithoutSynced() {
    if (!m_plainText.isEmpty()) {
        m_selected = m_plainCandidate;
        appendCandidates({ m_selected });
        emit selectedCandidateChanged();
        setPlainLyrics(m_plainText, m_selected.backend());
        // Don't persist an automatic plain selection: search for synced lyrics
        // again on the next play in case the provider has added them.
    }
    setLoading(false);
}

void Lyrics::clearLines() {
    if (!m_hasLyrics) {
        return;
    }

    // Doesn't actually clear lines, set a flag instead so anims can run
    m_hasLyrics = false;
    emit hasLyricsChanged();
}

void Lyrics::appendCandidates(const QList<LyricCandidate>& add) {
    if (add.isEmpty()) {
        return;
    }
    bool changed = false;
    for (const auto& c : add) {
        if (!m_candidates.contains(c)) {
            m_candidates.append(c);
            changed = true;
        }
    }
    if (changed) {
        emit lyricCandidatesChanged();
    }
}

void Lyrics::clearCandidates() {
    if (m_candidates.isEmpty()) {
        return;
    }
    m_candidates.clear();
    emit lyricCandidatesChanged();
}

void Lyrics::scheduleLoad() {
    m_loadDebounce->start();
}

int Lyrics::newRequestId() {
    return ++m_currentRequestId;
}

void Lyrics::cancelInFlight() {
    for (auto it = m_pendingReplies.begin(); it != m_pendingReplies.end(); ++it) {
        const auto& replies = it.value();
        for (const auto& ptr : replies) {
            if (auto* const reply = ptr.data()) {
                reply->abort();
                reply->deleteLater();
            }
        }
    }
    m_pendingReplies.clear();
}

void Lyrics::trackReply(int reqId, QNetworkReply* reply) {
    if (!reply) {
        return;
    }
    m_pendingReplies[reqId].append(QPointer<QNetworkReply>(reply));
}

void Lyrics::doLoad() {
    if (m_artist.isEmpty() && m_title.isEmpty()) {
        clearLines();
        clearCandidates();
        setLoading(false);
        return;
    }

    cancelInFlight();
    const int reqId = newRequestId();

    setLoading(true);
    clearLines();
    clearCandidates();
    m_selected = {};
    m_plainText.clear();
    m_plainCandidate = {};
    m_plainScore = std::numeric_limits<qreal>::max();
    m_altTitle.clear();
    m_altNames.clear();

    // Restore per-track prefs (offset, last-selected backend/id)
    m_settingFromPrefs = true;
    const QJsonObject saved = m_lyricsMap.value(trackKey()).toObject();
    setOffset(saved.value(u"offset"_s).toDouble(0.0));
    LyricCandidate restored;
    const QString savedBackendKey = saved.value(u"backend"_s).toString();
    const QString savedId = saved.value(u"id"_s).toString();
    if (!savedBackendKey.isEmpty() && !savedId.isEmpty()) {
        restored = LyricCandidate(backendFromKey(savedBackendKey), savedId, m_title, m_artist, m_album, m_duration);
    }
    m_settingFromPrefs = false;

    // Always populate online candidates for the picker, regardless of preferred backend
    searchLrclibCandidates(reqId);
    searchNetEaseCandidates(reqId);

    m_restored = restored;

    // Auto mode looks for local and YouTube lyrics before falling back to the saved selection (see chainNext)
    if (restored.isValid() && m_preferredBackend != LyricsBackend::Auto) {
        // Honor saved selection for this track
        m_settingFromPrefs = true;
        setSelectedCandidate(restored);
        m_settingFromPrefs = false;
        return;
    }

    // Primary attempt by preferred backend
    switch (m_preferredBackend) {
    case LyricsBackend::Local:
        tryLocal(reqId);
        break;
    case LyricsBackend::LRCLIB:
        tryLrclib(reqId);
        break;
    case LyricsBackend::NetEase:
        tryNetEase(reqId);
        break;
    case LyricsBackend::YouTube:
        tryYouTube(reqId);
        break;
    case LyricsBackend::Auto:
    default:
        tryLocal(reqId);
        break;
    }
}

void Lyrics::chainNext(LyricsBackend justFailed, int reqId) {
    if (m_preferredBackend != LyricsBackend::Auto) {
        // Non-auto modes don't chain
        finishWithoutSynced();
        return;
    }
    switch (justFailed) {
    case LyricsBackend::Local:
        tryYouTube(reqId);
        return;
    case LyricsBackend::YouTube:
        if (m_restored.isValid() && m_restored.backend() != LyricsBackend::YouTube) {
            m_settingFromPrefs = true;
            setSelectedCandidate(m_restored);
            m_settingFromPrefs = false;
        } else {
            tryLrclib(reqId);
        }
        return;
    case LyricsBackend::LRCLIB:
        tryNetEase(reqId);
        return;
    case LyricsBackend::NetEase:
    default:
        finishWithoutSynced();
        return;
    }
}

void Lyrics::tryLocal(int reqId) {
    if (reqId != m_currentRequestId) {
        return;
    }

    setBackend(LyricsBackend::Local);

    const QString dir = lyricsDir();
    if (dir.isEmpty()) {
        chainNext(LyricsBackend::Local, reqId);
        return;
    }

    const QString direct = tryReadLocalLrc(dir, m_artist, m_title);
    if (!direct.isEmpty()) {
        QFile f(direct);
        if (f.open(QIODevice::ReadOnly)) {
            const QString text = QString::fromUtf8(f.readAll());
            const auto lines = parseLrc(text);
            if (lines.isEmpty() && !text.trimmed().isEmpty() && m_plainText.isEmpty()) {
                m_plainText = text;
                m_plainScore = 0.0;
                m_plainCandidate = LyricCandidate(LyricsBackend::Local, direct, m_title, m_artist, m_album, m_duration);
            }
            if (!lines.isEmpty()) {
                setLines(lines, LyricsBackend::Local);
                appendCandidates(
                    { LyricCandidate(LyricsBackend::Local, direct, m_title, m_artist, m_album, m_duration) });
                m_selected = LyricCandidate(LyricsBackend::Local, direct, m_title, m_artist, m_album, m_duration);
                emit selectedCandidateChanged();
                if (!m_settingFromPrefs) {
                    persistTrackPrefs();
                }
                setLoading(false);
                return;
            }
        }
    }

    const QString recursive = findLocalLrcRecursive(dir, m_artist, m_title);
    if (!recursive.isEmpty()) {
        QFile f(recursive);
        if (f.open(QIODevice::ReadOnly)) {
            const QString text = QString::fromUtf8(f.readAll());
            const auto lines = parseLrc(text);
            if (lines.isEmpty() && !text.trimmed().isEmpty() && m_plainText.isEmpty()) {
                m_plainText = text;
                m_plainScore = 0.0;
                m_plainCandidate =
                    LyricCandidate(LyricsBackend::Local, recursive, m_title, m_artist, m_album, m_duration);
            }
            if (!lines.isEmpty()) {
                setLines(lines, LyricsBackend::Local);
                appendCandidates(
                    { LyricCandidate(LyricsBackend::Local, recursive, m_title, m_artist, m_album, m_duration) });
                m_selected = LyricCandidate(LyricsBackend::Local, recursive, m_title, m_artist, m_album, m_duration);
                emit selectedCandidateChanged();
                if (!m_settingFromPrefs) {
                    persistTrackPrefs();
                }
                setLoading(false);
                return;
            }
        }
    }

    qCDebug(lcLyrics) << "no local lrc for" << m_artist << "-" << m_title;
    chainNext(LyricsBackend::Local, reqId);
}

void Lyrics::tryLrclib(int reqId) {
    if (reqId != m_currentRequestId) {
        return;
    }

    setBackend(LyricsBackend::LRCLIB);

    QUrl url(u"https://lrclib.net/api/get"_s);
    QUrlQuery q;
    q.addQueryItem(u"track_name"_s, m_title);
    q.addQueryItem(u"artist_name"_s, m_artist);
    if (!m_album.isEmpty()) {
        q.addQueryItem(u"album_name"_s, m_album);
    }

    constexpr qreal k_maxDurationSecs = std::numeric_limits<int>::max();
    if (m_duration > 0 && qIsFinite(m_duration) && m_duration < k_maxDurationSecs) {
        q.addQueryItem(u"duration"_s, QString::number(qRound(m_duration)));
    }
    url.setQuery(q);

    auto* reply = getJson(url, lrclibHeaders());
    trackReply(reqId, reply);

    QObject::connect(reply, &QNetworkReply::finished, this, [this, reply, reqId] {
        reply->deleteLater();
        if (reqId != m_currentRequestId) {
            return;
        }
        if (reply->error() != QNetworkReply::NoError) {
            qCDebug(lcLyrics) << "lrclib /get error:" << reply->errorString();
            tryLrclibSearch(reqId);
            return;
        }
        const QJsonDocument doc = QJsonDocument::fromJson(reply->readAll());
        const QJsonObject obj = doc.object();
        rememberPlainLyrics(obj);
        const QString synced = obj.value(u"syncedLyrics"_s).toString();
        const qint64 id = static_cast<qint64>(obj.value(u"id"_s).toDouble());

        if (synced.isEmpty()) {
            qCDebug(lcLyrics) << "lrclib: no syncedLyrics for" << m_artist << "-" << m_title;
            tryLrclibSearch(reqId);
            return;
        }

        const auto lines = parseLrc(synced);
        if (lines.isEmpty()) {
            tryLrclibSearch(reqId);
            return;
        }

        writeCachedLrc(LyricsBackend::LRCLIB, QString::number(id), synced);
        setLines(lines, LyricsBackend::LRCLIB);
        const LyricCandidate cand(LyricsBackend::LRCLIB, QString::number(id), obj.value(u"trackName"_s).toString(),
            obj.value(u"artistName"_s).toString(), obj.value(u"albumName"_s).toString(),
            obj.value(u"duration"_s).toDouble());
        appendCandidates({ cand });
        m_selected = cand;
        emit selectedCandidateChanged();
        if (!m_settingFromPrefs) {
            persistTrackPrefs();
        }
        setLoading(false);
    });
}

void Lyrics::tryLrclibSearch(int reqId, int attempt) {
    if (reqId != m_currentRequestId) {
        return;
    }
    // Artist/script differences and inaccurate album tags can make /get miss a
    // synced entry. Search the title (simplified, then YouTube's original-language
    // title), then validate all candidates locally.
    QStringList queries{ m_title };
    if (simplifiedMetadata(m_title) != m_title) {
        queries.append(simplifiedMetadata(m_title));
    }
    if (!m_altTitle.isEmpty()) {
        queries.append(m_altTitle);
    }
    if (attempt >= queries.size()) {
        chainNext(LyricsBackend::LRCLIB, reqId);
        return;
    }

    QUrl url(u"https://lrclib.net/api/search"_s);
    QUrlQuery query;
    query.addQueryItem(u"q"_s, queries.at(attempt));
    url.setQuery(query);
    auto* reply = getJson(url, lrclibHeaders());
    trackReply(reqId, reply);
    QObject::connect(reply, &QNetworkReply::finished, this, [this, reply, reqId, attempt] {
        reply->deleteLater();
        if (reqId != m_currentRequestId) {
            return;
        }
        QJsonObject best;
        qreal bestScore = std::numeric_limits<qreal>::max();
        if (reply->error() == QNetworkReply::NoError) {
            const QJsonArray candidates = QJsonDocument::fromJson(reply->readAll()).array();
            for (const auto& value : candidates) {
                const QJsonObject candidate = value.toObject();
                rememberPlainLyrics(candidate);
                const QString lrc = candidate.value(u"syncedLyrics"_s).toString();
                const qreal duration = candidate.value(u"duration"_s).toDouble();
                if (lrc.isEmpty() || parseLrc(lrc).isEmpty() ||
                    !titleMatches(candidate.value(u"trackName"_s).toString()) ||
                    !artistMatchesTrack(candidate.value(u"artistName"_s).toString()) ||
                    !durationMatches(m_duration, duration)) {
                    continue;
                }
                const qreal score =
                    (m_duration > 0 ? qAbs(m_duration - duration) : 0.0) +
                    (metadataKey(candidate.value(u"albumName"_s).toString()) == metadataKey(m_album) ? 0.0 : 1.0);
                if (score < bestScore) {
                    best = candidate;
                    bestScore = score;
                }
            }
        }
        if (best.isEmpty()) {
            tryLrclibSearch(reqId, attempt + 1);
            return;
        }
        const QString id = QString::number(static_cast<qint64>(best.value(u"id"_s).toDouble()));
        const QString lrc = best.value(u"syncedLyrics"_s).toString();
        writeCachedLrc(LyricsBackend::LRCLIB, id, lrc);
        setLines(parseLrc(lrc), LyricsBackend::LRCLIB);
        m_selected = LyricCandidate(LyricsBackend::LRCLIB, id, best.value(u"trackName"_s).toString(),
            best.value(u"artistName"_s).toString(), best.value(u"albumName"_s).toString(),
            best.value(u"duration"_s).toDouble());
        appendCandidates({ m_selected });
        emit selectedCandidateChanged();
        if (!m_settingFromPrefs) {
            persistTrackPrefs();
        }
        setLoading(false);
    });
}

void Lyrics::tryNetEase(int reqId) {
    if (reqId != m_currentRequestId) {
        return;
    }

    setBackend(LyricsBackend::NetEase);

    // Reset cookies (LyricsBackend::NetEase rejects requests with stale cookies sometimes)
    m_nam->setCookieJar(new QNetworkCookieJar(m_nam));

    QUrl url(u"https://music.163.com/api/search/get"_s);
    QUrlQuery q;
    q.addQueryItem(u"s"_s, simplifiedMetadata(u"%1 %2"_s.arg(m_title, m_artist)));
    q.addQueryItem(u"type"_s, u"1"_s);
    q.addQueryItem(u"limit"_s, u"20"_s);
    url.setQuery(q);

    auto* reply = getJson(url, netEaseHeaders());
    trackReply(reqId, reply);

    QObject::connect(reply, &QNetworkReply::finished, this, [this, reply, reqId] {
        reply->deleteLater();
        if (reqId != m_currentRequestId) {
            return;
        }
        if (reply->error() != QNetworkReply::NoError) {
            qCDebug(lcLyrics) << "netease /search error:" << reply->errorString();
            chainNext(LyricsBackend::NetEase, reqId);
            return;
        }

        const QJsonDocument doc = QJsonDocument::fromJson(reply->readAll());
        const qint64 bestId =
            bestNetEaseMatch(doc.object().value(u"result"_s).toObject().value(u"songs"_s).toArray());

        if (bestId < 0) {
            qCDebug(lcLyrics) << "netease: no artist match for" << m_artist << "-" << m_title;
            chainNext(LyricsBackend::NetEase, reqId);
            return;
        }

        fetchNetEaseLyricsById(QString::number(bestId), reqId);
    });
}

void Lyrics::tryYouTube(int reqId, bool authRetried) {
    if (reqId != m_currentRequestId) {
        return;
    }
    if (m_pearDenied) {
        chainNext(LyricsBackend::YouTube, reqId);
        return;
    }

    setBackend(LyricsBackend::YouTube);

    // MPRIS doesn't expose the video id, so ask Pear Desktop for it
    QHash<QByteArray, QByteArray> headers;
    if (!m_pearToken.isEmpty()) {
        headers.insert("Authorization"_ba, "Bearer "_ba + m_pearToken.toUtf8());
    }
    auto* reply = getJson(QUrl(k_pearApi + u"/api/v1/song"_s), headers);
    trackReply(reqId, reply);

    QObject::connect(reply, &QNetworkReply::finished, this, [this, reply, reqId, authRetried] {
        reply->deleteLater();
        if (reqId != m_currentRequestId) {
            return;
        }
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (status == 401 && !authRetried) {
            requestPearToken(reqId);
            return;
        }
        if (reply->error() != QNetworkReply::NoError || status != 200) {
            qCDebug(lcLyrics) << "pear /song error:" << status << reply->errorString();
            chainNext(LyricsBackend::YouTube, reqId);
            return;
        }
        const QJsonObject song = QJsonDocument::fromJson(reply->readAll()).object();
        const QString videoId = song.value(u"videoId"_s).toString();
        // Pear may be open while another player is active
        if (videoId.isEmpty() || metadataKey(song.value(u"title"_s).toString()) != metadataKey(m_title)) {
            qCDebug(lcLyrics) << "pear is playing a different track:" << song.value(u"title"_s).toString();
            chainNext(LyricsBackend::YouTube, reqId);
            return;
        }

        // Original-language title and names (e.g. 彼岸花 / うぴ子 for "UPIKO - Red Spider Lily"),
        // so other backends can match romanized metadata
        const QString altTitle = song.value(u"alternativeTitle"_s).toString();
        if (metadataKey(altTitle) != metadataKey(m_title)) {
            m_altTitle = altTitle;
            m_altNames.append(altTitle);
        }
        for (const auto& tag : song.value(u"tags"_s).toArray()) {
            m_altNames.append(tag.toString());
        }

        fetchYouTubeLyrics(videoId, reqId);
    });
}

void Lyrics::requestPearToken(int reqId) {
    // Skip YouTube for tracks played while Pear is still asking the user
    if (m_pearAuthPending) {
        chainNext(LyricsBackend::YouTube, reqId);
        return;
    }
    m_pearAuthPending = true;

    // Pear asks the user to allow this client once, then remembers it. Not tracked with the
    // request so a track change while the dialog is open doesn't abort it.
    auto* reply = postJson(QUrl(k_pearApi + u"/auth/"_s + k_pearClientId), {});

    QObject::connect(reply, &QNetworkReply::finished, this, [this, reply, reqId] {
        reply->deleteLater();
        m_pearAuthPending = false;
        const QString token = QJsonDocument::fromJson(reply->readAll()).object().value(u"accessToken"_s).toString();
        if (!token.isEmpty()) {
            m_pearToken = token;
            QDir().mkpath(stateDir());
            QSaveFile out(pearTokenPath());
            if (out.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                out.write(token.toUtf8());
                out.commit();
            }
        } else if (reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 403) {
            qCWarning(lcLyrics) << "pear denied API access";
            m_pearDenied = true;
        }

        if (reqId != m_currentRequestId) {
            return;
        }
        if (token.isEmpty()) {
            chainNext(LyricsBackend::YouTube, reqId);
        } else {
            tryYouTube(reqId, true);
        }
    });
}

void Lyrics::fetchYouTubeLyrics(const QString& videoId, int reqId) {
    const auto select = [this, videoId](const QVector<LyricLine>& lines) {
        setLines(lines, LyricsBackend::YouTube);
        m_selected = LyricCandidate(LyricsBackend::YouTube, videoId, m_title, m_artist, m_album, m_duration);
        appendCandidates({ m_selected });
        emit selectedCandidateChanged();
        if (!m_settingFromPrefs) {
            persistTrackPrefs();
        }
        setLoading(false);
    };

    const auto cachedLines = parseLrc(readCachedLrc(LyricsBackend::YouTube, videoId));
    if (!cachedLines.isEmpty()) {
        select(cachedLines);
        return;
    }

    // Same flow as the YouTube Music app: the watch page links a lyrics tab, which is browsed for the lyrics
    QJsonObject next{ { u"videoId"_s, videoId } };
    next.insert(u"context"_s, innertubeContext(u"WEB_REMIX"_s, u"1.20241127.01.00"_s));
    auto* reply = postJson(innertubeUrl(u"next"_s), next, youTubeHeaders());
    trackReply(reqId, reply);

    QObject::connect(reply, &QNetworkReply::finished, this, [this, reply, reqId, videoId, select] {
        reply->deleteLater();
        if (reqId != m_currentRequestId) {
            return;
        }
        if (reply->error() != QNetworkReply::NoError) {
            qCDebug(lcLyrics) << "youtube /next error:" << reply->errorString();
            chainNext(LyricsBackend::YouTube, reqId);
            return;
        }
        const QJsonArray tabs = QJsonDocument::fromJson(reply->readAll())
                                    .object()
                                    .value(u"contents"_s)
                                    .toObject()
                                    .value(u"singleColumnMusicWatchNextResultsRenderer"_s)
                                    .toObject()
                                    .value(u"tabbedRenderer"_s)
                                    .toObject()
                                    .value(u"watchNextTabbedResultsRenderer"_s)
                                    .toObject()
                                    .value(u"tabs"_s)
                                    .toArray();
        QString browseId;
        for (const auto& tab : tabs) {
            const QJsonObject endpoint = tab.toObject()
                                             .value(u"tabRenderer"_s)
                                             .toObject()
                                             .value(u"endpoint"_s)
                                             .toObject()
                                             .value(u"browseEndpoint"_s)
                                             .toObject();
            const QString pageType = endpoint.value(u"browseEndpointContextSupportedConfigs"_s)
                                         .toObject()
                                         .value(u"browseEndpointContextMusicConfig"_s)
                                         .toObject()
                                         .value(u"pageType"_s)
                                         .toString();
            if (pageType == u"MUSIC_PAGE_TYPE_TRACK_LYRICS"_s) {
                browseId = endpoint.value(u"browseId"_s).toString();
                break;
            }
        }
        if (browseId.isEmpty()) {
            qCDebug(lcLyrics) << "youtube: no lyrics for" << videoId;
            chainNext(LyricsBackend::YouTube, reqId);
            return;
        }

        // Only the mobile app client gets timed lyrics; the web client gets plain text
        QJsonObject browse{ { u"browseId"_s, browseId } };
        browse.insert(u"context"_s, innertubeContext(u"26"_s, u"7.01.05"_s));
        auto* browseReply = postJson(innertubeUrl(u"browse"_s), browse, youTubeHeaders());
        trackReply(reqId, browseReply);

        QObject::connect(browseReply, &QNetworkReply::finished, this, [this, browseReply, reqId, videoId, select] {
            browseReply->deleteLater();
            if (reqId != m_currentRequestId) {
                return;
            }
            if (browseReply->error() != QNetworkReply::NoError) {
                qCDebug(lcLyrics) << "youtube /browse error:" << browseReply->errorString();
                chainNext(LyricsBackend::YouTube, reqId);
                return;
            }
            const QJsonObject contents =
                QJsonDocument::fromJson(browseReply->readAll()).object().value(u"contents"_s).toObject();
            const QJsonArray timed = contents.value(u"elementRenderer"_s)
                                         .toObject()
                                         .value(u"newElement"_s)
                                         .toObject()
                                         .value(u"type"_s)
                                         .toObject()
                                         .value(u"componentType"_s)
                                         .toObject()
                                         .value(u"model"_s)
                                         .toObject()
                                         .value(u"timedLyricsModel"_s)
                                         .toObject()
                                         .value(u"lyricsData"_s)
                                         .toObject()
                                         .value(u"timedLyricsData"_s)
                                         .toArray();

            // Stored as LRC so the cache and candidate selection work like the other backends
            QString lrc;
            for (const auto& value : timed) {
                const QJsonObject line = value.toObject();
                const qint64 ms =
                    line.value(u"cueRange"_s).toObject().value(u"startTimeMilliseconds"_s).toString().toLongLong();
                QString text = line.value(u"lyricLine"_s).toString().trimmed();
                if (text == u"♪"_s) {
                    text.clear();
                }
                lrc += u"[%1:%2.%3]%4\n"_s.arg(ms / 60000, 2, 10, QChar(u'0'))
                           .arg(ms / 1000 % 60, 2, 10, QChar(u'0'))
                           .arg(ms % 1000 / 10, 2, 10, QChar(u'0'))
                           .arg(text);
            }
            const auto lines = parseLrc(lrc);
            if (!lines.isEmpty()) {
                writeCachedLrc(LyricsBackend::YouTube, videoId, lrc);
                select(lines);
                return;
            }

            const QJsonArray runs = contents.value(u"sectionListRenderer"_s)
                                        .toObject()
                                        .value(u"contents"_s)
                                        .toArray()
                                        .first()
                                        .toObject()
                                        .value(u"musicDescriptionShelfRenderer"_s)
                                        .toObject()
                                        .value(u"description"_s)
                                        .toObject()
                                        .value(u"runs"_s)
                                        .toArray();
            QString plain;
            for (const auto& run : runs) {
                plain += run.toObject().value(u"text"_s).toString();
            }
            // Official plain lyrics beat a search match, but keep looking for synced ones
            if (!plain.trimmed().isEmpty()) {
                m_plainText = plain;
                m_plainScore = 0.0;
                m_plainCandidate =
                    LyricCandidate(LyricsBackend::YouTube, videoId, m_title, m_artist, m_album, m_duration);
            }
            chainNext(LyricsBackend::YouTube, reqId);
        });
    });
}

void Lyrics::searchLrclibCandidates(int reqId) {
    QUrl url(u"https://lrclib.net/api/search"_s);
    QUrlQuery q;
    q.addQueryItem(u"track_name"_s, m_title);
    q.addQueryItem(u"artist_name"_s, m_artist);
    url.setQuery(q);

    auto* reply = getJson(url, lrclibHeaders());
    trackReply(reqId, reply);

    QObject::connect(reply, &QNetworkReply::finished, this, [this, reply, reqId] {
        reply->deleteLater();
        if (reqId != m_currentRequestId) {
            return;
        }
        if (reply->error() != QNetworkReply::NoError) {
            qCDebug(lcLyrics) << "lrclib /search error:" << reply->errorString();
            return;
        }
        const QJsonDocument doc = QJsonDocument::fromJson(reply->readAll());
        const QJsonArray arr = doc.array();

        QList<LyricCandidate> add;
        add.reserve(arr.size());
        for (const auto& v : arr) {
            const QJsonObject o = v.toObject();
            if (o.value(u"syncedLyrics"_s).isNull() && o.value(u"plainLyrics"_s).isNull()) {
                continue;
            }
            add.append(
                LyricCandidate(LyricsBackend::LRCLIB, QString::number(static_cast<qint64>(o.value(u"id"_s).toDouble())),
                    o.value(u"trackName"_s).toString(), o.value(u"artistName"_s).toString(),
                    o.value(u"albumName"_s).toString(), o.value(u"duration"_s).toDouble()));
        }
        appendCandidates(add);
    });
}

void Lyrics::searchNetEaseCandidates(int reqId) {
    m_nam->setCookieJar(new QNetworkCookieJar(m_nam));

    QUrl url(u"https://music.163.com/api/search/get"_s);
    QUrlQuery q;
    q.addQueryItem(u"s"_s, simplifiedMetadata(u"%1 %2"_s.arg(m_title, m_artist)));
    q.addQueryItem(u"type"_s, u"1"_s);
    q.addQueryItem(u"limit"_s, u"20"_s);
    url.setQuery(q);

    auto* reply = getJson(url, netEaseHeaders());
    trackReply(reqId, reply);

    QObject::connect(reply, &QNetworkReply::finished, this, [this, reply, reqId] {
        reply->deleteLater();
        if (reqId != m_currentRequestId) {
            return;
        }
        if (reply->error() != QNetworkReply::NoError) {
            qCDebug(lcLyrics) << "netease candidates error:" << reply->errorString();
            return;
        }
        const QJsonDocument doc = QJsonDocument::fromJson(reply->readAll());
        const QJsonArray songs = doc.object().value(u"result"_s).toObject().value(u"songs"_s).toArray();

        QList<LyricCandidate> add;
        add.reserve(songs.size());
        for (const auto& v : songs) {
            const QJsonObject s = v.toObject();
            QStringList artistNames;
            const QJsonArray artists = s.value(u"artists"_s).toArray();
            artistNames.reserve(artists.size());
            for (const auto& a : artists) {
                artistNames.append(a.toObject().value(u"name"_s).toString());
            }
            add.append(LyricCandidate(LyricsBackend::NetEase,
                QString::number(static_cast<qint64>(s.value(u"id"_s).toDouble())), s.value(u"name"_s).toString(),
                artistNames.join(u", "_s)));
        }
        appendCandidates(add);
    });
}

void Lyrics::fetchLrclibById(const QString& id, int reqId) {
    const QUrl url(u"https://lrclib.net/api/get/"_s + id);
    auto* reply = getJson(url, lrclibHeaders());
    trackReply(reqId, reply);

    QObject::connect(reply, &QNetworkReply::finished, this, [this, reply, reqId, id] {
        reply->deleteLater();
        if (reqId != m_currentRequestId) {
            return;
        }
        if (reply->error() != QNetworkReply::NoError) {
            qCWarning(lcLyrics) << "lrclib /get/{id} error:" << reply->errorString();
            setLoading(false);
            return;
        }
        const QJsonDocument doc = QJsonDocument::fromJson(reply->readAll());
        const QString synced = doc.object().value(u"syncedLyrics"_s).toString();
        if (synced.isEmpty() || parseLrc(synced).isEmpty()) {
            setPlainLyrics(doc.object().value(u"plainLyrics"_s).toString(), LyricsBackend::LRCLIB);
            setLoading(false);
            return;
        }
        writeCachedLrc(LyricsBackend::LRCLIB, id, synced);
        setLines(parseLrc(synced), LyricsBackend::LRCLIB);
        setLoading(false);
    });
}

void Lyrics::fetchNetEaseLyricsById(const QString& id, int reqId) {
    QUrl url(u"https://music.163.com/api/song/lyric"_s);
    QUrlQuery q;
    q.addQueryItem(u"id"_s, id);
    q.addQueryItem(u"lv"_s, u"1"_s);
    q.addQueryItem(u"kv"_s, u"1"_s);
    q.addQueryItem(u"tv"_s, u"-1"_s);
    url.setQuery(q);

    auto* reply = getJson(url, netEaseHeaders());
    trackReply(reqId, reply);

    QObject::connect(reply, &QNetworkReply::finished, this, [this, reply, reqId, id] {
        reply->deleteLater();
        if (reqId != m_currentRequestId) {
            return;
        }
        if (reply->error() != QNetworkReply::NoError) {
            qCWarning(lcLyrics) << "netease /lyric error:" << reply->errorString();
            finishWithoutSynced();
            return;
        }
        const QJsonDocument doc = QJsonDocument::fromJson(reply->readAll());
        const QString lrc = doc.object().value(u"lrc"_s).toObject().value(u"lyric"_s).toString();
        if (lrc.isEmpty()) {
            qCDebug(lcLyrics) << "netease /lyric: empty for id" << id;
            finishWithoutSynced();
            return;
        }
        const auto lines = parseLrc(lrc);
        if (lines.isEmpty()) {
            if (m_plainText.isEmpty()) {
                m_netEaseId = id;
                setPlainLyrics(lrc, LyricsBackend::NetEase);
                setLoading(false);
            } else {
                finishWithoutSynced();
            }
            return;
        }
        writeCachedLrc(LyricsBackend::NetEase, id, lrc);
        m_netEaseId = id;
        setLines(lines, LyricsBackend::NetEase);
        setLoading(false);
    });
}

bool Lyrics::titleMatches(const QString& title) const {
    const QString key = metadataKey(baseTitle(title));
    if (key.isEmpty()) {
        return false;
    }
    if (key == metadataKey(baseTitle(m_title))) {
        return true;
    }
    return std::ranges::any_of(m_altNames, [&key](const QString& name) {
        return metadataKey(baseTitle(name)) == key;
    });
}

bool Lyrics::artistMatchesTrack(const QString& artist) const {
    if (artistMatches(m_artist, artist)) {
        return true;
    }
    return std::ranges::any_of(m_altNames, [&artist](const QString& name) {
        return artistMatches(name, artist);
    });
}

qint64 Lyrics::bestNetEaseMatch(const QJsonArray& songs, bool matchTitle, bool matchArtist) const {
    // Match title as well as all artists; don't select a different song by
    // the same artist just because it appears first in search results.
    // Matching only the artist, trust the search ranking and take the first hit; matching
    // neither, the closest duration is the best signal left.
    qint64 bestId = -1;
    qreal bestDifference = std::numeric_limits<qreal>::max();
    for (const auto& value : songs) {
        const QJsonObject song = value.toObject();
        const qreal duration = song.value(u"duration"_s).toDouble() / 1000.0;
        if ((matchTitle && !titleMatches(song.value(u"name"_s).toString())) || !durationMatches(m_duration, duration)) {
            continue;
        }
        const QJsonArray artists = song.value(u"artists"_s).toArray();
        const bool matches = !matchArtist || std::ranges::any_of(artists, [this](const QJsonValue& artist) {
            return artistMatchesTrack(artist.toObject().value(u"name"_s).toString());
        });
        const qreal difference = m_duration > 0 ? qAbs(m_duration - duration) : 0.0;
        if (matches && difference < bestDifference) {
            bestId = static_cast<qint64>(song.value(u"id"_s).toDouble());
            bestDifference = difference;
            if (!matchTitle && matchArtist) {
                break;
            }
        }
    }
    return bestId;
}

void Lyrics::loadExtras() {
    // Only NetEase provides romanization/translation, so look the song up there
    // even when the lyrics themselves came from another source.
    if (m_lines.isEmpty() || !containsKana(m_lyrics)) {
        return;
    }

    const int reqId = m_currentRequestId;
    if (!m_netEaseId.isEmpty()) {
        fetchExtras(m_netEaseId, reqId);
        return;
    }

    QUrl url(u"https://music.163.com/api/search/get"_s);
    QUrlQuery q;
    q.addQueryItem(u"s"_s, simplifiedMetadata(u"%1 %2"_s.arg(baseTitle(m_title), m_artist)));
    q.addQueryItem(u"type"_s, u"1"_s);
    q.addQueryItem(u"limit"_s, u"20"_s);
    url.setQuery(q);

    auto* reply = getJson(url, netEaseHeaders());
    trackReply(reqId, reply);

    QObject::connect(reply, &QNetworkReply::finished, this, [this, reply, reqId] {
        reply->deleteLater();
        if (reqId != m_currentRequestId) {
            return;
        }
        if (reply->error() != QNetworkReply::NoError) {
            qCDebug(lcLyrics) << "netease extras /search error:" << reply->errorString();
            return;
        }
        const QJsonDocument doc = QJsonDocument::fromJson(reply->readAll());
        const QJsonArray songs = doc.object().value(u"result"_s).toObject().value(u"songs"_s).toArray();
        // Player titles are often romanized (e.g. "Kataomoi" for カタオモイ), so fall back to
        // artist + duration, then title + duration for covers missing from NetEase (same lyrics),
        // then duration alone for a romanized artist (e.g. "Yuuri" for 優里).
        // applyExtras rejects the result if the lyrics don't line up.
        qint64 id = bestNetEaseMatch(songs);
        if (id < 0) {
            id = bestNetEaseMatch(songs, false);
        }
        if (id < 0) {
            id = bestNetEaseMatch(songs, true, false);
        }
        if (id < 0) {
            id = bestNetEaseMatch(songs, false, false);
        }
        if (id >= 0) {
            fetchExtras(QString::number(id), reqId);
        }
    });
}

void Lyrics::fetchExtras(const QString& netEaseId, int reqId) {
    const QString cacheId = netEaseId + u".extras"_s;
    const QString cached = readCachedLrc(LyricsBackend::NetEase, cacheId);
    if (!cached.isEmpty()) {
        applyExtras(QJsonDocument::fromJson(cached.toUtf8()).object());
        return;
    }

    QUrl url(u"https://music.163.com/api/song/lyric"_s);
    QUrlQuery q;
    q.addQueryItem(u"id"_s, netEaseId);
    q.addQueryItem(u"lv"_s, u"-1"_s);
    q.addQueryItem(u"tv"_s, u"-1"_s);
    q.addQueryItem(u"rv"_s, u"-1"_s);
    url.setQuery(q);

    auto* reply = getJson(url, netEaseHeaders());
    trackReply(reqId, reply);

    QObject::connect(reply, &QNetworkReply::finished, this, [this, reply, reqId, cacheId] {
        reply->deleteLater();
        if (reqId != m_currentRequestId) {
            return;
        }
        if (reply->error() != QNetworkReply::NoError) {
            qCDebug(lcLyrics) << "netease extras /lyric error:" << reply->errorString();
            return;
        }
        const QJsonObject obj = QJsonDocument::fromJson(reply->readAll()).object();
        const auto lyricOf = [&obj](const QString& key) {
            return obj.value(key).toObject().value(u"lyric"_s).toString();
        };
        const QJsonObject data{
            { u"lrc"_s, lyricOf(u"lrc"_s) },
            { u"tlyric"_s, lyricOf(u"tlyric"_s) },
            { u"romalrc"_s, lyricOf(u"romalrc"_s) },
        };
        writeCachedLrc(LyricsBackend::NetEase, cacheId, QString::fromUtf8(QJsonDocument(data).toJson()));
        applyExtras(data);
    });
}

void Lyrics::applyExtras(const QJsonObject& data) {
    // NetEase translation/romanization lines share timestamps with its own original
    // lyrics; map those to text so they also align with lyrics from other sources.
    const auto byTime = [](const QString& lrc) {
        QHash<qint64, QString> out;
        for (const auto& l : parseLrc(lrc)) {
            out.insert(qRound64(l.time * 1000), l.text);
        }
        return out;
    };
    const auto roma = byTime(data.value(u"romalrc"_s).toString());
    const auto trans = byTime(data.value(u"tlyric"_s).toString());
    if (roma.isEmpty() && trans.isEmpty()) {
        return;
    }

    struct Ref {
        qreal time;
        QString key;
        QSet<QString> bigrams;
        QString roma;
        QString trans;
    };
    QList<Ref> refs;
    QHash<QString, qsizetype> exact;
    for (const auto& l : parseLrc(data.value(u"lrc"_s).toString())) {
        const QString key = metadataKey(l.text);
        if (key.isEmpty()) {
            continue;
        }
        const qint64 ms = qRound64(l.time * 1000);
        exact.insert(key, refs.size()); // Last one wins; fuzzy matching prefers nearby lines anyway
        refs.append({ l.time, key, bigrams(key), roma.value(ms), convertChinese(trans.value(ms), true) });
    }

    // Sources often differ in kana/kanji spelling and line breaks, so lines without an
    // exact match are matched by bigram overlap against NetEase lines near the same time.
    // Estimate the timing offset between sources from exact matches first.
    QList<qreal> offsets;
    for (const auto& l : std::as_const(m_lines)) {
        const auto it = exact.constFind(metadataKey(l.text));
        if (l.time >= 0 && it != exact.constEnd()) {
            offsets.append(refs.at(*it).time - l.time);
        }
    }
    std::ranges::sort(offsets);
    const qreal offset = offsets.isEmpty() ? 0.0 : offsets.at(offsets.size() / 2);

    QStringList romanizations;
    QStringList translations;
    romanizations.reserve(m_lines.size());
    translations.reserve(m_lines.size());
    int keyed = 0;
    int matched = 0;
    for (const auto& l : std::as_const(m_lines)) {
        const QString key = metadataKey(l.text);
        QList<const Ref*> found;
        if (const auto it = exact.constFind(key); it != exact.constEnd()) {
            found.append(&refs.at(*it));
        } else if (!key.isEmpty()) {
            const auto b = bigrams(key);
            const Ref* best = nullptr;
            qreal bestScore = 0.5;
            qreal bestDistance = 0.0;
            QList<const Ref*> contained;
            for (const auto& r : std::as_const(refs)) {
                const qreal distance = l.time < 0 ? 0.0 : qAbs(r.time - l.time - offset);
                if (distance > 8.0) {
                    continue;
                }
                const auto common = static_cast<qreal>(QSet<QString>(b).intersect(r.bigrams).size());
                const qreal score = common / static_cast<qreal>(std::min(b.size(), r.bigrams.size()));
                if (score > bestScore || (best && qFuzzyCompare(score, bestScore) && distance < bestDistance)) {
                    best = &r;
                    bestScore = score;
                    bestDistance = distance;
                }
                // NetEase may split this line into several; take every part it mostly contains
                if (common / static_cast<qreal>(r.bigrams.size()) >= 0.7) {
                    contained.append(&r);
                }
            }
            if (best) {
                found = contained.contains(best) ? contained : QList<const Ref*>{ best };
            }
        }

        // Only count CJK lines: some sources interleave their own translations
        if (std::ranges::any_of(key, [](QChar c) {
                return c.unicode() >= 0x3000;
            })) {
            keyed++;
            matched += !found.isEmpty();
        }
        QStringList r;
        QStringList t;
        for (const auto* ref : std::as_const(found)) {
            if (!ref->roma.isEmpty() && !r.contains(ref->roma)) {
                r.append(ref->roma);
            }
            if (!ref->trans.isEmpty() && !t.contains(ref->trans)) {
                t.append(ref->trans);
            }
        }
        romanizations.append(r.join(u' '));
        translations.append(t.join(u' '));
    }
    // Most lines should match, otherwise this is a different song (or version)
    if (matched * 2 < keyed) {
        qCDebug(lcLyrics) << "netease extras: only" << matched << "of" << keyed << "lines matched";
        return;
    }
    qCDebug(lcLyrics) << "netease extras:" << matched << "of" << keyed << "lines matched";

    m_hasRomanization = std::ranges::any_of(romanizations, [](const QString& r) {
        return !r.isEmpty();
    });
    m_hasTranslation = std::ranges::any_of(translations, [](const QString& t) {
        return !t.isEmpty();
    });
    m_romanizations = std::move(romanizations);
    m_translations = std::move(translations);
    emit extrasChanged();
}

void Lyrics::clearExtras() {
    if (m_romanizations.isEmpty() && m_translations.isEmpty()) {
        return;
    }
    m_romanizations.clear();
    m_translations.clear();
    m_hasRomanization = false;
    m_hasTranslation = false;
    emit extrasChanged();
}

QNetworkReply* Lyrics::getJson(const QUrl& url, const QHash<QByteArray, QByteArray>& headers) {
    QNetworkRequest req(url);
    req.setAttribute(QNetworkRequest::CacheLoadControlAttribute, QNetworkRequest::AlwaysNetwork);
    req.setRawHeader("Cache-Control"_ba, "no-cache, no-store"_ba);
    req.setRawHeader("Pragma"_ba, "no-cache"_ba);
    req.setRawHeader("Connection"_ba, "close"_ba);
    req.setRawHeader("Accept"_ba, "application/json"_ba);
    for (auto it = headers.constBegin(); it != headers.constEnd(); ++it) {
        req.setRawHeader(it.key(), it.value());
    }
    return m_nam->get(req);
}

QNetworkReply* Lyrics::postJson(
    const QUrl& url, const QJsonObject& body, const QHash<QByteArray, QByteArray>& headers) {
    QNetworkRequest req(url);
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json"_ba);
    req.setRawHeader("Accept"_ba, "application/json"_ba);
    for (auto it = headers.constBegin(); it != headers.constEnd(); ++it) {
        req.setRawHeader(it.key(), it.value());
    }
    return m_nam->post(req, QJsonDocument(body).toJson(QJsonDocument::Compact));
}

void Lyrics::onPreferredBackendConfigChanged() {
    const LyricsBackend desired = config::ConfigSingleton::instance()->services()->lyricsBackend();
    if (desired == m_preferredBackend) {
        return;
    }
    m_preferredBackend = desired;
    emit preferredBackendChanged();
    scheduleLoad();
}

void Lyrics::onLyricsDirChanged() {
    scheduleLoad();
}

void Lyrics::loadLyricsMap() {
    m_lyricsMap = {};
    m_lyricsMapLoaded = false;

    QFile f(lyricsMapPath());
    if (!f.open(QIODevice::ReadOnly)) {
        m_lyricsMapLoaded = true;
        return;
    }
    const QByteArray bytes = f.readAll();
    f.close();

    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(bytes, &err);
    if (err.error != QJsonParseError::NoError) {
        qCWarning(lcLyrics) << "lyrics_map.json parse error:" << err.errorString();
        m_lyricsMapLoaded = true;
        return;
    }
    m_lyricsMap = doc.object();
    m_lyricsMapLoaded = true;
}

void Lyrics::persistTrackPrefs() {
    if (!m_lyricsMapLoaded || trackKey().isEmpty()) {
        return;
    }
    const QString key = trackKey();
    QJsonObject entry = m_lyricsMap.value(key).toObject();
    entry.insert(u"offset"_s, m_offset);
    if (m_selected.isValid()) {
        entry.insert(u"backend"_s, backendKey(m_selected.backend()));
        entry.insert(u"id"_s, m_selected.id());
    }
    m_lyricsMap.insert(key, entry);

    QDir().mkpath(stateDir());

    QSaveFile out(lyricsMapPath());
    if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        qCWarning(lcLyrics) << "cannot open" << lyricsMapPath() << "for write:" << out.errorString();
        return;
    }
    const QByteArray bytes = QJsonDocument(m_lyricsMap).toJson(QJsonDocument::Compact);
    if (out.write(bytes) != bytes.size()) {
        qCWarning(lcLyrics) << "short write to" << lyricsMapPath();
        out.cancelWriting();
        return;
    }
    if (!out.commit()) {
        qCWarning(lcLyrics) << "commit failed for" << lyricsMapPath() << ":" << out.errorString();
    }
}

QString Lyrics::lyricsDir() {
    QString dir = config::ConfigSingleton::instance()->paths()->lyricsDir();
    if (dir.isEmpty()) {
        return {};
    }
    if (dir == u"~"_s) {
        dir = QDir::homePath();
    } else if (dir.startsWith(u"~/"_s)) {
        dir.replace(0, 1, QDir::homePath());
    }
    while (dir.endsWith(u'/') && dir.size() > 1) {
        dir.chop(1);
    }
    return dir;
}

QString Lyrics::lyricsMapPath() {
    return stateDir() + u"/lyrics_map.json"_s;
}

QString Lyrics::trackKey() const {
    if (m_artist.isEmpty() && m_title.isEmpty()) {
        return {};
    }
    return u"%1 - %2"_s.arg(joinArtists(m_artist), m_title);
}

QString Lyrics::backendKey(LyricsBackend value) {
    switch (value) {
    case LyricsBackend::Local:
        return u"Local"_s;
    case LyricsBackend::LRCLIB:
        return u"LRCLIB"_s;
    case LyricsBackend::NetEase:
        return u"NetEase"_s;
    case LyricsBackend::YouTube:
        return u"YouTube"_s;
    case LyricsBackend::Auto:
    default:
        return u"Auto"_s;
    }
}

LyricsBackend Lyrics::backendFromKey(const QString& key) {
    if (key.compare(u"Local"_s, Qt::CaseInsensitive) == 0) {
        return LyricsBackend::Local;
    }
    if (key.compare(u"LRCLIB"_s, Qt::CaseInsensitive) == 0) {
        return LyricsBackend::LRCLIB;
    }
    if (key.compare(u"NetEase"_s, Qt::CaseInsensitive) == 0) {
        return LyricsBackend::NetEase;
    }
    if (key.compare(u"YouTube"_s, Qt::CaseInsensitive) == 0) {
        return LyricsBackend::YouTube;
    }
    return LyricsBackend::Auto;
}

const QString& Lyrics::stateDir() {
    static const QString k_dir = [] {
        QString state = qEnvironmentVariable("XDG_STATE_HOME");
        if (state.isEmpty()) {
            state = QDir::homePath() + u"/.local/state"_s;
        }
        return state + u"/caelestia/lyrics"_s;
    }();
    return k_dir;
}

QString Lyrics::pearTokenPath() {
    return stateDir() + u"/pear-token"_s;
}

const QString& Lyrics::cacheDir() {
    static const QString k_dir = [] {
        QString cache = qEnvironmentVariable("XDG_CACHE_HOME");
        if (cache.isEmpty()) {
            cache = QDir::homePath() + u"/.cache"_s;
        }
        return cache + u"/caelestia/lyrics"_s;
    }();
    return k_dir;
}

QString Lyrics::cachePathFor(LyricsBackend backend, const QString& id) {
    if (id.isEmpty() || backend == LyricsBackend::Auto || backend == LyricsBackend::Local) {
        return {};
    }
    return u"%1/%2/%3.lrc"_s.arg(cacheDir(), backendKey(backend), sanitizeFilenamePart(id));
}

QString Lyrics::readCachedLrc(LyricsBackend backend, const QString& id) {
    const QString path = cachePathFor(backend, id);
    if (path.isEmpty()) {
        return {};
    }
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        return {};
    }
    return QString::fromUtf8(f.readAll());
}

void Lyrics::writeCachedLrc(LyricsBackend backend, const QString& id, const QString& text) {
    if (text.isEmpty()) {
        return;
    }
    const QString path = cachePathFor(backend, id);
    if (path.isEmpty()) {
        return;
    }
    QDir().mkpath(QFileInfo(path).absolutePath());

    QSaveFile out(path);
    if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        qCWarning(lcLyrics) << "cannot open" << path << "for write:" << out.errorString();
        return;
    }
    const QByteArray bytes = text.toUtf8();
    if (out.write(bytes) != bytes.size()) {
        qCWarning(lcLyrics) << "short write to" << path;
        out.cancelWriting();
        return;
    }
    if (!out.commit()) {
        qCWarning(lcLyrics) << "commit failed for" << path << ":" << out.errorString();
    }
}

QString Lyrics::tryReadLocalLrc(const QString& dir, const QString& artist, const QString& title) {
    if (artist.isEmpty() && title.isEmpty()) {
        return {};
    }
    const QString flat = u"%1/%2 - %3.lrc"_s.arg(dir, sanitizeFilenamePart(artist), sanitizeFilenamePart(title));
    return QFile::exists(flat) ? flat : QString();
}

QString Lyrics::findLocalLrcRecursive(const QString& dir, const QString& artist, const QString& title) {
    if (dir.isEmpty()) {
        return {};
    }
    if (artist.isEmpty() && title.isEmpty()) {
        return {};
    }

    QDirIterator it(dir, QStringList{ u"*.lrc"_s }, QDir::Files | QDir::NoDotAndDotDot,
        QDirIterator::Subdirectories | QDirIterator::FollowSymlinks);

    while (it.hasNext()) {
        const QString path = it.next();
        const QString name = it.fileName();
        if ((artist.isEmpty() || containsCi(name, artist)) && (title.isEmpty() || containsCi(name, title))) {
            return path;
        }
    }
    return {};
}

QVector<LyricLine> Lyrics::parseLrc(const QString& text) {
    QVector<LyricLine> result;
    if (text.isEmpty()) {
        return result;
    }

    // Some NetEase lyrics use ':' before the fraction, e.g. [00:08:14]
    static const QRegularExpression k_timeRegex(u"\\[(\\d+):(\\d+)(?:[.:](\\d+))?\\]"_s);
    const auto timeOf = [](const QRegularExpressionMatch& m) {
        const qreal fraction = m.captured(3).isEmpty() ? 0.0 : (u"0."_s + m.captured(3)).toDouble();
        return m.captured(1).toInt() * 60.0 + m.captured(2).toInt() + fraction;
    };
    static const QStringList k_creditKeywords = {
        u"作词"_s,
        u"作曲"_s,
        u"编曲"_s,
        u"制作"_s,
        u"收录"_s,
        u"演奏"_s,
        u"词："_s,
        u"曲："_s,
        u"Lyricist"_s,
        u"Composer"_s,
        u"Arranger"_s,
        u"Producer"_s,
        u"Mixing"_s,
        u"Mastering"_s,
    };

    const QStringList lines = text.split(u'\n');
    for (const QString& line : lines) {
        QList<QRegularExpressionMatch> matches;
        auto it = k_timeRegex.globalMatch(line);
        while (it.hasNext()) {
            matches.append(it.next());
        }
        if (matches.isEmpty()) {
            continue;
        }

        QString lyric = line;
        lyric.replace(k_timeRegex, QString());
        lyric = lyric.trimmed();

        const qreal firstTime = timeOf(matches.first());

        if (firstTime < 20.0) {
            bool isCredit = false;
            for (const QString& k : k_creditKeywords) {
                if (lyric.contains(k, Qt::CaseInsensitive)) {
                    isCredit = true;
                    break;
                }
            }
            if (isCredit && (lyric.contains(u':') || lyric.contains(QChar(0xFF1A)) || lyric.size() < 25)) {
                continue;
            }
        }

        for (const auto& m : matches) {
            const qreal t = timeOf(m);
            result.append(LyricLine{ .time = t, .text = lyric });
        }
    }

    std::ranges::sort(result, [](const LyricLine& a, const LyricLine& b) {
        return a.time < b.time;
    });

    return result;
}

} // namespace caelestia::shell::services
