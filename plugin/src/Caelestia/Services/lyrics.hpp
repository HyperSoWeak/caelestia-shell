#pragma once

#include <qhash.h>
#include <qjsonarray.h>
#include <qjsonobject.h>
#include <qnetworkaccessmanager.h>
#include <qnetworkreply.h>
#include <qtimer.h>

#include "lyriccandidate.hpp"

namespace caelestia::shell::services {

struct LyricLine {
    qreal time = 0.0;
    QString text;
};

class Lyrics : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON

    Q_PROPERTY(QStringList lyrics READ lyrics NOTIFY lyricsChanged)
    Q_PROPERTY(caelestia::shell::config::LyricsBackend::Enum backend READ backend NOTIFY backendChanged)
    Q_PROPERTY(caelestia::shell::config::LyricsBackend::Enum preferredBackend READ preferredBackend WRITE
            setPreferredBackend NOTIFY preferredBackendChanged)
    Q_PROPERTY(QList<caelestia::shell::services::LyricCandidate> lyricCandidates READ lyricCandidates NOTIFY
            lyricCandidatesChanged)
    Q_PROPERTY(caelestia::shell::services::LyricCandidate selectedCandidate READ selectedCandidate WRITE
            setSelectedCandidate NOTIFY selectedCandidateChanged)
    Q_PROPERTY(bool loading READ loading NOTIFY loadingChanged)
    Q_PROPERTY(bool hasLyrics READ hasLyrics NOTIFY hasLyricsChanged)
    Q_PROPERTY(bool synced READ synced NOTIFY lyricsChanged)
    Q_PROPERTY(qreal offset READ offset WRITE setOffset NOTIFY offsetChanged)
    Q_PROPERTY(QString trackArtist READ trackArtist NOTIFY trackChanged)
    Q_PROPERTY(QString trackTitle READ trackTitle NOTIFY trackChanged)
    Q_PROPERTY(QStringList romanizations READ romanizations NOTIFY extrasChanged)
    Q_PROPERTY(QStringList translations READ translations NOTIFY extrasChanged)
    Q_PROPERTY(bool hasRomanization READ hasRomanization NOTIFY extrasChanged)
    Q_PROPERTY(bool hasTranslation READ hasTranslation NOTIFY extrasChanged)

public:
    explicit Lyrics(QObject* parent = nullptr);

    [[nodiscard]] QStringList lyrics() const;
    [[nodiscard]] LyricsBackend backend() const;
    [[nodiscard]] LyricsBackend preferredBackend() const;
    void setPreferredBackend(LyricsBackend value);
    [[nodiscard]] QList<LyricCandidate> lyricCandidates() const;
    [[nodiscard]] LyricCandidate selectedCandidate() const;
    void setSelectedCandidate(const LyricCandidate& value);
    [[nodiscard]] bool loading() const;
    [[nodiscard]] bool hasLyrics() const;
    [[nodiscard]] bool synced() const;
    [[nodiscard]] qreal offset() const;
    void setOffset(qreal value);
    [[nodiscard]] QString trackArtist() const;
    [[nodiscard]] QString trackTitle() const;
    [[nodiscard]] QStringList romanizations() const;
    [[nodiscard]] QStringList translations() const;
    [[nodiscard]] bool hasRomanization() const;
    [[nodiscard]] bool hasTranslation() const;

    [[nodiscard]] Q_INVOKABLE int indexForTime(qreal time) const;
    [[nodiscard]] Q_INVOKABLE qreal timeForIndex(int index) const;
    Q_INVOKABLE void setTrack(
        const QString& artist, const QString& title, const QString& album = {}, qreal duration = 0.0);
    Q_INVOKABLE void clearTrack();
    Q_INVOKABLE void refresh();

signals:
    void lyricsChanged();
    void backendChanged();
    void preferredBackendChanged();
    void lyricCandidatesChanged();
    void selectedCandidateChanged();
    void loadingChanged();
    void hasLyricsChanged();
    void offsetChanged();
    void trackChanged();
    void extrasChanged();

private:
    void setBackend(LyricsBackend value);
    void setLoading(bool value);
    void setLines(QVector<LyricLine> lines, LyricsBackend source, bool synced = true);
    void setPlainLyrics(const QString& text, LyricsBackend source);
    void rememberPlainLyrics(const QJsonObject& candidate);
    void finishWithoutSynced();
    void clearLines();
    void appendCandidates(const QList<LyricCandidate>& add);
    void clearCandidates();

