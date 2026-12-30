#include <gtest/gtest.h>

#include <QByteArray>
#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QHostAddress>
#include <QRegularExpression>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTimer>
#include <functional>

#include "engine/groove/ai/aimodeldownloader.h"

namespace {

using namespace mixxx::groove::ai;

QString sha256HexOf(const QByteArray& data) {
    return QString::fromLatin1(
            QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex())
            .toLower();
}

QByteArray makeDeterministicPayload(int sizeBytes) {
    QByteArray out;
    out.resize(sizeBytes);
    for (int i = 0; i < sizeBytes; ++i) {
        out[i] = static_cast<char>((i * 37 + 13) & 0xFF);
    }
    return out;
}

bool waitForAllFinished(AiModelDownloader& downloader, int timeoutMs = 5000) {
    if (!downloader.isBusy()) {
        return true;
    }
    QEventLoop loop;
    QTimer timer;
    timer.setSingleShot(true);
    QObject::connect(&downloader, &AiModelDownloader::allFinished, &loop, &QEventLoop::quit);
    QObject::connect(&timer, &QTimer::timeout, &loop, &QEventLoop::quit);
    timer.start(timeoutMs);
    loop.exec();
    return !downloader.isBusy();
}

class LocalHttpServer {
  public:
    using Handler = std::function<void(
            QTcpSocket* pSocket,
            const QString& path,
            const QByteArray& rangeHeader)>;

    explicit LocalHttpServer(Handler handler)
            : m_handler(std::move(handler)) {
        EXPECT_TRUE(m_server.listen(QHostAddress::LocalHost, 0));
        QObject::connect(&m_server, &QTcpServer::newConnection, &m_server, [this]() {
            while (QTcpSocket* pSock = m_server.nextPendingConnection()) {
                auto buf = std::make_shared<QByteArray>();
                QObject::connect(pSock, &QTcpSocket::readyRead, pSock, [this, pSock, buf]() {
                    buf->append(pSock->readAll());
                    const int headerEnd = buf->indexOf("\r\n\r\n");
                    if (headerEnd < 0) {
                        return;
                    }
                    const QByteArray rawHeaders = buf->left(headerEnd);
                    buf->clear();

                    const QList<QByteArray> lines = rawHeaders.split('\n');
                    if (lines.isEmpty()) {
                        pSock->disconnectFromHost();
                        return;
                    }
                    const QList<QByteArray> reqParts = lines.first().trimmed().split(' ');
                    const QString path = reqParts.size() >= 2
                            ? QString::fromLatin1(reqParts[1])
                            : QStringLiteral("/");
                    QByteArray rangeHeader;
                    for (int i = 1; i < lines.size(); ++i) {
                        const QByteArray line = lines[i].trimmed();
                        if (line.toLower().startsWith("range:")) {
                            rangeHeader = line.mid(6).trimmed();
                        }
                    }
                    m_handler(pSock, path, rangeHeader);
                });
                QObject::connect(pSock, &QTcpSocket::disconnected, pSock, &QTcpSocket::deleteLater);
            }
        });
    }

    QString urlFor(const QString& path) const {
        return QStringLiteral("http://127.0.0.1:%1%2")
                .arg(m_server.serverPort())
                .arg(path);
    }

  private:
    QTcpServer m_server;
    Handler m_handler;
};

void sendHttpResponse(
        QTcpSocket* pSock,
        const QByteArray& statusLine,
        const QByteArray& body,
        const QList<QByteArray>& extraHeaders = {}) {
    QByteArray resp;
    resp.append("HTTP/1.1 " + statusLine + "\r\n");
    resp.append("Connection: close\r\n");
    resp.append("Content-Length: " + QByteArray::number(body.size()) + "\r\n");
    for (const QByteArray& h : extraHeaders) {
        resp.append(h + "\r\n");
    }
    resp.append("\r\n");
    resp.append(body);
    pSock->write(resp);
    pSock->flush();
    pSock->disconnectFromHost();
}

} // namespace

