#pragma once

#include <QList>
#include <QNetworkAccessManager>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QVector>
#include <memory>

class QFile;
class QNetworkReply;

namespace mixxx::groove::ai {

enum class AiModelId {
    TwoStemDrums = 0,
    FourStemFull = 1,
};

struct AiModelSpec {
    AiModelId id = AiModelId::FourStemFull;
    QString key;
    QString displayName;
    QString fileName;
    QString downloadUrl;
    qint64 expectedSizeBytes = 0;
    QString sha256Hex;
    QString sourceRepo;
};

/// Asynchronous, streaming-to-disk HTTP(S) downloader for Drum Swap ONNX
/// stem models. Uses zero large in-memory buffers (safe on 8 GB RAM systems),
/// supports HTTP redirects, `Range` resume via `.part` files, free-space
/// checks, SHA-256 verification, and atomic rename on completion.
class AiModelDownloader : public QObject {
    Q_OBJECT
  public:
    enum class State {
        Idle,
        Downloading,
        Verifying,
    };

    explicit AiModelDownloader(QObject* pParent = nullptr);
    ~AiModelDownloader() override;

    static QVector<AiModelSpec> defaultCatalog();
    static AiModelSpec specFor(AiModelId id);
    static QString partFilePath(const QString& targetDir, const QString& fileName);
    static QString finalFilePath(const QString& targetDir, const QString& fileName);
    static qint64 existingPartSize(const QString& targetDir, const QString& fileName);

    State state() const noexcept {
        return m_state;
    }
    bool isBusy() const noexcept {
        return m_state != State::Idle;
    }
    bool isModelQueuedOrActive(AiModelId id) const;
    AiModelId activeModelId() const noexcept {
        return m_activeJob.spec.id;
    }
    QString activeFileName() const {
        return m_activeJob.spec.fileName;
    }
    int pendingCount() const noexcept {
        return static_cast<int>(m_queue.size());
    }
    qint64 bytesReceived() const noexcept {
        return m_bytesReceived;
    }
    qint64 bytesTotal() const noexcept {
        return m_bytesTotal;
    }
    qint64 bytesPerSecond() const noexcept {
        return m_bytesPerSecond;
    }
    QString lastError() const {
        return m_lastError;
    }

    /// Enqueue a model from the default catalog into `targetDir`.
    /// Returns false if the model is already active or queued.
    bool enqueueModel(AiModelId id, const QString& targetDir);

    /// Enqueue an explicit spec (also used by unit tests with local HTTP servers).
    /// Returns false if a job for the same model id is already active or queued.
    bool enqueue(const AiModelSpec& spec, const QString& targetDir);

    /// Cancel the active download and clear pending items.
    /// If `deletePartial` is false (default), keeps the `.part` file for resume.
    void cancel(bool deletePartial = false);

  signals:
    void stateChanged();
    void progressChanged(AiModelId id, qint64 bytesReceived, qint64 bytesTotal);
    void modelCompleted(AiModelId id, const QString& finalPath);
    void downloadFailed(AiModelId id, const QString& errorMessage);
    void allFinished(int succeededCount, int failedCount, bool canceled);

  private slots:
    void slotReadyRead();
    void slotDownloadProgress(qint64 received, qint64 total);
    void slotMetaDataChanged();
    void slotReplyFinished();

  private:
    struct Job {
        AiModelSpec spec;
        QString targetDir;
        bool retriedWithoutRange = false;
    };

    void startNextJob();
    void startActiveRequest(bool allowResume);
    void openPartFileIfNeeded(int httpStatus);
    bool verifyAndInstallFile(QString* pErrorOut);
    static QString computeFileSha256Hex(const QString& filePath, QString* pErrorOut);
    static bool checkFreeDiskSpace(
            const QString& targetDir,
            qint64 bytesNeeded,
            QString* pErrorOut);
    void closePartFile();
    void finishActiveJobWithError(const QString& message, bool deletePart);
    void updateSpeedSample(qint64 currentTotalBytes);

    QNetworkAccessManager m_network;
    QPointer<QNetworkReply> m_pReply;
    std::unique_ptr<QFile> m_pPartFile;

    QList<Job> m_queue;
    Job m_activeJob;
    State m_state = State::Idle;
    bool m_destroying = false;
    bool m_canceled = false;
    bool m_headersProcessed = false;
    bool m_abortRequested = false;
    bool m_deletePartialOnCancel = false;

    qint64 m_resumeOffset = 0;
    qint64 m_bytesReceived = 0;
    qint64 m_bytesTotal = 0;
    qint64 m_bytesPerSecond = 0;
    qint64 m_speedWindowStartMs = 0;
    qint64 m_speedWindowStartBytes = 0;

    int m_succeededCount = 0;
    int m_failedCount = 0;
    QString m_lastError;
};

} // namespace mixxx::groove::ai
