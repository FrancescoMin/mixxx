#include "engine/groove/ai/aimodeldownloader.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QStorageInfo>
#include <QUrl>
#include <algorithm>

#include "moc_aimodeldownloader.cpp"
#include "util/logger.h"

namespace mixxx::groove::ai {

namespace {

const mixxx::Logger kLogger("AiModelDownloader");

constexpr qint64 kDiskSpaceMarginBytes = 32LL * 1024LL * 1024LL; // 32 MiB safety headroom
constexpr qint64 kHashChunkBytes = 1024LL * 1024LL;            // 1 MiB streaming buffer
constexpr qint64 kSpeedUpdateMinMs = 250;

QString formatMb(qint64 bytes) {
    const double mb = static_cast<double>(bytes) / (1024.0 * 1024.0);
    return QString::number(mb, 'f', 1) + QStringLiteral(" MB");
}

bool parseContentRangeStart(const QByteArray& headerValue, qint64* pStartOut) {
    // Expected format: "bytes <start>-<end>/<total|*>".
    static const QRegularExpression kRe(
            QStringLiteral("^bytes\\s+(\\d+)-(\\d+|\\*)/(\\d+|\\*)$"),
            QRegularExpression::CaseInsensitiveOption);
    const auto match = kRe.match(QString::fromLatin1(headerValue).trimmed());
    if (!match.hasMatch()) {
        return false;
    }
    bool ok = false;
    const qint64 start = match.captured(1).toLongLong(&ok);
    if (!ok || start < 0) {
        return false;
    }
    if (pStartOut) {
        *pStartOut = start;
    }
    return true;
}

} // namespace

AiModelDownloader::AiModelDownloader(QObject* pParent)
        : QObject(pParent) {
}

AiModelDownloader::~AiModelDownloader() {
    m_destroying = true;
    m_queue.clear();
    if (m_pReply) {
        m_pReply->disconnect(this);
        m_pReply->abort();
        m_pReply->deleteLater();
        m_pReply = nullptr;
    }
    closePartFile();
}

// static
QVector<AiModelSpec> AiModelDownloader::defaultCatalog() {
    return {
            AiModelSpec{
                    AiModelId::TwoStemDrums,
                    QStringLiteral("2s_drums"),
                    QStringLiteral("2-Stem Drums Specialist (HTDemucs FT)"),
                    QStringLiteral("htdemucs_ft_drums.onnx"),
                    QStringLiteral("https://huggingface.co/StemSplitio/htdemucs-ft-drums-onnx/resolve/main/htdemucs_ft_drums.onnx"),
                    316446953LL,
                    QStringLiteral("f76b68af36066e38885b369299b5032a861038f9b49da5aa6cf1c31cfa69cf27"),
                    QStringLiteral("StemSplitio/htdemucs-ft-drums-onnx"),
            },
            AiModelSpec{
                    AiModelId::FourStemFull,
                    QStringLiteral("4s_full"),
                    QStringLiteral("4-Stem Full Model (HTDemucs FP16 Weights)"),
                    QStringLiteral("htdemucs_fp16weights.onnx"),
                    QStringLiteral("https://huggingface.co/StemSplitio/htdemucs-onnx/resolve/main/htdemucs_fp16weights.onnx"),
                    165612636LL,
                    QStringLiteral("d05c269d0178d2a72ad484b10b11dd370193fc923201c3b27a99f848745db70a"),
                    QStringLiteral("StemSplitio/htdemucs-onnx"),
            },
    };
}

// static
AiModelSpec AiModelDownloader::specFor(AiModelId id) {
    const auto catalog = defaultCatalog();
    for (const auto& spec : catalog) {
        if (spec.id == id) {
            return spec;
        }
    }
    return catalog.last();
}

// static
QString AiModelDownloader::finalFilePath(const QString& targetDir, const QString& fileName) {
    return QDir(targetDir).filePath(fileName);
}

// static
QString AiModelDownloader::partFilePath(const QString& targetDir, const QString& fileName) {
    return QDir(targetDir).filePath(fileName + QStringLiteral(".part"));
}

// static
qint64 AiModelDownloader::existingPartSize(const QString& targetDir, const QString& fileName) {
    const QFileInfo fi(partFilePath(targetDir, fileName));
    return (fi.exists() && fi.isFile()) ? fi.size() : 0;
}

bool AiModelDownloader::isModelQueuedOrActive(AiModelId id) const {
    if (m_state != State::Idle && m_activeJob.spec.id == id) {
        return true;
    }
    for (const Job& job : m_queue) {
        if (job.spec.id == id) {
            return true;
        }
    }
    return false;
}

bool AiModelDownloader::enqueueModel(AiModelId id, const QString& targetDir) {
    return enqueue(specFor(id), targetDir);
}

bool AiModelDownloader::enqueue(const AiModelSpec& spec, const QString& targetDir) {
    if (spec.fileName.trimmed().isEmpty() || spec.downloadUrl.trimmed().isEmpty() ||
            targetDir.trimmed().isEmpty()) {
        m_lastError = tr("Invalid model download configuration.");
        emit downloadFailed(spec.id, m_lastError);
        return false;
    }
    if (isModelQueuedOrActive(spec.id)) {
        return false;
    }

    if (m_state == State::Idle && m_queue.isEmpty()) {
        m_succeededCount = 0;
        m_failedCount = 0;
        m_canceled = false;
        m_deletePartialOnCancel = false;
        m_lastError.clear();
    }

    Job job;
    job.spec = spec;
    job.targetDir = QDir::cleanPath(targetDir);
    m_queue.append(std::move(job));

    if (m_state == State::Idle) {
        startNextJob();
    } else {
        emit stateChanged();
    }
    return true;
}

void AiModelDownloader::cancel(bool deletePartial) {
    if (m_state == State::Idle && m_queue.isEmpty()) {
        return;
    }

    m_canceled = true;
    m_abortRequested = true;
    m_deletePartialOnCancel = deletePartial;
    m_queue.clear();

    const QString partPath = partFilePath(m_activeJob.targetDir, m_activeJob.spec.fileName);

    if (m_pReply) {
        m_pReply->abort();
        // `slotReplyFinished` will perform final cleanup & emit `allFinished`.
        return;
    }

    closePartFile();
    if (deletePartial) {
        QFile::remove(partPath);
    }
    m_state = State::Idle;
    m_bytesPerSecond = 0;
    m_abortRequested = false;
    m_deletePartialOnCancel = false;
    emit stateChanged();
    emit allFinished(m_succeededCount, m_failedCount, true);
}

void AiModelDownloader::startNextJob() {
    if (m_queue.isEmpty()) {
        m_state = State::Idle;
        m_bytesReceived = 0;
        m_bytesTotal = 0;
        m_bytesPerSecond = 0;
        emit stateChanged();
        emit allFinished(m_succeededCount, m_failedCount, m_canceled);
        return;
    }

    m_activeJob = m_queue.takeFirst();
    m_state = State::Downloading;
    m_abortRequested = false;
    m_headersProcessed = false;
    m_bytesPerSecond = 0;
    m_lastError.clear();

    QDir dir(m_activeJob.targetDir);
    if (!dir.exists() && !dir.mkpath(QStringLiteral("."))) {
        finishActiveJobWithError(
                tr("Could not create models folder:\n%1")
                        .arg(QDir::toNativeSeparators(m_activeJob.targetDir)),
                false);
        return;
    }

    startActiveRequest(true);
}

void AiModelDownloader::startActiveRequest(bool allowResume) {
    closePartFile();
    m_headersProcessed = false;
    m_resumeOffset = 0;

    const QString partPath = partFilePath(m_activeJob.targetDir, m_activeJob.spec.fileName);
    const QFileInfo partFi(partPath);
    if (allowResume && partFi.exists() && partFi.isFile() && partFi.size() > 0) {
        if (m_activeJob.spec.expectedSizeBytes > 0 &&
                partFi.size() == m_activeJob.spec.expectedSizeBytes) {
            // Already fully downloaded to .part — jump straight to verification!
            m_bytesReceived = partFi.size();
            m_bytesTotal = partFi.size();
            m_state = State::Verifying;
            emit stateChanged();
            QString verifyError;
            if (verifyAndInstallFile(&verifyError)) {
                const QString finalPath =
                        finalFilePath(m_activeJob.targetDir, m_activeJob.spec.fileName);
                ++m_succeededCount;
                kLogger.info() << "Verified existing partial model:" << finalPath;
                emit modelCompleted(m_activeJob.spec.id, finalPath);
                startNextJob();
                return;
            }
            // Corrupt partial file: delete and download cleanly from byte 0.
            kLogger.warning() << "Existing partial file failed verification, restarting:"
                              << verifyError;
            QFile::remove(partPath);
            m_state = State::Downloading;
        } else if (m_activeJob.spec.expectedSizeBytes > 0 &&
                partFi.size() > m_activeJob.spec.expectedSizeBytes) {
            QFile::remove(partPath);
        } else {
            m_resumeOffset = partFi.size();
        }
    }

    const qint64 remainingNeeded = m_activeJob.spec.expectedSizeBytes > 0
            ? std::max<qint64>(0, m_activeJob.spec.expectedSizeBytes - m_resumeOffset)
            : 0;
    QString spaceErr;
    if (remainingNeeded > 0 &&
            !checkFreeDiskSpace(m_activeJob.targetDir, remainingNeeded, &spaceErr)) {
        finishActiveJobWithError(spaceErr, false);
        return;
    }

    m_bytesReceived = m_resumeOffset;
    m_bytesTotal = m_activeJob.spec.expectedSizeBytes;
    m_speedWindowStartMs = QDateTime::currentMSecsSinceEpoch();
    m_speedWindowStartBytes = m_resumeOffset;

    const QUrl url(m_activeJob.spec.downloadUrl);
    QNetworkRequest req(url);
    req.setAttribute(
            QNetworkRequest::RedirectPolicyAttribute,
            QNetworkRequest::NoLessSafeRedirectPolicy);
    req.setRawHeader("User-Agent", "Mixxx-DrumSwap-ModelDownloader/1.0");
    if (m_resumeOffset > 0) {
        req.setRawHeader(
                "Range",
                QByteArrayLiteral("bytes=") + QByteArray::number(m_resumeOffset) + '-');
    }

    kLogger.info() << "Starting AI model download:" << m_activeJob.spec.fileName
                   << "from" << url.toString() << "offset=" << m_resumeOffset;

    m_pReply = m_network.get(req);
    connect(m_pReply,
            &QNetworkReply::metaDataChanged,
            this,
            &AiModelDownloader::slotMetaDataChanged);
    connect(m_pReply,
            &QNetworkReply::readyRead,
            this,
            &AiModelDownloader::slotReadyRead);
    connect(m_pReply,
            &QNetworkReply::downloadProgress,
            this,
            &AiModelDownloader::slotDownloadProgress);
    connect(m_pReply,
            &QNetworkReply::finished,
            this,
            &AiModelDownloader::slotReplyFinished);

    emit stateChanged();
    emit progressChanged(m_activeJob.spec.id, m_bytesReceived, m_bytesTotal);
}

void AiModelDownloader::openPartFileIfNeeded(int httpStatus) {
    if (m_headersProcessed || m_destroying || m_abortRequested) {
        return;
    }
    m_headersProcessed = true;

    const QString partPath = partFilePath(m_activeJob.targetDir, m_activeJob.spec.fileName);
    QIODevice::OpenMode openMode = QIODevice::WriteOnly | QIODevice::Truncate;

    if (m_resumeOffset > 0 && httpStatus == 206) {
        qint64 rangeStart = -1;
        const QByteArray contentRange = m_pReply
                ? m_pReply->rawHeader("Content-Range")
                : QByteArray();
        if (parseContentRangeStart(contentRange, &rangeStart) && rangeStart == m_resumeOffset) {
            openMode = QIODevice::WriteOnly | QIODevice::Append;
        } else {
            kLogger.warning() << "Unexpected Content-Range header:" << contentRange
                              << "— restarting from byte 0.";
            m_resumeOffset = 0;
            m_bytesReceived = 0;
            m_speedWindowStartBytes = 0;
            m_speedWindowStartMs = QDateTime::currentMSecsSinceEpoch();
        }
    } else if (m_resumeOffset > 0 && httpStatus == 200) {
        // Server ignored Range and sent full content: restart cleanly.
        kLogger.info() << "Server ignored Range header for" << m_activeJob.spec.fileName
                       << "— restarting download from byte 0.";
        m_resumeOffset = 0;
        m_bytesReceived = 0;
        m_speedWindowStartBytes = 0;
        m_speedWindowStartMs = QDateTime::currentMSecsSinceEpoch();
    }

    m_pPartFile = std::make_unique<QFile>(partPath);
    if (!m_pPartFile->open(openMode)) {
        const QString err = tr("Cannot write temporary file:\n%1\n%2")
                                    .arg(QDir::toNativeSeparators(partPath),
                                            m_pPartFile->errorString());
        m_pPartFile.reset();
        m_lastError = err;
        m_abortRequested = true;
        if (m_pReply) {
            m_pReply->abort();
        }
    }
}

void AiModelDownloader::slotMetaDataChanged() {
    if (!m_pReply || m_destroying || m_abortRequested) {
        return;
    }
    const int httpStatus =
            m_pReply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    // Skip redirect responses (3xx) — wait for the final target response.
    if (httpStatus >= 300 && httpStatus < 400) {
        return;
    }
    if (httpStatus == 200 || httpStatus == 206) {
        openPartFileIfNeeded(httpStatus);
    }
}

void AiModelDownloader::slotReadyRead() {
    if (!m_pReply || m_destroying || m_abortRequested) {
        return;
    }
    const int httpStatus =
            m_pReply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    if (httpStatus >= 400) {
        return;
    }
    if (!m_pPartFile) {
        openPartFileIfNeeded(httpStatus);
        if (!m_pPartFile) {
            return;
        }
    }

    const QByteArray chunk = m_pReply->readAll();
    if (chunk.isEmpty()) {
        return;
    }
    const qint64 written = m_pPartFile->write(chunk);
    if (written != chunk.size()) {
        m_lastError = tr("Disk write error while saving %1: %2")
                              .arg(m_activeJob.spec.fileName, m_pPartFile->errorString());
        m_abortRequested = true;
        m_pReply->abort();
        return;
    }

    m_bytesReceived += written;
    updateSpeedSample(m_bytesReceived);
    emit progressChanged(m_activeJob.spec.id, m_bytesReceived, m_bytesTotal);
}

void AiModelDownloader::slotDownloadProgress(qint64 received, qint64 total) {
    if (m_destroying || m_abortRequested) {
        return;
    }
    if (total > 0) {
        const qint64 fullTotal = m_resumeOffset + total;
        if (m_activeJob.spec.expectedSizeBytes > 0) {
            m_bytesTotal = m_activeJob.spec.expectedSizeBytes;
        } else {
            m_bytesTotal = fullTotal;
        }
    }
    const qint64 reported = std::max(m_bytesReceived, m_resumeOffset + received);
    updateSpeedSample(reported);
    emit progressChanged(m_activeJob.spec.id, reported, m_bytesTotal);
}

void AiModelDownloader::slotReplyFinished() {
    if (m_destroying) {
        return;
    }
    QNetworkReply* pReply = m_pReply;
    m_pReply = nullptr;
    if (!pReply) {
        return;
    }
    pReply->deleteLater();

    const int httpStatus =
            pReply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    const auto netErr = pReply->error();
    const QString netErrStr = pReply->errorString();

    // Flush any remaining bytes still buffered in the reply on success.
    if (!m_abortRequested && netErr == QNetworkReply::NoError && httpStatus < 400) {
        if (!m_pPartFile) {
            openPartFileIfNeeded(httpStatus);
        }
        const QByteArray tail = pReply->readAll();
        if (!tail.isEmpty() && m_pPartFile) {
            if (m_pPartFile->write(tail) != tail.size()) {
                m_lastError = tr("Disk write error while saving %1: %2")
                                      .arg(m_activeJob.spec.fileName,
                                              m_pPartFile->errorString());
                m_abortRequested = true;
            } else {
                m_bytesReceived += tail.size();
            }
        }
    }

    closePartFile();

    if (m_canceled) {
        if (m_deletePartialOnCancel) {
            QFile::remove(partFilePath(m_activeJob.targetDir, m_activeJob.spec.fileName));
        }
        m_state = State::Idle;
        m_bytesPerSecond = 0;
        m_abortRequested = false;
        m_deletePartialOnCancel = false;
        emit stateChanged();
        emit allFinished(m_succeededCount, m_failedCount, true);
        return;
    }

    if (m_abortRequested && !m_lastError.isEmpty()) {
        finishActiveJobWithError(m_lastError, false);
        return;
    }

    // Automatic recovery if server rejected a stale Range offset.
    if (httpStatus == 416 && m_resumeOffset > 0 && !m_activeJob.retriedWithoutRange) {
        kLogger.info() << "HTTP 416 on resume for" << m_activeJob.spec.fileName
                       << "— removing stale .part and retrying from byte 0.";
        QFile::remove(partFilePath(m_activeJob.targetDir, m_activeJob.spec.fileName));
        m_activeJob.retriedWithoutRange = true;
        startActiveRequest(false);
        return;
    }

    if (netErr != QNetworkReply::NoError || httpStatus >= 400) {
        const QString msg = httpStatus >= 400
                ? tr("HTTP %1 while downloading %2: %3")
                          .arg(httpStatus)
                          .arg(m_activeJob.spec.fileName, netErrStr)
                : tr("Download failed for %1: %2")
                          .arg(m_activeJob.spec.fileName, netErrStr);
        finishActiveJobWithError(msg, false);
        return;
    }

    m_state = State::Verifying;
    m_bytesPerSecond = 0;
    emit stateChanged();

    QString verifyError;
    if (!verifyAndInstallFile(&verifyError)) {
        finishActiveJobWithError(verifyError, true);
        return;
    }

    const QString finalPath =
            finalFilePath(m_activeJob.targetDir, m_activeJob.spec.fileName);
    ++m_succeededCount;
    kLogger.info() << "AI model downloaded and verified:" << finalPath;
    emit modelCompleted(m_activeJob.spec.id, finalPath);
    startNextJob();
}

bool AiModelDownloader::verifyAndInstallFile(QString* pErrorOut) {
    const QString partPath = partFilePath(m_activeJob.targetDir, m_activeJob.spec.fileName);
    const QString finalPath = finalFilePath(m_activeJob.targetDir, m_activeJob.spec.fileName);
    const QFileInfo partFi(partPath);
    if (!partFi.exists() || !partFi.isFile()) {
        if (pErrorOut) {
            *pErrorOut = tr("Downloaded temporary file is missing: %1")
                                 .arg(m_activeJob.spec.fileName);
        }
        return false;
    }

    if (m_activeJob.spec.expectedSizeBytes > 0 &&
            partFi.size() != m_activeJob.spec.expectedSizeBytes) {
        if (pErrorOut) {
            *pErrorOut = tr("Size mismatch for %1 (got %2, expected %3).")
                                 .arg(m_activeJob.spec.fileName,
                                         formatMb(partFi.size()),
                                         formatMb(m_activeJob.spec.expectedSizeBytes));
        }
        return false;
    }

    const QString expectedHash = m_activeJob.spec.sha256Hex.trimmed().toLower();
    if (!expectedHash.isEmpty()) {
        QString hashErr;
        const QString actualHash = computeFileSha256Hex(partPath, &hashErr);
        if (actualHash.isEmpty()) {
            if (pErrorOut) {
                *pErrorOut = hashErr;
            }
            return false;
        }
        if (actualHash != expectedHash) {
            if (pErrorOut) {
                *pErrorOut = tr("SHA-256 verification failed for %1. The file may be corrupted or modified.")
                                     .arg(m_activeJob.spec.fileName);
            }
            return false;
        }
    }

    // Safe atomic-like replace (Windows QFile::rename fails if destination exists).
    const QString backupPath = finalPath + QStringLiteral(".bak");
    bool hadExisting = false;
    if (QFile::exists(finalPath)) {
        QFile::remove(backupPath);
        if (!QFile::rename(finalPath, backupPath)) {
            if (pErrorOut) {
                *pErrorOut = tr("Could not replace existing model file (is it in use?):\n%1")
                                     .arg(QDir::toNativeSeparators(finalPath));
            }
            return false;
        }
        hadExisting = true;
    }

    if (!QFile::rename(partPath, finalPath)) {
        if (hadExisting) {
            QFile::rename(backupPath, finalPath);
        }
        if (pErrorOut) {
            *pErrorOut = tr("Could not finalize model file:\n%1")
                                 .arg(QDir::toNativeSeparators(finalPath));
        }
        return false;
    }

    if (hadExisting) {
        QFile::remove(backupPath);
    }
    return true;
}

// static
QString AiModelDownloader::computeFileSha256Hex(const QString& filePath, QString* pErrorOut) {
    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly)) {
        if (pErrorOut) {
            *pErrorOut = tr("Could not open %1 for verification: %2")
                                 .arg(QFileInfo(filePath).fileName(), file.errorString());
        }
        return {};
    }

    QCryptographicHash hasher(QCryptographicHash::Sha256);
    QByteArray buffer;
    buffer.resize(static_cast<int>(kHashChunkBytes));
    while (!file.atEnd()) {
        const qint64 readBytes = file.read(buffer.data(), kHashChunkBytes);
        if (readBytes < 0) {
            if (pErrorOut) {
                *pErrorOut = tr("Read error while verifying %1: %2")
                                     .arg(QFileInfo(filePath).fileName(), file.errorString());
            }
            return {};
        }
        if (readBytes > 0) {
            hasher.addData(QByteArrayView(buffer.constData(), readBytes));
        }
    }
    return QString::fromLatin1(hasher.result().toHex()).toLower();
}