TEST(AiModelDownloaderTest, DefaultCatalogHasValidSpecs) {
    const auto catalog = AiModelDownloader::defaultCatalog();
    ASSERT_EQ(catalog.size(), 2);

    const QRegularExpression shaRe(QStringLiteral("^[0-9a-f]{64}$"));
    for (const auto& spec : catalog) {
        EXPECT_FALSE(spec.fileName.isEmpty());
        EXPECT_TRUE(spec.downloadUrl.startsWith(QStringLiteral("https://")));
        EXPECT_GT(spec.expectedSizeBytes, 0);
        EXPECT_TRUE(shaRe.match(spec.sha256Hex).hasMatch());
    }

    const auto s2 = AiModelDownloader::specFor(AiModelId::TwoStemDrums);
    const auto s4 = AiModelDownloader::specFor(AiModelId::FourStemFull);
    EXPECT_EQ(s2.fileName, QStringLiteral("htdemucs_ft_drums.onnx"));
    EXPECT_EQ(s2.expectedSizeBytes, 316446953LL);
    EXPECT_EQ(s4.fileName, QStringLiteral("htdemucs_fp16weights.onnx"));
    EXPECT_EQ(s4.expectedSizeBytes, 165612636LL);
}

TEST(AiModelDownloaderTest, DownloadFollowsRedirectAndVerifiesSha256) {
    QTemporaryDir tmpDir;
    ASSERT_TRUE(tmpDir.isValid());

    const QByteArray payload = makeDeterministicPayload(4096);
    bool sawRedirect = false;

    LocalHttpServer server([&](QTcpSocket* pSock, const QString& path, const QByteArray&) {
        if (path == QStringLiteral("/redirect")) {
            sawRedirect = true;
            sendHttpResponse(
                    pSock,
                    "302 Found",
                    {},
                    {"Location: /actual.onnx"});
            return;
        }
        sendHttpResponse(pSock, "200 OK", payload);
    });

    AiModelSpec spec;
    spec.id = AiModelId::FourStemFull;
    spec.fileName = QStringLiteral("test_model.onnx");
    spec.downloadUrl = server.urlFor(QStringLiteral("/redirect"));
    spec.expectedSizeBytes = payload.size();
    spec.sha256Hex = sha256HexOf(payload);

    AiModelDownloader dl;
    QSignalSpy completedSpy(&dl, &AiModelDownloader::modelCompleted);
    QSignalSpy failedSpy(&dl, &AiModelDownloader::downloadFailed);
    QSignalSpy finishedSpy(&dl, &AiModelDownloader::allFinished);

    ASSERT_TRUE(dl.enqueue(spec, tmpDir.path()));
    ASSERT_TRUE(waitForAllFinished(dl));

    EXPECT_TRUE(sawRedirect);
    EXPECT_EQ(failedSpy.count(), 0);
    ASSERT_EQ(completedSpy.count(), 1);
    ASSERT_EQ(finishedSpy.count(), 1);
    EXPECT_EQ(finishedSpy.first().at(0).toInt(), 1);
    EXPECT_EQ(finishedSpy.first().at(1).toInt(), 0);
    EXPECT_FALSE(finishedSpy.first().at(2).toBool());

    const QString finalPath = AiModelDownloader::finalFilePath(tmpDir.path(), spec.fileName);
    EXPECT_FALSE(QFile::exists(AiModelDownloader::partFilePath(tmpDir.path(), spec.fileName)));
    QFile f(finalPath);
    ASSERT_TRUE(f.open(QIODevice::ReadOnly));
    EXPECT_EQ(f.readAll(), payload);
}

