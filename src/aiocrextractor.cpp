/*
    SPDX-FileCopyrightText: 2026 kfilemetadata-ai-ocr contributors
    SPDX-License-Identifier: LGPL-2.1-or-later
*/

#include "aiocrextractor.h"

#include <QCoreApplication>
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
#include <unistd.h>
#include <vector>

Q_LOGGING_CATEGORY(KFILEMETADATA_AI_OCR, "kf.filemetadata.extractors.aiocr", QtWarningMsg)

namespace KFileMetaDataAiOcr
{

namespace
{
qint64 currentProcessRssMb()
{
    std::ifstream in("/proc/self/statm");
    long long sizePages = 0, rssPages = 0;
    if (!(in >> sizePages >> rssPages)) return 0;
    const long pageSize = ::sysconf(_SC_PAGESIZE);
    if (pageSize <= 0) return 0;
    return static_cast<qint64>((rssPages * pageSize) / (1024LL * 1024LL));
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
    static const QStringList kSkipFragments = {
        QStringLiteral("/.cache/"),
        QStringLiteral("/.thumbnails/"),
        QStringLiteral("/thumbnails/"),
        QStringLiteral("/.local/share/Trash/"),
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
        QStringLiteral("/@eaDir/"),
        QStringLiteral("/#recycle/"),
        QStringLiteral("/#snapshot/"),
        QStringLiteral("/_sheets/"),
        QStringLiteral("/trim_strips/"),
        QStringLiteral("/qa/"),
        QStringLiteral("/textures/"),
        QStringLiteral("/sprites/"),
    };
    const QString normalized = QDir::cleanPath(path);
    const QString withLeadingSlash = normalized.startsWith(QLatin1Char('/'))
        ? normalized
        : (QLatin1Char('/') + normalized);
    for (const QString &frag : kSkipFragments) {
        if (withLeadingSlash.contains(frag)) {
            return true;
        }
    }

    // Skip 3D texture directories (*_tex/, *.lrdata/, *.photoslibrary/) and QA contact sheets.
    const QFileInfo fi(normalized);
    const QString fnameLower = fi.fileName().toLower();
    if (fnameLower.startsWith(QLatin1String("qa_sheet")) || fnameLower.startsWith(QLatin1String("trim_strip"))) {
        return true;
    }
    const QString parentName = fi.dir().dirName().toLower();
    if (parentName.endsWith(QLatin1String("_tex")) || parentName == QLatin1String("tex")
        || parentName.endsWith(QLatin1String(".lrdata")) || parentName.endsWith(QLatin1String(".photoslibrary"))) {
        return true;
    }
    // Respect freedesktop.org CACHEDIR.TAG standard.
    if (QFileInfo::exists(fi.dir().filePath(QStringLiteral("CACHEDIR.TAG")))) {
        return true;
    }
    // Deduplicate raw/<name>.png when sibling ../webp/<name>.webp already exists.
    if (parentName == QLatin1String("raw")) {
        QDir grandParent = fi.dir();
        if (grandParent.cdUp()) {
            const QString siblingWebp = grandParent.filePath(QStringLiteral("webp/") + fi.completeBaseName() + QStringLiteral(".webp"));
            if (QFileInfo::exists(siblingWebp)) {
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
    const QString cfgPath = QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation)
        + QStringLiteral("/kfilemetadata-ai-ocrrc");

    {
        std::lock_guard<std::mutex> lock(m_configMutex);
        const QFileInfo fi(cfgPath);
        const bool exists = fi.exists();
        const QDateTime mtime = exists ? fi.lastModified() : QDateTime();

        if (m_hasCachedFileConfig && m_cachedConfigPath == cfgPath && m_cachedConfigMtime == mtime) {
            cfg = m_cachedFileConfig;
        } else {
            if (exists) {
                QSettings st(cfgPath, QSettings::IniFormat);
                cfg.enabled = st.value(QStringLiteral("General/Enabled"), cfg.enabled).toBool();
                cfg.backendPreference = st.value(QStringLiteral("General/Backend"), QStringLiteral("auto")).toString().toStdString();
                cfg.devicePreference = KdeInference::parseDeviceKind(
                    st.value(QStringLiteral("General/Device"), QStringLiteral("auto")).toString().toStdString());
                const QString langs = st.contains(QStringLiteral("General/Languages"))
                    ? st.value(QStringLiteral("General/Languages")).toString()
                    : st.value(QStringLiteral("General/Language"), QStringLiteral("auto")).toString();
                cfg.languages = langs.toStdString();
                cfg.enablePdfScans = st.value(QStringLiteral("PDF/EnableScannedPdf"), cfg.enablePdfScans).toBool();
                cfg.maxPdfPages = parseIntSetting(st, QStringLiteral("PDF/MaxPages"), cfg.maxPdfPages, 1, 100);
                cfg.maxFileSizeMb = parseIntSetting(st, QStringLiteral("Limits/MaxFileSizeMb"), cfg.maxFileSizeMb, 1, 512);
                cfg.minImageSidePx = parseIntSetting(st, QStringLiteral("Limits/MinImageSidePx"), cfg.minImageSidePx, 16, 4096);
                cfg.maxImagePixels = parseInt64Setting(st, QStringLiteral("Limits/MaxImagePixels"), cfg.maxImagePixels, 100'000, 100'000'000);
                cfg.idleUnloadSeconds = parseIntSetting(st, QStringLiteral("Limits/IdleUnloadSeconds"), cfg.idleUnloadSeconds, 0, 3600);
            }
            m_cachedConfigPath = cfgPath;
            m_cachedConfigMtime = mtime;
            m_cachedFileConfig = cfg;
            m_hasCachedFileConfig = true;
        }
    }

    // Environment overrides take precedence (useful for per-session tuning and tests).
    cfg.enabled = envTruthy("KDE_OCR_ENABLED", cfg.enabled);
    cfg.enablePdfScans = envTruthy("KDE_OCR_PDF", cfg.enablePdfScans);
    if (const char *v = std::getenv("KDE_OCR_BACKEND"); v && *v) {
        cfg.backendPreference = v;
    }
    if (const char *v = std::getenv("KDE_OCR_DEVICE"); v && *v) {
        cfg.devicePreference = KdeInference::parseDeviceKind(v);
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
            cfg.maxPdfPages = std::clamp(parsed, 1, 100);
        }
    }
    return cfg;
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

    // Decode all pages (supports multi-page TIFF scans, bounded by cfg.maxPdfPages).
    std::vector<QImage> frames;
    const int maxFrames = std::max(1, cfg.maxPdfPages);
    for (int f = 0; f < maxFrames; ++f) {
        const QImage img = reader.read();
        if (img.isNull()) {
            break;
        }
        const qint64 pixels = static_cast<qint64>(img.width()) * static_cast<qint64>(img.height());
        if (img.width() >= cfg.minImageSidePx && img.height() >= cfg.minImageSidePx
            && pixels <= cfg.maxImagePixels) {
            frames.push_back(img);
        }
        if (!reader.canRead() || !reader.jumpToNextImage()) {
            break;
        }
    }

    if (frames.empty()) {
        return;
    }

    // Acquire background-priority accelerator lease BEFORE locking m_pipelineMutex or loading models
    // (AcceleratorLease::acquire may spin QCoreApplication::processEvents while queued).
    KdeInference::AcceleratorLease lease;
    if (!lease.acquire(QStringLiteral("kfilemetadata-ai-ocr"), QStringLiteral("background"), 256)) {
        qCWarning(KFILEMETADATA_AI_OCR) << "Skipping OCR: background accelerator lease timed out";
        return;
    }

    QStringList allLines;
    for (const QImage &frame : frames) {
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

    lease.release();
    // Hard self-protection for long-running baloo_file_extractor batches:
    // if process RSS exceeds 1200 MiB during a huge crawl, drop compiled sessions immediately.
    if (currentProcessRssMb() > 1200) {
        releasePipelineSafely();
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

        // Bound render DPI so huge CAD/corrupt MediaBoxes can never trigger OOM.
        const QSizeF ptSize = page->pageSizeF();
        if (ptSize.width() <= 1.0 || ptSize.height() <= 1.0) {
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
    scheduleIdleUnload(cfg.idleUnloadSeconds);

    if (!allLines.isEmpty()) {
        result->append(allLines.join(QLatin1Char('\n')));
    }
#endif
}

} // namespace KFileMetaDataAiOcr
