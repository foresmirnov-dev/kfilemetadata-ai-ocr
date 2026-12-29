/*
    SPDX-FileCopyrightText: 2026 kfilemetadata-ai-ocr contributors
    SPDX-License-Identifier: LGPL-2.1-or-later
*/

#include "ocr_pipeline.h"

#include <QFileInfo>
#include <QLocale>
#include <QPainter>
#include <QSettings>
#include <QStandardPaths>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <fstream>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <tuple>
#include <vector>

namespace fs = std::filesystem;
using namespace KdeInference;

namespace KFileMetaDataAiOcr
{

namespace
{
constexpr std::array<std::pair<int, int>, 2> kDetShapes = {{{1088, 1920}, {1920, 1088}}};
constexpr int kRecHeight = 48;
constexpr std::array<int, 3> kRecWidths = {320, 640, 1280};
constexpr float kMaxUpscale = 4.0f;
constexpr float kDetThresh = 0.3f;
constexpr float kBoxThresh = 0.5f;
constexpr float kUnclip = 1.6f;
constexpr float kMinRecScore = 0.45f;
/// When multiple script packs are enabled, lines scoring below this threshold are re-evaluated
/// against secondary packs and the highest-confidence decode wins.
constexpr float kMultiPackRetryThresh = 0.90f;
constexpr std::size_t kMaxLinesPerImage = 350;

std::string toLowerAscii(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

std::string trimAscii(std::string s)
{
    std::size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    std::size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

std::vector<std::string> loadDict(const fs::path &dictPath)
{
    std::ifstream in(dictPath);
    if (!in.is_open()) {
        throw std::runtime_error("Failed to open OCR dictionary: " + dictPath.string());
    }
    std::vector<std::string> chars;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        chars.push_back(line);
    }
    if (chars.empty()) {
        throw std::runtime_error("OCR dictionary is empty: " + dictPath.string());
    }
    return chars;
}

std::pair<std::string, float> ctcDecode(const float *probs,
                                        std::size_t steps,
                                        std::size_t classes,
                                        const std::vector<std::string> &chars)
{
    std::string text;
    float sum = 0.0f;
    std::size_t count = 0;
    std::size_t last = 0;
    for (std::size_t t = 0; t < steps; ++t) {
        const float *row = probs + t * classes;
        std::size_t best = 0;
        float bestVal = -std::numeric_limits<float>::infinity();
        for (std::size_t c = 0; c < classes; ++c) {
            if (row[c] > bestVal) {
                bestVal = row[c];
                best = c;
            }
        }
        if (best != 0 && best != last) {
            if (best - 1 < chars.size()) {
                text += chars[best - 1];
            } else {
                text.push_back(' ');
            }
            sum += bestVal;
            ++count;
        }
        last = best;
    }
    return {text, count > 0 ? (sum / static_cast<float>(count)) : 0.0f};
}

cv::Mat qimageToBgr(const QImage &src)
{
    if (src.isNull()) {
        return {};
    }

    QImage opaque;
    if (src.hasAlphaChannel()) {
        // Composite onto white so dark text on transparent PNG/WebP remains legible.
        opaque = QImage(src.size(), QImage::Format_RGB888);
        opaque.fill(Qt::white);
        QPainter painter(&opaque);
        painter.setCompositionMode(QPainter::CompositionMode_SourceOver);
        painter.drawImage(0, 0, src);
        painter.end();
    } else if (src.format() == QImage::Format_RGB888) {
        opaque = src;
    } else {
        opaque = src.convertToFormat(QImage::Format_RGB888);
    }

    if (opaque.isNull()) {
        return {};
    }

    cv::Mat rgbMat(opaque.height(), opaque.width(), CV_8UC3,
                   const_cast<uchar *>(opaque.constBits()),
                   static_cast<std::size_t>(opaque.bytesPerLine()));
    cv::Mat bgr;
    cv::cvtColor(rgbMat, bgr, cv::COLOR_RGB2BGR);
    return bgr;
}

/// Map an ISO-639 language/locale token (e.g. "de_DE", "ru", "zh-Hans", "ar", "el", "hi")
/// to preferred OCR script pack names in priority order (matches any dynamically installed pack).
std::vector<std::string> candidatePacksForLocaleToken(const std::string &rawToken)
{
    std::string tok = toLowerAscii(trimAscii(rawToken));
    if (tok.empty()) return {};

    // Extract primary language subtag before '-' or '_'
    std::string base = tok;
    const auto sep = base.find_first_of("-_.");
    if (sep != std::string::npos) {
        base = base.substr(0, sep);
    }

    // Direct exact match always has highest priority (e.g. user passed "arabic", "greek", "eslav", "latin", "cjk").
    std::vector<std::string> out = {tok};
    if (base != tok) out.push_back(base);

    if (base == "ru" || base == "uk" || base == "be") {
        out.push_back("eslav");
        out.push_back("cyrillic");
    } else if (base == "bg" || base == "sr" || base == "mk" || base == "kk" || base == "ky"
               || base == "mn" || base == "tg" || base == "tt" || base == "uz") {
        out.push_back("cyrillic");
        out.push_back("eslav");
    } else if (base == "zh" || base == "ja") {
        out.push_back("cjk");
    } else if (base == "ko") {
        out.push_back("korean");
        out.push_back("cjk");
    } else if (base == "ar" || base == "fa" || base == "ur") {
        out.push_back("arabic");
    } else if (base == "hi" || base == "mr" || base == "ne" || base == "sa") {
        out.push_back("devanagari");
    } else if (base == "el") {
        out.push_back("el");
        out.push_back("greek");
    } else if (base == "th") {
        out.push_back("th");
        out.push_back("thai");
    } else if (base == "ta") {
        out.push_back("ta");
        out.push_back("tamil");
    } else if (base == "te") {
        out.push_back("te");
        out.push_back("telugu");
    } else {
        out.push_back("latin");
    }

    return out;
}

fs::path findFirstByExt(const fs::path &dir, const std::string &ext, const std::string &nameHint = {})
{
    std::error_code ec;
    fs::path fallback;
    for (const auto &entry : fs::directory_iterator(dir, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        const fs::path p = entry.path();
        if (toLowerAscii(p.extension().string()) != ext) continue;
        const std::string fname = toLowerAscii(p.filename().string());
        if (!nameHint.empty() && fname.find(nameHint) != std::string::npos) {
            return p;
        }
        if (fallback.empty()) {
            fallback = p;
        }
    }
    return fallback;
}
} // namespace

struct RecognizerPack {
    std::string id;
    fs::path recPath;
    SessionOptions baseOptions;
    std::vector<std::string> chars;
    std::array<std::unique_ptr<Session>, 3> rec;
    std::array<Tensor, 3> recIn;

    Session &ensureRec(std::size_t idx)
    {
        if (!rec[idx]) {
            const int w = kRecWidths[idx];
            SessionOptions opts = baseOptions;
            opts.staticInputShapes[""] = {1, 3, kRecHeight, w};
            rec[idx] = Engine::loadModel(recPath, opts);
            recIn[idx] = Tensor::makeFloat32({1, 3, kRecHeight, w}, 0.0f);
        }
        return *rec[idx];
    }

    std::pair<QString, float> decodeCrop(const cv::Mat &resizedBgr, int targetW, std::size_t recIdx)
    {
        const int bucketW = kRecWidths[recIdx];
        Session &session = ensureRec(recIdx);

        Tensor &recInput = recIn[recIdx];
        float *rPtr = recInput.floatData();
        const std::size_t rPlane = static_cast<std::size_t>(kRecHeight) * static_cast<std::size_t>(bucketW);

        constexpr float inv = 1.0f / 127.5f;
        const int padW = bucketW - targetW;
        for (int y = 0; y < kRecHeight; ++y) {
            const auto *row = resizedBgr.ptr<cv::Vec3b>(y);
            const std::size_t dstRow = static_cast<std::size_t>(y) * static_cast<std::size_t>(bucketW);
            for (int x = 0; x < targetW; ++x) {
                const std::size_t idx = dstRow + static_cast<std::size_t>(x);
                rPtr[idx] = static_cast<float>(row[x][0]) * inv - 1.0f;
                rPtr[rPlane + idx] = static_cast<float>(row[x][1]) * inv - 1.0f;
                rPtr[2 * rPlane + idx] = static_cast<float>(row[x][2]) * inv - 1.0f;
            }
            if (padW > 0) {
                const std::size_t padOff = dstRow + static_cast<std::size_t>(targetW);
                std::fill_n(rPtr + padOff, padW, 0.0f);
                std::fill_n(rPtr + rPlane + padOff, padW, 0.0f);
                std::fill_n(rPtr + 2 * rPlane + padOff, padW, 0.0f);
            }
        }

        const Tensor outT = session.runSingle(recInput);
        if (outT.type != ElementType::Float32 || outT.shape.size() < 3) {
            return {};
        }
        const std::size_t steps = static_cast<std::size_t>(outT.shape[1]);
        const std::size_t classes = static_cast<std::size_t>(outT.shape[2]);
        if (steps == 0 || classes == 0 || outT.elementCount() < steps * classes) {
            return {};
        }

        auto [text, score] = ctcDecode(outT.floatData(), steps, classes, chars);
        QString qtext = QString::fromUtf8(text.c_str(), static_cast<qsizetype>(text.size())).trimmed();
        return {std::move(qtext), score};
    }
};

struct OcrPipeline::Impl {
    fs::path detPath;
    SessionOptions detBaseOptions;
    std::array<std::unique_ptr<Session>, 2> det;
    std::array<Tensor, 2> detIn;
    std::vector<std::unique_ptr<RecognizerPack>> packs;

    Session &ensureDet(std::size_t idx)
    {
        if (!det[idx]) {
            const auto [h, w] = kDetShapes[idx];
            SessionOptions opts = detBaseOptions;
            opts.staticInputShapes[""] = {1, 3, h, w};
            det[idx] = Engine::loadModel(detPath, opts);
            detIn[idx] = Tensor::makeFloat32({1, 3, h, w}, -1.0f);
        }
        return *det[idx];
    }
};

OcrPipeline::OcrPipeline() = default;
OcrPipeline::~OcrPipeline() = default;

void OcrPipeline::releaseSessions() noexcept
{
    try {
        m_impl.reset();
        m_loadedPacks.clear();
        m_loadedBackend.clear();
        m_activeDevice.clear();
    } catch (...) {
        // Never propagate exceptions during teardown.
    }
}

std::vector<LanguagePackInfo> OcrPipeline::discoverInstalledPacks()
{
    std::map<std::string, LanguagePackInfo> byId;
    std::error_code ec;
    const fs::path ocrRoot = Engine::sharedModelsRoot() / "ocr";

    // 1. Subdirectory layout: <sharedModelsRoot>/ocr/rec/<pack>/*.onnx + *dict*.txt
    const fs::path recRoot = ocrRoot / "rec";
    if (fs::is_directory(recRoot, ec)) {
        for (const auto &entry : fs::directory_iterator(recRoot, ec)) {
            if (!entry.is_directory(ec)) continue;
            const std::string packId = toLowerAscii(entry.path().filename().string());
            if (packId.empty() || packId[0] == '.') continue;

            const fs::path modelPath = findFirstByExt(entry.path(), ".onnx");
            const fs::path dictPath = findFirstByExt(entry.path(), ".txt", "dict");
            if (!modelPath.empty() && !dictPath.empty()) {
                byId[packId] = LanguagePackInfo{packId, modelPath, dictPath};
            }
        }
    }

    // 2. Flat directory layout: <sharedModelsRoot>/ocr/<pack>_*rec*.onnx + *<pack>*dict*.txt
    if (fs::is_directory(ocrRoot, ec)) {
        std::vector<fs::path> txtFiles;
        std::vector<fs::path> onnxFiles;
        for (const auto &entry : fs::directory_iterator(ocrRoot, ec)) {
            if (!entry.is_regular_file(ec)) continue;
            const std::string ext = toLowerAscii(entry.path().extension().string());
            if (ext == ".onnx") onnxFiles.push_back(entry.path());
            else if (ext == ".txt") txtFiles.push_back(entry.path());
        }
        for (const fs::path &modelPath : onnxFiles) {
            const std::string fname = toLowerAscii(modelPath.filename().string());
            if (fname.find("rec") == std::string::npos || fname.find("det") != std::string::npos) {
                continue;
            }
            const auto us = fname.find('_');
            if (us == std::string::npos || us == 0) continue;
            const std::string prefix = fname.substr(0, us);
            if (prefix == "pp-ocrv5" || prefix == "pp-ocrv6" || prefix == "ppocr") {
                continue; // handled as cjk via broker/standard fallback below
            }
            if (byId.count(prefix)) continue;

            fs::path matchedDict;
            for (const fs::path &t : txtFiles) {
                const std::string tf = toLowerAscii(t.filename().string());
                if (tf.find("dict") != std::string::npos && tf.find(prefix) != std::string::npos) {
                    matchedDict = t;
                    break;
                }
            }
            if (!matchedDict.empty()) {
                byId[prefix] = LanguagePackInfo{prefix, modelPath, matchedDict};
            }
        }
    }

    // 3. Broker-registered OCR packs (covers cjk / eslav / latin and any future broker packs).
    static const std::array<std::tuple<const char *, const char *, const char *>, 11> kKnownIds = {{
        {"eslav", "ocr/eslav_PP-OCRv5_mobile_rec.onnx", "ocr/ppocrv5_eslav_dict.txt"},
        {"latin", "ocr/latin_PP-OCRv5_mobile_rec.onnx", "ocr/ppocrv5_latin_dict.txt"},
        {"cjk", "ocr/PP-OCRv6_rec_small.onnx", "ocr/ppocrv6_dict.txt"},
        {"cyrillic", "", ""},
        {"arabic", "", ""},
        {"devanagari", "", ""},
        {"korean", "", ""},
        {"el", "", ""},
        {"th", "", ""},
        {"ta", "", ""},
        {"te", "", ""},
    }};
    for (const auto &[packId, recFb, dictFb] : kKnownIds) {
        if (byId.count(packId)) continue;
        const fs::path recPath = Engine::resolveModel(std::string("ocr-rec-") + packId, recFb);
        const fs::path dictPath = Engine::resolveModel(std::string("ocr-dict-") + packId, dictFb);
        if (!recPath.empty() && !dictPath.empty() && fs::exists(recPath, ec) && fs::exists(dictPath, ec)) {
            byId[packId] = LanguagePackInfo{packId, recPath, dictPath};
        }
    }

    std::vector<LanguagePackInfo> packs;
    packs.reserve(byId.size());
    for (auto &[id, info] : byId) {
        packs.push_back(std::move(info));
    }
    return packs;
}

std::vector<std::string> OcrPipeline::resolveLanguagePacks(const std::string &requestedSpec,
                                                           const std::vector<LanguagePackInfo> &installed)
{
    if (installed.empty()) {
        return {};
    }

    std::set<std::string> available;
    for (const auto &p : installed) {
        available.insert(p.id);
    }

    std::vector<std::string> selected;
    auto addIfAvailable = [&](const std::string &id) {
        if (available.count(id) && std::find(selected.begin(), selected.end(), id) == selected.end()) {
            selected.push_back(id);
            return true;
        }
        return false;
    };

    const std::string norm = toLowerAscii(trimAscii(requestedSpec));
    if (norm == "all" || norm == "*") {
        // Put user's system UI languages first, then every remaining installed pack.
        for (const QString &ql : QLocale::system().uiLanguages()) {
            for (const std::string &cand : candidatePacksForLocaleToken(ql.toStdString())) {
                if (addIfAvailable(cand)) break;
            }
        }
        for (const auto &p : installed) {
            addIfAvailable(p.id);
        }
        return selected;
    }

    if (norm.empty() || norm == "auto") {
        // 1. Respect the user's full ordered KDE/system UI language list (e.g. de_DE, ru_RU, en_US).
        const QStringList uiLangs = QLocale::system().uiLanguages();
        for (const QString &ql : uiLangs) {
            for (const std::string &cand : candidatePacksForLocaleToken(ql.toStdString())) {
                if (addIfAvailable(cand)) {
                    break;
                }
            }
        }
        // 2. Also include configured KDE keyboard layouts (~/.config/kxkbrc Layout/LayoutList, e.g. "us,ru")
        //    so users with an English UI and Cyrillic/Greek/Arabic/CJK keyboard get OCR for their documents automatically!
        const QString kxkbPath = QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation)
            + QStringLiteral("/kxkbrc");
        if (QFileInfo::exists(kxkbPath)) {
            QSettings kxkb(kxkbPath, QSettings::IniFormat);
            const QVariant layoutVar = kxkb.value(QStringLiteral("Layout/LayoutList"));
            const QStringList layouts = (layoutVar.typeId() == QMetaType::QStringList)
                ? layoutVar.toStringList()
                : layoutVar.toString().split(QLatin1Char(','), Qt::SkipEmptyParts);
            for (const QString &lay : layouts) {
                const QString code = lay.section(QLatin1Char('('), 0, 0).trimmed().toLower();
                if (code.isEmpty()) continue;
                for (const std::string &cand : candidatePacksForLocaleToken(code.toStdString())) {
                    if (addIfAvailable(cand)) {
                        break;
                    }
                }
            }
        }
        // Fallback: if nothing matched, prefer latin -> eslav -> first installed pack.
        if (selected.empty()) {
            if (!addIfAvailable("latin") && !addIfAvailable("eslav")) {
                selected.push_back(installed.front().id);
            }
        }
        return selected;
    }

    // Parse comma/semicolon/plus-separated list of pack names or ISO locale codes.
    std::size_t pos = 0;
    while (pos < norm.size()) {
        const std::size_t next = norm.find_first_of(",;+ ", pos);
        const std::string token = trimAscii(norm.substr(pos, next == std::string::npos ? std::string::npos : next - pos));
        pos = (next == std::string::npos) ? norm.size() : next + 1;
        if (token.empty()) continue;

        if (token == "all" || token == "*") {
            for (const auto &p : installed) addIfAvailable(p.id);
            continue;
        }
        for (const std::string &cand : candidatePacksForLocaleToken(token)) {
            if (addIfAvailable(cand)) {
                break;
            }
        }
    }

    if (selected.empty()) {
        if (!addIfAvailable("latin") && !addIfAvailable("eslav")) {
            selected.push_back(installed.front().id);
        }
    }
    return selected;
}

bool OcrPipeline::ensureLoaded(const OcrConfig &cfg, std::string *errorOut) noexcept
{
    try {
        const auto installed = discoverInstalledPacks();
        const auto targetPacks = resolveLanguagePacks(cfg.languages, installed);
        if (targetPacks.empty()) {
            if (errorOut) {
                *errorOut = "No OCR language packs installed in " + (Engine::sharedModelsRoot() / "ocr" / "rec").string();
            }
            return false;
        }

        if (m_impl && m_loadedPacks == targetPacks && m_loadedBackend == cfg.backendPreference
            && m_loadedDevice == cfg.devicePreference) {
            return true;
        }

        const fs::path detPath = Engine::resolveModel("ocr-det", "ocr/PP-OCRv6_det_small.onnx");
        if (!fs::exists(detPath)) {
            if (errorOut) {
                *errorOut = "OCR detector model not installed: " + detPath.string();
            }
            return false;
        }

        std::map<std::string, LanguagePackInfo> byId;
        for (const auto &p : installed) {
            byId[p.id] = p;
        }

        SessionOptions baseOpts;
        baseOpts.backendPreference = cfg.backendPreference;
        baseOpts.devicePreference = cfg.devicePreference;
        baseOpts.cacheDir = Engine::defaultCacheDir();

        auto impl = std::make_unique<Impl>();
        impl->detPath = detPath;
        impl->detBaseOptions = baseOpts;
        if (!baseOpts.cacheDir.empty()) {
            impl->detBaseOptions.cacheDir = baseOpts.cacheDir / "ocr" / "det";
        }

        for (const std::string &packId : targetPacks) {
            auto it = byId.find(packId);
            if (it == byId.end()) continue;

            // Allow broker resolution to override local path when registered.
            fs::path recPath = Engine::resolveModel("ocr-rec-" + packId, "");
            if (recPath.empty() || !fs::exists(recPath)) {
                recPath = it->second.recModelPath;
            }
            fs::path dictPath = Engine::resolveModel("ocr-dict-" + packId, "");
            if (dictPath.empty() || !fs::exists(dictPath)) {
                dictPath = it->second.dictPath;
            }
            if (!fs::exists(recPath) || !fs::exists(dictPath)) {
                continue;
            }

            auto pack = std::make_unique<RecognizerPack>();
            pack->id = packId;
            pack->recPath = recPath;
            pack->baseOptions = baseOpts;
            if (!baseOpts.cacheDir.empty()) {
                pack->baseOptions.cacheDir = baseOpts.cacheDir / "ocr" / packId;
            }
            pack->chars = loadDict(dictPath);
            impl->packs.push_back(std::move(pack));
        }

        if (impl->packs.empty()) {
            if (errorOut) {
                *errorOut = "No usable OCR recognizer packs could be loaded";
            }
            return false;
        }

        // Validate backend & device eagerly on primary pack's smallest bucket.
        Session &r0 = impl->packs.front()->ensureRec(0);
        m_activeDevice = r0.activeDeviceLabel();
        m_loadedPacks = targetPacks;
        m_loadedBackend = cfg.backendPreference;
        m_loadedDevice = cfg.devicePreference;
        m_impl = std::move(impl);
        return true;
    } catch (const std::exception &ex) {
        if (errorOut) {
            *errorOut = ex.what();
        }
        return false;
    } catch (...) {
        if (errorOut) {
            *errorOut = "Unknown error while loading OCR pipeline";
        }
        return false;
    }
}

QStringList OcrPipeline::recognizeImage(const QImage &image, std::string *errorOut) noexcept
{
    try {
        if (!m_impl || m_impl->packs.empty() || image.isNull()) {
            return {};
        }

        const cv::Mat bgrImage = qimageToBgr(image);
        if (bgrImage.empty()) {
            return {};
        }

        const std::size_t detIdx = (bgrImage.rows > bgrImage.cols) ? 1 : 0;
        const auto [detH, detW] = kDetShapes[detIdx];
        Session &det = m_impl->ensureDet(detIdx);

        const float scale = std::min({static_cast<float>(detH) / static_cast<float>(bgrImage.rows),
                                      static_cast<float>(detW) / static_cast<float>(bgrImage.cols),
                                      kMaxUpscale});
        const int nh = std::clamp(static_cast<int>(std::lround(static_cast<float>(bgrImage.rows) * scale)), 1, detH);
        const int nw = std::clamp(static_cast<int>(std::lround(static_cast<float>(bgrImage.cols) * scale)), 1, detW);

        cv::Mat scaled;
        if (nw == bgrImage.cols && nh == bgrImage.rows) {
            scaled = bgrImage;
        } else {
            cv::resize(bgrImage, scaled, cv::Size(nw, nh), 0, 0, cv::INTER_LINEAR);
        }

        Tensor &detInput = m_impl->detIn[detIdx];
        float *inPtr = detInput.floatData();
        const std::size_t plane = static_cast<std::size_t>(detH) * static_cast<std::size_t>(detW);
        std::fill_n(inPtr, 3 * plane, -1.0f);

        constexpr float inv = 1.0f / 127.5f;
        for (int y = 0; y < nh; ++y) {
            const auto *row = scaled.ptr<cv::Vec3b>(y);
            const std::size_t dstRow = static_cast<std::size_t>(y) * static_cast<std::size_t>(detW);
            for (int x = 0; x < nw; ++x) {
                const std::size_t idx = dstRow + static_cast<std::size_t>(x);
                inPtr[idx] = static_cast<float>(row[x][0]) * inv - 1.0f;
                inPtr[plane + idx] = static_cast<float>(row[x][1]) * inv - 1.0f;
                inPtr[2 * plane + idx] = static_cast<float>(row[x][2]) * inv - 1.0f;
            }
        }

        const Tensor detOut = det.runSingle(detInput);
        if (detOut.type != ElementType::Float32 || detOut.elementCount() < plane) {
            return {};
        }

        const cv::Mat probFull(detH, detW, CV_32FC1, const_cast<float *>(detOut.floatData()));
        const cv::Mat probActive = probFull(cv::Rect(0, 0, nw, nh));

        cv::Mat binMask;
        cv::compare(probActive, kDetThresh, binMask, cv::CMP_GT);
        cv::Mat kernel = cv::getStructuringElement(cv::MORPH_RECT, cv::Size(3, 3));
        cv::dilate(binMask, binMask, kernel);

        std::vector<std::vector<cv::Point>> contours;
        cv::findContours(binMask, contours, cv::RETR_EXTERNAL, cv::CHAIN_APPROX_SIMPLE);

        std::vector<cv::Rect> boxes;
        boxes.reserve(contours.size());
        for (const auto &cnt : contours) {
            if (cnt.size() < 3) continue;
            int minX = cnt[0].x, maxX = cnt[0].x, minY = cnt[0].y, maxY = cnt[0].y;
            double area2 = 0.0;
            double perim = 0.0;
            for (std::size_t i = 0; i < cnt.size(); ++i) {
                const cv::Point &p0 = cnt[i];
                const cv::Point &p1 = cnt[(i + 1) % cnt.size()];
                minX = std::min(minX, p0.x);
                maxX = std::max(maxX, p0.x);
                minY = std::min(minY, p0.y);
                maxY = std::max(maxY, p0.y);
                area2 += static_cast<double>(p0.x) * p1.y - static_cast<double>(p1.x) * p0.y;
                perim += std::hypot(static_cast<double>(p1.x - p0.x), static_cast<double>(p1.y - p0.y));
            }
            const cv::Rect br(minX, minY, maxX - minX + 1, maxY - minY + 1);
            if (br.width < 3 || br.height < 3) continue;

            cv::Mat patchMask = cv::Mat::zeros(br.size(), CV_8UC1);
            std::vector<cv::Point> shifted;
            shifted.reserve(cnt.size());
            for (const auto &pt : cnt) shifted.emplace_back(pt.x - br.x, pt.y - br.y);
            cv::fillPoly(patchMask, std::vector<std::vector<cv::Point>>{shifted}, cv::Scalar(255));
            const double meanScore = cv::mean(probActive(br), patchMask)[0];
            if (meanScore < kBoxThresh) continue;

            const double area = std::max(1.0, std::abs(area2) * 0.5);
            perim = std::max(1.0, perim);
            const double dist = area * kUnclip / perim;

            const double x0 = (static_cast<double>(br.x) - dist * 1.1) / scale;
            const double y0 = (static_cast<double>(br.y) - dist * 0.9) / scale;
            const double x1 = (static_cast<double>(br.x + br.width) + dist * 1.1) / scale;
            const double y1 = (static_cast<double>(br.y + br.height) + dist * 0.9) / scale;

            const int ix0 = std::clamp(static_cast<int>(std::floor(x0)), 0, bgrImage.cols - 1);
            const int iy0 = std::clamp(static_cast<int>(std::floor(y0)), 0, bgrImage.rows - 1);
            const int ix1 = std::clamp(static_cast<int>(std::ceil(x1)), ix0 + 1, bgrImage.cols);
            const int iy1 = std::clamp(static_cast<int>(std::ceil(y1)), iy0 + 1, bgrImage.rows);
            if (ix1 - ix0 < 4 || iy1 - iy0 < 4) continue;

            boxes.emplace_back(ix0, iy0, ix1 - ix0, iy1 - iy0);
        }

        // Strict weak ordering by vertical center, then group into reading rows sorted by X.
        std::sort(boxes.begin(), boxes.end(), [](const cv::Rect &a, const cv::Rect &b) {
            const int ay = a.y + a.height / 2;
            const int by = b.y + b.height / 2;
            if (ay != by) return ay < by;
            return a.x < b.x;
        });
        std::vector<cv::Rect> ordered;
        ordered.reserve(boxes.size());
        std::size_t rowStart = 0;
        while (rowStart < boxes.size()) {
            const int anchorY = boxes[rowStart].y + boxes[rowStart].height / 2;
            const int rowTol = std::max(8, boxes[rowStart].height / 2);
            std::size_t rowEnd = rowStart + 1;
            while (rowEnd < boxes.size()) {
                const int cy = boxes[rowEnd].y + boxes[rowEnd].height / 2;
                if (std::abs(cy - anchorY) > rowTol) break;
                ++rowEnd;
            }
            std::sort(boxes.begin() + static_cast<std::ptrdiff_t>(rowStart),
                      boxes.begin() + static_cast<std::ptrdiff_t>(rowEnd),
                      [](const cv::Rect &a, const cv::Rect &b) { return a.x < b.x; });
            for (std::size_t i = rowStart; i < rowEnd; ++i) ordered.push_back(boxes[i]);
            rowStart = rowEnd;
        }
        boxes = std::move(ordered);
        m_activeDevice = det.activeDeviceLabel();

        QStringList lines;
        lines.reserve(static_cast<qsizetype>(std::min(boxes.size(), kMaxLinesPerImage)));
        cv::Mat resized;
        for (const auto &box : boxes) {
            if (static_cast<std::size_t>(lines.size()) >= kMaxLinesPerImage) break;
            const float aspect = static_cast<float>(box.width) / std::max(1.0f, static_cast<float>(box.height));
            const int fitW = std::max(1, static_cast<int>(std::lround(static_cast<float>(kRecHeight) * aspect)));
            std::size_t recIdx = kRecWidths.size() - 1;
            for (std::size_t i = 0; i < kRecWidths.size(); ++i) {
                if (kRecWidths[i] >= fitW) {
                    recIdx = i;
                    break;
                }
            }
            const int bucketW = kRecWidths[recIdx];
            const int targetW = std::min(fitW, bucketW);
            cv::resize(bgrImage(box), resized, cv::Size(targetW, kRecHeight), 0, 0, cv::INTER_LINEAR);

            QString bestText;
            float bestRank = -1.0f;
            float bestScore = -1.0f;
            // Estimate rough minimum visible character count from box aspect ratio so a script
            // that drops unknown glyphs and only outputs a few high-confidence digits won't win early.
            const float expectedChars = std::max(1.0f, aspect * 1.15f);
            for (std::size_t pi = 0; pi < m_impl->packs.size(); ++pi) {
                auto [text, score] = m_impl->packs[pi]->decodeCrop(resized, targetW, recIdx);
                if (!text.isEmpty() && score >= kMinRecScore) {
                    const float coverage = std::min(1.0f, static_cast<float>(text.size()) / expectedChars);
                    const float rank = score * (0.45f + 0.55f * coverage);
                    if (rank > bestRank) {
                        bestText = std::move(text);
                        bestRank = rank;
                        bestScore = score;
                    }
                    // High-confidence AND full-width coverage on primary pack skips extra recognizers.
                    if (score >= kMultiPackRetryThresh && coverage >= 0.70f) {
                        break;
                    }
                }
            }

            if (!bestText.isEmpty() && bestScore >= kMinRecScore) {
                lines.push_back(std::move(bestText));
            }
        }

        return lines;
    } catch (const std::exception &ex) {
        if (errorOut) *errorOut = ex.what();
        return {};
    } catch (...) {
        if (errorOut) *errorOut = "Unknown error during OCR inference";
        return {};
    }
}

} // namespace KFileMetaDataAiOcr