TEST(AiModelDownloaderTest, ResumeWithPartialContent206) {
    QTemporaryDir tmpDir;
    ASSERT_TRUE(tmpDir.isValid());

    const QByteArray payload = makeDeterministicPayload(8192);
    constexpr int kPrefixLen = 3000;

    const QString partPath =
            AiModelDownloader::partFilePath(tmpDir.path(), QStringLiteral("resume.onnx"));
    {
        QFile pf(partPath);
        ASSERT_TRUE(pf.open(QIODevice::WriteOnly | QIODevice::Truncate));
        pf.write(payload.left(kPrefixLen));
    }

    QByteArray observedRange;
    LocalHttpServer server([&](QTcpSocket* pSock, const QString&, const QByteArray& range) {
        observedRange = range;
        const QByteArray tail = payload.mid(kPrefixLen);
        const QByteArray contentRange = QByteArrayLiteral("bytes ") +
                QByteArray::number(kPrefixLen) + '-' +
                QByteArray::number(payload.size() - 1) + '/' +
                QByteArray::number(payload.size());
        sendHttpResponse(
                pSock,
                "206 Partial Content",
                tail,
                {"Content-Range: " + contentRange});
    });

    AiModelSpec spec;
    spec.id = AiModelId::TwoStemDrums;
    spec.fileName = QStringLiteral("resume.onnx");
    spec.downloadUrl = server.urlFor(QStringLiteral("/resume.onnx"));
    spec.expectedSizeBytes = payload.size();
    spec.sha256Hex = sha256HexOf(payload);

    AiModelDownloader dl;
    QSignalSpy completedSpy(&dl, &AiModelDownloader::modelCompleted);
    ASSERT_TRUE(dl.enqueue(spec, tmpDir.path()));
    ASSERT_TRUE(waitForAllFinished(dl));

    EXPECT_EQ(observedRange, QByteArrayLiteral("bytes=3000-"));
    ASSERT_EQ(completedSpy.count(), 1);

    QFile f(AiModelDownloader::finalFilePath(tmpDir.path(), spec.fileName));
    ASSERT_TRUE(f.open(QIODevice::ReadOnly));
    EXPECT_EQ(f.readAll(), payload);
}

TEST(AiModelDownloaderTest, FallbackWhenServerIgnoresRange) {
    QTemporaryDir tmpDir;
    ASSERT_TRUE(tmpDir.isValid());

    const QByteArray payload = makeDeterministicPayload(4096);
    const QString partPath =
            AiModelDownloader::partFilePath(tmpDir.path(), QStringLiteral("norange.onnx"));
    {
        QFile pf(partPath);
        ASSERT_TRUE(pf.open(QIODevice::WriteOnly | QIODevice::Truncate));
        pf.write(QByteArray(1000, 'X'));
    }

    LocalHttpServer server([&](QTcpSocket* pSock, const QString&, const QByteArray&) {
        sendHttpResponse(pSock, "200 OK", payload);
    });

    AiModelSpec spec;
    spec.id = AiModelId::FourStemFull;
    spec.fileName = QStringLiteral("norange.onnx");
    spec.downloadUrl = server.urlFor(QStringLiteral("/norange.onnx"));
    spec.expectedSizeBytes = payload.size();
    spec.sha256Hex = sha256HexOf(payload);

    AiModelDownloader dl;
    QSignalSpy completedSpy(&dl, &AiModelDownloader::modelCompleted);
    ASSERT_TRUE(dl.enqueue(spec, tmpDir.path()));
    ASSERT_TRUE(waitForAllFinished(dl));

    ASSERT_EQ(completedSpy.count(), 1);
    QFile f(AiModelDownloader::finalFilePath(tmpDir.path(), spec.fileName));
    ASSERT_TRUE(f.open(QIODevice::ReadOnly));
    EXPECT_EQ(f.readAll(), payload);
}

TEST(AiModelDownloaderTest, Sha256MismatchDeletesPartFile) {
    QTemporaryDir tmpDir;
    ASSERT_TRUE(tmpDir.isValid());

    const QByteArray payload = makeDeterministicPayload(2048);
    QByteArray corrupted = payload;
    corrupted[100] = static_cast<char>(corrupted[100] ^ 0xFF);

    LocalHttpServer server([&](QTcpSocket* pSock, const QString&, const QByteArray&) {
        sendHttpResponse(pSock, "200 OK", corrupted);
    });

    AiModelSpec spec;
    spec.id = AiModelId::FourStemFull;
    spec.fileName = QStringLiteral("badhash.onnx");
    spec.downloadUrl = server.urlFor(QStringLiteral("/badhash.onnx"));
    spec.expectedSizeBytes = payload.size();
    spec.sha256Hex = sha256HexOf(payload);

    AiModelDownloader dl;
    QSignalSpy failedSpy(&dl, &AiModelDownloader::downloadFailed);
    QSignalSpy completedSpy(&dl, &AiModelDownloader::modelCompleted);
    ASSERT_TRUE(dl.enqueue(spec, tmpDir.path()));
    ASSERT_TRUE(waitForAllFinished(dl));

    EXPECT_EQ(completedSpy.count(), 0);
    ASSERT_EQ(failedSpy.count(), 1);
    EXPECT_FALSE(QFile::exists(AiModelDownloader::partFilePath(tmpDir.path(), spec.fileName)));
    EXPECT_FALSE(QFile::exists(AiModelDownloader::finalFilePath(tmpDir.path(), spec.fileName)));
}