    void scheduleLoad();
    void doLoad();
    void cancelInFlight();
    int newRequestId();

    void tryLocal(int reqId);
    void tryLrclib(int reqId);
    void tryLrclibSearch(int reqId, int attempt = 0);
    void tryNetEase(int reqId);
    void tryYouTube(int reqId, bool authRetried = false);
    void requestPearToken(int reqId);
    void chainNext(LyricsBackend justFailed, int reqId);

    void searchLrclibCandidates(int reqId);
    void searchNetEaseCandidates(int reqId);

    void fetchLrclibById(const QString& id, int reqId);
    void fetchNetEaseLyricsById(const QString& id, int reqId);
    void fetchYouTubeLyrics(const QString& videoId, int reqId);
    [[nodiscard]] bool titleMatches(const QString& title) const;
    [[nodiscard]] bool artistMatchesTrack(const QString& artist) const;
    [[nodiscard]] qint64 bestNetEaseMatch(
        const QJsonArray& songs, bool matchTitle = true, bool matchArtist = true) const;

    void loadExtras();
    void fetchExtras(const QString& netEaseId, int reqId);
    void applyExtras(const QJsonObject& data);
    void clearExtras();

    QNetworkReply* getJson(const QUrl& url, const QHash<QByteArray, QByteArray>& headers = {});
    QNetworkReply* postJson(
        const QUrl& url, const QJsonObject& body, const QHash<QByteArray, QByteArray>& headers = {});
    void trackReply(int reqId, QNetworkReply* reply);

    void onPreferredBackendConfigChanged();
    void onLyricsDirChanged();

    void loadLyricsMap();
    void persistTrackPrefs();

    [[nodiscard]] static QString lyricsDir();
    [[nodiscard]] static QString lyricsMapPath();
    [[nodiscard]] QString trackKey() const;
    [[nodiscard]] static QString backendKey(LyricsBackend value);
    [[nodiscard]] static LyricsBackend backendFromKey(const QString& key);

    [[nodiscard]] static const QString& stateDir();
    [[nodiscard]] static const QString& cacheDir();
    [[nodiscard]] static QString pearTokenPath();
    [[nodiscard]] static QString cachePathFor(LyricsBackend backend, const QString& id);
    [[nodiscard]] static QString readCachedLrc(LyricsBackend backend, const QString& id);
    static void writeCachedLrc(LyricsBackend backend, const QString& id, const QString& text);

    [[nodiscard]] static QVector<LyricLine> parseLrc(const QString& text);
    [[nodiscard]] static QString tryReadLocalLrc(const QString& dir, const QString& artist, const QString& title);
    [[nodiscard]] static QString findLocalLrcRecursive(const QString& dir, const QString& artist, const QString& title);

    QNetworkAccessManager* m_nam;
    QTimer* m_loadDebounce;

    QVector<LyricLine> m_lines;
    QStringList m_lyrics;
    LyricsBackend m_backend = LyricsBackend::Auto;
    LyricsBackend m_preferredBackend = LyricsBackend::Auto;
    QList<LyricCandidate> m_candidates;
    LyricCandidate m_selected;
    LyricCandidate m_restored; // Saved selection for this track, tried after Local/YouTube in Auto mode
    bool m_loading = false;
    bool m_hasLyrics = false;
    bool m_synced = false;
    QString m_plainText;
    LyricCandidate m_plainCandidate;
    qreal m_plainScore = 0.0;
    qreal m_offset = 0.0;

    // Romanization/translation from NetEase, index-aligned with m_lyrics
    QStringList m_romanizations;
    QStringList m_translations;
    bool m_hasRomanization = false;
    bool m_hasTranslation = false;
    QString m_netEaseId; // NetEase id of the shown lyrics, if they came from NetEase

    // Pear Desktop API server token; YouTube lyrics are skipped for the session if access is denied
    QString m_pearToken;
    bool m_pearDenied = false;
    bool m_pearAuthPending = false;

    QString m_artist;
    QString m_title;
    QString m_album;
    qreal m_duration = 0.0;
    // From Pear Desktop: YouTube's original-language title and tags (artist/title spellings)
    QString m_altTitle;
    QStringList m_altNames;

    int m_currentRequestId = 0;
    QHash<int, QList<QPointer<QNetworkReply>>> m_pendingReplies;

    QJsonObject m_lyricsMap;
    bool m_lyricsMapLoaded = false;
    bool m_settingFromPrefs = false;
};

} // namespace caelestia::shell::services
