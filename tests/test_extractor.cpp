/*
    SPDX-FileCopyrightText: 2026 kfilemetadata-ai-ocr contributors
    SPDX-License-Identifier: LGPL-2.1-or-later
*/

#include <KFileMetaData/Extractor>
#include <KFileMetaData/ExtractorCollection>
#include <KFileMetaData/SimpleExtractionResult>
#include <kde_inference/engine.h>

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFont>
#include <QGuiApplication>
#include <QImage>
#include <QPainter>
#include <QPdfWriter>
#include <QSettings>
#include <QTemporaryDir>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>

namespace
{
void require(bool cond, const std::string &msg)
{
    if (!cond) {
        throw std::runtime_error("TEST FAILED: " + msg);
    }
}

QImage renderTextCard(const QStringList &lines, int w = 960, int h = 380, int fontPt = 28, bool transparentBg = false)
{
    QImage img(w, h, transparentBg ? QImage::Format_ARGB32 : QImage::Format_RGB888);
    img.fill(transparentBg ? Qt::transparent : Qt::white);
    QPainter p(&img);
    p.setRenderHint(QPainter::TextAntialiasing, true);
    QFont f(QStringLiteral("Noto Sans"), fontPt);
    f.setBold(false);
    p.setFont(f);
    p.setPen(Qt::black);
    int y = 74;
    for (const QString &line : lines) {
        p.drawText(48, y, line);
        y += fontPt * 2 + 12;
    }
    p.end();
    return img;
}

KFileMetaData::Extractor *findAiOcrExtractor(KFileMetaData::ExtractorCollection &coll, const QString &mime)
{
    const auto list = coll.fetchExtractors(mime);
    for (auto *ex : list) {
        const auto props = ex->extractorProperties();
        if (props.value(QStringLiteral("Id")).toString() == QLatin1String("org.kde.kfilemetadata.aiocrextractor")) {
            return ex;
        }
    }
    return nullptr;
}
} // namespace