TEST(AiModelDownloaderTest, Http416RetriesOnceFromZero) {
    QTemporaryDir tmpDir;
    ASSERT_TRUE(tmpDir.isValid());

    const QByteArray payload = makeDeterministicPayload(2048);
    const QString partPath =
            AiModelDownloader::partFilePath(tmpDir.path(), QStringLiteral("stale416.onnx"));
    {
        QFile pf(partPath);
        ASSERT_TRUE(pf.open(QIODevice::WriteOnly | QIODevice::Truncate));
        pf.write(QByteArray(5000, 'Z'));
    }

    int requestCount = 0;
    LocalHttpServer server([&](QTcpSocket* pSock, const QString&, const QByteArray& range) {
        ++requestCount;
        if (!range.isEmpty()) {
            sendHttpResponse(pSock, "416 Range Not Satisfiable", {});
            return;
        }
        sendHttpResponse(pSock, "200 OK", payload);
    });

    AiModelSpec spec;
    spec.id = AiModelId::TwoStemDrums;
    spec.fileName = QStringLiteral("stale416.onnx");
    spec.downloadUrl = server.urlFor(QStringLiteral("/stale416.onnx"));
    spec.expectedSizeBytes = 0; // force Range request so 416 path is exercised
    spec.sha256Hex = sha256HexOf(payload);

    AiModelDownloader dl;
    QSignalSpy completedSpy(&dl, &AiModelDownloader::modelCompleted);
    ASSERT_TRUE(dl.enqueue(spec, tmpDir.path()));
    ASSERT_TRUE(waitForAllFinished(dl));

    EXPECT_EQ(requestCount, 2);
    ASSERT_EQ(completedSpy.count(), 1);
    QFile f(AiModelDownloader::finalFilePath(tmpDir.path(), spec.fileName));
    ASSERT_TRUE(f.open(QIODevice::ReadOnly));
    EXPECT_EQ(f.readAll(), payload);
}

TEST(AiModelDownloaderTest, SequentialQueueDownloadsBothModels) {
    QTemporaryDir tmpDir;
    ASSERT_TRUE(tmpDir.isValid());

    const QByteArray p1 = makeDeterministicPayload(1500);
    const QByteArray p2 = makeDeterministicPayload(2500);

    LocalHttpServer server([&](QTcpSocket* pSock, const QString& path, const QByteArray&) {
        if (path == QStringLiteral("/m1.onnx")) {
            sendHttpResponse(pSock, "200 OK", p1);
        } else {
            sendHttpResponse(pSock, "200 OK", p2);
        }
    });

    AiModelSpec s1;
    s1.id = AiModelId::FourStemFull;
    s1.fileName = QStringLiteral("m1.onnx");
    s1.downloadUrl = server.urlFor(QStringLiteral("/m1.onnx"));
    s1.expectedSizeBytes = p1.size();
    s1.sha256Hex = sha256HexOf(p1);

    AiModelSpec s2;
    s2.id = AiModelId::TwoStemDrums;
    s2.fileName = QStringLiteral("m2.onnx");
    s2.downloadUrl = server.urlFor(QStringLiteral("/m2.onnx"));
    s2.expectedSizeBytes = p2.size();
    s2.sha256Hex = sha256HexOf(p2);

    AiModelDownloader dl;
    QSignalSpy completedSpy(&dl, &AiModelDownloader::modelCompleted);
    QSignalSpy finishedSpy(&dl, &AiModelDownloader::allFinished);

    ASSERT_TRUE(dl.enqueue(s1, tmpDir.path()));
    ASSERT_TRUE(dl.enqueue(s2, tmpDir.path()));
    EXPECT_FALSE(dl.enqueue(s2, tmpDir.path())); // duplicate rejected
    ASSERT_TRUE(waitForAllFinished(dl));

    EXPECT_EQ(completedSpy.count(), 2);
    ASSERT_EQ(finishedSpy.count(), 1);
    EXPECT_EQ(finishedSpy.first().at(0).toInt(), 2);
    EXPECT_EQ(finishedSpy.first().at(1).toInt(), 0);
    EXPECT_FALSE(finishedSpy.first().at(2).toBool());

    EXPECT_TRUE(QFile::exists(AiModelDownloader::finalFilePath(tmpDir.path(), s1.fileName)));
    EXPECT_TRUE(QFile::exists(AiModelDownloader::finalFilePath(tmpDir.path(), s2.fileName)));
}

