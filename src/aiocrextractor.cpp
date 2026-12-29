/*
    SPDX-FileCopyrightText: 2026 kfilemetadata-ai-ocr contributors
    SPDX-License-Identifier: LGPL-2.1-or-later
*/

#include "aiocrextractor.h"

#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusVariant>
#include <QDir>
#include <QFileInfo>
#include <QImageReader>
#include <QLoggingCategory>
#include <QMetaObject>
#include <QSettings>
#include <QStandardPaths>
#include <QUrl>

#ifdef HAVE_POPPLER_QT6
#include <poppler-qt6.h>
#endif

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <string>
#include <unistd.h>
#include <unordered_map>
#include <vector>
#ifdef __GLIBC__
#include <malloc.h>
#endif

Q_LOGGING_CATEGORY(KFILEMETADATA_AI_OCR, "kf.filemetadata.extractors.aiocr", QtWarningMsg)

namespace KFileMetaDataAiOcr
{

namespace
{
/// Returns private anonymous RAM + Swap (MiB) from /proc/self/status.
/// Unlike raw VmRSS (which includes Baloo's 500+ MiB read-only LMDB index mmap and hides swapped heap),
/// RssAnon + VmSwap accurately measures true heap/driver memory pressure inside baloo_file_extractor.
qint64 currentPrivateAnonAndSwapMb()
{
    std::ifstream in("/proc/self/status");
    if (!in.is_open()) return 0;
    std::string line;
    long long rssAnonKb = 0;
    long long vmSwapKb = 0;
    while (std::getline(in, line)) {
        if (line.rfind("RssAnon:", 0) == 0) {
            std::sscanf(line.c_str() + 8, "%lld", &rssAnonKb);
        } else if (line.rfind("VmSwap:", 0) == 0) {
            std::sscanf(line.c_str() + 7, "%lld", &vmSwapKb);
        }
    }
    return static_cast<qint64>((rssAnonKb + vmSwapKb) / 1024LL);
}
const QStringList kSupportedMimeTypes = {
    QStringLiteral("image/png"),
    QStringLiteral("image/jpeg"),
    QStringLiteral("image/webp"),
    QStringLiteral("image/tiff"),
    QStringLiteral("image/bmp"),
    QStringLiteral("application/pdf"),
};

bool envTruthy(const char *name, bool defaultValue)
{
    const char *v = std::getenv(name);
    if (!v || !*v) return defaultValue;
    const QString s = QString::fromLocal8Bit(v).trimmed().toLower();
    if (s == QLatin1String("0") || s == QLatin1String("false") || s == QLatin1String("off") || s == QLatin1String("no")) {
        return false;
    }
    return true;
}

int parseIntSetting(const QSettings &st, const QString &key, int fallback, int lo, int hi)
{
    if (!st.contains(key)) {
        return fallback;
    }
    bool ok = false;
    const int val = st.value(key).toInt(&ok);
    return ok ? std::clamp(val, lo, hi) : fallback;
}

qint64 parseInt64Setting(const QSettings &st, const QString &key, qint64 fallback, qint64 lo, qint64 hi)
{
    if (!st.contains(key)) {
        return fallback;
    }
    bool ok = false;
    const qint64 val = st.value(key).toLongLong(&ok);
    return ok ? std::clamp(val, lo, hi) : fallback;
}

QVariant unwrapDbusPropertyReply(const QDBusMessage &reply)
{
    if (reply.type() != QDBusMessage::ReplyMessage || reply.arguments().isEmpty()) {
        return {};
    }
    const QVariant first = reply.arguments().constFirst();
    if (first.canConvert<QDBusVariant>()) {
        return first.value<QDBusVariant>().variant();
    }
    return first;
}

QVariant queryDbusPropertyFast(QDBusConnection &bus,
                               const QString &service,
                               const QString &path,
                               const QString &iface,
                               const QString &prop,
                               int timeoutMs = 150)
{
    QDBusMessage msg = QDBusMessage::createMethodCall(
        service, path, QStringLiteral("org.freedesktop.DBus.Properties"), QStringLiteral("Get"));
    msg << iface << prop;
    const QDBusMessage reply = bus.call(msg, QDBus::Block, timeoutMs);
    return unwrapDbusPropertyReply(reply);
}

QString resolveLocalFilePath(const QString &inputUrl)
{
    if (inputUrl.isEmpty()) {
        return {};
    }
    if (inputUrl.startsWith(QLatin1String("file:"), Qt::CaseInsensitive)) {
        const QUrl url(inputUrl);
        return url.isLocalFile() ? url.toLocalFile() : QString();
    }
    // Reject non-local schemes (smb://, sftp://, http://, trash:/, etc.).
    const qsizetype colonIdx = inputUrl.indexOf(QLatin1Char(':'));
    if (colonIdx > 1 && inputUrl.mid(colonIdx, 2) == QLatin1String(":/")) {
        return {};
    }
    return inputUrl;
}

int countAlphaNum(const QString &s)
{
    int count = 0;
    for (const QChar ch : s) {
        if (ch.isLetterOrNumber()) {
            ++count;
        }
    }
    return count;
}

bool hasSkippedSegment(const QString &path)
{
    static const QStringList kSkipFragmentsLower = {
        QStringLiteral("/.cache/"),
        QStringLiteral("/.thumbnails/"),
        QStringLiteral("/thumbnails/"),
        QStringLiteral("/.local/share/trash/"),
        QStringLiteral("/.local/share/icons/"),
        QStringLiteral("/.local/share/baloo/"),
        QStringLiteral("/.config/"),
        QStringLiteral("/.mozilla/"),
        QStringLiteral("/.thunderbird/"),
        QStringLiteral("/.git/"),
        QStringLiteral("/.venv/"),
        QStringLiteral("/venv/"),
        QStringLiteral("/__pycache__/"),
        QStringLiteral("/node_modules/"),
        QStringLiteral("/@eadir/"),
        QStringLiteral("/#recycle/"),
        QStringLiteral("/#snapshot/"),
        QStringLiteral("/_sheets/"),
        QStringLiteral("/trim_strips/"),
        QStringLiteral("/cut_strips/"),
        QStringLiteral("/_tmp_frames/"),
        QStringLiteral("/qa/"),
        QStringLiteral("/textures/"),
        QStringLiteral("/sprites/"),
    };
    const QString normalized = QDir::cleanPath(path);
    const QString withLeadingSlashLower = (normalized.startsWith(QLatin1Char('/'))
        ? normalized
        : (QLatin1Char('/') + normalized)).toLower();
    for (const QString &frag : kSkipFragmentsLower) {
        if (withLeadingSlashLower.contains(frag)) {
            return true;
        }
    }

    // Skip QA contact sheets and temp files.
    const QFileInfo fi(normalized);
    const QString fnameLower = fi.fileName().toLower();
    if (fnameLower.startsWith(QLatin1String("qa_sheet"))
        || fnameLower.startsWith(QLatin1String("trim_strip"))
        || fnameLower.startsWith(QLatin1String("cut_strip"))) {
        return true;
    }

    // Cached ancestor directory check (eliminates up to 16 stat() syscalls per file in the same folder!).
    const QString dirKey = QDir::cleanPath(fi.absolutePath());
    {
        static std::mutex s_dirCacheMutex;
        static std::unordered_map<std::string, bool> s_dirSkipCache;
        const std::string keyUtf8 = dirKey.toUtf8().toStdString();
        bool cachedSkip = false;
        bool cacheHit = false;
        {
            std::lock_guard<std::mutex> lk(s_dirCacheMutex);
            if (auto it = s_dirSkipCache.find(keyUtf8); it != s_dirSkipCache.end()) {
                cachedSkip = it->second;
                cacheHit = true;
            }
        }
        if (cacheHit) {
            if (cachedSkip) return true;
        } else {
            bool skipDir = false;
            const QString homeClean = QDir::cleanPath(QDir::homePath());
            QDir curDir = fi.dir();
            for (int depth = 0; depth < 16; ++depth) {
                const QString curPath = QDir::cleanPath(curDir.absolutePath());
                const QString dirNameLower = curDir.dirName().toLower();
                if (dirNameLower.endsWith(QLatin1String("_tex")) || dirNameLower == QLatin1String("tex")
                    || dirNameLower.endsWith(QLatin1String("_qa"))
                    || dirNameLower.endsWith(QLatin1String(".lrdata"))
                    || dirNameLower.endsWith(QLatin1String(".photoslibrary"))) {
                    skipDir = true;
                    break;
                }
                if (QFileInfo::exists(curDir.filePath(QStringLiteral("CACHEDIR.TAG")))) {
                    skipDir = true;
                    break;
                }
                if (curPath == homeClean || curPath == QLatin1String("/") || !curDir.cdUp()) {
                    break;
                }
            }
            {
                std::lock_guard<std::mutex> lk(s_dirCacheMutex);
                if (s_dirSkipCache.size() >= 4096) s_dirSkipCache.clear();
                s_dirSkipCache.emplace(keyUtf8, skipDir);
            }
            if (skipDir) return true;
        }
    }

    // Deduplicate raw/<name>.png when sibling ../webp/<name>.webp (any case) already exists.
    if (fi.dir().dirName().compare(QLatin1String("raw"), Qt::CaseInsensitive) == 0) {
        QDir grandParent = fi.dir();
        if (grandParent.cdUp()) {
            const QString stem = fi.completeBaseName();
            if (QFileInfo::exists(grandParent.filePath(QStringLiteral("webp/") + stem + QStringLiteral(".webp")))
                || QFileInfo::exists(grandParent.filePath(QStringLiteral("webp/") + stem + QStringLiteral(".WEBP")))) {
                return true;
            }
        }
    }
    return false;
}
} // namespace

AiOcrExtractor::AiOcrExtractor(QObject *parent)
    : KFileMetaData::ExtractorPlugin(parent)
{
    m_idleTimer = new QTimer(this);
    m_idleTimer->setSingleShot(true);
    connect(m_idleTimer, &QTimer::timeout, this, &AiOcrExtractor::releasePipelineSafely);

    // Release OpenVINO / LevelZero sessions cleanly before static teardown (__cxa_finalize).
    if (auto *app = QCoreApplication::instance()) {
        connect(app, &QCoreApplication::aboutToQuit, this, &AiOcrExtractor::releasePipelineSafely);
    }
}

AiOcrExtractor::~AiOcrExtractor()
{
    releasePipelineSafely();
}

void AiOcrExtractor::releasePipelineSafely()
{
    std::lock_guard<std::mutex> lock(m_pipelineMutex);
    m_pipeline.releaseSessions();
}

void AiOcrExtractor::scheduleIdleUnload(int idleSeconds)
{
    if (!m_idleTimer || idleSeconds <= 0) {
        return;
    }
    const int msec = std::clamp(idleSeconds, 5, 3600) * 1000;
    QMetaObject::invokeMethod(m_idleTimer, [timer = m_idleTimer, msec]() {
        timer->start(msec);
    }, Qt::QueuedConnection);
}

QStringList AiOcrExtractor::mimetypes() const
{
    return kSupportedMimeTypes;
}

OcrConfig AiOcrExtractor::loadConfig()
{
    OcrConfig cfg;
    const QString cfgDir = QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation);
    const QString cfgPath = cfgDir + QStringLiteral("/kfilemetadata-ai-ocrrc");
    const QString localAiPath = cfgDir + QStringLiteral("/kde-local-airc");