int main(int argc, char **argv)
{
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QCoreApplication::addLibraryPath(QStringLiteral(PLUGIN_BUILD_DIR));
    QGuiApplication app(argc, argv);

    QTemporaryDir tmpDir;
    require(tmpDir.isValid(), "QTemporaryDir creation failed");

    // Isolate user config & environment overrides.
    const QString cfgDir = tmpDir.filePath(QStringLiteral("cfg"));
    QDir().mkpath(cfgDir);
    qputenv("XDG_CONFIG_HOME", cfgDir.toUtf8());
    qputenv("KDE_OCR_ENABLED", "1");
    qputenv("KDE_OCR_PDF", "1");
    qputenv("KDE_OCR_PAUSE_ON_BATTERY", "0");
    qputenv("KDE_OCR_PAUSE_ON_POWER_SAVER", "0");
    qunsetenv("KDE_OCR_LANG");
    qunsetenv("KDE_OCR_LANGUAGES");
    qunsetenv("KDE_OCR_MAX_PDF_PAGES");

    KFileMetaData::ExtractorCollection coll;
    auto *imgExtractor = findAiOcrExtractor(coll, QStringLiteral("image/png"));
    require(imgExtractor != nullptr, "kfilemetadata_aiocrextractor plugin was not discovered by KFileMetaData");
    auto *pdfExtractor = findAiOcrExtractor(coll, QStringLiteral("application/pdf"));
    require(pdfExtractor != nullptr, "kfilemetadata_aiocrextractor did not register for application/pdf");

    // 1. Metadata-only flag must return immediately without running OCR.
    const QString multiPng = tmpDir.filePath(QStringLiteral("multilingual_card.png"));
    renderTextCard({
        QStringLiteral("München Straße Prüfbericht 2026"),
        QStringLiteral("Договор поставки № 4829"),
        QStringLiteral("東京 システム 検索 Dolphin"),
    }, 1000, 380, 28).save(multiPng);

    {
        const auto t0 = std::chrono::steady_clock::now();
        KFileMetaData::SimpleExtractionResult metaOnly(
            multiPng, QStringLiteral("image/png"), KFileMetaData::ExtractionResult::ExtractMetaData);
        imgExtractor->extract(&metaOnly);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        std::cout << "[1] MetaData-only time: " << ms << " ms, text len=" << metaOnly.text().size() << "\n";
        require(metaOnly.text().isEmpty(), "MetaData-only extraction must not run OCR");
        require(ms < 100.0, "MetaData-only extraction took too long");
    }

    // 2. Small icon, non-local URLs, corrupt files, and symlink into .cache must be safely skipped.
    const QString tinyPng = tmpDir.filePath(QStringLiteral("tiny_icon.png"));
    QImage tiny(48, 48, QImage::Format_RGB888);
    tiny.fill(Qt::white);
    tiny.save(tinyPng);

    const QString corruptPng = tmpDir.filePath(QStringLiteral("corrupt.png"));
    {
        QFile f(corruptPng);
        require(f.open(QIODevice::WriteOnly), "Failed to create corrupt test file");
        f.write("not a valid png payload");
    }

    const QString cacheDir = tmpDir.filePath(QStringLiteral(".cache"));
    QDir().mkpath(cacheDir);
    const QString cachedPng = cacheDir + QStringLiteral("/secret.png");
    require(QFile::copy(multiPng, cachedPng), "Failed to copy into .cache");
    const QString symlinkPng = tmpDir.filePath(QStringLiteral("link_to_cache.png"));
    require(QFile::link(cachedPng, symlinkPng), "Failed to create symlink to .cache");

    for (const auto &[label, url] : std::vector<std::pair<std::string, QString>>{
             {"tiny icon", tinyPng},
             {"corrupt png", corruptPng},
             {"smb url", QStringLiteral("smb://server/share/image.png")},
             {"symlink into .cache", symlinkPng},
         }) {
        KFileMetaData::SimpleExtractionResult res(
            url, QStringLiteral("image/png"), KFileMetaData::ExtractionResult::ExtractPlainText);
        imgExtractor->extract(&res);
        require(res.text().isEmpty(), "Expected skip for: " + label);
    }
    std::cout << "[2] Safety filters (tiny, corrupt, smb://, .cache symlink) passed\n";

    // [2b] Unified kde-local-airc config + power policy check (offline CI-safe: must never hang/crash without D-Bus).
    {
        const QString localAiRc = cfgDir + QStringLiteral("/kde-local-airc");
        QSettings localAi(localAiRc, QSettings::IniFormat);
        localAi.setValue(QStringLiteral("Inference/PreferredDevice"), QStringLiteral("CPU"));
        localAi.setValue(QStringLiteral("Inference/PreferredBackend"), QStringLiteral("auto"));
        localAi.setValue(QStringLiteral("Power/PauseOnBattery"), true);
        localAi.setValue(QStringLiteral("Power/PauseOnPowerSaver"), true);
        localAi.sync();

        qunsetenv("KDE_OCR_PAUSE_ON_BATTERY");
        qunsetenv("KDE_OCR_PAUSE_ON_POWER_SAVER");
        KFileMetaData::SimpleExtractionResult powerProbe(
            tinyPng, QStringLiteral("image/png"), KFileMetaData::ExtractionResult::ExtractPlainText);
        imgExtractor->extract(&powerProbe);
        require(powerProbe.text().isEmpty(), "Tiny icon under kde-local-airc power check must remain skipped");

        // Restore deterministic test override so integration tests still run even if laptop is on battery.
        qputenv("KDE_OCR_PAUSE_ON_BATTERY", "0");
        qputenv("KDE_OCR_PAUSE_ON_POWER_SAVER", "0");
        QFile::remove(localAiRc);
        std::cout << "[2b] Unified kde-local-airc & non-blocking power policy probe passed\n";
    }

    // Gate model-dependent integration tests cleanly so `ctest` passes on clean machines / distro CI.
    const auto detModel = KdeInference::Engine::resolveModel("ocr-det", "ocr/PP-OCRv6_det_small.onnx");
    const auto backends = KdeInference::Engine::listBackends();
    auto hasBackend = [&](const std::string &id) {
        for (const auto &b : backends) {
            if (b.id == id) return true;
        }
        return false;
    };
    if (detModel.empty() || backends.empty()) {
        std::cout << "[SKIP] OCR models or kde-inference backends not installed — skipping integration checks 3..6.\n";
        std::cout << "ALL KFILEMETADATA AI OCR UNIT TESTS PASSED!\n";
        QMetaObject::invokeMethod(&app, &QCoreApplication::quit, Qt::QueuedConnection);
        return app.exec();
    }

    // 3. True multi-script OCR on a single image with Latin diacritics + Cyrillic + CJK simultaneously!
    //    Strictly require EVERY installed script (&&, never ||) so a broken language pack cannot hide behind another.
    auto hasPack = [](const std::string &packId, const std::string &fallbackRec) {
        std::error_code ec;
        const auto p = KdeInference::Engine::resolveModel("ocr-rec-" + packId, fallbackRec);
        if (!p.empty() && std::filesystem::exists(p, ec) && !ec) return true;
        const auto subDir = KdeInference::Engine::sharedModelsRoot() / "ocr" / "rec" / packId;
        return std::filesystem::is_directory(subDir, ec) && !ec;
    };
    const bool hasLatinPack = hasPack("latin", "ocr/latin_PP-OCRv5_mobile_rec.onnx");
    const bool hasEslavPack = hasPack("eslav", "ocr/eslav_PP-OCRv5_mobile_rec.onnx");
    const bool hasCjkPack = hasPack("cjk", "ocr/PP-OCRv6_rec_small.onnx");

    qputenv("KDE_OCR_LANGUAGES", "all");
    qputenv("KDE_OCR_BACKEND", hasBackend("openvino") ? "openvino" : "auto");
    qputenv("KDE_OCR_DEVICE", "auto");
    {
        KFileMetaData::SimpleExtractionResult res(
            QStringLiteral("file://") + multiPng, QStringLiteral("image/png"),
            KFileMetaData::ExtractionResult::ExtractPlainText);
        imgExtractor->extract(&res);
        const QString text = res.text();
        std::cout << "[3] Multi-script single-image (Languages=all):\n" << text.toStdString() << "\n";
        require(!text.trimmed().isEmpty(), "Expected non-empty OCR output");
        require(text.contains(QStringLiteral("Dolphin"), Qt::CaseInsensitive)
                && text.contains(QStringLiteral("2026")),
                "Missing ASCII tokens (Dolphin / 2026) in multi-script OCR");
        if (hasLatinPack) {
            require(text.contains(QStringLiteral("München"), Qt::CaseInsensitive)
                    && text.contains(QStringLiteral("Prüfbericht"), Qt::CaseInsensitive),
                    "Missing Latin diacritics (München && Prüfbericht) in multi-script OCR");
        }
        if (hasEslavPack) {
            require(text.contains(QStringLiteral("Договор"), Qt::CaseInsensitive)
                    && text.contains(QStringLiteral("4829")),
                    "Missing Cyrillic line (Договор && 4829) in multi-script OCR");
        }
        if (hasCjkPack) {
            require(text.contains(QStringLiteral("東京"))
                    && text.contains(QStringLiteral("検索")),
                    "Missing CJK tokens (東京 && 検索) in multi-script OCR");
        }
        require(hasLatinPack || hasEslavPack || hasCjkPack, "No OCR script pack was verified in multi-script test");
    }

    // 4. Transparent PNG (black text on alpha=0 background) must composite onto white cleanly.
    qputenv("KDE_OCR_LANGUAGES", "latin");
    const QString alphaPng = tmpDir.filePath(QStringLiteral("transparent_text.png"));
    renderTextCard({
        QStringLiteral("Résumé café été français"),
        QStringLiteral("España mañana comunicación"),
    }, 900, 260, 28, /*transparentBg=*/true).save(alphaPng);
    {
        KFileMetaData::SimpleExtractionResult res(
            alphaPng, QStringLiteral("image/png"), KFileMetaData::ExtractionResult::ExtractPlainText);
        imgExtractor->extract(&res);
        const QString text = res.text();
        std::cout << "[4] Transparent PNG (Latin diacritics):\n" << text.toStdString() << "\n";
        require(text.contains(QStringLiteral("café"), Qt::CaseInsensitive)
                && text.contains(QStringLiteral("français"), Qt::CaseInsensitive)
                && text.contains(QStringLiteral("España"), Qt::CaseInsensitive)
                && text.contains(QStringLiteral("comunicación"), Qt::CaseInsensitive),
                "Missing expected Latin diacritics from transparent PNG");
    }

    // 5. Cross-vendor ONNX Runtime backend on the exact same plugin binary (when installed).
    if (hasBackend("onnxruntime")) {
        qputenv("KDE_OCR_LANGUAGES", "eslav");
        qputenv("KDE_OCR_BACKEND", "onnxruntime");
        qputenv("KDE_OCR_DEVICE", "cpu");
        {
            KFileMetaData::SimpleExtractionResult res(
                multiPng, QStringLiteral("image/png"), KFileMetaData::ExtractionResult::ExtractPlainText);
            imgExtractor->extract(&res);
            const QString text = res.text();
            std::cout << "[5] Cross-vendor ONNX Runtime (CPU):\n" << text.toStdString() << "\n";
            require(text.contains(QStringLiteral("Договор"), Qt::CaseInsensitive)
                    && text.contains(QStringLiteral("4829")),
                    "Missing text on ONNX Runtime backend");
        }
    } else {
        std::cout << "[5] SKIP: onnxruntime backend not installed\n";
    }

    // 6. PDF tests: pure native text PDF skipped; mixed PDF (native page 1 + scanned page 2) OCRs page 2 cleanly.
    qputenv("KDE_OCR_BACKEND", "auto");
    qputenv("KDE_OCR_DEVICE", "auto");
    qputenv("KDE_OCR_LANGUAGES", "eslav,latin");
    qputenv("KDE_OCR_MAX_PDF_PAGES", "999999999999999999"); // overflow guard check

    const QString textPdf = tmpDir.filePath(QStringLiteral("native_text.pdf"));
    {
        QPdfWriter writer(textPdf);
        writer.setPageSize(QPageSize(QPageSize::A4));
        QPainter p(&writer);
        p.setFont(QFont(QStringLiteral("Noto Sans"), 18));
        p.drawText(100, 200, QStringLiteral("This PDF already has a real searchable text layer 1234567890."));
        p.end();
    }
    {
        KFileMetaData::SimpleExtractionResult res(
            textPdf, QStringLiteral("application/pdf"), KFileMetaData::ExtractionResult::ExtractPlainText);
        pdfExtractor->extract(&res);
        std::cout << "[6a] Native text PDF skipped: text len=" << res.text().size() << "\n";
        require(res.text().isEmpty(), "Native text PDF must be skipped to avoid duplicating Poppler");
    }

    const QString mixedPdf = tmpDir.filePath(QStringLiteral("mixed_cover_plus_scan.pdf"));
    {
        QPdfWriter writer(mixedPdf);
        writer.setPageSize(QPageSize(QPageSize::A4));
        writer.setResolution(150);
        QPainter p(&writer);
        // Page 1: real text cover sheet
        p.setFont(QFont(QStringLiteral("Noto Sans"), 18));
        p.drawText(80, 140, QStringLiteral("Cover Page: Official Document Summary 2026"));
        // Page 2: pure raster scan image fitting cleanly inside A4 @ 150 DPI (1240 x 1754 px)
        writer.newPage();
        QImage scanImg = renderTextCard({
            QStringLiteral("СКАН ПРИКАЗА № 7710"),
            QStringLiteral("Индексация сканов в Dolphin"),
        }, 1000, 320, 32);
        p.drawImage(QRect(80, 120, 1000, 320), scanImg);
        p.end();
    }
    {
        KFileMetaData::SimpleExtractionResult res(
            mixedPdf, QStringLiteral("application/pdf"), KFileMetaData::ExtractionResult::ExtractPlainText);
        pdfExtractor->extract(&res);
        const QString text = res.text();
        std::cout << "[6b] Mixed PDF (native p1 + scanned p2) extracted:\n" << text.toStdString() << "\n";
        require(text.contains(QStringLiteral("7710")), "Missing 7710 in mixed PDF scan page");
        require(text.contains(QStringLiteral("Индексация"), Qt::CaseInsensitive)
                && text.contains(QStringLiteral("Dolphin"), Qt::CaseInsensitive),
                "Missing full Cyrillic+English line in mixed PDF scan page");
        require(!text.contains(QStringLiteral("Cover Page")), "Native text page 1 should not be re-OCR'd");
    }

    std::cout << "ALL KFILEMETADATA AI OCR TESTS PASSED!\n";
    // Fire aboutToQuit explicitly before exiting main so static teardown is verified clean.
    QMetaObject::invokeMethod(&app, &QCoreApplication::quit, Qt::QueuedConnection);
    return app.exec();
}