TEST(AiModelDownloaderTest, CancelPreservesOrDeletesPartialFile) {
    QTemporaryDir tmpDir;
    ASSERT_TRUE(tmpDir.isValid());

    const QByteArray firstChunk = makeDeterministicPayload(4096);
    QByteArray fullPayload = firstChunk;
    fullPayload.append(QByteArray(4096, 'A'));

    // Hold the connection open after sending the first chunk so cancel() runs mid-flight.
    QList<QTcpSocket*> heldSockets;
    LocalHttpServer server([&](QTcpSocket* pSock, const QString&, const QByteArray&) {
        heldSockets.append(pSock);
        QByteArray hdr;
        hdr.append("HTTP/1.1 200 OK\r\n");
        hdr.append("Content-Length: " + QByteArray::number(fullPayload.size()) + "\r\n");
        hdr.append("\r\n");
        pSock->write(hdr);
        pSock->write(firstChunk);
        pSock->flush();
    });

    auto runCancelCase = [&](bool deletePartial) {
        AiModelSpec spec;
        spec.id = AiModelId::FourStemFull;
        spec.fileName = deletePartial
                ? QStringLiteral("cancel_del.onnx")
                : QStringLiteral("cancel_keep.onnx");
        spec.downloadUrl = server.urlFor(QStringLiteral("/slow.onnx"));
        spec.expectedSizeBytes = fullPayload.size();
        spec.sha256Hex = sha256HexOf(fullPayload);

        AiModelDownloader dl;
        QSignalSpy finishedSpy(&dl, &AiModelDownloader::allFinished);
        QEventLoop waitChunkLoop;
        QTimer guard;
        guard.setSingleShot(true);
        QObject::connect(
                &dl,
                &AiModelDownloader::progressChanged,
                &waitChunkLoop,
                [&](AiModelId, qint64 recv, qint64) {
                    if (recv >= firstChunk.size()) {
                        waitChunkLoop.quit();
                    }
                });
        QObject::connect(&guard, &QTimer::timeout, &waitChunkLoop, &QEventLoop::quit);

        ASSERT_TRUE(dl.enqueue(spec, tmpDir.path()));
        guard.start(3000);
        waitChunkLoop.exec();
        ASSERT_GE(dl.bytesReceived(), firstChunk.size());

        dl.cancel(deletePartial);
        ASSERT_TRUE(waitForAllFinished(dl));

        ASSERT_EQ(finishedSpy.count(), 1);
        EXPECT_TRUE(finishedSpy.first().at(2).toBool());

        const QString partPath = AiModelDownloader::partFilePath(tmpDir.path(), spec.fileName);
        if (deletePartial) {
            EXPECT_FALSE(QFile::exists(partPath));
        } else {
            EXPECT_TRUE(QFile::exists(partPath));
            EXPECT_GE(QFileInfo(partPath).size(), firstChunk.size());
        }
        EXPECT_FALSE(QFile::exists(AiModelDownloader::finalFilePath(tmpDir.path(), spec.fileName)));
    };

    runCancelCase(false);
    runCancelCase(true);
}