    {
        std::lock_guard<std::mutex> lock(m_configMutex);
        const QFileInfo fi(cfgPath);
        const bool exists = fi.exists();
        const QDateTime mtime = exists ? fi.lastModified() : QDateTime();

        const QFileInfo localAiFi(localAiPath);
        const bool localAiExists = localAiFi.exists();
        const QDateTime localAiMtime = localAiExists ? localAiFi.lastModified() : QDateTime();

        if (m_hasCachedFileConfig
            && m_cachedConfigPath == cfgPath && m_cachedConfigMtime == mtime
            && m_cachedLocalAiPath == localAiPath && m_cachedLocalAiMtime == localAiMtime) {
            cfg = m_cachedFileConfig;
        } else {
            QString rawBackend = QStringLiteral("auto");
            QString rawDevice = QStringLiteral("auto");
            if (exists) {
                QSettings st(cfgPath, QSettings::IniFormat);
                cfg.enabled = st.value(QStringLiteral("General/Enabled"), cfg.enabled).toBool();
                rawBackend = st.value(QStringLiteral("General/Backend"), QStringLiteral("auto")).toString().trimmed().toLower();
                rawDevice = st.value(QStringLiteral("General/Device"), QStringLiteral("auto")).toString().trimmed().toLower();
                if (!rawBackend.isEmpty()) {
                    cfg.backendPreference = rawBackend.toStdString();
                }
                if (!rawDevice.isEmpty()) {
                    cfg.devicePreference = KdeInference::parseDeviceKind(rawDevice.toStdString());
                }
                const QVariant langsVar = st.contains(QStringLiteral("General/Languages"))
                    ? st.value(QStringLiteral("General/Languages"))
                    : st.value(QStringLiteral("General/Language"), QStringLiteral("auto"));
                const QString langs = (langsVar.typeId() == QMetaType::QStringList)
                    ? langsVar.toStringList().join(QLatin1Char(','))
                    : langsVar.toString();
                cfg.languages = langs.toStdString();
                cfg.enablePdfScans = st.value(QStringLiteral("PDF/EnableScannedPdf"), cfg.enablePdfScans).toBool();
                cfg.maxPdfPages = parseIntSetting(st, QStringLiteral("PDF/MaxPages"), cfg.maxPdfPages, 1, 500);
                cfg.maxFileSizeMb = parseIntSetting(st, QStringLiteral("Limits/MaxFileSizeMb"), cfg.maxFileSizeMb, 1, 512);
                cfg.minImageSidePx = parseIntSetting(st, QStringLiteral("Limits/MinImageSidePx"), cfg.minImageSidePx, 16, 4096);
                cfg.maxImagePixels = parseInt64Setting(st, QStringLiteral("Limits/MaxImagePixels"), cfg.maxImagePixels, 100'000, 100'000'000);
                cfg.idleUnloadSeconds = parseIntSetting(st, QStringLiteral("Limits/IdleUnloadSeconds"), cfg.idleUnloadSeconds, 0, 3600);
            }
            if (localAiExists) {
                QSettings localAi(localAiPath, QSettings::IniFormat);
                cfg.pauseOnBattery = localAi.value(QStringLiteral("Power/PauseOnBattery"), cfg.pauseOnBattery).toBool();
                cfg.pauseOnPowerSaver = localAi.value(QStringLiteral("Power/PauseOnPowerSaver"), cfg.pauseOnPowerSaver).toBool();

                if (rawBackend.isEmpty() || rawBackend == QLatin1String("auto")) {
                    const QString prefBackend = localAi.value(QStringLiteral("Inference/PreferredBackend"), QStringLiteral("auto"))
                                                    .toString()
                                                    .trimmed()
                                                    .toLower();
                    if (!prefBackend.isEmpty()) {
                        cfg.backendPreference = prefBackend.toStdString();
                    }
                }
                if (rawDevice.isEmpty() || rawDevice == QLatin1String("auto")) {
                    const QString prefDevice = localAi.value(QStringLiteral("Inference/PreferredDevice"), QStringLiteral("auto"))
                                                   .toString()
                                                   .trimmed()
                                                   .toLower();
                    if (!prefDevice.isEmpty()) {
                        cfg.devicePreference = KdeInference::parseDeviceKind(prefDevice.toStdString());
                    }
                }
            }
            m_cachedConfigPath = cfgPath;
            m_cachedConfigMtime = mtime;
            m_cachedLocalAiPath = localAiPath;
            m_cachedLocalAiMtime = localAiMtime;
            m_cachedFileConfig = cfg;
            m_hasCachedFileConfig = true;
        }
    }

    // Environment overrides take precedence (useful for per-session tuning and tests).
    cfg.enabled = envTruthy("KDE_OCR_ENABLED", cfg.enabled);
    cfg.enablePdfScans = envTruthy("KDE_OCR_PDF", cfg.enablePdfScans);
    cfg.pauseOnBattery = envTruthy("KDE_OCR_PAUSE_ON_BATTERY", cfg.pauseOnBattery);
    cfg.pauseOnPowerSaver = envTruthy("KDE_OCR_PAUSE_ON_POWER_SAVER", cfg.pauseOnPowerSaver);
    if (const char *v = std::getenv("KDE_OCR_BACKEND"); v && *v) {
        cfg.backendPreference = QString::fromLocal8Bit(v).trimmed().toLower().toStdString();
    }
    if (const char *v = std::getenv("KDE_OCR_DEVICE"); v && *v) {
        cfg.devicePreference = KdeInference::parseDeviceKind(QString::fromLocal8Bit(v).trimmed().toLower().toStdString());
    }
    if (const char *v = std::getenv("KDE_OCR_LANGUAGES"); v && *v) {
        cfg.languages = v;
    } else if (const char *v2 = std::getenv("KDE_OCR_LANG"); v2 && *v2) {
        cfg.languages = v2;
    }
    if (const char *v = std::getenv("KDE_OCR_MAX_PDF_PAGES"); v && *v) {
        bool ok = false;
        const int parsed = QByteArray(v).trimmed().toInt(&ok);
        if (ok && parsed > 0) {
            cfg.maxPdfPages = std::clamp(parsed, 1, 500);
        }
    }
    return cfg;
}

bool AiOcrExtractor::isPowerPaused(const OcrConfig &cfg)
{
    if (!cfg.pauseOnBattery && !cfg.pauseOnPowerSaver) {
        return false;
    }

    bool onBattery = false;
    bool powerSaver = false;
    {
        std::lock_guard<std::mutex> lock(m_powerMutex);
        const auto now = std::chrono::steady_clock::now();
        if (m_hasPowerCheck && (now - m_lastPowerCheck) < std::chrono::seconds(30)) {
            onBattery = m_cachedOnBattery;
            powerSaver = m_cachedPowerSaver;
        } else {
            QDBusConnection sysBus = QDBusConnection::systemBus();
            if (sysBus.isConnected()) {
                const QVariant battVar = queryDbusPropertyFast(
                    sysBus,
                    QStringLiteral("org.freedesktop.UPower"),
                    QStringLiteral("/org/freedesktop/UPower"),
                    QStringLiteral("org.freedesktop.UPower"),
                    QStringLiteral("OnBattery"));
                if (battVar.isValid()) {
                    onBattery = battVar.toBool();
                }

                QVariant profVar = queryDbusPropertyFast(
                    sysBus,
                    QStringLiteral("org.freedesktop.UPower.PowerProfiles"),
                    QStringLiteral("/org/freedesktop/UPower/PowerProfiles"),
                    QStringLiteral("org.freedesktop.UPower.PowerProfiles"),
                    QStringLiteral("ActiveProfile"));
                if (!profVar.isValid()) {
                    profVar = queryDbusPropertyFast(
                        sysBus,
                        QStringLiteral("net.hadess.PowerProfiles"),
                        QStringLiteral("/net/hadess/PowerProfiles"),
                        QStringLiteral("net.hadess.PowerProfiles"),
                        QStringLiteral("ActiveProfile"));
                }
                if (profVar.isValid()) {
                    powerSaver = (profVar.toString() == QLatin1String("power-saver"));
                }
            }
            m_cachedOnBattery = onBattery;
            m_cachedPowerSaver = powerSaver;
            m_lastPowerCheck = now;
            m_hasPowerCheck = true;
        }
    }

    return (cfg.pauseOnBattery && onBattery) || (cfg.pauseOnPowerSaver && powerSaver);
}

bool AiOcrExtractor::shouldSkipPath(const QString &path)
{
    return hasSkippedSegment(path);
}

void AiOcrExtractor::extract(KFileMetaData::ExtractionResult *result)
{
    try {
        if (!result) {
            return;
        }

        // Never stall Dolphin's metadata info panel: only run OCR when full-text indexing is requested.
        if (!result->inputFlags().testFlag(KFileMetaData::ExtractionResult::ExtractPlainText)) {
            return;
        }

        const OcrConfig cfg = loadConfig();
        if (!cfg.enabled) {
            return;
        }

        if (isPowerPaused(cfg)) {
            qCDebug(KFILEMETADATA_AI_OCR) << "Skipping background OCR: paused on battery / power-saver per kde-local-airc for"
                                          << result->inputUrl();
            return;
        }

        const QString filePath = resolveLocalFilePath(result->inputUrl());
        if (filePath.isEmpty() || shouldSkipPath(filePath)) {
            return;
        }

        const QFileInfo fi(filePath);
        if (!fi.exists() || !fi.isFile() || !fi.isReadable()) {
            return;
        }

        // Also check canonical target path so symlinks into .cache/.thumbnails are skipped.
        const QString canonicalPath = fi.canonicalFilePath();
        if (canonicalPath.isEmpty() || shouldSkipPath(canonicalPath)) {
            return;
        }

        const qint64 maxBytes = static_cast<qint64>(cfg.maxFileSizeMb) * 1024 * 1024;
        if (fi.size() <= 0 || fi.size() > maxBytes) {
            return;
        }

        const QString supportedMime = getSupportedMimeType(result->inputMimetype());
        if (supportedMime.isEmpty()) {
            return;
        }

        if (supportedMime == QLatin1String("application/pdf")) {
            if (cfg.enablePdfScans) {
                extractPdfScan(canonicalPath, cfg, result);
            }
            return;
        }

        // Avoid decoding camera RAW formats that inherit image/tiff.
        if (supportedMime == QLatin1String("image/tiff")
            && result->inputMimetype() != QLatin1String("image/tiff")) {
            return;
        }

        extractImage(canonicalPath, cfg, result);
    } catch (const std::exception &ex) {
        qCWarning(KFILEMETADATA_AI_OCR) << "Unhandled exception in AiOcrExtractor:" << ex.what();
    } catch (...) {
        qCWarning(KFILEMETADATA_AI_OCR) << "Unknown unhandled exception in AiOcrExtractor";
    }
}

void AiOcrExtractor::extractImage(const QString &filePath,
                                  const OcrConfig &cfg,
                                  KFileMetaData::ExtractionResult *result)
{
    QImageReader reader(filePath);
    reader.setAutoTransform(true);

    // Header-only dimension check before decoding pixels or acquiring accelerator resources.
    const QSize sz = reader.size();
    if (sz.isValid()) {
        if (sz.width() < cfg.minImageSidePx || sz.height() < cfg.minImageSidePx) {
            return;
        }
        const qint64 pixels = static_cast<qint64>(sz.width()) * static_cast<qint64>(sz.height());
        if (pixels > cfg.maxImagePixels) {
            return;
        }
    }

    // Stream pages one-by-one (prevents holding multi-page TIFF scans in RAM simultaneously).
    const int maxFrames = std::max(1, cfg.maxPdfPages);
    KdeInference::AcceleratorLease lease;
    bool leaseAcquired = false;

    QStringList allLines;
    for (int f = 0; f < maxFrames; ++f) {
        const QImage frame = reader.read();
        if (frame.isNull()) {
            break;
        }
        const qint64 pixels = static_cast<qint64>(frame.width()) * static_cast<qint64>(frame.height());
        if (frame.width() >= cfg.minImageSidePx && frame.height() >= cfg.minImageSidePx
            && pixels <= cfg.maxImagePixels) {
            if (!leaseAcquired) {
                if (!lease.acquire(QStringLiteral("kfilemetadata-ai-ocr"), QStringLiteral("background"), 256)) {
                    qCWarning(KFILEMETADATA_AI_OCR) << "Skipping OCR: background accelerator lease timed out";
                    return;
                }
                leaseAcquired = true;
            }
            std::string err;
            QStringList pageLines;
            {
                std::lock_guard<std::mutex> lock(m_pipelineMutex);
                if (!m_pipeline.ensureLoaded(cfg, &err)) {
                    qCWarning(KFILEMETADATA_AI_OCR) << "OCR pipeline unavailable:" << QString::fromStdString(err);
                    lease.release();
                    return;
                }
                pageLines = m_pipeline.recognizeImage(frame, &err);
            }
            if (!err.empty()) {
                qCWarning(KFILEMETADATA_AI_OCR) << "OCR frame error:" << QString::fromStdString(err);
            }
            allLines.append(pageLines);
            lease.heartbeat();
        }
        if (!reader.canRead() || !reader.jumpToNextImage()) {
            break;
        }
    }

    if (!leaseAcquired) {
        return;
    }

    lease.release();
    // Hard self-protection for long-running baloo_file_extractor batches:
    // if private anonymous heap + swap exceeds 450 MiB, drop compiled sessions immediately.
    if (currentPrivateAnonAndSwapMb() > 450) {
        releasePipelineSafely();
#ifdef __GLIBC__
        ::malloc_trim(0);
#endif
    } else {
        scheduleIdleUnload(cfg.idleUnloadSeconds);
    }

    if (!allLines.isEmpty()) {
        result->append(allLines.join(QLatin1Char('\n')));
    }
}

void AiOcrExtractor::extractPdfScan(const QString &filePath,
                                    const OcrConfig &cfg,
                                    KFileMetaData::ExtractionResult *result)
{
#ifndef HAVE_POPPLER_QT6
    Q_UNUSED(filePath);
    Q_UNUSED(cfg);
    Q_UNUSED(result);
    return;
#else
    auto doc = Poppler::Document::load(filePath);
    if (!doc || doc->isLocked()) {
        return;
    }

    const int numPages = doc->numPages();
    if (numPages <= 0) {
        return;
    }

    // Fast path: scan text layer across all candidate pages (no rendering!) to find scanned pages.
    // Mixed PDFs (e.g., native cover sheet + scanned attachments) only OCR the scanned pages.
    const int pagesToCheck = std::min(numPages, cfg.maxPdfPages);
    std::vector<int> scanPageIndices;
    scanPageIndices.reserve(static_cast<std::size_t>(pagesToCheck));
    for (int i = 0; i < pagesToCheck; ++i) {
        auto page = doc->page(i);
        if (!page) continue;
        if (countAlphaNum(page->text(QRectF())) < 20) {
            scanPageIndices.push_back(i);
        }
    }

    if (scanPageIndices.empty()) {
        // Pure text PDF: already indexed by kfilemetadata_popplerextractor.
        return;
    }

    doc->setRenderHint(Poppler::Document::Antialiasing, true);
    doc->setRenderHint(Poppler::Document::TextAntialiasing, true);

    // Acquire background-priority lease outside m_pipelineMutex.
    KdeInference::AcceleratorLease lease;
    if (!lease.acquire(QStringLiteral("kfilemetadata-ai-ocr"), QStringLiteral("background"), 320)) {
        qCWarning(KFILEMETADATA_AI_OCR) << "Skipping PDF OCR: background accelerator lease timed out";
        return;
    }

    QStringList allLines;
    for (int pageIdx : scanPageIndices) {
        auto page = doc->page(pageIdx);
        if (!page) continue;

        // Bound render DPI so huge CAD/corrupt MediaBoxes (including NaN/Inf) can never trigger OOM.
        const QSizeF ptSize = page->pageSizeF();
        if (!std::isfinite(ptSize.width()) || !std::isfinite(ptSize.height())
            || ptSize.width() <= 1.0 || ptSize.height() <= 1.0) {
            continue;
        }
        double dpi = 150.0;
        const double estPixels = (ptSize.width() * dpi / 72.0) * (ptSize.height() * dpi / 72.0);
        if (estPixels > static_cast<double>(cfg.maxImagePixels)) {
            const double scaleDown = std::sqrt(static_cast<double>(cfg.maxImagePixels) / estPixels);
            dpi = std::max(36.0, dpi * scaleDown);
        }
        const double boundedPixels = (ptSize.width() * dpi / 72.0) * (ptSize.height() * dpi / 72.0);
        if (boundedPixels > static_cast<double>(cfg.maxImagePixels) * 1.1) {
            continue;
        }

        const QImage rendered = page->renderToImage(dpi, dpi);
        if (rendered.isNull()) continue;
        const qint64 actualPixels = static_cast<qint64>(rendered.width()) * static_cast<qint64>(rendered.height());
        if (rendered.width() < cfg.minImageSidePx || rendered.height() < cfg.minImageSidePx
            || actualPixels > cfg.maxImagePixels) {
            continue;
        }

        std::string err;
        QStringList pageLines;
        {
            std::lock_guard<std::mutex> lock(m_pipelineMutex);
            if (!m_pipeline.ensureLoaded(cfg, &err)) {
                qCWarning(KFILEMETADATA_AI_OCR) << "OCR pipeline unavailable:" << QString::fromStdString(err);
                lease.release();
                return;
            }
            pageLines = m_pipeline.recognizeImage(rendered, &err);
        }
        if (!err.empty()) {
            qCWarning(KFILEMETADATA_AI_OCR) << "PDF OCR page error:" << QString::fromStdString(err);
        }
        allLines.append(pageLines);
        lease.heartbeat();
    }

    lease.release();
    if (currentPrivateAnonAndSwapMb() > 450) {
        releasePipelineSafely();
#ifdef __GLIBC__
        ::malloc_trim(0);
#endif
    } else {
        scheduleIdleUnload(cfg.idleUnloadSeconds);
    }

    if (!allLines.isEmpty()) {
        result->append(allLines.join(QLatin1Char('\n')));
    }
#endif
}

} // namespace KFileMetaDataAiOcr
