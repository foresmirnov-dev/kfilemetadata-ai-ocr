/*
    SPDX-FileCopyrightText: 2026 kfilemetadata-ai-ocr contributors
    SPDX-License-Identifier: LGPL-2.1-or-later
*/

#pragma once

#include "ocr_pipeline.h"

#include <KFileMetaData/ExtractorPlugin>
#include <QDateTime>
#include <QTimer>

#include <chrono>
#include <mutex>

namespace KFileMetaDataAiOcr
{

class AiOcrExtractor : public KFileMetaData::ExtractorPlugin
{
    Q_OBJECT
    Q_PLUGIN_METADATA(IID kfilemetadata_extractor_iid FILE "aiocrextractor.json")
    Q_INTERFACES(KFileMetaData::ExtractorPlugin)

public:
    explicit AiOcrExtractor(QObject *parent = nullptr);
    ~AiOcrExtractor() override;

    QStringList mimetypes() const override;
    void extract(KFileMetaData::ExtractionResult *result) override;

private:
    OcrConfig loadConfig();
    bool isPowerPaused(const OcrConfig &cfg);
    static bool shouldSkipPath(const QString &path);
    void scheduleIdleUnload(int idleSeconds);
    void releasePipelineSafely();
    void extractImage(const QString &filePath, const OcrConfig &cfg, KFileMetaData::ExtractionResult *result);
    void extractPdfScan(const QString &filePath, const OcrConfig &cfg, KFileMetaData::ExtractionResult *result);

    std::mutex m_configMutex;
    QString m_cachedConfigPath;
    QDateTime m_cachedConfigMtime;
    QString m_cachedLocalAiPath;
    QDateTime m_cachedLocalAiMtime;
    OcrConfig m_cachedFileConfig;
    bool m_hasCachedFileConfig = false;

    std::mutex m_powerMutex;
    std::chrono::steady_clock::time_point m_lastPowerCheck{};
    bool m_hasPowerCheck = false;
    bool m_cachedOnBattery = false;
    bool m_cachedPowerSaver = false;

    std::mutex m_pipelineMutex;
    OcrPipeline m_pipeline;
    QTimer *m_idleTimer = nullptr;
};

} // namespace KFileMetaDataAiOcr
