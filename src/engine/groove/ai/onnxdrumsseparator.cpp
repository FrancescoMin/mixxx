#include "engine/groove/ai/onnxdrumsseparator.h"

#include <QDir>
#include <QFileInfo>
#include <QMutexLocker>
#include <QThread>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <numeric>
#include <unordered_map>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <dxgi.h>
#endif

#ifdef __FFMPEG__
extern "C" {
#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
}
#endif

#ifdef __GROOVE_AI_STEMS__
#include <onnxruntime_cxx_api.h>
#ifdef __GROOVE_AI_DIRECTML__
#include <dml_provider_factory.h>
#endif
#endif

#include "util/logger.h"

namespace mixxx::groove::ai {

namespace {

const mixxx::Logger kLogger("OnnxDrumsSeparator");

std::mutex g_swrDelayCacheMutex;
std::unordered_map<uint64_t, int> g_swrDelayCache;

uint64_t makeRatePairKey(int srcRate, int dstRate) noexcept {
    return (static_cast<uint64_t>(static_cast<uint32_t>(srcRate)) << 32) |
            static_cast<uint64_t>(static_cast<uint32_t>(dstRate));
}

QString ortApiVersionTag() {
#ifdef __GROOVE_AI_STEMS__
    return QStringLiteral("ort%1").arg(ORT_API_VERSION);
#else
    return QStringLiteral("noort");
#endif
}

#ifdef __FFMPEG__
SINT alignedPadFrames(int srcRate, int dstRate, SINT minPad) {
    const int g = std::gcd(srcRate, dstRate);
    const SINT step = std::max<SINT>(1, srcRate / std::max(1, g));
    // If step is reasonable (e.g. 160 for 48k->44.1k, 147 for 44.1k->48k),
    // align padding to an exact integer multiple so pad * dstRate / srcRate
    // has zero fractional rounding error.
    if (step <= 1024) {
        const SINT mult = (minPad + step - 1) / step;
        return mult * step;
    }
    return minPad;
}

int measureSwrGroupDelayDstFrames(int srcRate, int dstRate) {
    const uint64_t cacheKey = makeRatePairKey(srcRate, dstRate);
    {
        std::lock_guard<std::mutex> lock(g_swrDelayCacheMutex);
        auto it = g_swrDelayCache.find(cacheKey);
        if (it != g_swrDelayCache.end()) {
            return it->second;
        }
    }

    AVChannelLayout layout = AV_CHANNEL_LAYOUT_STEREO;
    SwrContext* pSwr = nullptr;
    if (swr_alloc_set_opts2(&pSwr,
                &layout,
                AV_SAMPLE_FMT_FLT,
                dstRate,
                &layout,
                AV_SAMPLE_FMT_FLT,
                srcRate,
                0,
                nullptr) < 0 ||
            pSwr == nullptr) {
        return 0;
    }

    av_opt_set_int(pSwr, "filter_size", 32, 0);
    av_opt_set_double(pSwr, "cutoff", 0.97, 0);
    av_opt_set_int(pSwr, "linear_interp", 0, 0);
    if (swr_init(pSwr) < 0) {
        swr_free(&pSwr);
        return 0;
    }

    const SINT calibPad = alignedPadFrames(srcRate, dstRate, 128);
    const SINT calibTotal = calibPad * 2 + 128;
    std::vector<float> impulse(static_cast<std::size_t>(calibTotal) * 2, 0.0f);
    impulse[static_cast<std::size_t>(calibPad) * 2] = 1.0f;
    impulse[static_cast<std::size_t>(calibPad) * 2 + 1] = 1.0f;

    const int maxOut = static_cast<int>(
            std::ceil(static_cast<double>(calibTotal) * dstRate / srcRate)) +
            256;
    std::vector<float> out(static_cast<std::size_t>(maxOut) * 2, 0.0f);

    const uint8_t* pInPtr = reinterpret_cast<const uint8_t*>(impulse.data());
    uint8_t* pOutPtr = reinterpret_cast<uint8_t*>(out.data());
    int n1 = swr_convert(pSwr, &pOutPtr, maxOut, &pInPtr, static_cast<int>(calibTotal));
    if (n1 < 0) {
        n1 = 0;
    }
    int n2 = 0;
    if (n1 < maxOut) {
        uint8_t* pFlushPtr = reinterpret_cast<uint8_t*>(out.data() + static_cast<std::size_t>(n1) * 2);
        n2 = swr_convert(pSwr, &pFlushPtr, maxOut - n1, nullptr, 0);
        if (n2 < 0) {
            n2 = 0;
        }
    }
    swr_free(&pSwr);

    const int totalOut = n1 + n2;
    int peakIdx = 0;
    float peakVal = -1.0f;
    for (int i = 0; i < totalOut; ++i) {
        const float v = std::abs(out[static_cast<std::size_t>(i) * 2]);
        if (v > peakVal) {
            peakVal = v;
            peakIdx = i;
        }
    }
    const int idealIdx = static_cast<int>(
            std::llround(static_cast<double>(calibPad) * dstRate / srcRate));
    const int delay = peakIdx - idealIdx;
    {
        std::lock_guard<std::mutex> lock(g_swrDelayCacheMutex);
        g_swrDelayCache[cacheKey] = delay;
    }
    return delay;
}
#endif

} // namespace

// static
void OnnxDrumsSeparator::clearResamplerDelayCache() {
    std::lock_guard<std::mutex> lock(g_swrDelayCacheMutex);
    g_swrDelayCache.clear();
}

// static
int OnnxDrumsSeparator::computeAutoCpuThreads(
        int logicalCores, uint64_t totalRamMb) noexcept {
    const int safeCores = std::max(1, logicalCores);
    // On 16 GB+ systems with > 8 logical threads we can safely allocate up to 6
    // non-spinning ONNX threads while leaving at least 2 cores for Mixxx audio + UI.
    if (totalRamMb >= 14000 && safeCores > 8) {
        return std::clamp(safeCores - 2, 2, 6);
    }
    // On 8 GB / 4-8 thread laptops keep CPU usage balanced so audio/UI stay glitch-free.
    return std::clamp(safeCores / 2, 1, 4);
}

// static
HardwareAiProfile OnnxDrumsSeparator::detectHardwareAiProfile() {
    HardwareAiProfile prof;
    prof.logicalCpuCores = std::max(1, QThread::idealThreadCount());

#ifdef _WIN32
    MEMORYSTATUSEX memStatus{};
    memStatus.dwLength = sizeof(memStatus);
    if (GlobalMemoryStatusEx(&memStatus)) {
        prof.totalRamMb = static_cast<uint64_t>(memStatus.ullTotalPhys / (1024ULL * 1024ULL));
        prof.availableRamMb = static_cast<uint64_t>(memStatus.ullAvailPhys / (1024ULL * 1024ULL));
    }

    using CreateDXGIFactory1Fn = HRESULT(WINAPI*)(REFIID, void**);
    HMODULE hDxgi = LoadLibraryW(L"dxgi.dll");
    if (hDxgi != nullptr) {
        auto pCreateFactory = reinterpret_cast<CreateDXGIFactory1Fn>(
                GetProcAddress(hDxgi, "CreateDXGIFactory1"));
        IDXGIFactory1* pFactory = nullptr;
        if (pCreateFactory != nullptr &&
                SUCCEEDED(pCreateFactory(__uuidof(IDXGIFactory1),
                        reinterpret_cast<void**>(&pFactory))) &&
                pFactory != nullptr) {
            IDXGIAdapter1* pBestAdapter = nullptr;
            DXGI_ADAPTER_DESC1 bestDesc{};
            bool hasBest = false;
            UINT idx = 0;
            IDXGIAdapter1* pAdapter = nullptr;
            while (pFactory->EnumAdapters1(idx++, &pAdapter) != DXGI_ERROR_NOT_FOUND) {
                DXGI_ADAPTER_DESC1 desc{};
                if (SUCCEEDED(pAdapter->GetDesc1(&desc))) {
                    const bool isSoftware = (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
                    if (!isSoftware) {
                        if (!hasBest ||
                                desc.DedicatedVideoMemory > bestDesc.DedicatedVideoMemory) {
                            if (pBestAdapter) {
                                pBestAdapter->Release();
                            }
                            pBestAdapter = pAdapter;
                            bestDesc = desc;
                            hasBest = true;
                            pAdapter = nullptr;
                        }
                    }
                }
                if (pAdapter) {
                    pAdapter->Release();
                }
            }

            if (pBestAdapter != nullptr) {
                prof.gpuName = QString::fromWCharArray(bestDesc.Description).trimmed();
                prof.gpuDedicatedVramMb = static_cast<uint64_t>(
                        bestDesc.DedicatedVideoMemory / (1024ULL * 1024ULL));
                // Intel (0x8086) iGPUs or adapters with < 1.5 GB dedicated VRAM are treated as iGPU.
                prof.isIntegratedGpu =
                        (bestDesc.VendorId == 0x8086u) || (prof.gpuDedicatedVramMb < 1536ULL);

                LARGE_INTEGER umdVer{};
                if (SUCCEEDED(pBestAdapter->CheckInterfaceSupport(
                            __uuidof(IDXGIDevice), &umdVer))) {
                    const uint64_t v = static_cast<uint64_t>(umdVer.QuadPart);
                    prof.gpuDriverVersion = QStringLiteral("%1.%2.%3.%4")
                                                    .arg((v >> 48) & 0xFFFFu)
                                                    .arg((v >> 32) & 0xFFFFu)
                                                    .arg((v >> 16) & 0xFFFFu)
                                                    .arg(v & 0xFFFFu);
                } else {
                    prof.gpuDriverVersion = QStringLiteral("0.0.0.0");
                }
                prof.gpuFingerprint = QStringLiteral("%1|%2|%3")
                                              .arg(prof.gpuName,
                                                      prof.gpuDriverVersion,
                                                      ortApiVersionTag());
                pBestAdapter->Release();
            }
            pFactory->Release();
        }
        FreeLibrary(hDxgi);
    }
#endif

    if (prof.gpuName.isEmpty()) {
        prof.gpuName = QStringLiteral("Unknown GPU");
        prof.gpuFingerprint = QStringLiteral("unknown|0|%1").arg(ortApiVersionTag());
    }

    prof.recommendedCpuThreads =
            computeAutoCpuThreads(prof.logicalCpuCores, prof.totalRamMb);

    const bool hasDiscreteGpu = !prof.isIntegratedGpu && prof.gpuDedicatedVramMb >= 3500ULL;
    prof.recommendedBackend = hasDiscreteGpu
            ? BackendPreference::Auto
            : BackendPreference::Cpu;

    if (prof.totalRamMb >= 14000ULL) {
        // 16 GB+ RAM system
        prof.recommendedCacheMb = 2048;
        prof.recommendedMode = AiStemMode::FourStem;
        prof.recommendedStorage = AiStemStorageMode::PermanentStemMp4;
        prof.recommendedFinishUnloaded = true;
    } else if (prof.totalRamMb > 0 && prof.totalRamMb <= 9000ULL) {
        // 8 GB RAM system (target profile: keep RAM headroom safe)
        prof.recommendedCacheMb = 1024;
        prof.recommendedMode = AiStemMode::TwoStem;
        prof.recommendedStorage = AiStemStorageMode::PermanentStemMp4;
        prof.recommendedFinishUnloaded = false;
    } else {
        // 12 GB or unknown RAM
        prof.recommendedCacheMb = 1024;
        prof.recommendedMode = AiStemMode::FourStem;
        prof.recommendedStorage = AiStemStorageMode::PermanentStemMp4;
        prof.recommendedFinishUnloaded = false;
    }

    return prof;
}

// static
QString OnnxDrumsSeparator::findModelFile(
        const QStringList& searchDirs,
        const QString& preferredModelName) {
    const QString trimmedPreferred = preferredModelName.trimmed();
    if (!trimmedPreferred.isEmpty()) {
        const QFileInfo directFi(trimmedPreferred);
        if (directFi.isAbsolute() && directFi.exists() && directFi.isFile() &&
                directFi.size() > 0) {
            return directFi.absoluteFilePath();
        }
    }

    QStringList candidateNames;
    if (!trimmedPreferred.isEmpty()) {
        candidateNames.append(trimmedPreferred);
    }
    candidateNames.append(QStringLiteral("htdemucs_ft_drums.onnx"));
    candidateNames.append(QStringLiteral("htdemucs_ft_drums_fp16weights.onnx"));
    candidateNames.append(QStringLiteral("htdemucs_ft_drums_int8.onnx"));

    for (const QString& dirPath : searchDirs) {
        if (dirPath.isEmpty()) {
            continue;
        }
        QDir dir(dirPath);
        if (!dir.exists()) {
            continue;
        }
        for (const QString& fileName : candidateNames) {
            const QString candidate = dir.filePath(fileName);
            const QFileInfo fi(candidate);
            if (fi.exists() && fi.isFile() && fi.size() > 0) {
                return fi.absoluteFilePath();
            }
        }
    }
    return {};
}

// static
QString OnnxDrumsSeparator::findFourStemModelFile(
        const QStringList& searchDirs,
        const QString& preferredFourStemModelName) {
    const QString trimmedPreferred = preferredFourStemModelName.trimmed();
    if (!trimmedPreferred.isEmpty()) {
        const QFileInfo directFi(trimmedPreferred);
        if (directFi.isAbsolute() && directFi.exists() && directFi.isFile() &&
                directFi.size() > 0) {
            return directFi.absoluteFilePath();
        }
    }

    QStringList candidateNames;
    if (!trimmedPreferred.isEmpty()) {
        candidateNames.append(trimmedPreferred);
    }
    candidateNames.append(QStringLiteral("htdemucs_fp16weights.onnx"));
    candidateNames.append(QStringLiteral("htdemucs_int8.onnx"));
    candidateNames.append(QStringLiteral("htdemucs.onnx"));
    candidateNames.append(QStringLiteral("htdemucs_4s_fp16weights.onnx"));
    candidateNames.append(QStringLiteral("htdemucs_4s_int8.onnx"));
    candidateNames.append(QStringLiteral("htdemucs_4s.onnx"));
    candidateNames.append(QStringLiteral("htdemucs_ft.onnx"));

    for (const QString& dirPath : searchDirs) {
        if (dirPath.isEmpty()) {
            continue;
        }
        QDir dir(dirPath);
        if (!dir.exists()) {
            continue;
        }
        for (const QString& fileName : candidateNames) {
            const QString candidate = dir.filePath(fileName);
            const QFileInfo fi(candidate);
            if (fi.exists() && fi.isFile() && fi.size() > 0) {
                return fi.absoluteFilePath();
            }
        }
    }
    return {};
}

// static
bool OnnxDrumsSeparator::validateFiniteSamples(
        const float* pSamples,
        std::size_t count,
        float maxAbs) noexcept {
    if (pSamples == nullptr) {
        return false;
    }
    // Use IEEE-754 bitwise NaN/Inf detection so this check can NEVER be
    // optimized away under MSVC `/fp:fast` or `-ffast-math`.
    constexpr uint32_t kExpMask = 0x7F800000u;
    for (std::size_t i = 0; i < count; ++i) {
        const float v = pSamples[i];
        uint32_t bits = 0;
        std::memcpy(&bits, &v, sizeof(bits));
        if ((bits & kExpMask) == kExpMask) {
            return false;
        }
        if (v > maxAbs || v < -maxAbs) {
            return false;
        }
    }
    return true;
}

// static
bool OnnxDrumsSeparator::shouldUseConservativeDirectMlOptions(
        const HardwareAiProfile& profile) noexcept {
    return profile.isIntegratedGpu || profile.gpuDedicatedVramMb < 3500ULL;
}

OnnxDrumsSeparator::ReusableSwrContext::~ReusableSwrContext() {
    reset();
}

void OnnxDrumsSeparator::ReusableSwrContext::reset() noexcept {
#ifdef __FFMPEG__
    if (m_pCtx != nullptr) {
        swr_free(&m_pCtx);
    }
#else
    m_pCtx = nullptr;
#endif
    m_srcSampleRate = 0;
    m_dstSampleRate = 0;
}

SwrContext* OnnxDrumsSeparator::ReusableSwrContext::getOrInit(
        int srcSampleRate, int dstSampleRate) {
#ifdef __FFMPEG__
    if (srcSampleRate <= 0 || dstSampleRate <= 0) {
        return nullptr;
    }
    if (m_pCtx == nullptr || m_srcSampleRate != srcSampleRate ||
            m_dstSampleRate != dstSampleRate) {
        reset();
        AVChannelLayout layout = AV_CHANNEL_LAYOUT_STEREO;
        if (swr_alloc_set_opts2(&m_pCtx,
                    &layout,
                    AV_SAMPLE_FMT_FLT,
                    dstSampleRate,
                    &layout,
                    AV_SAMPLE_FMT_FLT,
                    srcSampleRate,
                    0,
                    nullptr) < 0 ||
                m_pCtx == nullptr) {
            reset();
            return nullptr;
        }
        av_opt_set_int(m_pCtx, "filter_size", 32, 0);
        av_opt_set_double(m_pCtx, "cutoff", 0.97, 0);
        av_opt_set_int(m_pCtx, "linear_interp", 0, 0);
        m_srcSampleRate = srcSampleRate;
        m_dstSampleRate = dstSampleRate;
        ++m_allocCount;
    }
    // Re-initialize resets internal FIR delay/flush buffers while reusing the
    // pre-computed polyphase filter bank when parameters are unchanged.
    if (swr_init(m_pCtx) < 0) {
        reset();
        return nullptr;
    }
    return m_pCtx;
#else
    Q_UNUSED(srcSampleRate);
    Q_UNUSED(dstSampleRate);
    return nullptr;
#endif
}

// static
bool OnnxDrumsSeparator::resampleStereoZeroPhaseInto(
        const float* pSrcStereo,
        SINT srcFrames,
        int srcSampleRate,
        int dstSampleRate,
        SINT expectedDstFrames,
        std::vector<float>* pOutStereo,
        std::vector<float>* pPadScratch,
        std::vector<float>* pRawOutScratch,
        ReusableSwrContext* pReusableSwr) {
    if (pSrcStereo == nullptr || pOutStereo == nullptr || srcFrames <= 0 ||
            srcSampleRate <= 0 || dstSampleRate <= 0 || expectedDstFrames <= 0) {
        if (pOutStereo != nullptr) {
            pOutStereo->clear();
        }
        return false;
    }

    const std::size_t outSamples = static_cast<std::size_t>(expectedDstFrames) * 2;
    pOutStereo->resize(outSamples);

    if (srcSampleRate == dstSampleRate) {
        const SINT copyFrames = std::min(srcFrames, expectedDstFrames);
        const std::size_t copySamples = static_cast<std::size_t>(copyFrames) * 2;
        std::memcpy(pOutStereo->data(), pSrcStereo, copySamples * sizeof(float));
        if (copySamples < outSamples) {
            std::memset(pOutStereo->data() + copySamples,
                    0,
                    (outSamples - copySamples) * sizeof(float));
        }
        return true;
    }

#ifdef __FFMPEG__
    const int delayDst = measureSwrGroupDelayDstFrames(srcSampleRate, dstSampleRate);
    // Align guard padding to srcRate / gcd(srcRate, dstRate) so padDst is an
    // exact integer with zero fractional phase offset.
    const SINT padSrc = alignedPadFrames(srcSampleRate, dstSampleRate, 64);
    const SINT paddedSrcFrames = srcFrames + 2 * padSrc;
    std::vector<float> localPad;
    std::vector<float>& paddedIn = (pPadScratch != nullptr) ? *pPadScratch : localPad;
    paddedIn.resize(static_cast<std::size_t>(paddedSrcFrames) * 2);

    // Reflect/clamp edge padding on the left and right.
    for (SINT i = 0; i < padSrc; ++i) {
        const SINT refIdx = std::min(padSrc - i, srcFrames - 1);
        paddedIn[static_cast<std::size_t>(i) * 2] =
                pSrcStereo[static_cast<std::size_t>(refIdx) * 2];
        paddedIn[static_cast<std::size_t>(i) * 2 + 1] =
                pSrcStereo[static_cast<std::size_t>(refIdx) * 2 + 1];
    }
    std::memcpy(paddedIn.data() + static_cast<std::size_t>(padSrc) * 2,
            pSrcStereo,
            static_cast<std::size_t>(srcFrames) * 2 * sizeof(float));
    for (SINT i = 0; i < padSrc; ++i) {
        const SINT refIdx = std::max<SINT>(0, srcFrames - 1 - std::min(i + 1, srcFrames - 1));
        const SINT dstIdx = padSrc + srcFrames + i;
        paddedIn[static_cast<std::size_t>(dstIdx) * 2] =
                pSrcStereo[static_cast<std::size_t>(refIdx) * 2];
        paddedIn[static_cast<std::size_t>(dstIdx) * 2 + 1] =
                pSrcStereo[static_cast<std::size_t>(refIdx) * 2 + 1];
    }

    ReusableSwrContext localSwr;
    ReusableSwrContext& swrHolder = (pReusableSwr != nullptr) ? *pReusableSwr : localSwr;
    SwrContext* pSwr = swrHolder.getOrInit(srcSampleRate, dstSampleRate);
    if (pSwr == nullptr) {
        pOutStereo->clear();
        return false;
    }

    const int maxOutFrames = static_cast<int>(
            std::ceil(static_cast<double>(paddedSrcFrames) * dstSampleRate / srcSampleRate)) +
            512;
    std::vector<float> localRawOut;
    std::vector<float>& rawOut = (pRawOutScratch != nullptr) ? *pRawOutScratch : localRawOut;
    rawOut.resize(static_cast<std::size_t>(maxOutFrames) * 2);

    const uint8_t* pInPtr = reinterpret_cast<const uint8_t*>(paddedIn.data());
    uint8_t* pOutPtr = reinterpret_cast<uint8_t*>(rawOut.data());
    int written = swr_convert(
            pSwr, &pOutPtr, maxOutFrames, &pInPtr, static_cast<int>(paddedSrcFrames));
    if (written < 0) {
        swrHolder.reset();
        pOutStereo->clear();
        return false;
    }
    if (written < maxOutFrames) {
        uint8_t* pFlushPtr = reinterpret_cast<uint8_t*>(
                rawOut.data() + static_cast<std::size_t>(written) * 2);
        const int flushed = swr_convert(pSwr, &pFlushPtr, maxOutFrames - written, nullptr, 0);
        if (flushed > 0) {
            written += flushed;
        }
    }

    const SINT padDst = static_cast<SINT>(
            std::llround(static_cast<double>(padSrc) * dstSampleRate / srcSampleRate));
    const SINT startOffset = padDst + delayDst;

    float* pResult = pOutStereo->data();
    std::memset(pResult, 0, outSamples * sizeof(float));
    const SINT validBegin = std::max<SINT>(0, -startOffset);
    const SINT validEnd = std::min<SINT>(expectedDstFrames, written - startOffset);
    if (validEnd > validBegin) {
        std::memcpy(
                pResult + static_cast<std::size_t>(validBegin) * 2,
                rawOut.data() + static_cast<std::size_t>(startOffset + validBegin) * 2,
                static_cast<std::size_t>(validEnd - validBegin) * 2 * sizeof(float));
    }
    return true;
#else
    // Linear fallback if built without FFmpeg.
    float* pResult = pOutStereo->data();
    const double ratio = static_cast<double>(srcSampleRate) / static_cast<double>(dstSampleRate);
    for (SINT i = 0; i < expectedDstFrames; ++i) {
        const double pos = static_cast<double>(i) * ratio;
        const SINT i0 = std::clamp<SINT>(static_cast<SINT>(std::floor(pos)), 0, srcFrames - 1);
        const SINT i1 = std::min<SINT>(i0 + 1, srcFrames - 1);
        const float frac = static_cast<float>(pos - static_cast<double>(i0));
        pResult[static_cast<std::size_t>(i) * 2] =
                pSrcStereo[static_cast<std::size_t>(i0) * 2] * (1.0f - frac) +
                pSrcStereo[static_cast<std::size_t>(i1) * 2] * frac;
        pResult[static_cast<std::size_t>(i) * 2 + 1] =
                pSrcStereo[static_cast<std::size_t>(i0) * 2 + 1] * (1.0f - frac) +
                pSrcStereo[static_cast<std::size_t>(i1) * 2 + 1] * frac;
    }
    return true;
#endif
}

// static
std::vector<float> OnnxDrumsSeparator::resampleStereoZeroPhase(
        const float* pSrcStereo,
        SINT srcFrames,
        int srcSampleRate,
        int dstSampleRate,
        SINT expectedDstFrames) {
    std::vector<float> result;
    if (!resampleStereoZeroPhaseInto(
                pSrcStereo,
                srcFrames,
                srcSampleRate,
                dstSampleRate,
                expectedDstFrames,
                &result,
                nullptr,
                nullptr)) {
        return {};
    }
    return result;
}

OnnxDrumsSeparator::OnnxDrumsSeparator(
        const QStringList& modelSearchDirs,
        BackendPreference backendPref,
        const QString& preferredModelName,
        const QString& preferredFourStemModelName,
        int cpuThreads,
        const QString& knownFailedDmlFingerprint)
        : m_modelPath(findModelFile(modelSearchDirs, preferredModelName)),
          m_fourStemModelPath(findFourStemModelFile(modelSearchDirs, preferredFourStemModelName)),
          m_backendPref(backendPref),
          m_cpuThreads(std::max(0, cpuThreads)),
          m_preferDirectML(backendPref != BackendPreference::Cpu),
          m_knownFailedDmlFingerprint(knownFailedDmlFingerprint.trimmed()) {
    const HardwareAiProfile hwProfile = detectHardwareAiProfile();
    m_detectedGpuFingerprint = hwProfile.gpuFingerprint;
    m_useConservativeDml = shouldUseConservativeDirectMlOptions(hwProfile);
    // If no dedicated 2-stem Drums specialist is installed, reuse the 4-stem
    // model for 2S as well (shares a single Ort::Session with 0 ms switch cost).
    if (m_modelPath.isEmpty() && !m_fourStemModelPath.isEmpty()) {
        m_modelPath = m_fourStemModelPath;
    }
    m_modelAvailable.store(
            !m_modelPath.isEmpty() || !m_fourStemModelPath.isEmpty(),
            std::memory_order_release);
    m_fourStemAvailable.store(!m_fourStemModelPath.isEmpty(), std::memory_order_release);
    if (m_backendPref == BackendPreference::Auto &&
            !m_knownFailedDmlFingerprint.isEmpty() &&
            !m_detectedGpuFingerprint.isEmpty() &&
            m_knownFailedDmlFingerprint == m_detectedGpuFingerprint) {
        m_preferDirectML = false;
        m_skippedDmlByCache.store(true, std::memory_order_release);
        m_lastFallbackReason = QStringLiteral("Persisted DirectML fallback for %1")
                                       .arg(m_detectedGpuFingerprint);
        kLogger.info() << "Skipping DirectML automatically due to persisted GPU+driver fallback:"
                       << m_detectedGpuFingerprint;
    }
#ifdef __GROOVE_AI_STEMS__
    if (m_modelPath.isEmpty() && m_fourStemModelPath.isEmpty()) {
        kLogger.info() << "No AI Stem ONNX model found in search dirs:"
                       << modelSearchDirs
                       << "(preferred2S=" << preferredModelName
                       << "preferred4S=" << preferredFourStemModelName
                       << ") - AI stems will remain inactive until a model is installed.";
    } else {
        kLogger.info() << "Found AI Stem models: 2S=" << m_modelPath
                       << "4S=" << (m_fourStemModelPath.isEmpty() ? QStringLiteral("<none>") : m_fourStemModelPath)
                       << "backendPreference=" << backendPreferenceToString(m_backendPref)
                       << "cpuThreads=" << m_cpuThreads
                       << "dmlSkippedByCache=" << m_skippedDmlByCache.load(std::memory_order_acquire);
    }
#else
    kLogger.info() << "Built without ONNX Runtime (__GROOVE_AI_STEMS__ disabled).";
#endif
}

OnnxDrumsSeparator::OnnxDrumsSeparator(const QString& explicitModelPath, bool preferDirectML)
        : OnnxDrumsSeparator(
                  explicitModelPath,
                  preferDirectML ? BackendPreference::Auto : BackendPreference::Cpu) {
}

OnnxDrumsSeparator::OnnxDrumsSeparator(
        const QString& explicitModelPath,
        BackendPreference backendPref)
        : OnnxDrumsSeparator(explicitModelPath, QString(), backendPref) {
}

OnnxDrumsSeparator::OnnxDrumsSeparator(
        const QString& explicitTwoStemModelPath,
        const QString& explicitFourStemModelPath,
        BackendPreference backendPref)
        : m_modelPath(explicitTwoStemModelPath),
          m_fourStemModelPath(explicitFourStemModelPath),
          m_backendPref(backendPref),
          m_preferDirectML(backendPref != BackendPreference::Cpu) {
    const HardwareAiProfile hwProfile = detectHardwareAiProfile();
    m_detectedGpuFingerprint = hwProfile.gpuFingerprint;
    m_useConservativeDml = shouldUseConservativeDirectMlOptions(hwProfile);
    if (!m_modelPath.isEmpty()) {
        const QFileInfo fi(m_modelPath);
        if (!fi.exists() || !fi.isFile() || fi.size() <= 0) {
            m_modelPath.clear();
        }
    }
    if (!m_fourStemModelPath.isEmpty()) {
        const QFileInfo fi(m_fourStemModelPath);
        if (!fi.exists() || !fi.isFile() || fi.size() <= 0) {
            m_fourStemModelPath.clear();
        }
    }
    if (m_modelPath.isEmpty() && !m_fourStemModelPath.isEmpty()) {
        m_modelPath = m_fourStemModelPath;
    }
    m_modelAvailable.store(
            !m_modelPath.isEmpty() || !m_fourStemModelPath.isEmpty(),
            std::memory_order_release);
    m_fourStemAvailable.store(!m_fourStemModelPath.isEmpty(), std::memory_order_release);
}

OnnxDrumsSeparator::~OnnxDrumsSeparator() = default;

bool OnnxDrumsSeparator::isModelAvailable() const {
#ifdef __GROOVE_AI_STEMS__
    // Lock-free atomic read: safe to call from the real-time audio thread!
    return m_modelAvailable.load(std::memory_order_acquire);
#else
    return false;
#endif
}

bool OnnxDrumsSeparator::supportsFourStem() const {
#ifdef __GROOVE_AI_STEMS__
    // Lock-free atomic read: safe to call from the real-time audio thread!
    return m_fourStemAvailable.load(std::memory_order_acquire);
#else
    return false;
#endif
}

ExecutionBackend OnnxDrumsSeparator::activeBackend() const {
    return static_cast<ExecutionBackend>(m_backend.load(std::memory_order_acquire));
}

BackendPreference OnnxDrumsSeparator::backendPreference() const {
    QMutexLocker locker(&m_configMutex);
    return m_backendPref;
}

int OnnxDrumsSeparator::cpuThreads() const {
    QMutexLocker locker(&m_configMutex);
    return m_cpuThreads;
}

bool OnnxDrumsSeparator::wasDirectMlSkippedByCache() const {
    return m_skippedDmlByCache.load(std::memory_order_acquire);
}

QString OnnxDrumsSeparator::lastFallbackReason() const {
    QMutexLocker locker(&m_configMutex);
    return m_lastFallbackReason;
}

QString OnnxDrumsSeparator::detectedGpuFingerprint() const {
    QMutexLocker locker(&m_configMutex);
    return m_detectedGpuFingerprint;
}

QString OnnxDrumsSeparator::modelPath() const {
    QMutexLocker locker(&m_configMutex);
    return m_modelPath;
}

QString OnnxDrumsSeparator::fourStemModelPath() const {
    QMutexLocker locker(&m_configMutex);
    return m_fourStemModelPath;
}

void OnnxDrumsSeparator::setKnownFailedDirectMlFingerprint(const QString& fingerprint) {
    QMutexLocker locker(&m_configMutex);
    m_knownFailedDmlFingerprint = fingerprint.trimmed();
    if (m_backendPref == BackendPreference::Auto &&
            !m_knownFailedDmlFingerprint.isEmpty() &&
            !m_detectedGpuFingerprint.isEmpty() &&
            m_knownFailedDmlFingerprint == m_detectedGpuFingerprint) {
        m_preferDirectML = false;
        m_skippedDmlByCache.store(true, std::memory_order_release);
    } else if (m_knownFailedDmlFingerprint.isEmpty() &&
            m_backendPref != BackendPreference::Cpu) {
        m_preferDirectML = true;
        m_skippedDmlByCache.store(false, std::memory_order_release);
    }
}

void OnnxDrumsSeparator::setDirectMlFallbackCallback(DirectMlFallbackCallback callback) {
    QMutexLocker locker(&m_configMutex);
    m_fallbackCallback = std::move(callback);
}

void OnnxDrumsSeparator::reconfigureBackend(
        BackendPreference pref,
        int cpuThreads,
        bool resetDmlFallback) {
    {
        QMutexLocker cfgLocker(&m_configMutex);
        m_backendPref = pref;
        m_cpuThreads = std::max(0, cpuThreads);
        if (resetDmlFallback) {
            m_knownFailedDmlFingerprint.clear();
            m_lastFallbackReason.clear();
            m_skippedDmlByCache.store(false, std::memory_order_release);
        }
        const bool skipByCache = (m_backendPref == BackendPreference::Auto &&
                !m_knownFailedDmlFingerprint.isEmpty() &&
                !m_detectedGpuFingerprint.isEmpty() &&
                m_knownFailedDmlFingerprint == m_detectedGpuFingerprint);
        m_skippedDmlByCache.store(skipByCache, std::memory_order_release);
        m_preferDirectML = (m_backendPref != BackendPreference::Cpu) && !skipByCache;
    }
    // Release active session without blocking the GUI thread if inference is in flight.
    // `m_backend` is reset to None inside releaseSessionLocked() under m_sessionMutex
    // so an in-flight chunk never loses DirectML->CPU retry or usedCpuFallback status.
    requestReleaseSessionNonBlocking();
}

void OnnxDrumsSeparator::rescanModels(
        const QStringList& modelSearchDirs,
        const QString& preferredModelName,
        const QString& preferredFourStemModelName) {
    QString found2s = findModelFile(modelSearchDirs, preferredModelName);
    QString found4s = findFourStemModelFile(modelSearchDirs, preferredFourStemModelName);
    if (found2s.isEmpty() && !found4s.isEmpty()) {
        found2s = found4s;
    }
    bool changed = false;
    {
        QMutexLocker cfgLocker(&m_configMutex);
        changed = (found2s != m_modelPath) || (found4s != m_fourStemModelPath);
        m_modelPath = std::move(found2s);
        m_fourStemModelPath = std::move(found4s);
        m_modelAvailable.store(
                !m_modelPath.isEmpty() || !m_fourStemModelPath.isEmpty(),
                std::memory_order_release);
        m_fourStemAvailable.store(!m_fourStemModelPath.isEmpty(), std::memory_order_release);
    }
    if (changed) {
        requestReleaseSessionNonBlocking();
    }
}

void OnnxDrumsSeparator::notifyDirectMlFallbackLocked(const QString& reason) {
    DirectMlFallbackCallback cb;
    QString fp;
    {
        QMutexLocker cfgLocker(&m_configMutex);
        m_preferDirectML = false;
        m_lastFallbackReason = reason;
        if (!m_detectedGpuFingerprint.isEmpty()) {
            m_knownFailedDmlFingerprint = m_detectedGpuFingerprint;
        }
        fp = m_detectedGpuFingerprint;
        cb = m_fallbackCallback;
    }
    if (cb && !fp.isEmpty()) {
        cb(fp, reason);
    }
}

QString OnnxDrumsSeparator::activeSessionModelPath() const {
#ifdef __GROOVE_AI_STEMS__
    QMutexLocker locker(&m_sessionMutex);
    return m_pSession ? m_loadedModelPath : QString();
#else
    return {};
#endif
}

bool OnnxDrumsSeparator::hasActiveSession() const {
#ifdef __GROOVE_AI_STEMS__
    QMutexLocker locker(&m_sessionMutex);
    return static_cast<bool>(m_pSession);
#else
    return false;
#endif
}

void OnnxDrumsSeparator::releaseSessionLocked() {
#ifdef __GROOVE_AI_STEMS__
    if (m_pSession) {
        kLogger.info() << "Releasing ONNX session explicitly:" << m_loadedModelPath;
        m_pSession.reset();
        m_loadedModelPath.clear();
    }
    std::vector<float>().swap(m_planarInput);
    std::vector<float>().swap(m_resamplePadScratch);
    std::vector<float>().swap(m_resampleOutScratch);
    std::vector<float>().swap(m_resampledInScratch);
    std::vector<float>().swap(m_drums44kScratch);
    for (auto& v : m_stems44kScratch) {
        std::vector<float>().swap(v);
    }
    m_swrIn.reset();
    m_swrOut.reset();
#endif
    m_backend.store(static_cast<uint8_t>(ExecutionBackend::None), std::memory_order_release);
}

void OnnxDrumsSeparator::releaseSession() {
#ifdef __GROOVE_AI_STEMS__
    QMutexLocker locker(&m_sessionMutex);
    m_pendingSessionRelease.store(false, std::memory_order_release);
    releaseSessionLocked();
#endif
}

void OnnxDrumsSeparator::requestReleaseSessionNonBlocking() {
#ifdef __GROOVE_AI_STEMS__
    // Mark pending BEFORE tryLock() so a worker exiting separateWindow() cannot
    // race past its scope-exit check without observing the deferred release.
    m_pendingSessionRelease.store(true, std::memory_order_release);
    if (m_sessionMutex.tryLock()) {
        m_pendingSessionRelease.store(false, std::memory_order_release);
        releaseSessionLocked();
        m_sessionMutex.unlock();
    }
#else
    m_backend.store(static_cast<uint8_t>(ExecutionBackend::None), std::memory_order_release);
#endif
}

bool OnnxDrumsSeparator::ensureSessionInitialized(
        const QString& targetModelPath, bool forceCpu) {
#ifndef __GROOVE_AI_STEMS__
    Q_UNUSED(targetModelPath);
    Q_UNUSED(forceCpu);
    return false;
#else
    if (targetModelPath.isEmpty()) {
        return false;
    }
    if (m_pSession && m_loadedModelPath == targetModelPath &&
            (!forceCpu || activeBackend() == ExecutionBackend::CpuFallback)) {
        return true;
    }

    // Strict Single Active Ort::Session invariant for 8 GB RAM systems:
    // ALWAYS destroy the previous session and release its weights/scratch
    // buffers before constructing a new Ort::Session for a different model.
    if (m_pSession) {
        kLogger.info() << "Releasing previous ONNX session (" << m_loadedModelPath
                       << ") before switching to (" << targetModelPath << ")";
        m_pSession.reset();
        m_loadedModelPath.clear();
        m_planarInput.clear();
        m_planarInput.shrink_to_fit();
    }

    try {
        if (!m_pEnv) {
            m_pEnv = std::make_unique<Ort::Env>(ORT_LOGGING_LEVEL_WARNING, "MixxxGrooveAI");
        }

        const std::wstring wideModelPath = targetModelPath.toStdWString();
        auto tryCreateSession = [&](bool useDirectML) -> bool {
            Ort::SessionOptions opts;
            opts.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
            opts.SetInterOpNumThreads(1);

            if (useDirectML) {
#ifdef __GROOVE_AI_DIRECTML__
                opts.DisableMemPattern();
                opts.SetExecutionMode(ExecutionMode::ORT_SEQUENTIAL);
                opts.SetIntraOpNumThreads(1);
                if (m_useConservativeDml) {
                    // Disable DML graph fusion (DmlFusedNode_0_0) on iGPUs (e.g. Intel Iris Xe)
                    // so smaller command lists avoid Windows WDDM TDR (DXGI_ERROR_DEVICE_HUNG).
                    opts.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_DISABLE_ALL);
                    opts.AddConfigEntry("ep.dml.disable_metacommands", "1");
                    opts.AddConfigEntry("ep.dml.enable_dynamic_graph_fusion", "0");
                } else {
                    // Discrete GPUs (>= 3.5 GB dedicated VRAM) benefit from full graph
                    // optimization, metacommands, and dynamic graph fusion.
                    opts.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
                    opts.AddConfigEntry("ep.dml.disable_metacommands", "0");
                    opts.AddConfigEntry("ep.dml.enable_dynamic_graph_fusion", "1");
                }

                try {
                    const std::unordered_map<std::string, std::string> dmlOpts = {
                            {"device_id", "0"},
                            {"disable_metacommands", m_useConservativeDml ? "true" : "false"},
                            {"enable_dynamic_graph_fusion", m_useConservativeDml ? "false" : "true"},
                    };
                    opts.AppendExecutionProvider("DML", dmlOpts);
                } catch (const Ort::Exception& epEx) {
                    kLogger.warning() << "AppendExecutionProvider(DML, opts) failed ("
                                      << epEx.what()
                                      << "); retrying via OrtDmlApi.";
                    const OrtApi& api = Ort::GetApi();
                    const OrtDmlApi* pDmlApi = nullptr;
                    OrtStatus* pEpStatus = api.GetExecutionProviderApi(
                            "DML",
                            ORT_API_VERSION,
                            reinterpret_cast<const void**>(&pDmlApi));
                    if (pEpStatus != nullptr || pDmlApi == nullptr) {
                        if (pEpStatus != nullptr) {
                            kLogger.warning() << "DirectML EP API unavailable:"
                                              << api.GetErrorMessage(pEpStatus);
                            api.ReleaseStatus(pEpStatus);
                        }
                        return false;
                    }
                    OrtStatus* pAppendStatus = pDmlApi->SessionOptionsAppendExecutionProvider_DML(
                            static_cast<OrtSessionOptions*>(opts), 0);
                    if (pAppendStatus != nullptr) {
                        kLogger.warning() << "Failed to append DirectML EP (device 0):"
                                          << api.GetErrorMessage(pAppendStatus);
                        api.ReleaseStatus(pAppendStatus);
                        return false;
                    }
                }
#else
                return false;
#endif
            } else {
                // Keep CPU thread count balanced and disable ONNX Runtime busy-spin
                // so Mixxx's real-time audio callback and waveform UI never glitch.
                int configuredThreads = 0;
                {
                    QMutexLocker cfgLocker(&m_configMutex);
                    configuredThreads = m_cpuThreads;
                }
                const int logicalCores = std::max(1, QThread::idealThreadCount());
                const int cpuThreads = (configuredThreads > 0)
                        ? std::clamp(configuredThreads, 1, logicalCores)
                        : computeAutoCpuThreads(
                                  logicalCores,
                                  detectHardwareAiProfile().totalRamMb);
                opts.SetExecutionMode(ExecutionMode::ORT_SEQUENTIAL);
                opts.SetIntraOpNumThreads(cpuThreads);
                opts.AddConfigEntry("session.intra_op.allow_spinning", "0");
            }

            auto pNewSession = std::make_unique<Ort::Session>(
                    *m_pEnv, wideModelPath.c_str(), opts);

            Ort::AllocatorWithDefaultOptions allocator;
            if (pNewSession->GetInputCount() < 1 || pNewSession->GetOutputCount() < 1) {
                kLogger.warning() << "ONNX model has unexpected I/O count:"
                                  << pNewSession->GetInputCount()
                                  << "/" << pNewSession->GetOutputCount();
                return false;
            }

            auto inNameAlloc = pNewSession->GetInputNameAllocated(0, allocator);
            auto outNameAlloc = pNewSession->GetOutputNameAllocated(0, allocator);
            m_inputName = inNameAlloc.get();
            m_outputName = outNameAlloc.get();

            const auto inInfo = pNewSession->GetInputTypeInfo(0).GetTensorTypeAndShapeInfo();
            const auto inShape = inInfo.GetShape();
            if (inShape.size() == 3 && inShape[2] > 0) {
                m_modelSegmentFrames = static_cast<SINT>(inShape[2]);
            } else {
                m_modelSegmentFrames = kDefaultModelSegmentFrames;
            }

            const auto outInfo = pNewSession->GetOutputTypeInfo(0).GetTensorTypeAndShapeInfo();
            const auto outShape = outInfo.GetShape();
            m_outputIs4D = (outShape.size() == 4);
            m_outputStemCount = (m_outputIs4D && outShape[1] > 0)
                    ? static_cast<int>(outShape[1])
                    : 1;
            m_drumsStemIdx = 0; // Demucs convention: [drums, bass, other, vocals]

            m_planarInput.assign(static_cast<std::size_t>(2) * m_modelSegmentFrames, 0.0f);
            m_pSession = std::move(pNewSession);
            m_loadedModelPath = targetModelPath;
            m_sessionInitCount.fetch_add(1, std::memory_order_release);
            m_backend.store(
                    static_cast<uint8_t>(useDirectML ? ExecutionBackend::DirectML
                                                     : ExecutionBackend::CpuFallback),
                    std::memory_order_release);

            kLogger.info() << "Initialized ONNX Stem session ("
                           << (useDirectML ? "DirectML GPU" : "CPU Fallback")
                           << ") model=" << m_loadedModelPath
                           << "input=" << QString::fromStdString(m_inputName)
                           << "output=" << QString::fromStdString(m_outputName)
                           << "segmentFrames=" << m_modelSegmentFrames
                           << "outputRank=" << outShape.size()
                           << "outputStems=" << m_outputStemCount;
            return true;
        };

        BackendPreference backendPref = BackendPreference::Auto;
        bool preferDirectML = true;
        {
            QMutexLocker cfgLocker(&m_configMutex);
            backendPref = m_backendPref;
            preferDirectML = m_preferDirectML;
        }
        const bool allowCpuFallback = (backendPref != BackendPreference::DirectML);
        const bool tryDirectMLFirst = !forceCpu && preferDirectML &&
                (backendPref != BackendPreference::Cpu);

        if (tryDirectMLFirst) {
            if (tryCreateSession(true)) {
                return true;
            }
            if (!allowCpuFallback) {
                kLogger.warning() << "DirectML session init failed and ai_stem_backend=directml disables CPU fallback.";
                m_backend.store(static_cast<uint8_t>(ExecutionBackend::None),
                        std::memory_order_release);
                return false;
            }
            kLogger.warning() << "DirectML session init failed; falling back to CPUExecutionProvider.";
            notifyDirectMlFallbackLocked(QStringLiteral("DirectML session initialization failed"));
        }
        if (!allowCpuFallback && forceCpu) {
            m_backend.store(static_cast<uint8_t>(ExecutionBackend::None),
                    std::memory_order_release);
            return false;
        }
        return tryCreateSession(false);
    } catch (const Ort::Exception& ex) {
        kLogger.warning() << "ONNX Runtime exception during session init:" << ex.what();
        m_pSession.reset();
        m_loadedModelPath.clear();
        BackendPreference backendPref = BackendPreference::Auto;
        bool preferDirectML = false;
        {
            QMutexLocker cfgLocker(&m_configMutex);
            backendPref = m_backendPref;
            preferDirectML = m_preferDirectML;
        }
        if (!forceCpu && preferDirectML && backendPref == BackendPreference::Auto) {
            // Retry once explicitly on CPU if DirectML threw during Session construction.
            notifyDirectMlFallbackLocked(QString::fromUtf8(ex.what()));
            return ensureSessionInitialized(targetModelPath, true);
        }
        m_backend.store(static_cast<uint8_t>(ExecutionBackend::None),
                std::memory_order_release);
        return false;
    } catch (const std::exception& ex) {
        kLogger.warning() << "Exception during ONNX session init:" << ex.what();
        m_pSession.reset();
        m_loadedModelPath.clear();
        m_backend.store(static_cast<uint8_t>(ExecutionBackend::None),
                std::memory_order_release);
        return false;
    }
#endif
}

bool OnnxDrumsSeparator::runInference44k(
        const float* pMixStereo44k,
        SINT frames44k,
        AiStemMode mode,
        bool includeOtherStem,
        std::vector<float>* pOutDrumsStereo44k,
        std::array<std::vector<float>, 4>* pOutFourStems44k,
        QString* pOutError) {
#ifndef __GROOVE_AI_STEMS__
    Q_UNUSED(pMixStereo44k);
    Q_UNUSED(frames44k);
    Q_UNUSED(mode);
    Q_UNUSED(includeOtherStem);
    Q_UNUSED(pOutDrumsStereo44k);
    Q_UNUSED(pOutFourStems44k);
    Q_UNUSED(pOutError);
    return false;
#else
    if (!m_pSession || pMixStereo44k == nullptr || frames44k <= 0) {
        return false;
    }
    if (mode == AiStemMode::TwoStem && pOutDrumsStereo44k == nullptr) {
        return false;
    }
    if (mode == AiStemMode::FourStem && pOutFourStems44k == nullptr) {
        return false;
    }

    const SINT segFrames = m_modelSegmentFrames;
    const SINT copyFrames = std::min(frames44k, segFrames);
    if (m_planarInput.size() != static_cast<std::size_t>(2) * segFrames) {
        m_planarInput.assign(static_cast<std::size_t>(2) * segFrames, 0.0f);
    } else {
        std::fill(m_planarInput.begin(), m_planarInput.end(), 0.0f);
    }

    // Interleaved [L0, R0, L1, R1, ...] -> planar [1, 2, segFrames]
    float* pInL = m_planarInput.data();
    float* pInR = m_planarInput.data() + segFrames;
    for (SINT i = 0; i < copyFrames; ++i) {
        pInL[i] = pMixStereo44k[static_cast<std::size_t>(i) * 2];
        pInR[i] = pMixStereo44k[static_cast<std::size_t>(i) * 2 + 1];
    }

    try {
        Ort::MemoryInfo memInfo =
                Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        const std::array<int64_t, 3> inputShape = {1, 2, static_cast<int64_t>(segFrames)};
        Ort::Value inputTensor = Ort::Value::CreateTensor<float>(
                memInfo,
                m_planarInput.data(),
                m_planarInput.size(),
                inputShape.data(),
                inputShape.size());

        const char* inputNames[] = {m_inputName.c_str()};
        const char* outputNames[] = {m_outputName.c_str()};

        auto outputs = m_pSession->Run(
                Ort::RunOptions{nullptr},
                inputNames,
                &inputTensor,
                1,
                outputNames,
                1);
        if (outputs.empty() || !outputs[0].IsTensor()) {
            kLogger.warning() << "ONNX session returned no valid output tensor.";
            return false;
        }

        const auto outInfo = outputs[0].GetTensorTypeAndShapeInfo();
        const auto outShape = outInfo.GetShape();
        const float* pOutData = outputs[0].GetTensorData<float>();
        if (pOutData == nullptr) {
            return false;
        }

        if (mode == AiStemMode::FourStem) {
            if (outShape.size() != 4 || outShape[1] < 4 || outShape[2] != 2 || outShape[3] <= 0) {
                kLogger.warning() << "4-stem model output tensor shape invalid:"
                                  << "rank=" << outShape.size()
                                  << "stems=" << (outShape.size() > 1 ? outShape[1] : 0);
                return false;
            }
            const SINT outFrames = static_cast<SINT>(outShape[3]);
            const SINT validFrames = std::min(frames44k, outFrames);
            const std::size_t stemStride = static_cast<std::size_t>(2) * outFrames;

            // Demucs output order: [0=drums, 1=bass, 2=other, 3=vocals]
            for (int s = 0; s < 4; ++s) {
                auto& dstVec = (*pOutFourStems44k)[static_cast<std::size_t>(s)];
                if (!includeOtherStem && s == 2) {
                    dstVec.clear();
                    continue;
                }
                const std::size_t stemBase = static_cast<std::size_t>(s) * stemStride;
                const float* pStemL = pOutData + stemBase;
                const float* pStemR = pOutData + stemBase + outFrames;
                const std::size_t dstSamples = static_cast<std::size_t>(frames44k) * 2;
                dstVec.resize(dstSamples);
                float* pDst = dstVec.data();
                for (SINT i = 0; i < validFrames; ++i) {
                    pDst[static_cast<std::size_t>(i) * 2] = pStemL[i];
                    pDst[static_cast<std::size_t>(i) * 2 + 1] = pStemR[i];
                }
                if (validFrames < frames44k) {
                    std::memset(pDst + static_cast<std::size_t>(validFrames) * 2,
                            0,
                            static_cast<std::size_t>(frames44k - validFrames) * 2 * sizeof(float));
                }
                if (!validateFiniteSamples(pDst, dstSamples)) {
                    return false;
                }
            }
            return true;
        }

        SINT outFrames = 0;
        const float* pDrumsL = nullptr;
        const float* pDrumsR = nullptr;

        if (outShape.size() == 4 && outShape[1] >= 1 && outShape[2] == 2 && outShape[3] > 0) {
            // [1, numStems(4), 2, T] -> drums at stem index 0
            outFrames = static_cast<SINT>(outShape[3]);
            const std::size_t stemStride = static_cast<std::size_t>(2) * outFrames;
            const std::size_t stemBase = static_cast<std::size_t>(m_drumsStemIdx) * stemStride;
            pDrumsL = pOutData + stemBase;
            pDrumsR = pOutData + stemBase + outFrames;
        } else if (outShape.size() == 3 && outShape[1] == 2 && outShape[2] > 0) {
            // [1, 2, T]
            outFrames = static_cast<SINT>(outShape[2]);
            pDrumsL = pOutData;
            pDrumsR = pOutData + outFrames;
        } else {
            kLogger.warning() << "Unexpected ONNX output tensor rank:" << outShape.size();
            return false;
        }

        const SINT validFrames = std::min(frames44k, outFrames);
        pOutDrumsStereo44k->assign(static_cast<std::size_t>(frames44k) * 2, 0.0f);
        float* pDst = pOutDrumsStereo44k->data();
        for (SINT i = 0; i < validFrames; ++i) {
            pDst[static_cast<std::size_t>(i) * 2] = pDrumsL[i];
            pDst[static_cast<std::size_t>(i) * 2 + 1] = pDrumsR[i];
        }

        return validateFiniteSamples(pDst, pOutDrumsStereo44k->size());
    } catch (const Ort::Exception& ex) {
        kLogger.warning() << "ONNX Runtime inference failed:" << ex.what();
        if (pOutError) {
            *pOutError = QString::fromUtf8(ex.what());
        }
        return false;
    } catch (const std::exception& ex) {
        kLogger.warning() << "Inference exception:" << ex.what();
        if (pOutError) {
            *pOutError = QString::fromUtf8(ex.what());
        }
        return false;
    }
#endif
}

SeparatorChunkResult OnnxDrumsSeparator::separateWindow(
        const float* pMixStereo,
        SINT numFrames,
        int inputSampleRate,
        const std::atomic<bool>& cancelFlag) {
    return separateWindow(
            pMixStereo, numFrames, inputSampleRate, AiStemMode::TwoStem, cancelFlag, true);
}

SeparatorChunkResult OnnxDrumsSeparator::separateWindow(
        const float* pMixStereo,
        SINT numFrames,
        int inputSampleRate,
        AiStemMode mode,
        const std::atomic<bool>& cancelFlag) {
    return separateWindow(
            pMixStereo, numFrames, inputSampleRate, mode, cancelFlag, true);
}

SeparatorChunkResult OnnxDrumsSeparator::separateWindow(
        const float* pMixStereo,
        SINT numFrames,
        int inputSampleRate,
        AiStemMode mode,
        const std::atomic<bool>& cancelFlag,
        bool includeOtherStem) {
    SeparatorChunkResult result;
    result.mode = mode;
#ifndef __GROOVE_AI_STEMS__
    Q_UNUSED(pMixStereo);
    Q_UNUSED(numFrames);
    Q_UNUSED(inputSampleRate);
    Q_UNUSED(cancelFlag);
    Q_UNUSED(includeOtherStem);
    return result;
#else
    QString targetModelPath;
    BackendPreference backendPref = BackendPreference::Auto;
    {
        QMutexLocker cfgLocker(&m_configMutex);
        targetModelPath = (mode == AiStemMode::FourStem) ? m_fourStemModelPath : m_modelPath;
        backendPref = m_backendPref;
    }
    if (pMixStereo == nullptr || numFrames <= 0 || inputSampleRate <= 0 ||
            targetModelPath.isEmpty() || cancelFlag.load(std::memory_order_acquire)) {
        return result;
    }

    QMutexLocker locker(&m_sessionMutex);
    if (m_pendingSessionRelease.exchange(false, std::memory_order_acq_rel)) {
        releaseSessionLocked();
    }
    // Drain any deferred release requested mid-inference AFTER resampling and
    // computing `result.usedCpuFallback`, and BEFORE `locker` unlocks m_sessionMutex.
    struct PendingReleaseGuard {
        OnnxDrumsSeparator* self;
        ~PendingReleaseGuard() {
            if (self->m_pendingSessionRelease.exchange(false, std::memory_order_acq_rel)) {
                self->releaseSessionLocked();
            }
        }
    } pendingReleaseGuard{this};
    if (!ensureSessionInitialized(targetModelPath, false)) {
        return result;
    }
    if (cancelFlag.load(std::memory_order_acquire)) {
        return result;
    }

    const int modelSr = modelSampleRate();
    const bool direct44k = (inputSampleRate == modelSr);
    const SINT frames44k = direct44k
            ? numFrames
            : static_cast<SINT>(std::llround(
                      static_cast<double>(numFrames) * modelSr / inputSampleRate));
    if (frames44k <= 0) {
        return result;
    }

    const float* pInput44k = pMixStereo;
    if (!direct44k) {
        if (!resampleStereoZeroPhaseInto(
                    pMixStereo,
                    numFrames,
                    inputSampleRate,
                    modelSr,
                    frames44k,
                    &m_resampledInScratch,
                    &m_resamplePadScratch,
                    &m_resampleOutScratch,
                    &m_swrIn) ||
                m_resampledInScratch.size() != static_cast<std::size_t>(frames44k) * 2) {
            return result;
        }
        pInput44k = m_resampledInScratch.data();
    }

    if (cancelFlag.load(std::memory_order_acquire)) {
        return result;
    }

    // Write directly into `result` when inputSampleRate == 44.1 kHz to avoid a
    // redundant 2.8-8.4 MB deep copy on every chunk (S4).
    std::vector<float>* pDrumsOut44k = direct44k ? &result.drumsStereo : &m_drums44kScratch;
    std::array<std::vector<float>, 4>* pStemsOut44k =
            direct44k ? &result.stemsStereo : &m_stems44kScratch;

    QString inferErr;
    bool inferOk = runInference44k(
            pInput44k,
            frames44k,
            mode,
            includeOtherStem,
            pDrumsOut44k,
            pStemsOut44k,
            &inferErr);

    // If DirectML failed or produced NaN/Inf in Auto mode, persist the GPU+driver
    // fallback fingerprint and retry once on CPU so future startups skip the ~14 s TDR.
    if (!inferOk && activeBackend() == ExecutionBackend::DirectML &&
            backendPref == BackendPreference::Auto) {
        const QString reason = inferErr.isEmpty()
                ? QStringLiteral("DirectML produced non-finite output samples")
                : inferErr;
        kLogger.warning()
                << "DirectML inference failed or produced non-finite samples (" << reason
                << "); persisting GPU fallback and retrying chunk on CPU.";
        m_pSession.reset();
        m_loadedModelPath.clear();
        notifyDirectMlFallbackLocked(reason);
        if (!cancelFlag.load(std::memory_order_acquire) &&
                ensureSessionInitialized(targetModelPath, true)) {
            inferOk = runInference44k(
                    pInput44k,
                    frames44k,
                    mode,
                    includeOtherStem,
                    pDrumsOut44k,
                    pStemsOut44k);
        }
    }

    if (!inferOk || cancelFlag.load(std::memory_order_acquire)) {
        result.drumsStereo.clear();
        for (auto& v : result.stemsStereo) {
            v.clear();
        }
        return result;
    }

    if (mode == AiStemMode::FourStem) {
        if (!direct44k) {
            for (int s = 0; s < 4; ++s) {
                if (!includeOtherStem && s == 2) {
                    continue;
                }
                if (cancelFlag.load(std::memory_order_acquire)) {
                    for (auto& v : result.stemsStereo) {
                        v.clear();
                    }
                    return result;
                }
                const auto& src44k = m_stems44kScratch[static_cast<std::size_t>(s)];
                auto& dstOut = result.stemsStereo[static_cast<std::size_t>(s)];
                if (!resampleStereoZeroPhaseInto(
                            src44k.data(),
                            frames44k,
                            modelSr,
                            inputSampleRate,
                            numFrames,
                            &dstOut,
                            &m_resamplePadScratch,
                            &m_resampleOutScratch,
                            &m_swrOut) ||
                        dstOut.size() != static_cast<std::size_t>(numFrames) * 2 ||
                        !validateFiniteSamples(dstOut.data(), dstOut.size())) {
                    for (auto& v : result.stemsStereo) {
                        v.clear();
                    }
                    return result;
                }
            }
        }
    } else {
        if (!direct44k) {
            if (!resampleStereoZeroPhaseInto(
                        m_drums44kScratch.data(),
                        frames44k,
                        modelSr,
                        inputSampleRate,
                        numFrames,
                        &result.drumsStereo,
                        &m_resamplePadScratch,
                        &m_resampleOutScratch,
                        &m_swrOut) ||
                    result.drumsStereo.size() != static_cast<std::size_t>(numFrames) * 2 ||
                    !validateFiniteSamples(result.drumsStereo.data(), result.drumsStereo.size())) {
                result.drumsStereo.clear();
                return result;
            }
        }
    }

    result.ok = true;
    result.usedCpuFallback = (activeBackend() == ExecutionBackend::CpuFallback);
    return result;
#endif
}

} // namespace mixxx::groove::ai