// static
bool AiModelDownloader::checkFreeDiskSpace(
        const QString& targetDir,
        qint64 bytesNeeded,
        QString* pErrorOut) {
    QStorageInfo storage(targetDir);
    if (!storage.isValid() || !storage.isReady()) {
        // Don't block download if platform cannot report free space cleanly.
        return true;
    }
    const qint64 requiredWithMargin = bytesNeeded + kDiskSpaceMarginBytes;
    const qint64 available = storage.bytesAvailable();
    if (available >= 0 && available < requiredWithMargin) {
        if (pErrorOut) {
            *pErrorOut = tr("Not enough free disk space in %1 (available: %2, needed: %3).")
                                 .arg(QDir::toNativeSeparators(storage.rootPath()),
                                         formatMb(available),
                                         formatMb(requiredWithMargin));
        }
        return false;
    }
    return true;
}

void AiModelDownloader::closePartFile() {
    if (m_pPartFile) {
        if (m_pPartFile->isOpen()) {
            m_pPartFile->flush();
            m_pPartFile->close();
        }
        m_pPartFile.reset();
    }
}

void AiModelDownloader::finishActiveJobWithError(const QString& message, bool deletePart) {
    closePartFile();
    if (deletePart) {
        QFile::remove(partFilePath(m_activeJob.targetDir, m_activeJob.spec.fileName));
    }
    m_lastError = message;
    ++m_failedCount;
    kLogger.warning() << "AI model download error:" << message;
    emit downloadFailed(m_activeJob.spec.id, message);
    startNextJob();
}

void AiModelDownloader::updateSpeedSample(qint64 currentTotalBytes) {
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    const qint64 elapsedMs = nowMs - m_speedWindowStartMs;
    if (elapsedMs < kSpeedUpdateMinMs) {
        return;
    }
    const qint64 deltaBytes = std::max<qint64>(0, currentTotalBytes - m_speedWindowStartBytes);
    m_bytesPerSecond = (deltaBytes * 1000LL) / std::max<qint64>(1, elapsedMs);
    m_speedWindowStartMs = nowMs;
    m_speedWindowStartBytes = currentTotalBytes;
}

} // namespace mixxx::groove::ai
