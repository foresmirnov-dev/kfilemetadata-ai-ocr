/*
    SPDX-FileCopyrightText: 2026 kfilemetadata-ai-ocr contributors
    SPDX-License-Identifier: LGPL-2.1-or-later
*/

#pragma once

#include <kde_inference/engine.h>
#include <QImage>
#include <QString>
#include <QStringList>

#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace KFileMetaDataAiOcr
{

struct OcrConfig {
    bool enabled = true;
    std::string backendPreference = "auto";
    KdeInference::DeviceKind devicePreference = KdeInference::DeviceKind::Auto;
    /// "auto" (from KDE/system uiLanguages), "all" (every installed pack), or comma-separated pack/locale list.
    std::string languages = "auto";
    bool enablePdfScans = true;
    int maxPdfPages = 50;
    int maxFileSizeMb = 64;
    int minImageSidePx = 96;
    qint64 maxImagePixels = 40'000'000;
    int idleUnloadSeconds = 45;
    bool pauseOnBattery = true;
    bool pauseOnPowerSaver = true;
};

struct LanguagePackInfo {
    std::string id;
    std::filesystem::path recModelPath;
    std::filesystem::path dictPath;
};

class OcrPipeline
{
public:
    OcrPipeline();
    ~OcrPipeline();

    OcrPipeline(const OcrPipeline &) = delete;
    OcrPipeline &operator=(const OcrPipeline &) = delete;

    /// Dynamically discover all OCR recognition packs installed under <sharedModelsRoot>/ocr/rec/<pack>/.
    static std::vector<LanguagePackInfo> discoverInstalledPacks();

    /// Resolve an ordered list of installed pack IDs from config ("auto", "all", or comma-separated list).
    static std::vector<std::string> resolveLanguagePacks(const std::string &requestedSpec,
                                                         const std::vector<LanguagePackInfo> &installed);

    /// Lazily ensure detector & recognizer pack(s) are loaded; never throws.
    bool ensureLoaded(const OcrConfig &cfg, std::string *errorOut = nullptr) noexcept;

    /// Run OCR on a QImage (handling alpha compositing and multi-script fallback); never throws.
    QStringList recognizeImage(const QImage &image, std::string *errorOut = nullptr) noexcept;

    /// Explicitly unload compiled inference sessions to free accelerator/RAM resources.
    void releaseSessions() noexcept;

    std::string activeDevice() const { return m_activeDevice; }
    std::vector<std::string> loadedPacks() const { return m_loadedPacks; }

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
    std::string m_activeDevice;
    std::vector<std::string> m_loadedPacks;
    std::string m_loadedBackend;
    KdeInference::DeviceKind m_loadedDevice = KdeInference::DeviceKind::Auto;
};

} // namespace KFileMetaDataAiOcr
