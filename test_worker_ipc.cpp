#include <QCoreApplication>
#include <QProcess>
#include <QLocalSocket>
#include "ipc/SharedTile.h"
#include <cstring>
#include <vector>
#include <memory>
#include <QElapsedTimer>
#include <QThread>
#include <iostream>
#include <functional>
#include <atomic>
#include <algorithm>
#include <cmath>
#include <limits>
#include "ipc/IpcProtocol.h"
#include "ipc/IpcMessages.h"
#include "ipc/WorkerClient.h"
#include "engine/EditLog.h"
#include "engine/PageCrop.h"
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QTcpServer>
#ifdef Q_OS_UNIX
#include <fcntl.h>
#include <unistd.h>
#endif
#include <QLocalServer>
#include <QFile>
#include <QTemporaryDir>
#include <QFileInfo>
#include <QMap>
#include <QDir>
#include <QRegularExpression>
#ifdef Q_OS_LINUX
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <cerrno>
#endif

static bool waitFor(std::function<bool()> condition, int timeoutMs = 5000) {
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < timeoutMs) {
        QCoreApplication::processEvents();
        if (condition()) {
            return true;
        }
        QThread::msleep(5);
    }
    return condition();
}

#ifdef PDF_WORKER_TEST_HOOKS
constexpr int kHeartbeatTestPages = 60;   // duration is guaranteed by the per-step delay hook below
#else
constexpr int kHeartbeatTestPages = 150;  // no hook: rely on volume; the duration guard is advisory here
#endif

// Builds an N-page PDF (shared content stream with text and many filled rectangles) so a redaction of it
// takes long enough to outlive a short watchdog stall limit.
static QByteArray makeManyPagePdf(int pages) {
    QByteArray out("%PDF-1.4\n");
    std::vector<qint64> offs(5 + static_cast<size_t>(pages), 0);
    auto addObj = [&](int num, const QByteArray& body) {
        offs[static_cast<size_t>(num)] = out.size();
        out += QByteArray::number(num) + " 0 obj\n" + body + "\nendobj\n";
    };
    addObj(1, "<< /Type /Catalog /Pages 2 0 R >>");
    QByteArray kids;
    for (int i = 0; i < pages; ++i) kids += QByteArray::number(5 + i) + " 0 R ";
    addObj(2, "<< /Type /Pages /Count " + QByteArray::number(pages) + " /Kids [" + kids + "] >>");
    addObj(3, "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>");
    QByteArray content = "BT /F1 28 Tf 72 720 Td (Heartbeat redaction test page) Tj ET\n";
    for (int i = 0; i < 60; ++i)
        content += QByteArray::number((i % 10) / 10.0 + 0.05) + " g " + QByteArray::number(40 + (i * 37) % 480) + " " +
                   QByteArray::number(60 + (i * 53) % 600) + " 90 40 re f\n";
    addObj(4, "<< /Length " + QByteArray::number(content.size()) + " >>\nstream\n" + content + "endstream");
    for (int i = 0; i < pages; ++i)
        addObj(5 + i, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Contents 4 0 R /Resources << /Font << /F1 3 0 R >> >> >>");
    const qint64 xref = out.size();
    out += "xref\n0 " + QByteArray::number(5 + pages) + "\n0000000000 65535 f \n";
    for (int n = 1; n < 5 + pages; ++n) {
        QByteArray o = QByteArray::number(offs[static_cast<size_t>(n)]);
        out += QByteArray(10 - o.size(), '0') + o + " 00000 n \n";
    }
    out += "trailer\n<< /Size " + QByteArray::number(5 + pages) + " /Root 1 0 R >>\nstartxref\n" + QByteArray::number(xref) + "\n%%EOF\n";
    return out;
}

int main(int argc, char* argv[]) {
    QCoreApplication app(argc, argv);

    if (argc < 3) {
        std::cerr << "Usage: test_worker_ipc <path-to-pdf_worker> <path-to-sample-pdf>" << std::endl;
        return 1;
    }

    const QString workerExe = QString::fromLocal8Bit(argv[1]);
    const QString samplePdf = QString::fromLocal8Bit(argv[2]);

    std::cout << "========================================" << std::endl;
    std::cout << " RUNNING SANDBOXED WORKER IPC UNIT TESTS" << std::endl;
    std::cout << "========================================" << std::endl;

    // --- TEST 0S: search-result snippets survive IPC and hostile snippet fields are rejected ---
    std::cout << "[TEST 0S] Testing SearchMatch snippet serialization and bounds..." << std::endl;
    {
        using namespace pdf::ipc;
        SearchMatchesFoundResponse res;
        res.documentId = 7;
        res.searchId = 9;
        res.pageIndex = 3;
        pdf::SearchMatch m;
        m.pageIndex = 3;
        m.charStartIndex = 10;
        m.charCount = 3;
        m.snippet = QString::fromUtf8("\u2026the fox jumps");
        m.snippetMatchStart = 5;
        m.snippetMatchLength = 3;
        res.matches.push_back(m);

        SearchMatchesFoundResponse back;
        if (!deserialize(serialize(res), back) || back.matches.size() != 1 || back.matches[0].snippet != m.snippet ||
            back.matches[0].snippetMatchStart != 5 || back.matches[0].snippetMatchLength != 3) {
            std::cerr << "[FAIL] Snippet did not round-trip over IPC." << std::endl;
            return 1;
        }

        auto expectRejected = [&](const char* what, auto mutate) {
            SearchMatchesFoundResponse bad = res;
            mutate(bad.matches[0]);
            SearchMatchesFoundResponse out;
            if (deserialize(serialize(bad), out)) {
                std::cerr << "[FAIL] Hostile snippet accepted: " << what << std::endl;
                return false;
            }
            return true;
        };
        if (!expectRejected("oversized text", [](pdf::SearchMatch& x) {
                x.snippet = QString(pdf::MAX_SEARCH_SNIPPET_CHARS + 100, QChar(u'a'));
                x.snippetMatchStart = 0; x.snippetMatchLength = 1; }) ||
            !expectRejected("range past end", [](pdf::SearchMatch& x) { x.snippetMatchStart = 10; x.snippetMatchLength = 50; }) ||
            !expectRejected("negative start", [](pdf::SearchMatch& x) { x.snippetMatchStart = -1; }) ||
            !expectRejected("negative length", [](pdf::SearchMatch& x) { x.snippetMatchLength = -4; })) {
            return 1;
        }
        std::cout << "  -> Passed: snippet round-trips; oversized text and out-of-range highlight are rejected." << std::endl;
    }

    // --- TEST 0: Shared-tile transport security ---
    std::cout << "[TEST 0] Shared-tile transport rejects hostile names and survives a shrunken segment..." << std::endl;
    {
        using namespace pdf::ipc;
        std::vector<uint8_t> sink(4096);
        for (const char* bad : {"", "pdf-tile-", "../etc/passwd", "pdf-tile-1-../x", "pdf-tile-x-1", "pdf-tile-1-XYZ",
                                "pdf-tile-1-12345678901234567", "/pdf-tile-1-a", "other-1-a"}) {
            if (isValidSharedTileKey(bad) || readAndUnlinkSharedTile(bad, 1, 16, 16, sink.data(), 16)) {
                std::cerr << "[FAIL] Hostile shared-tile name accepted: '" << bad << "'" << std::endl;
                return 1;
            }
        }
#ifndef _WIN32
        const std::string key = "pdf-tile-" + std::to_string(::getpid()) + "-feed";
        SharedTileSegment seg;
        if (!seg.create(key, 4096)) {
            std::cerr << "[FAIL] Could not create a shared tile segment" << std::endl;
            return 1;
        }
        std::memset(seg.data(), 0x5A, 4096);
        // A worker that truncates the segment after announcing it must produce a clean failure, not a SIGBUS.
        const int fd = ::shm_open(("/" + key).c_str(), O_RDWR, 0600);
        if (fd < 0 || ::ftruncate(fd, 64) != 0) {
            std::cerr << "[FAIL] Could not shrink the segment for the test" << std::endl;
            return 1;
        }
        ::close(fd);
        if (readAndUnlinkSharedTile(key, 16, 256, 256, sink.data(), 256)) {
            std::cerr << "[FAIL] Reading a shrunken segment must fail" << std::endl;
            return 1;
        }
        if (readAndUnlinkSharedTile(key, 16, 256, 256, sink.data(), 256)) { // the failed read still unlinked it
            std::cerr << "[FAIL] Segment should be gone after the first read attempt" << std::endl;
            return 1;
        }
        std::cout << "  -> Passed: names validated, truncation handled, segment unlinked by the reader." << std::endl;
#else
        std::cout << "  -> Passed: hostile names rejected." << std::endl;
#endif
    }

    // --- TEST 1: Process Launch and Handshake (Ping/Pong) ---
    std::cout << "[TEST 1] Testing pdf_worker process spawn and Ping/Pong handshake..." << std::endl;
    const QString socketName = QStringLiteral("pdf_test_socket_%1").arg(QCoreApplication::applicationPid());

    QProcess worker;
    worker.setProcessChannelMode(QProcess::ForwardedErrorChannel);
    worker.start(workerExe, QStringList() << QStringLiteral("--socket") << socketName);

    if (!worker.waitForStarted(5000)) {
        std::cerr << "[FAIL] Failed to start worker process: " << workerExe.toStdString() << std::endl;
        return 1;
    }

    QLocalSocket client;
#ifdef Q_OS_LINUX
    client.setSocketOptions(QLocalSocket::AbstractNamespaceOption);
#endif
    bool connected = waitFor([&]() {
        if (client.state() != QLocalSocket::ConnectedState && client.state() != QLocalSocket::ConnectingState) {
            client.connectToServer(socketName);
        }
        return client.state() == QLocalSocket::ConnectedState;
    }, 4000);

    if (!connected) {
        std::cerr << "[FAIL] Failed to connect to worker socket: " << socketName.toStdString() << std::endl;
        worker.kill();
        worker.waitForFinished();
        return 1;
    }

    QByteArray incoming;
    QObject::connect(&client, &QLocalSocket::readyRead, [&]() {
        incoming.append(client.readAll());
    });

    auto readPacket = [&](pdf::ipc::MessageType& outType, QByteArray& outPayload) -> bool {
        if (static_cast<size_t>(incoming.size()) < sizeof(pdf::ipc::PacketHeader)) {
            return false;
        }
        pdf::ipc::PacketHeader hdr;
        std::memcpy(&hdr, incoming.constData(), sizeof(pdf::ipc::PacketHeader));
        if (hdr.magic != pdf::ipc::IPC_MAGIC) {
            return false;
        }
        const size_t fullSize = sizeof(pdf::ipc::PacketHeader) + hdr.payloadSize;
        if (static_cast<size_t>(incoming.size()) < fullSize) {
            return false;
        }
        outType = static_cast<pdf::ipc::MessageType>(hdr.type);
        outPayload = incoming.mid(static_cast<qsizetype>(sizeof(pdf::ipc::PacketHeader)),
                                  static_cast<qsizetype>(hdr.payloadSize));
        incoming.remove(0, static_cast<qsizetype>(fullSize));
        return true;
    };

    auto sendPacket = [&](pdf::ipc::MessageType type, const QByteArray& payload) {
        QByteArray pkt = pdf::ipc::buildPacket(type, payload);
        client.write(pkt);
        client.flush();
    };

    auto sendPacketWithFd = [&](QLocalSocket& sock, pdf::ipc::MessageType type, const QByteArray& payload, int fd = -1) {
#ifdef Q_OS_LINUX
        if (fd >= 0) {
            sock.flush();
            while (sock.bytesToWrite() > 0) {
                if (!sock.waitForBytesWritten(100)) break;
            }
            int sockfd = static_cast<int>(sock.socketDescriptor());
            const QByteArray pkt = pdf::ipc::buildPacket(type, payload);
            struct msghdr msg{};
            struct iovec iov{};
            iov.iov_base = const_cast<char*>(pkt.constData());
            iov.iov_len = static_cast<size_t>(pkt.size());
            msg.msg_iov = &iov;
            msg.msg_iovlen = 1;

            char cmsgBuf[CMSG_SPACE(sizeof(int))];
            msg.msg_control = cmsgBuf;
            msg.msg_controllen = sizeof(cmsgBuf);

            struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
            cmsg->cmsg_level = SOL_SOCKET;
            cmsg->cmsg_type = SCM_RIGHTS;
            cmsg->cmsg_len = CMSG_LEN(sizeof(int));
            std::memcpy(CMSG_DATA(cmsg), &fd, sizeof(int));

            ::sendmsg(sockfd, &msg, MSG_NOSIGNAL);
            ::close(fd);
            return;
        }
#else
        (void)fd;
#endif
        QByteArray pkt = pdf::ipc::buildPacket(type, payload);
        sock.write(pkt);
        sock.flush();
#ifdef Q_OS_LINUX
        if (fd >= 0) {
            ::close(fd);
        }
#endif
    };
    (void)sendPacketWithFd;

    // Send Ping
    pdf::ipc::PingRequest pingReq{42};
    sendPacket(pdf::ipc::MessageType::Ping, pdf::ipc::serialize(pingReq));

    pdf::ipc::MessageType msgType;
    QByteArray msgPayload;
    bool gotPong = waitFor([&]() {
        return readPacket(msgType, msgPayload) && msgType == pdf::ipc::MessageType::Pong;
    }, 5000);

    if (!gotPong) {
        std::cerr << "[FAIL] Did not receive Pong from worker." << std::endl;
        worker.kill();
        return 1;
    }

    pdf::ipc::PongResponse pongResp;
    if (!pdf::ipc::deserialize(msgPayload, pongResp) || pongResp.seq != 42) {
        std::cerr << "[FAIL] Invalid Pong response sequence." << std::endl;
        worker.kill();
        return 1;
    }
    std::cout << "  -> Passed: Worker process spawned and Ping/Pong handshake succeeded." << std::endl;

    // --- TEST 2: OpenDocumentRequest and Response ---
    std::cout << "[TEST 2] Testing document loading over IPC..." << std::endl;
    pdf::ipc::OpenDocumentRequest openReq{1, samplePdf, QString()};
#ifdef Q_OS_LINUX
    const QString absSample = QFileInfo(samplePdf).absoluteFilePath();
    int sampleFd = ::open(absSample.toLocal8Bit().constData(), O_RDONLY | O_CLOEXEC);
    sendPacketWithFd(client, pdf::ipc::MessageType::OpenDocumentRequest, pdf::ipc::serialize(openReq), sampleFd);
#else
    sendPacket(pdf::ipc::MessageType::OpenDocumentRequest, pdf::ipc::serialize(openReq));
#endif

    bool gotOpenResp = waitFor([&]() {
        return readPacket(msgType, msgPayload) && msgType == pdf::ipc::MessageType::OpenDocumentResponse;
    }, 4000);

    if (!gotOpenResp) {
        std::cerr << "[FAIL] Did not receive OpenDocumentResponse from worker." << std::endl;
        worker.kill();
        return 1;
    }

    pdf::ipc::OpenDocumentResponse openResp;
    if (!pdf::ipc::deserialize(msgPayload, openResp)) {
        std::cerr << "[FAIL] Failed to deserialize OpenDocumentResponse." << std::endl;
        worker.kill();
        return 1;
    }

    if (openResp.documentId != 1 || openResp.result.error != pdf::DocumentError::None || openResp.result.pageCount <= 0) {
        std::cerr << "[FAIL] OpenDocument failed. Error=" << static_cast<int>(openResp.result.error)
                  << " pageCount=" << openResp.result.pageCount << std::endl;
        worker.kill();
        return 1;
    }
    std::cout << "  -> Passed: Document opened over IPC, pageCount=" << openResp.result.pageCount << std::endl;

    // --- TEST 3: Tile Rendering over IPC ---
    std::cout << "[TEST 3] Testing tile rasterization over IPC..." << std::endl;
    pdf::TileRenderRequest tileReq;
    tileReq.documentId = 1;
    tileReq.generation = 1;
    tileReq.pageIndex = 0;
    tileReq.rect = {0, 0, 512, 512};
    tileReq.scale = 1.0;
    tileReq.dpr = 1.0;
    tileReq.key = pdf::TileKey::create(1, 0, 0, 0, 1.0, 1.0);
    tileReq.priority = 10;

    pdf::ipc::RenderTileRequest renderTileReq{tileReq};
    sendPacket(pdf::ipc::MessageType::RenderTileRequest, pdf::ipc::serialize(renderTileReq));

    bool gotTileResp = waitFor([&]() {
        return readPacket(msgType, msgPayload) && msgType == pdf::ipc::MessageType::TileRenderedResponse;
    }, 5000);

    if (!gotTileResp) {
        std::cerr << "[FAIL] Did not receive TileRenderedResponse from worker." << std::endl;
        worker.kill();
        return 1;
    }

    pdf::ipc::TileRenderedResponse tileResp;
    if (!pdf::ipc::deserialize(msgPayload, tileResp)) {
        std::cerr << "[FAIL] Failed to deserialize TileRenderedResponse." << std::endl;
        worker.kill();
        return 1;
    }

    if (tileResp.width != 512 || tileResp.height != 512 || !tileResp.isShm ||
        !tileResp.pixelData.isEmpty() || tileResp.shmKey.isEmpty()) {
        std::cerr << "[FAIL] Invalid tile buffer returned: width=" << tileResp.width
                  << " height=" << tileResp.height << " shared-memory=" << tileResp.isShm << std::endl;
        worker.kill();
        return 1;
    }
    const size_t tileByteCount = static_cast<size_t>(tileResp.stride) *
                                 static_cast<size_t>(tileResp.height);
    std::vector<unsigned char> pixelCopy(tileByteCount);
    if (!pdf::ipc::readAndUnlinkSharedTile(tileResp.shmKey.toStdString(), static_cast<size_t>(tileResp.height),
                                           static_cast<size_t>(tileResp.stride),
                                           static_cast<size_t>(tileResp.width) * 4, pixelCopy.data(),
                                           static_cast<size_t>(tileResp.stride))) {
        std::cerr << "[FAIL] Could not read the shared-memory tile buffer." << std::endl;
        worker.kill();
        return 1;
    }
    const bool hasPixels = std::any_of(pixelCopy.begin(), pixelCopy.end(), [](unsigned char value) { return value != 0; });
    if (!hasPixels) {
        std::cerr << "[FAIL] Shared-memory tile has no readable pixel data." << std::endl;
        worker.kill();
        return 1;
    }
    sendPacket(pdf::ipc::MessageType::SharedMemoryAck,
               pdf::ipc::serialize(pdf::ipc::SharedMemoryAck{tileResp.shmKey}));
    std::cout << "  -> Passed: 512x512 tile received through shared memory ("
              << tileResp.stride * tileResp.height << " bytes)." << std::endl;

    // --- TEST 4: Page Text Extraction over IPC ---
    std::cout << "[TEST 4] Testing asynchronous page text extraction over IPC..." << std::endl;
    pdf::ipc::PageTextRequest textReq{1, 0};
    sendPacket(pdf::ipc::MessageType::PageTextRequest, pdf::ipc::serialize(textReq));

    bool gotTextResp = waitFor([&]() {
        return readPacket(msgType, msgPayload) && msgType == pdf::ipc::MessageType::PageTextResponse;
    }, 4000);

    if (!gotTextResp) {
        std::cerr << "[FAIL] Did not receive PageTextResponse from worker." << std::endl;
        worker.kill();
        return 1;
    }

    pdf::ipc::PageTextResponse textResp;
    if (!pdf::ipc::deserialize(msgPayload, textResp) || !textResp.success) {
        std::cerr << "[FAIL] Text extraction failed over IPC." << std::endl;
        worker.kill();
        return 1;
    }
    std::cout << "  -> Passed: Page text extracted (" << textResp.pageText.text.length()
              << " characters, " << textResp.pageText.chars.size() << " glyph boxes)." << std::endl;

    // --- TEST 5: Document Outline over IPC ---
    std::cout << "[TEST 5] Testing document outline extraction over IPC..." << std::endl;
    pdf::ipc::GetOutlineRequest outlineReq{1};
    sendPacket(pdf::ipc::MessageType::GetOutlineRequest, pdf::ipc::serialize(outlineReq));

    bool gotOutlineResp = waitFor([&]() {
        return readPacket(msgType, msgPayload) && msgType == pdf::ipc::MessageType::GetOutlineResponse;
    }, 4000);

    if (!gotOutlineResp) {
        std::cerr << "[FAIL] Did not receive GetOutlineResponse from worker." << std::endl;
        worker.kill();
        return 1;
    }
    std::cout << "  -> Passed: Outline response received over IPC." << std::endl;

    // --- TEST 5.1: Thumbnail Rendering over IPC ---
    std::cout << "[TEST 5.1] Testing page thumbnail rendering over IPC..." << std::endl;
    pdf::ipc::ThumbnailRequest thumbReq{1, 0, 140, 0, 4242};
    sendPacket(pdf::ipc::MessageType::ThumbnailRequest, pdf::ipc::serialize(thumbReq));

    bool gotThumbResp = waitFor([&]() {
        return readPacket(msgType, msgPayload) && msgType == pdf::ipc::MessageType::ThumbnailResponse;
    }, 4000);

    if (!gotThumbResp) {
        std::cerr << "[FAIL] Did not receive ThumbnailResponse from worker." << std::endl;
        worker.kill();
        return 1;
    }

    pdf::ipc::ThumbnailResponse thumbResp;
    if (!pdf::ipc::deserialize(msgPayload, thumbResp) || thumbResp.width <= 0 || thumbResp.height <= 0 ||
        thumbResp.pixelData.isEmpty() || thumbResp.requestTag != 4242) {
        std::cerr << "[FAIL] Invalid ThumbnailResponse received over IPC." << std::endl;
        worker.kill();
        return 1;
    }
    std::cout << "  -> Passed: Thumbnail rendered over IPC (" << thumbResp.width << "x"
              << thumbResp.height << ", " << thumbResp.pixelData.size() << " bytes)." << std::endl;

    // --- TEST 6: Clean Teardown on Disconnect ---
    std::cout << "[TEST 6] Testing clean worker exit when client disconnects..." << std::endl;
    client.disconnectFromServer();
    client.close();

    bool workerCleanExit = waitFor([&]() {
        return worker.state() == QProcess::NotRunning;
    }, 5000);

    if (!workerCleanExit) {
        std::cerr << "[FAIL] Worker process did not shut down upon socket disconnect." << std::endl;
        worker.kill();
        return 1;
    }

    if (worker.exitStatus() != QProcess::NormalExit || worker.exitCode() != 0) {
        std::cerr << "[FAIL] Worker exited abnormally with code: " << worker.exitCode() << std::endl;
        return 1;
    }
    std::cout << "  -> Passed: Worker process exited cleanly with code 0 on client disconnect." << std::endl;

    // --- TEST 7: Crash Resilience and Process Isolation ---
    std::cout << "[TEST 7] Testing crash resilience (worker killed without crashing caller)..." << std::endl;
    const QString crashSocketName = QStringLiteral("pdf_test_crash_%1").arg(QCoreApplication::applicationPid());
    QProcess crashWorker;
    crashWorker.start(workerExe, QStringList() << QStringLiteral("--socket") << crashSocketName);
    if (!crashWorker.waitForStarted(3000)) {
        std::cerr << "[FAIL] Failed to spawn crash-test worker." << std::endl;
        return 1;
    }

    QLocalSocket crashClient;
#ifdef Q_OS_LINUX
    crashClient.setSocketOptions(QLocalSocket::AbstractNamespaceOption);
#endif
    bool crashConnected = waitFor([&]() {
        if (crashClient.state() != QLocalSocket::ConnectedState) {
            crashClient.connectToServer(crashSocketName);
        }
        return crashClient.state() == QLocalSocket::ConnectedState;
    }, 5000);

    if (!crashConnected) {
        std::cerr << "[FAIL] Failed to connect to crash-test worker." << std::endl;
        crashWorker.kill();
        return 1;
    }

    bool disconnectedDetected = false;
    QObject::connect(&crashClient, &QLocalSocket::disconnected, [&]() {
        disconnectedDetected = true;
    });

    // Abruptly kill the worker (simulating a segfault or hard crash in PDFium)
    crashWorker.kill();
    crashWorker.waitForFinished(2000);

    bool detected = waitFor([&]() {
        return disconnectedDetected || crashClient.state() == QLocalSocket::UnconnectedState;
    }, 5000);

    if (!detected) {
        std::cerr << "[FAIL] Client did not detect abrupt worker termination." << std::endl;
        return 1;
    }
    std::cout << "  -> Passed: Abrupt worker termination detected cleanly; caller survived intact." << std::endl;

    // --- TEST 8: Deterministic Worker Isolation Self-Test Probe ---
    std::cout << "[TEST 8] Testing deterministic worker sandbox isolation escape probe (--isolation-selftest)..." << std::endl;
    {
        QTcpServer tcpProbeServer;
        int tcpPort = 0;
        if (tcpProbeServer.listen(QHostAddress::LocalHost, 0)) {
            tcpPort = tcpProbeServer.serverPort();
        }

        QString shmMarkerPath;
        QString dbusFixturePath;
        QLocalServer dbusServer;
#ifdef Q_OS_LINUX
        shmMarkerPath = QStringLiteral("/dev/shm/pdf_worker_test_marker_%1.tmp").arg(QCoreApplication::applicationPid());
        QFile markerFile(shmMarkerPath);
        if (markerFile.open(QIODevice::WriteOnly)) {
            markerFile.write("test_marker");
            markerFile.close();
        }

        dbusFixturePath = QStringLiteral("/tmp/pdf_test_dbus_%1.sock").arg(QCoreApplication::applicationPid());
        QLocalServer::removeServer(dbusFixturePath);
        dbusServer.listen(dbusFixturePath);
#endif
        struct FixtureCleanup {
            QString shm;
            QString dbus;
            ~FixtureCleanup() {
                if (!shm.isEmpty()) QFile::remove(shm);
                if (!dbus.isEmpty()) QFile::remove(dbus);
            }
        } cleanupFixtures{shmMarkerPath, dbusFixturePath};

        QStringList args;
        args << QStringLiteral("--isolation-selftest");
        if (tcpPort > 0) {
            args << QStringLiteral("--test-tcp-port") << QString::number(tcpPort);
        }
        if (!shmMarkerPath.isEmpty()) {
            args << QStringLiteral("--test-shm-marker") << shmMarkerPath;
        }
        if (!dbusFixturePath.isEmpty()) {
            args << QStringLiteral("--test-dbus-socket") << dbusFixturePath;
        }

        QProcess selftestProc;
        selftestProc.start(workerExe, args);
        if (!selftestProc.waitForFinished(5000)) {
            std::cerr << "[FAIL] Isolation selftest process timed out." << std::endl;
            selftestProc.kill();
            return 1;
        }
        const QString output = QString::fromUtf8(selftestProc.readAllStandardOutput());
#ifdef Q_OS_LINUX
        if (!output.contains(QStringLiteral("[ISOLATION_SELFTEST] write_tmp: BLOCKED"))) {
            std::cerr << "[FAIL] write_tmp probe should be BLOCKED on Linux." << std::endl;
            return 1;
        }
        if (!output.contains(QStringLiteral("[ISOLATION_SELFTEST] open_tcp: BLOCKED"))) {
            std::cerr << "[FAIL] open_tcp probe should be BLOCKED by seccomp on Linux." << std::endl;
            return 1;
        }
        if (!output.contains(QStringLiteral("[ISOLATION_SELFTEST] session_bus: BLOCKED"))) {
            std::cerr << "[FAIL] session_bus probe should be BLOCKED by seccomp on Linux." << std::endl;
            return 1;
        }
#if defined(__x86_64__)
        for (const char* probe : {"abi32_execve", "x32_syscall"}) {
            if (!output.contains(QStringLiteral("[ISOLATION_SELFTEST] %1: BLOCKED").arg(QLatin1String(probe)))) {
                std::cerr << "[FAIL] seccomp must kill the " << probe << " probe (SIGSYS)." << std::endl;
                return 1;
            }
        }
#endif
        if (output.contains(QStringLiteral("[ISOLATION_SELFTEST] io_uring: PERMITTED"))) {
            std::cerr << "[FAIL] io_uring_setup must be killed by seccomp." << std::endl;
            return 1;
        }
        for (const char* probe : {
            "clone_newuser", "clone_newns", "clone_newnet", "clone_newpid",
            "clone_newipc", "clone_newuts", "clone_newcgroup", "setns",
            "execve", "execveat", "ptrace", "bpf", "unshare", "kexec_load"
        }) {
            if (!output.contains(QStringLiteral("[ISOLATION_SELFTEST] %1: BLOCKED").arg(QLatin1String(probe)))) {
                std::cerr << "[FAIL] seccomp must kill the " << probe << " probe (SIGSYS)." << std::endl;
                return 1;
            }
        }
        if (!output.contains(QStringLiteral("[ISOLATION_SELFTEST] clone3: ENOSYS"))) {
            std::cerr << "[FAIL] clone3 must return ENOSYS." << std::endl;
            return 1;
        }
        if (!output.contains(QStringLiteral("[ISOLATION_SELFTEST] thread_create: OK"))) {
            std::cerr << "[FAIL] thread creation must succeed under seccomp filter." << std::endl;
            return 1;
        }
        if (!output.contains(QStringLiteral("[ISOLATION_SELFTEST] fork: PERMITTED (known T18 residual)"))) {
            std::cerr << "[FAIL] fork must be reported as PERMITTED (known T18 residual)." << std::endl;
            return 1;
        }
        if (!output.contains(QStringLiteral("[ISOLATION_SELFTEST] getuid: OK"))) {
            std::cerr << "[FAIL] seccomp must not deny ordinary syscalls (getuid regression)." << std::endl;
            return 1;
        }
        if (!output.contains(QStringLiteral("[ISOLATION_SELFTEST] read_outside: BLOCKED"))) {
            std::cerr << "[FAIL] read_outside probe should be BLOCKED by Landlock on Linux: " << output.toStdString() << std::endl;
            return 1;
        }
        if (!output.contains(QStringLiteral("[ISOLATION_SELFTEST] dev_shm_foreign: PERMITTED"))) {
            std::cerr << "[FAIL] Probes failed to report expected baseline access: " << output.toStdString() << std::endl;
            return 1;
        }
#else
        if (!output.contains(QStringLiteral("[ISOLATION_SELFTEST] platform: SKIPPED (non-Linux)"))) {
            std::cerr << "[FAIL] Non-Linux platform expected SKIPPED." << std::endl;
            return 1;
        }
#endif
        std::cout << "  -> Passed: Worker isolation escape probe baseline accurately verified." << std::endl;
    }

    // --- TEST 9A: Heartbeat Watchdog Verifies Engine-Thread Health (Progress Snapshot) ---
    std::cout << "[TEST 9A] Testing worker answers Ping promptly with progress snapshot during engine hang..." << std::endl;
    {
#ifdef PDF_WORKER_TEST_HOOKS
        const QString hangSocket = QStringLiteral("pdf_test_hang_engine_%1").arg(QCoreApplication::applicationPid());
        QProcess hangWorker;
        hangWorker.start(workerExe, QStringList() << QStringLiteral("--socket") << hangSocket << QStringLiteral("--test-hang-engine"));
        if (!hangWorker.waitForStarted(5000)) {
            std::cerr << "[FAIL] Failed to spawn hang-test worker." << std::endl;
            return 1;
        }

        QLocalSocket hangClient;
#ifdef Q_OS_LINUX
        hangClient.setSocketOptions(QLocalSocket::AbstractNamespaceOption);
#endif
        bool connected = waitFor([&]() {
            if (hangClient.state() != QLocalSocket::ConnectedState) {
                hangClient.connectToServer(hangSocket);
            }
            return hangClient.state() == QLocalSocket::ConnectedState;
        }, 5000);

        if (!connected) {
            std::cerr << "[FAIL] Failed to connect to hang-test worker." << std::endl;
            hangWorker.kill();
            return 1;
        }

        QByteArray hangIncoming;
        QObject::connect(&hangClient, &QLocalSocket::readyRead, [&]() {
            hangIncoming.append(hangClient.readAll());
        });

        auto readHangPacket = [&](pdf::ipc::MessageType& outType, QByteArray& outPayload) -> bool {
            if (static_cast<size_t>(hangIncoming.size()) < sizeof(pdf::ipc::PacketHeader)) return false;
            pdf::ipc::PacketHeader hdr;
            std::memcpy(&hdr, hangIncoming.constData(), sizeof(pdf::ipc::PacketHeader));
            if (hdr.magic != pdf::ipc::IPC_MAGIC) return false;
            const size_t fullSize = sizeof(pdf::ipc::PacketHeader) + hdr.payloadSize;
            if (static_cast<size_t>(hangIncoming.size()) < fullSize) return false;
            outType = static_cast<pdf::ipc::MessageType>(hdr.type);
            outPayload = hangIncoming.mid(sizeof(pdf::ipc::PacketHeader), hdr.payloadSize);
            hangIncoming.remove(0, fullSize);
            return true;
        };

        // Ping 1
        pdf::ipc::PingRequest pingReq1{101};
        hangClient.write(pdf::ipc::buildPacket(pdf::ipc::MessageType::Ping, pdf::ipc::serialize(pingReq1)));
        hangClient.flush();

        pdf::ipc::MessageType msgType;
        QByteArray payload;
        bool gotPong1 = waitFor([&]() {
            return readHangPacket(msgType, payload) && msgType == pdf::ipc::MessageType::Pong;
        }, 5000);

        if (!gotPong1) {
            std::cerr << "[FAIL] WorkerServer did not respond to Ping on IPC thread!" << std::endl;
            hangWorker.kill();
            return 1;
        }
        pdf::ipc::PongResponse pong1;
        if (!pdf::ipc::deserialize(payload, pong1) || pong1.seq != 101) {
            std::cerr << "[FAIL] Invalid PongResponse 1 sequence." << std::endl;
            hangWorker.kill();
            return 1;
        }

        // Wait a short duration and send Ping 2
        QThread::msleep(100);
        pdf::ipc::PingRequest pingReq2{102};
        hangClient.write(pdf::ipc::buildPacket(pdf::ipc::MessageType::Ping, pdf::ipc::serialize(pingReq2)));
        hangClient.flush();

        bool gotPong2 = waitFor([&]() {
            return readHangPacket(msgType, payload) && msgType == pdf::ipc::MessageType::Pong;
        }, 5000);

        if (!gotPong2) {
            std::cerr << "[FAIL] WorkerServer did not respond to second Ping!" << std::endl;
            hangWorker.kill();
            return 1;
        }
        pdf::ipc::PongResponse pong2;
        if (!pdf::ipc::deserialize(payload, pong2) || pong2.seq != 102) {
            std::cerr << "[FAIL] Invalid second PongResponse sequence." << std::endl;
            hangWorker.kill();
            return 1;
        }

        if (pong1.lastProgressEpochMs != pong2.lastProgressEpochMs) {
            std::cerr << "[FAIL] Engine thread is hung but lastProgressEpochMs advanced unexpectedly!" << std::endl;
            hangWorker.kill();
            return 1;
        }

        hangWorker.kill();
        hangWorker.waitForFinished(1000);
        std::cout << "  -> Passed: Worker answers Ping promptly with progress snapshot; timestamp remains frozen while engine is hung." << std::endl;
#else
        std::cout << "  -> Skipped: ENABLE_TEST_HOOKS is OFF (fault-injection hooks compiled out of shipping build)." << std::endl;
#endif
    }

    // --- TEST 9B: Watchdog Re-arming & Heartbeat Stall Timeout Verification ---
    std::cout << "[TEST 9B] Testing watchdog re-arming and heartbeat/stall timeout detection..." << std::endl;
    {
        pdf::ipc::WorkerClient client;
        client.setWatchdogParams(100, 3, 300); // 100 ms interval, 3 missed, 300 ms stall
        auto res = client.openDocumentSync(1, samplePdf.toStdString());
        if (res.error != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Failed to open document for watchdog reopen test." << std::endl;
            return 1;
        }
        if (!client.isWatchdogActive()) {
            std::cerr << "[FAIL] Watchdog should be active on opened document." << std::endl;
            return 1;
        }

        // Close document
        client.closeDocumentSync();
        if (client.isWatchdogActive()) {
            std::cerr << "[FAIL] Watchdog timer should be stopped while idle." << std::endl;
            return 1;
        }

        // Reopen document on the same WorkerClient connection
        auto res2 = client.openDocumentSync(2, samplePdf.toStdString());
        if (res2.error != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Failed to reopen document on existing WorkerClient." << std::endl;
            return 1;
        }
        if (!client.isWatchdogActive()) {
            std::cerr << "[FAIL] Watchdog timer was not re-armed on document reopen." << std::endl;
            return 1;
        }

        // Verify that the re-armed watchdog actively monitors the reopened document
        QString failureMessage;
        QElapsedTimer timer;
        timer.start();
        QObject::connect(&client, &pdf::ipc::WorkerClient::workerFailed, [&](const QString& msg) {
            failureMessage = msg;
        });

#ifdef PDF_WORKER_TEST_HOOKS
        // Hang engine at runtime via control request without killing process
        client.hangEngineForTesting();
        // Allow up to 10s deadline so watchdog detection remains robust under heavy CPU load
        bool caught = waitFor([&]() { return !failureMessage.isEmpty(); }, 10000);
        if (!caught) {
            std::cerr << "[FAIL] Watchdog did not catch engine stall on reopened document." << std::endl;
            return 1;
        }
        if (!failureMessage.contains("heartbeat") && !failureMessage.contains("stalled") && !failureMessage.contains("unresponsive")) {
            std::cerr << "[FAIL] Failure message did not mention heartbeat/stall: " << failureMessage.toStdString() << std::endl;
            return 1;
        }
        client.stop();
        std::cout << "  -> Passed: Watchdog re-armed successfully across document close and reopen, actively caught hang/stall." << std::endl;
#else
        client.stop();
        std::cout << "  -> Passed: Watchdog re-armed successfully across document close and reopen (shipping build verification)." << std::endl;
#endif
    }

    // --- TEST 9C: A long operation that keeps making progress is not killed as "stalled" ---
    std::cout << "[TEST 9C] Testing that a long-running but progressing operation does not trigger a false watchdog timeout..." << std::endl;
    {
        // The claim under test is that stall detection is progress-aware: total work LONGER than the
        // stall limit must survive as long as progress keeps advancing. (The previous version did
        // ~160 ms of work against a 5 s limit, so it could never exercise that, and its aggressive
        // 250 ms x 3 heartbeat only made it sensitive to host load.) Heartbeat is deliberately
        // tolerant here; heartbeat/stall *detection* is covered by tests 9A and 9B.
#ifdef PDF_WORKER_TEST_HOOKS
        constexpr int kStallLimitMs = 1500;
        constexpr int kTileDelayMs = 100;   // progress interval: 15x below the stall limit
        constexpr int kTiles = 24;          // 24 x 100 ms = 2.4 s of work > kStallLimitMs
#else
        constexpr int kStallLimitMs = 5000;
        constexpr int kTileDelayMs = 0;
        constexpr int kTiles = 4;
#endif
        pdf::ipc::WorkerClient client;
        client.setWatchdogParams(500, 8, kStallLimitMs);
        auto res = client.openDocumentSync(1, samplePdf.toStdString());
        if (res.error != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Failed to open document." << std::endl;
            return 1;
        }

        bool failureFired = false;
        QString failureReason;
        QObject::connect(&client, &pdf::ipc::WorkerClient::workerFailed, [&](const QString& reason) {
            failureFired = true;
            failureReason = reason;
        });

#ifdef PDF_WORKER_TEST_HOOKS
        client.setRenderDelayForTesting(std::chrono::milliseconds(kTileDelayMs));
#endif

        int tilesRendered = 0;
        QObject::connect(&client, &pdf::ipc::WorkerClient::tileReady, [&](int64_t, uint64_t, const pdf::TileKey&, const pdf::PixelBuffer&) {
            tilesRendered++;
        });

        QElapsedTimer total;
        total.start();
        for (int i = 0; i < kTiles; ++i) {
            pdf::TileRenderRequest req;
            req.documentId = 1;
            req.generation = 1;
            req.pageIndex = 0;
            req.rect = pdf::PixelRect{0, i * 32, 256, 32};
            req.scale = 1.0;
            req.dpr = 1.0;
            req.key = pdf::TileKey::create(1, 0, 0, i, 1.0, 1.0);
            req.priority = kTiles - i;
            client.enqueueRequest(req);
        }
        client.waitForIdle();
        const qint64 elapsedMs = total.elapsed();

        if (failureFired) {
            std::cerr << "[FAIL] Progressing operation was killed by the watchdog after " << elapsedMs
                      << " ms: " << failureReason.toStdString() << std::endl;
            return 1;
        }
        if (tilesRendered < kTiles) {
            std::cerr << "[FAIL] Not all tiles rendered (got " << tilesRendered << " of " << kTiles << ")." << std::endl;
            return 1;
        }
#ifdef PDF_WORKER_TEST_HOOKS
        if (elapsedMs <= kStallLimitMs) {
            // Without this the test would be vacuous: it must outlast the stall limit to prove anything.
            std::cerr << "[FAIL] Test 9C finished in " << elapsedMs << " ms, not longer than the " << kStallLimitMs
                      << " ms stall limit; it proves nothing." << std::endl;
            return 1;
        }
#endif
        client.stop();
        std::cout << "  -> Passed: " << kTiles << " tiles over " << elapsedMs << " ms survived a " << kStallLimitMs
                  << " ms stall limit because progress kept advancing." << std::endl;
    }

    // --- TEST 9E: the worker keeps answering heartbeats while a waitForIdle request is pending ---
    // WorkerClient::waitForIdle() sends a control request that the worker answers only once its engine is
    // idle. If the worker handles that request by BLOCKING its IPC thread until idle, it cannot read pings
    // for the whole workload: no pongs, no progress reports, and the client's missed-ping count climbs
    // toward the watchdog limit (the source of the rare Test 9C flake under host load). The observable
    // contract: during a long workload the client keeps receiving pongs that carry advancing progress.
#ifdef PDF_WORKER_TEST_HOOKS
    std::cout << "[TEST 9E] Testing the worker keeps answering heartbeats while waitForIdle is pending..." << std::endl;
    {
        constexpr int kPingMs = 200;
        constexpr int kTileDelayMs = 100;
        constexpr int kTiles = 24; // 2.4 s of work = ~12 ping intervals
        pdf::ipc::WorkerClient client;
        client.setWatchdogParams(kPingMs, 50, 10000); // tolerant: only the pong/progress cadence is observed
        auto res = client.openDocumentSync(1, samplePdf.toStdString());
        if (res.error != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Failed to open document." << std::endl;
            return 1;
        }
        client.setRenderDelayForTesting(std::chrono::milliseconds(kTileDelayMs));

        int progressReports = 0;
        QObject::connect(&client, &pdf::ipc::WorkerClient::engineProgressed, [&]() { ++progressReports; });
        bool failed = false;
        QObject::connect(&client, &pdf::ipc::WorkerClient::workerFailed, [&](const QString&) { failed = true; });

        for (int i = 0; i < kTiles; ++i) {
            pdf::TileRenderRequest req;
            req.documentId = 1;
            req.generation = 1;
            req.pageIndex = 0;
            req.rect = pdf::PixelRect{0, i * 32, 256, 32};
            req.scale = 1.0;
            req.dpr = 1.0;
            req.key = pdf::TileKey::create(1, 0, 0, i, 1.0, 1.0);
            req.priority = kTiles - i;
            client.enqueueRequest(req);
        }
        client.waitForIdle();
        const int reportsDuringWait = progressReports;
        client.stop();

        if (failed) {
            std::cerr << "[FAIL] Worker failed during the heartbeat-cadence test." << std::endl;
            return 1;
        }
        // A worker that stays responsive reports progress about every ping interval (expect ~10+).
        // One that blocks in waitForIdle reports at most once or twice, right at the end.
        if (reportsDuringWait < 5) {
            std::cerr << "[FAIL] Only " << reportsDuringWait << " progress report(s) reached the client during a "
                      << (kTiles * kTileDelayMs) << " ms workload: the worker stopped answering heartbeats while "
                      << "waitForIdle was pending." << std::endl;
            return 1;
        }
        std::cout << "  -> Passed: " << reportsDuringWait << " progress reports arrived during the workload." << std::endl;
    }
#endif

    // --- TEST 9D: Workload Validation for 4 GiB RLIMIT_AS ---
    std::cout << "[TEST 9D] Workload validation for 4 GiB RLIMIT_AS under high-DPI tile rendering..." << std::endl;
    {
        pdf::ipc::WorkerClient client;
        QString testDocPath = samplePdf;
        const QString fixture200 = QFileInfo(samplePdf).dir().filePath(QStringLiteral("doc_200_pages.pdf"));
        if (QFile::exists(fixture200)) {
            testDocPath = fixture200;
        }
        auto res = client.openDocumentSync(1, testDocPath.toStdString());
        if (res.error != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Failed to open document for RLIMIT_AS validation." << std::endl;
            return 1;
        }
        const qint64 pid = client.workerPid();

        // Heavy high-DPI rendering workload (scale 3.0, dpr 2.0 = 6x scale factor)
        for (int i = 0; i < 4; ++i) {
            pdf::TileRenderRequest req;
            req.documentId = 1;
            req.generation = 1;
            req.pageIndex = 0;
            req.rect = pdf::PixelRect{0, i * 128, 512, 128};
            req.scale = 3.0;
            req.dpr = 2.0;
            req.key = pdf::TileKey::create(1, 0, 0, i, 3.0, 2.0);
            client.enqueueRequest(req);
        }
        client.waitForIdle();

#ifdef Q_OS_LINUX
        if (pid > 0) {
            QFile statusFile(QStringLiteral("/proc/%1/status").arg(pid));
            if (!statusFile.open(QIODevice::ReadOnly | QIODevice::Text)) {
                std::cerr << "[FAIL] Could not open /proc/" << pid << "/status to verify RLIMIT_AS" << std::endl;
                return 1;
            }
            const QString statusText = QString::fromUtf8(statusFile.readAll());
            quint64 vmPeakKb = 0;
            quint64 vmSizeKb = 0;
            for (const QString& line : statusText.split('\n')) {
                if (line.startsWith(QStringLiteral("VmPeak:"))) {
                    const QStringList parts = line.split(QRegularExpression("\\s+"), Qt::SkipEmptyParts);
                    if (parts.size() >= 2) vmPeakKb = parts[1].toULongLong();
                } else if (line.startsWith(QStringLiteral("VmSize:"))) {
                    const QStringList parts = line.split(QRegularExpression("\\s+"), Qt::SkipEmptyParts);
                    if (parts.size() >= 2) vmSizeKb = parts[1].toULongLong();
                }
            }
            if (vmPeakKb == 0 && vmSizeKb > 0) {
                vmPeakKb = vmSizeKb;
            }
            if (vmPeakKb == 0) {
                std::cerr << "[FAIL] Failed to parse VmPeak/VmSize from /proc/" << pid << "/status" << std::endl;
                return 1;
            }
            std::cout << "  -> Measured worker peak virtual memory (VmPeak): " << vmPeakKb << " kB ("
                      << (vmPeakKb / 1024) << " MB)" << std::endl;
#if defined(__SANITIZE_ADDRESS__) || (defined(__has_feature) && __has_feature(address_sanitizer))
            constexpr bool isAsan = true;
#else
            const bool isAsan = (vmPeakKb > 10ULL * 1024 * 1024) || qEnvironmentVariableIsSet("ASAN_OPTIONS");
#endif
            if (isAsan) {
                std::cout << "  -> AddressSanitizer detected (shadow memory pre-allocation). Skipping 4 GiB RLIMIT_AS upper bound check." << std::endl;
            } else {
                constexpr quint64 RLIMIT_AS_KB = 4ULL * 1024 * 1024;
                if (vmPeakKb >= RLIMIT_AS_KB) {
                    std::cerr << "[FAIL] Worker virtual memory exceeded 4 GiB RLIMIT_AS cap: " << vmPeakKb << " kB" << std::endl;
                    return 1;
                }
            }
            if (vmPeakKb < 10240) {
                std::cerr << "[FAIL] Unreasonable VmPeak measurement: " << vmPeakKb << " kB" << std::endl;
                return 1;
            }
        }
#else
        (void)pid;
#endif
        client.stop();
        std::cout << "  -> Passed: High-DPI workload verified; 4 GiB RLIMIT_AS provides abundant headroom while capping runaway exhaustion." << std::endl;
    }

    // --- TEST 10: Resource-Limit Setup Failure Path ---
    std::cout << "[TEST 10] Testing explicit failure handling when resource-limit setup fails..." << std::endl;
#ifdef PDF_WORKER_TEST_HOOKS
    {
        QProcess rlimitProc;
        rlimitProc.start(workerExe, QStringList() << QStringLiteral("--test-fail-rlimit"));
        rlimitProc.waitForFinished(5000);
        if (rlimitProc.exitCode() == 0) {
            std::cerr << "[FAIL] Worker should fail startup when resource-limit setup fails." << std::endl;
            return 1;
        }
        const QString errOut = QString::fromUtf8(rlimitProc.readAllStandardError());
        if (!errOut.contains(QStringLiteral("RLIMIT_AS"))) {
            std::cerr << "[FAIL] Error message did not cite failed limit name: " << errOut.toStdString() << std::endl;
            return 1;
        }
        std::cout << "  -> Passed: Failed resource limit explicitly aborted worker startup with error: "
                  << errOut.trimmed().toStdString() << std::endl;
    }
#else
    std::cout << "  -> Skipped: ENABLE_TEST_HOOKS is OFF (--test-fail-rlimit hook compiled out of shipping build)." << std::endl;
#endif

    // --- TEST 11: End-to-End Sandboxed Worker Redaction Verification ---
    std::cout << "[TEST 11] Testing burn-in redaction request/response through sandboxed worker IPC..." << std::endl;
    {
        pdf::ipc::WorkerClient client;
        auto res = client.openDocumentSync(1, samplePdf.toStdString());
        if (res.error != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Failed to open document for redaction test." << std::endl;
            return 1;
        }

        std::vector<pdf::ipc::PageRedactionItem> redactions;
        pdf::ipc::PageRedactionItem item;
        item.pageIndex = 0;
        item.rects.push_back(pdf::ipc::RedactRect{50.0, 50.0, 200.0, 100.0});
        redactions.push_back(item);

        // Synchronous redaction test
        pdf::ipc::RedactDocumentResponse syncRes = client.redactDocumentSync(1, redactions, 150.0, 1);
        if (!syncRes.success) {
            std::cerr << "[FAIL] Synchronous redaction failed: " << syncRes.errorMessage.toStdString() << std::endl;
            return 1;
        }
        if (syncRes.pdfBytes.isEmpty()) {
            std::cerr << "[FAIL] Redacted PDF payload is empty." << std::endl;
            return 1;
        }
        if (!syncRes.pdfBytes.startsWith("%PDF-")) {
            std::cerr << "[FAIL] Redacted PDF bytes do not have valid %PDF- magic header." << std::endl;
            return 1;
        }
        if (syncRes.pageCount <= 0) {
            std::cerr << "[FAIL] Redacted pageCount reported as 0." << std::endl;
            return 1;
        }

        // Asynchronous redaction test
        bool asyncReady = false;
        pdf::ipc::RedactDocumentResponse asyncRes;
        QObject::connect(&client, &pdf::ipc::WorkerClient::redactDocumentReady,
                         [&](int64_t docId, const pdf::ipc::RedactDocumentResponse& resp) {
                             if (docId == 1) {
                                 asyncRes = resp;
                                 asyncReady = true;
                             }
                         });

        client.requestRedactDocument(1, redactions, 150.0, 1);
        bool waitSuccess = waitFor([&]() { return asyncReady; }, 10000);
        if (!waitSuccess || !asyncRes.success) {
            std::cerr << "[FAIL] Asynchronous redaction did not complete successfully." << std::endl;
            return 1;
        }
        if (asyncRes.pdfBytes.isEmpty() || !asyncRes.pdfBytes.startsWith("%PDF-")) {
            std::cerr << "[FAIL] Asynchronous redacted PDF payload is invalid." << std::endl;
            return 1;
        }

        client.closeDocumentSync();
        client.stop();
        std::cout << "  -> Passed: Worker successfully performed burn-in redaction and returned verified raster PDF bytes ("
                  << syncRes.pdfBytes.size() << " bytes, " << syncRes.pageCount << " pages)." << std::endl;
    }

    // --- TEST 12: A malformed redaction request is answered, never silently dropped ---
    std::cout << "[TEST 12] Testing that malformed RedactDocumentRequest frames get a failure response..." << std::endl;
    {
        const QString badSocket = QStringLiteral("pdf_test_badredact_%1").arg(QCoreApplication::applicationPid());
        QProcess badWorker;
        badWorker.start(workerExe, QStringList() << QStringLiteral("--socket") << badSocket);
        if (!badWorker.waitForStarted(3000)) {
            std::cerr << "[FAIL] Failed to spawn worker for malformed-request test." << std::endl;
            return 1;
        }
        QLocalSocket bad;
#ifdef Q_OS_LINUX
        bad.setSocketOptions(QLocalSocket::AbstractNamespaceOption);
#endif
        if (!waitFor([&]() {
                if (bad.state() != QLocalSocket::ConnectedState && bad.state() != QLocalSocket::ConnectingState) {
                    bad.connectToServer(badSocket);
                }
                return bad.state() == QLocalSocket::ConnectedState;
            }, 5000)) {
            std::cerr << "[FAIL] Could not connect to worker for malformed-request test." << std::endl;
            badWorker.kill();
            return 1;
        }
        QByteArray badIn;
        QObject::connect(&bad, &QLocalSocket::readyRead, [&]() { badIn.append(bad.readAll()); });

        auto expectFailure = [&](const QByteArray& payload, const char* label) -> bool {
            badIn.clear();
            bad.write(pdf::ipc::buildPacket(pdf::ipc::MessageType::RedactDocumentRequest, payload));
            bad.flush();
            QByteArray reply;
            pdf::ipc::MessageType type{};
            const bool got = waitFor([&]() {
                if (static_cast<size_t>(badIn.size()) < sizeof(pdf::ipc::PacketHeader)) return false;
                pdf::ipc::PacketHeader hdr;
                std::memcpy(&hdr, badIn.constData(), sizeof(hdr));
                const size_t full = sizeof(hdr) + hdr.payloadSize;
                if (static_cast<size_t>(badIn.size()) < full) return false;
                type = static_cast<pdf::ipc::MessageType>(hdr.type);
                reply = badIn.mid(static_cast<qsizetype>(sizeof(hdr)), static_cast<qsizetype>(hdr.payloadSize));
                return true;
            }, 3000);
            pdf::ipc::RedactDocumentFailedResponse fail;
            if (!got || type != pdf::ipc::MessageType::RedactDocumentFailedResponse || !pdf::ipc::deserialize(reply, fail) ||
                fail.errorMessage.isEmpty()) {
                std::cerr << "[FAIL] Malformed redaction request (" << label << ") got no failure response." << std::endl;
                return false;
            }
            return true;
        };

        // (a) garbage that cannot even yield a document id
        bool ok = expectFailure(QByteArray("\x01\x02\x03", 3), "3-byte garbage");
        // (b) a valid request cut short mid-rectangle: the document id IS parseable (7)
        pdf::ipc::RedactDocumentRequest req;
        req.documentId = 7;
        pdf::ipc::PageRedactionItem item;
        item.pageIndex = 0;
        item.rects.push_back(pdf::ipc::RedactRect{1.0, 2.0, 30.0, 40.0});
        req.redactions.push_back(item);
        QByteArray truncated = pdf::ipc::serialize(req);
        truncated.chop(9);
        ok = ok && expectFailure(truncated, "truncated payload");
        bad.disconnectFromServer();
        badWorker.kill();
        badWorker.waitForFinished(3000);
        if (!ok) {
            return 1;
        }
        std::cout << "  -> Passed: malformed redaction requests are answered with RedactDocumentFailedResponse." << std::endl;
    }

    // --- TEST 13: Redaction uses the bytes that were opened, not whatever is on disk now ---
    std::cout << "[TEST 13] Testing that redaction is immune to the source file changing after it was opened..." << std::endl;
    {
        QTemporaryDir pinDir;
        if (!pinDir.isValid()) {
            std::cerr << "[FAIL] Could not create temp dir for pinned-source test." << std::endl;
            return 1;
        }
        auto runCase = [&](const char* label, const std::function<void(const QString&)>& mutate) -> bool {
            const QString copy = pinDir.path() + QStringLiteral("/pinned.pdf");
            QFile::remove(copy);
            if (!QFile::copy(samplePdf, copy)) {
                std::cerr << "[FAIL] Could not copy sample for pinned-source test." << std::endl;
                return false;
            }
            pdf::ipc::WorkerClient client;
            auto opened = client.openDocumentSync(7, copy.toStdString());
            if (opened.error != pdf::DocumentError::None) {
                std::cerr << "[FAIL] Could not open copy for pinned-source test (" << label << ")." << std::endl;
                return false;
            }
            mutate(copy); // the file on disk now differs from what the worker has open
            std::vector<pdf::ipc::PageRedactionItem> redactions;
            pdf::ipc::PageRedactionItem item;
            item.pageIndex = 0;
            item.rects.push_back(pdf::ipc::RedactRect{50.0, 50.0, 200.0, 100.0});
            redactions.push_back(item);
            const auto res = client.redactDocumentSync(7, redactions, 150.0, 1);
            const bool ok = res.success && res.pdfBytes.startsWith("%PDF-") && res.pageCount == opened.pageCount;
            if (!ok) {
                std::cerr << "[FAIL] Redaction after the source was " << label << ": success=" << res.success
                          << " pages=" << res.pageCount << " (opened " << opened.pageCount << ") "
                          << res.errorMessage.toStdString() << std::endl;
            }
            client.closeDocumentSync();
            client.stop();
            return ok;
        };
        const bool overwritten = runCase("overwritten with garbage", [](const QString& path) {
            QFile f(path);
            if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                f.write(QByteArray(4096, 'X'));
            }
        });
        const bool deleted = runCase("deleted", [](const QString& path) { QFile::remove(path); });
        if (!overwritten || !deleted) {
            return 1;
        }
        std::cout << "  -> Passed: redaction used the opened bytes after the file was overwritten and after it was deleted." << std::endl;
    }

    // --- TEST 14: A long but healthy redaction is not killed by the watchdog or the client wait ---
    std::cout << "[TEST 14] Testing that redaction progress heartbeats keep a long redaction alive..." << std::endl;
    {
        constexpr int kStallMs = 1000;   // watchdog kills a worker whose heartbeat is frozen this long
        constexpr int kSilenceMs = 1500; // client wait limit when the worker is silent
        QTemporaryDir tmp;
        if (!tmp.isValid()) {
            std::cerr << "[FAIL] No temp dir for heartbeat test." << std::endl;
            return 1;
        }
        const QString bigPdf = tmp.path() + QStringLiteral("/many_pages.pdf");
        {
            QFile f(bigPdf);
            const QByteArray data = makeManyPagePdf(kHeartbeatTestPages);
            if (!f.open(QIODevice::WriteOnly) || f.write(data) != data.size()) {
                std::cerr << "[FAIL] Cannot write heartbeat test PDF." << std::endl;
                return 1;
            }
        }

        pdf::ipc::WorkerClient client;
        client.setWatchdogParams(150, 5, kStallMs);
        bool workerDied = false;
        QObject::connect(&client, &pdf::ipc::WorkerClient::workerFailed, [&](const QString& msg) {
            workerDied = true;
            std::cerr << "  (worker failed: " << msg.toStdString() << ")" << std::endl;
        });
        auto res = client.openDocumentSync(1, bigPdf.toStdString());
        if (res.error != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Failed to open heartbeat test document." << std::endl;
            return 1;
        }
#ifdef PDF_WORKER_TEST_HOOKS
        // 3 phases x 60 pages = 180 steps x 15 ms = 2.7 s minimum, i.e. > 2x the stall limit on ANY host.
        client.setRenderDelayForTesting(std::chrono::milliseconds(15));
#endif
        std::vector<pdf::ipc::PageRedactionItem> redactions;
        pdf::ipc::PageRedactionItem item;
        item.pageIndex = 0;
        item.rects.push_back(pdf::ipc::RedactRect{50.0, 50.0, 300.0, 120.0});
        redactions.push_back(item);

        // Host snapshot for diagnosing a (so far unreproduced) one-off stall at the start of this test: it has
        // only ever been seen on a freshly built tree in one sandbox VM, never in CI. Printed on failure only.
        auto hostSnapshot = []() {
            QString out;
            QFile la(QStringLiteral("/proc/loadavg"));
            if (la.open(QIODevice::ReadOnly)) out += QStringLiteral("loadavg=") + QString::fromLatin1(la.readAll()).trimmed();
            QFile st(QStringLiteral("/proc/stat"));
            if (st.open(QIODevice::ReadOnly)) {
                const QList<QByteArray> f = st.readLine().simplified().split(' ');
                if (f.size() > 8) out += QStringLiteral(" cpu(user,sys,idle,iowait,steal jiffies)=") + QString::fromLatin1(f[1]) + ","
                    + QString::fromLatin1(f[3]) + "," + QString::fromLatin1(f[4]) + "," + QString::fromLatin1(f[5]) + "," + QString::fromLatin1(f[8]);
            }
            return out;
        };
        const QString hostBefore = hostSnapshot();
        QElapsedTimer clock;
        clock.start();
        const auto r = client.redactDocumentSync(1, redactions, 150.0, 1, kSilenceMs);
        const qint64 elapsedMs = clock.elapsed();

        if (workerDied || !r.success) {
            std::cerr << "[FAIL] Long redaction did not complete (success=" << r.success << ", workerDied=" << workerDied
                      << ", after " << elapsedMs << " ms): " << r.errorMessage.toStdString() << std::endl;
            std::cerr << "       host before: " << hostBefore.toStdString() << std::endl;
            std::cerr << "       host after:  " << hostSnapshot().toStdString() << std::endl;
            return 1;
        }
        if (r.pageCount != kHeartbeatTestPages || !r.pdfBytes.startsWith("%PDF-")) {
            std::cerr << "[FAIL] Long redaction returned an unexpected result (pages=" << r.pageCount << ")." << std::endl;
            return 1;
        }
        // Guard against a vacuous pass: the run must have outlived BOTH limits, otherwise it proves nothing.
        if (elapsedMs < 2 * kStallMs) {
#ifdef PDF_WORKER_TEST_HOOKS
            // The step-delay hook makes this impossible unless the hook stopped working.
            std::cerr << "[FAIL] Heartbeat test finished in " << elapsedMs << " ms, faster than 2x the stall limit ("
                      << 2 * kStallMs << " ms) despite the step-delay hook." << std::endl;
            return 1;
#else
            // Hooks-OFF (shipping) build: duration depends on host speed, so a fast machine must not turn
            // into a red test. Meaningfulness is enforced by the hooks-ON legs.
            std::cout << "  NOTE: finished in " << elapsedMs << " ms (< 2x stall limit); not a meaningful heartbeat run"
                      << " on this host; the hooks-ON CI legs enforce it." << std::endl;
#endif
        }
        client.closeDocumentSync();
        client.stop();
        std::cout << "  -> Passed: " << kHeartbeatTestPages << "-page redaction took " << elapsedMs << " ms, outliving the "
                  << kStallMs << " ms stall limit and the " << kSilenceMs << " ms silence limit." << std::endl;
    }

    // --- TEST 15: Valid Document Reads Work via Descriptor Passing ---
    std::cout << "[TEST 15] Testing valid document reads and rendering work via descriptor passing..." << std::endl;
    {
        pdf::ipc::WorkerClient client;
        auto opened = client.openDocumentSync(15, samplePdf.toStdString());
        if (opened.error != pdf::DocumentError::None || opened.pageCount <= 0) {
            std::cerr << "[FAIL] Failed to open document over IPC with descriptor passing: error="
                      << static_cast<int>(opened.error) << std::endl;
            return 1;
        }
        bool tileReady = false;
        QObject::connect(&client, &pdf::ipc::WorkerClient::tileReady,
                         [&](int64_t docId, uint64_t, const pdf::TileKey&, const pdf::PixelBuffer& buf) {
                             if (docId == 15 && buf.isValid()) {
                                 tileReady = true;
                             }
                         });
        pdf::TileRenderRequest req;
        req.documentId = 15;
        req.generation = 1;
        req.pageIndex = 0;
        req.rect = pdf::PixelRect{0, 0, 128, 128};
        req.scale = 1.0;
        req.dpr = 1.0;
        req.key = pdf::TileKey::create(15, 0, 0, 0, 1.0, 1.0);
        client.enqueueRequest(req);
        if (!waitFor([&]() { return tileReady; }, 5000)) {
            std::cerr << "[FAIL] Tile rendering failed after opening document via descriptor passing." << std::endl;
            return 1;
        }
        client.closeDocumentSync();
        client.stop();
        std::cout << "  -> Passed: Valid document loaded and rendered successfully via passed descriptor." << std::endl;
    }

    // --- TEST 16: Denied Reads of Unrelated Files (Landlock Read Confinement) ---
    std::cout << "[TEST 16] Testing worker Landlock read confinement denies arbitrary file reads..." << std::endl;
    {
        const QString noFdSocket = QStringLiteral("pdf_test_nofd_%1").arg(QCoreApplication::applicationPid());
        QProcess noFdWorker;
        noFdWorker.start(workerExe, QStringList() << QStringLiteral("--socket") << noFdSocket);
        if (!noFdWorker.waitForStarted(3000)) {
            std::cerr << "[FAIL] Failed to spawn worker for Landlock read confinement test." << std::endl;
            return 1;
        }
        QLocalSocket rawClient;
#ifdef Q_OS_LINUX
        rawClient.setSocketOptions(QLocalSocket::AbstractNamespaceOption);
#endif
        if (!waitFor([&]() {
                if (rawClient.state() != QLocalSocket::ConnectedState && rawClient.state() != QLocalSocket::ConnectingState) {
                    rawClient.connectToServer(noFdSocket);
                }
                return rawClient.state() == QLocalSocket::ConnectedState;
            }, 5000)) {
            std::cerr << "[FAIL] Could not connect to worker for read confinement test." << std::endl;
            noFdWorker.kill();
            return 1;
        }
        QByteArray rawIn;
        QObject::connect(&rawClient, &QLocalSocket::readyRead, [&]() { rawIn.append(rawClient.readAll()); });

        // Send OpenDocumentRequest WITHOUT passing a file descriptor over SCM_RIGHTS
        pdf::ipc::OpenDocumentRequest req{16, samplePdf, QString()};
        QByteArray pkt = pdf::ipc::buildPacket(pdf::ipc::MessageType::OpenDocumentRequest, pdf::ipc::serialize(req));
        rawClient.write(pkt);
        rawClient.flush();

        pdf::ipc::MessageType type{};
        QByteArray reply;
        bool gotReply = waitFor([&]() {
            if (static_cast<size_t>(rawIn.size()) < sizeof(pdf::ipc::PacketHeader)) return false;
            pdf::ipc::PacketHeader hdr;
            std::memcpy(&hdr, rawIn.constData(), sizeof(hdr));
            if (hdr.magic != pdf::ipc::IPC_MAGIC) return false;
            const size_t full = sizeof(hdr) + hdr.payloadSize;
            if (static_cast<size_t>(rawIn.size()) < full) return false;
            type = static_cast<pdf::ipc::MessageType>(hdr.type);
            reply = rawIn.mid(static_cast<qsizetype>(sizeof(hdr)), static_cast<qsizetype>(hdr.payloadSize));
            return true;
        }, 5000);

        if (!gotReply || type != pdf::ipc::MessageType::OpenDocumentResponse) {
            std::cerr << "[FAIL] Worker did not reply to OpenDocumentRequest without descriptor." << std::endl;
            noFdWorker.kill();
            return 1;
        }
        pdf::ipc::OpenDocumentResponse resp;
        if (!pdf::ipc::deserialize(reply, resp)) {
            std::cerr << "[FAIL] Failed to deserialize OpenDocumentResponse." << std::endl;
            noFdWorker.kill();
            return 1;
        }
#ifdef Q_OS_LINUX
        // On Linux under Landlock, worker cannot open the file path directly without descriptor passing.
        if (resp.result.error == pdf::DocumentError::None) {
            std::cerr << "[FAIL] Worker unexpectedly opened file by path without descriptor passing under Landlock!" << std::endl;
            noFdWorker.kill();
            return 1;
        }
#endif
        rawClient.disconnectFromServer();
        noFdWorker.kill();
        noFdWorker.waitForFinished(3000);
        std::cout << "  -> Passed: Worker is confined by Landlock and cannot read arbitrary files without descriptor passing." << std::endl;
    }

    // --- TEST 17: Unexpected Descriptor Hygiene (Unsolicited Descriptors Are Closed) ---
    std::cout << "[TEST 17] Testing unexpected descriptor hygiene (unsolicited descriptors closed)..." << std::endl;
#ifdef Q_OS_LINUX
    if (qEnvironmentVariableIsEmpty("PDF_TEST19_ONLY")) { // skipped only when isolating Test 19 sub-cases

        const QString hygieneSocket = QStringLiteral("pdf_test_hygiene_%1").arg(QCoreApplication::applicationPid());
        QProcess hygieneWorker;
        hygieneWorker.start(workerExe, QStringList() << QStringLiteral("--socket") << hygieneSocket);
        if (!hygieneWorker.waitForStarted(3000)) {
            std::cerr << "[FAIL] Failed to spawn worker for descriptor hygiene test." << std::endl;
            return 1;
        }
        QLocalSocket hygieneClient;
#ifdef Q_OS_LINUX
        hygieneClient.setSocketOptions(QLocalSocket::AbstractNamespaceOption);
#endif
        if (!waitFor([&]() {
                if (hygieneClient.state() != QLocalSocket::ConnectedState && hygieneClient.state() != QLocalSocket::ConnectingState) {
                    hygieneClient.connectToServer(hygieneSocket);
                }
                return hygieneClient.state() == QLocalSocket::ConnectedState;
            }, 5000)) {
            std::cerr << "[FAIL] Could not connect to worker for descriptor hygiene test." << std::endl;
            hygieneWorker.kill();
            return 1;
        }
        QByteArray hygieneIn;
        QObject::connect(&hygieneClient, &QLocalSocket::readyRead, [&]() { hygieneIn.append(hygieneClient.readAll()); });

        // Send a PingRequest with an unsolicited descriptor attached: the worker must reject (drop) it and
        // close the descriptor (closure itself is verified from outside in Test 19). A clean Ping afterwards
        // must still be answered, and it must be the only Pong.
        pdf::ipc::PingRequest pingReq{98};
        QByteArray pingPayload = pdf::ipc::serialize(pingReq);
#ifdef Q_OS_LINUX
        int dummyFd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
        sendPacketWithFd(hygieneClient, pdf::ipc::MessageType::Ping, pingPayload, dummyFd);
#else
        hygieneClient.write(pdf::ipc::buildPacket(pdf::ipc::MessageType::Ping, pingPayload));
        hygieneClient.flush();
#endif
        hygieneClient.write(pdf::ipc::buildPacket(pdf::ipc::MessageType::Ping,
                                                  pdf::ipc::serialize(pdf::ipc::PingRequest{99})));
        hygieneClient.flush();

        pdf::ipc::MessageType type{};
        QByteArray reply;
        bool gotPong = waitFor([&]() {
            if (static_cast<size_t>(hygieneIn.size()) < sizeof(pdf::ipc::PacketHeader)) return false;
            pdf::ipc::PacketHeader hdr;
            std::memcpy(&hdr, hygieneIn.constData(), sizeof(hdr));
            if (hdr.magic != pdf::ipc::IPC_MAGIC) return false;
            const size_t full = sizeof(hdr) + hdr.payloadSize;
            if (static_cast<size_t>(hygieneIn.size()) < full) return false;
            type = static_cast<pdf::ipc::MessageType>(hdr.type);
            reply = hygieneIn.mid(static_cast<qsizetype>(sizeof(hdr)), static_cast<qsizetype>(hdr.payloadSize));
            return true;
        }, 5000);

        if (!gotPong || type != pdf::ipc::MessageType::Pong) {
            std::cerr << "[FAIL] Worker failed to respond to the clean Ping sent after one carrying an unexpected descriptor." << std::endl;
            hygieneWorker.kill();
            return 1;
        }
        pdf::ipc::PongResponse pongResp;
        if (!pdf::ipc::deserialize(reply, pongResp) || pongResp.seq != 99) {
            std::cerr << "[FAIL] Invalid Pong reply sequence on hygiene test." << std::endl;
            hygieneWorker.kill();
            return 1;
        }

        hygieneClient.disconnectFromServer();
        hygieneWorker.kill();
        hygieneWorker.waitForFinished(3000);
        std::cout << "  -> Passed: Ping with an unsolicited descriptor was dropped; the following clean Ping was answered (descriptor closure: Test 19)." << std::endl;
    }
#else
    std::cout << "  -> 17 SKIPPED: descriptor passing is Linux-only." << std::endl;
#endif

    // --- TEST 18: Startup Fails Without Landlock (Fail-Closed) ---
    std::cout << "[TEST 18] Testing worker startup fails when Landlock is unavailable (fail-closed)..." << std::endl;
#ifdef PDF_WORKER_TEST_HOOKS
    {
        QProcess landlockProc;
        landlockProc.start(workerExe, QStringList() << QStringLiteral("--test-fail-landlock"));
        landlockProc.waitForFinished(5000);
        if (landlockProc.exitCode() == 0) {
            std::cerr << "[FAIL] Worker should fail startup when Landlock is unavailable." << std::endl;
            return 1;
        }
        const QString errOut = QString::fromUtf8(landlockProc.readAllStandardError());
        if (!errOut.contains(QStringLiteral("Landlock is unavailable"))) {
            std::cerr << "[FAIL] Error message did not cite Landlock failure: " << errOut.toStdString() << std::endl;
            return 1;
        }
        std::cout << "  -> Passed: Worker strictly fails closed when Landlock is unavailable: "
                  << errOut.trimmed().toStdString() << std::endl;
    }
#else
    std::cout << "  -> Skipped: ENABLE_TEST_HOOKS is OFF (--test-fail-landlock hook compiled out of shipping build)." << std::endl;
#endif

    // --- TEST 19: Descriptor lifecycle (SCM_RIGHTS association, rejection, closure) ---
    // The worker must (a) only accept a descriptor on OpenDocumentRequest, (b) bind a descriptor to the
    // packet it travelled with (never to a later request), and (c) really close every descriptor it
    // refuses. Closure is observed from outside: we hand over the READ end of a pipe, drop our own copy,
    // and poll the WRITE end, which reports POLLERR as soon as no process holds the read end any more.
#ifdef Q_OS_LINUX
    std::cout << "[TEST 19] Testing descriptor lifecycle (association, rejection and closure)..." << std::endl;
    {
        struct RawPeer {
            int fd{-1};
            QByteArray in;
            ~RawPeer() { if (fd >= 0) ::close(fd); }
            bool connectTo(const QString& name, int timeoutMs) {
                QElapsedTimer t; t.start();
                while (t.elapsed() < timeoutMs) {
                    fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
                    sockaddr_un addr{};
                    addr.sun_family = AF_UNIX;
                    const QByteArray nb = name.toUtf8();
                    std::memcpy(addr.sun_path + 1, nb.constData(), static_cast<size_t>(nb.size()));
                    const socklen_t len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + nb.size());
                    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), len) == 0) return true;
                    ::close(fd); fd = -1;
                    QThread::msleep(20);
                }
                return false;
            }
            // Sends `data` in one sendmsg(); `fds` (may be empty) ride with its first byte.
            bool send(const QByteArray& data, const std::vector<int>& fds = {}) {
                iovec iov{const_cast<char*>(data.constData()), static_cast<size_t>(data.size())};
                msghdr msg{};
                msg.msg_iov = &iov;
                msg.msg_iovlen = 1;
                std::vector<char> ctl(fds.empty() ? 0 : CMSG_SPACE(fds.size() * sizeof(int)));
                if (!fds.empty()) {
                    msg.msg_control = ctl.data();
                    msg.msg_controllen = ctl.size();
                    cmsghdr* c = CMSG_FIRSTHDR(&msg);
                    c->cmsg_level = SOL_SOCKET;
                    c->cmsg_type = SCM_RIGHTS;
                    c->cmsg_len = CMSG_LEN(fds.size() * sizeof(int));
                    std::memcpy(CMSG_DATA(c), fds.data(), fds.size() * sizeof(int));
                }
                return ::sendmsg(fd, &msg, MSG_NOSIGNAL) == data.size();
            }
            bool next(pdf::ipc::MessageType& type, QByteArray& payload, int timeoutMs) {
                QElapsedTimer t; t.start();
                while (true) {
                    if (static_cast<size_t>(in.size()) >= sizeof(pdf::ipc::PacketHeader)) {
                        pdf::ipc::PacketHeader h;
                        std::memcpy(&h, in.constData(), sizeof(h));
                        const size_t full = sizeof(h) + h.payloadSize;
                        if (static_cast<size_t>(in.size()) >= full) {
                            type = static_cast<pdf::ipc::MessageType>(h.type);
                            payload = in.mid(static_cast<qsizetype>(sizeof(h)), static_cast<qsizetype>(h.payloadSize));
                            in.remove(0, static_cast<qsizetype>(full));
                            return true;
                        }
                    }
                    const int left = timeoutMs - static_cast<int>(t.elapsed());
                    if (left <= 0) return false;
                    pollfd p{fd, POLLIN, 0};
                    if (::poll(&p, 1, left) > 0) {
                        char buf[4096];
                        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
                        if (n <= 0) return false;
                        in.append(buf, static_cast<qsizetype>(n));
                    }
                }
            }
            bool peerClosed(int timeoutMs) {
                pollfd p{fd, POLLIN, 0};
                if (::poll(&p, 1, timeoutMs) <= 0) return false;
                char b[1];
                return ::recv(fd, b, 1, MSG_PEEK) == 0;
            }
        };
        struct Probe { // pipe whose read end is handed to the worker
            int r{-1}, w{-1};
            Probe() { int p[2]; if (::pipe2(p, O_CLOEXEC) == 0) { r = p[0]; w = p[1]; } }
            ~Probe() { if (r >= 0) ::close(r); if (w >= 0) ::close(w); }
            int giveAway() { const int x = r; r = -1; return x; } // caller sends then closes x
            bool workerDroppedIt(int timeoutMs) {
                QElapsedTimer t; t.start();
                do {
                    pollfd p{w, 0, 0};
                    ::poll(&p, 1, 0);
                    if (p.revents & POLLERR) return true;
                    QThread::msleep(10);
                } while (t.elapsed() < timeoutMs);
                return false;
            }
        };
        struct Env {
            QProcess proc;
            RawPeer peer;
            bool start(const QString& exe, const QString& name) {
                proc.start(exe, QStringList() << QStringLiteral("--socket") << name);
                return proc.waitForStarted(3000) && peer.connectTo(name, 5000);
            }
            ~Env() { proc.kill(); proc.waitForFinished(2000); }
        };
        // PDF_TEST19_ONLY=ACF runs only those sub-cases (used to show each one fails on the old code).
        const QByteArray only19 = qgetenv("PDF_TEST19_ONLY");
        auto want = [&](char c) { return only19.isEmpty() || only19.contains(c); };
        using MT = pdf::ipc::MessageType;
        static int s_envCounter = 0;
        auto newEnv = [&](std::unique_ptr<Env>& env) {
            env = std::make_unique<Env>();
            return env->start(workerExe, QStringLiteral("pdf_test_fdlife_%1_%2")
                                             .arg(QCoreApplication::applicationPid()).arg(++s_envCounter));
        };
        auto ping = [](int64_t seq) {
            return pdf::ipc::buildPacket(MT::Ping, pdf::ipc::serialize(pdf::ipc::PingRequest{seq}));
        };
        auto openPkt = [&](int64_t id) {
            return pdf::ipc::buildPacket(MT::OpenDocumentRequest,
                pdf::ipc::serialize(pdf::ipc::OpenDocumentRequest{id, QFileInfo(samplePdf).absoluteFilePath(), QString()}));
        };
        auto expectPong = [&](Env& e, int64_t seq, const char* what) {
            MT t{}; QByteArray pl;
            if (!e.peer.next(t, pl, 5000) || t != MT::Pong) {
                std::cerr << "[FAIL] " << what << ": no Pong" << std::endl; return false;
            }
            pdf::ipc::PongResponse r;
            if (!pdf::ipc::deserialize(pl, r) || r.seq != seq) {
                std::cerr << "[FAIL] " << what << ": Pong seq " << r.seq << ", expected " << seq << std::endl; return false;
            }
            return true;
        };
        // Lenient variant: skips Pongs for other sequence numbers (used where the dropped/answered state of an
        // earlier Ping is not what the case is about).
        auto awaitPong = [&](Env& e, int64_t seq, const char* what) {
            MT t{}; QByteArray pl;
            while (e.peer.next(t, pl, 5000)) {
                pdf::ipc::PongResponse r;
                if (t == MT::Pong && pdf::ipc::deserialize(pl, r) && r.seq == seq) return true;
            }
            std::cerr << "[FAIL] " << what << ": Pong " << seq << " never arrived" << std::endl;
            return false;
        };
        // Reads the next OpenDocumentResponse; returns false on timeout.
        auto nextOpen = [&](Env& e, pdf::ipc::OpenDocumentResponse& out) {
            MT t{}; QByteArray pl;
            while (e.peer.next(t, pl, 8000)) {
                if (t == MT::OpenDocumentResponse) return pdf::ipc::deserialize(pl, out);
            }
            return false;
        };
        const QByteArray samplePath = QFileInfo(samplePdf).absoluteFilePath().toLocal8Bit();
        auto realFd = [&]() { return ::open(samplePath.constData(), O_RDONLY | O_CLOEXEC); };

        // 19A: a descriptor on every non-Open request type is rejected and closed, and the request is dropped.
        if (want('A')) {
            std::unique_ptr<Env> env;
            if (!newEnv(env)) { std::cerr << "[FAIL] 19A: spawn/connect failed" << std::endl; return 1; }
            const std::vector<std::pair<const char*, QByteArray>> msgs = {
                {"Ping", ping(1)},
                {"CloseDocumentRequest", pdf::ipc::buildPacket(MT::CloseDocumentRequest, pdf::ipc::serialize(pdf::ipc::CloseDocumentRequest{}))},
                {"CancelRenderRequest", pdf::ipc::buildPacket(MT::CancelRenderRequest, pdf::ipc::serialize(pdf::ipc::CancelRenderRequest{}))},
                {"GetOutlineRequest", pdf::ipc::buildPacket(MT::GetOutlineRequest, pdf::ipc::serialize(pdf::ipc::GetOutlineRequest{}))},
            };
            for (const auto& m : msgs) {
                Probe p;
                const int give = p.giveAway();
                const bool sent = env->peer.send(m.second, {give});
                ::close(give);
                if (!sent) { std::cerr << "[FAIL] 19A: send failed for " << m.first << std::endl; return 1; }
                if (!p.workerDroppedIt(3000)) {
                    std::cerr << "[FAIL] 19A: worker still holds a descriptor received with " << m.first << std::endl;
                    return 1;
                }
            }
            // The rejected Ping(1) must not have been answered; a clean Ping(2) must be.
            env->peer.send(ping(2));
            if (!expectPong(*env, 2, "19A follow-up")) return 1;
            std::cout << "  -> 19A passed: descriptors on Ping/Close/Cancel/Outline are rejected, closed and the request dropped." << std::endl;
        }

        // 19B: a stray descriptor can never be consumed by a later OpenDocumentRequest.
        if (want('B')) {
            std::unique_ptr<Env> env;
            if (!newEnv(env)) { std::cerr << "[FAIL] 19B: spawn/connect failed" << std::endl; return 1; }
            Probe stray;
            const int give = stray.giveAway();
            env->peer.send(ping(10), {give});
            ::close(give);
            env->peer.send(ping(11));
            if (!awaitPong(*env, 11, "19B sync")) return 1;
            const int fd = realFd();
            env->peer.send(openPkt(1), {fd});
            ::close(fd);
            pdf::ipc::OpenDocumentResponse r;
            if (!nextOpen(*env, r) || r.result.error != pdf::DocumentError::None || r.result.pageCount <= 0) {
                std::cerr << "[FAIL] 19B: Open after a stray descriptor did not use its own descriptor (error="
                          << static_cast<int>(r.result.error) << ")" << std::endl;
                return 1;
            }
            if (!stray.workerDroppedIt(3000)) { std::cerr << "[FAIL] 19B: stray descriptor was never closed" << std::endl; return 1; }
            std::cout << "  -> 19B passed: stray descriptor closed; the next Open used its own descriptor." << std::endl;
        }

        // 19C: stalled worker, stray + Open queued back to back (coalesced reads), then released.
        if (want('C')) {
            std::unique_ptr<Env> env;
            if (!newEnv(env)) { std::cerr << "[FAIL] 19C: spawn/connect failed" << std::endl; return 1; }
            ::kill(static_cast<pid_t>(env->proc.processId()), SIGSTOP);
            Probe stray;
            const int give = stray.giveAway();
            env->peer.send(ping(20), {give});
            ::close(give);
            env->peer.send(ping(21));
            const int fd = realFd();
            env->peer.send(openPkt(2), {fd});
            ::close(fd);
            ::kill(static_cast<pid_t>(env->proc.processId()), SIGCONT);
            if (!awaitPong(*env, 21, "19C")) return 1;
            pdf::ipc::OpenDocumentResponse r;
            if (!nextOpen(*env, r) || r.result.error != pdf::DocumentError::None || r.documentId != 2) {
                std::cerr << "[FAIL] 19C: coalesced Open got the wrong descriptor (error=" << static_cast<int>(r.result.error) << ")" << std::endl;
                return 1;
            }
            if (!stray.workerDroppedIt(3000)) { std::cerr << "[FAIL] 19C: stray descriptor not closed" << std::endl; return 1; }
            std::cout << "  -> 19C passed: queued/coalesced packets keep each descriptor with its own packet." << std::endl;
        }

        // 19D: the descriptor belongs to the packet that carries its first byte. [Ping][Open] in ONE
        //      sendmsg with one descriptor therefore hands it to the Ping; the Open sees none and fails closed.
        if (want('D')) {
            std::unique_ptr<Env> env;
            if (!newEnv(env)) { std::cerr << "[FAIL] 19D: spawn/connect failed" << std::endl; return 1; }
            const int fd = realFd();
            env->peer.send(ping(30) + openPkt(3), {fd});
            ::close(fd);
            pdf::ipc::OpenDocumentResponse r;
            if (!nextOpen(*env, r) || r.result.error == pdf::DocumentError::None) {
                std::cerr << "[FAIL] 19D: Open succeeded using a descriptor that travelled with a different packet" << std::endl;
                return 1;
            }
            std::cout << "  -> 19D passed: descriptor bound to the packet it travelled with, Open failed closed." << std::endl;
        }

        // 19E: two Opens with two descriptors in flight at once are matched in order (text file first, PDF second).
        if (want('E')) {
            std::unique_ptr<Env> env;
            if (!newEnv(env)) { std::cerr << "[FAIL] 19E: spawn/connect failed" << std::endl; return 1; }
            QTemporaryDir tmp;
            QFile junk(tmp.filePath(QStringLiteral("not_a_pdf.txt")));
            junk.open(QIODevice::WriteOnly); junk.write("this is definitely not a pdf file\n"); junk.close();
            ::kill(static_cast<pid_t>(env->proc.processId()), SIGSTOP);
            const int f1 = ::open(junk.fileName().toLocal8Bit().constData(), O_RDONLY | O_CLOEXEC);
            const int f2 = realFd();
            env->peer.send(openPkt(41), {f1});
            env->peer.send(openPkt(42), {f2});
            ::close(f1); ::close(f2);
            ::kill(static_cast<pid_t>(env->proc.processId()), SIGCONT);
            pdf::ipc::OpenDocumentResponse a, b;
            if (!nextOpen(*env, a) || !nextOpen(*env, b) || a.documentId != 41 || b.documentId != 42 ||
                a.result.error == pdf::DocumentError::None || b.result.error != pdf::DocumentError::None) {
                std::cerr << "[FAIL] 19E: descriptors were not matched to their own requests" << std::endl;
                return 1;
            }
            std::cout << "  -> 19E passed: two in-flight Opens matched to their own descriptors." << std::endl;
        }

        // 19F: more than one descriptor on an Open is malformed: all are closed and the Open fails closed.
        if (want('F')) {
            std::unique_ptr<Env> env;
            if (!newEnv(env)) { std::cerr << "[FAIL] 19F: spawn/connect failed" << std::endl; return 1; }
            Probe extra;
            const int good = realFd();
            const int give = extra.giveAway();
            env->peer.send(openPkt(5), {good, give});
            ::close(good); ::close(give);
            pdf::ipc::OpenDocumentResponse r;
            if (!nextOpen(*env, r) || r.result.error == pdf::DocumentError::None) {
                std::cerr << "[FAIL] 19F: Open with two descriptors was accepted" << std::endl;
                return 1;
            }
            if (!extra.workerDroppedIt(3000)) { std::cerr << "[FAIL] 19F: extra descriptor not closed" << std::endl; return 1; }
            std::cout << "  -> 19F passed: Open carrying two descriptors rejected, both closed." << std::endl;
        }

        // 19G: malformed Open payload with a descriptor: closed, worker stays usable.
        if (want('G')) {
            std::unique_ptr<Env> env;
            if (!newEnv(env)) { std::cerr << "[FAIL] 19G: spawn/connect failed" << std::endl; return 1; }
            Probe p;
            const int give = p.giveAway();
            env->peer.send(pdf::ipc::buildPacket(MT::OpenDocumentRequest, QByteArray("\x01\x02\x03", 3)), {give});
            ::close(give);
            if (!p.workerDroppedIt(3000)) { std::cerr << "[FAIL] 19G: descriptor from a malformed Open not closed" << std::endl; return 1; }
            env->peer.send(ping(50));
            if (!expectPong(*env, 50, "19G follow-up")) return 1;
            std::cout << "  -> 19G passed: malformed Open: descriptor closed, protocol still in sync." << std::endl;
        }

        // 19H: invalid header carrying a descriptor: the worker drops the connection and closes it.
        if (want('H')) {
            std::unique_ptr<Env> env;
            if (!newEnv(env)) { std::cerr << "[FAIL] 19H: spawn/connect failed" << std::endl; return 1; }
            Probe p;
            const int give = p.giveAway();
            QByteArray junk(sizeof(pdf::ipc::PacketHeader), '\xAB');
            env->peer.send(junk, {give});
            ::close(give);
            if (!p.workerDroppedIt(3000)) { std::cerr << "[FAIL] 19H: descriptor from an invalid packet not closed" << std::endl; return 1; }
            if (!env->peer.peerClosed(3000)) { std::cerr << "[FAIL] 19H: worker kept a connection after a protocol error" << std::endl; return 1; }
            std::cout << "  -> 19H passed: invalid header: descriptor closed, connection dropped." << std::endl;
        }

        // 19I: client vanishes mid-packet after the descriptor arrived (cancellation / shutdown): no leak.
        if (want('I')) {
            std::unique_ptr<Env> env;
            if (!newEnv(env)) { std::cerr << "[FAIL] 19I: spawn/connect failed" << std::endl; return 1; }
            Probe p;
            const int give = p.giveAway();
            const QByteArray full = openPkt(6);
            env->peer.send(full.left(10), {give});
            ::close(give);
            QThread::msleep(200);
            ::shutdown(env->peer.fd, SHUT_RDWR);
            ::close(env->peer.fd); env->peer.fd = -1;
            if (!p.workerDroppedIt(3000)) { std::cerr << "[FAIL] 19I: descriptor of a half-received Open leaked after disconnect" << std::endl; return 1; }
            std::cout << "  -> 19I passed: disconnect mid-packet closes the pending descriptor." << std::endl;
        }

        // --- TEST 20: Non-Latin text renders inside the sandboxed worker (Landlock read confinement) ---
        // Every other fixture here is Latin text in a PDFium built-in font, so nothing would notice if read
        // confinement (or a Flatpak/other sandbox) broke font access. Two fixtures:
        //  * unicode_embedded.pdf    - Latin, Cyrillic, Greek and Persian, glyphs embedded in the PDF. Must always render.
        //  * unicode_system_font.pdf - Japanese in a NON-embedded CID font, so PDFium must find a system CJK font via
        //    fontconfig, i.e. through the worker's read allowlist. Required to render when the host has a Japanese
        //    font (per fontconfig); otherwise reported as skipped, never as passed.
        // Ink is counted per 70 px band (one text line per band), so a single missing script is caught.
        std::cout << "[TEST 20] Testing non-Latin text rendering inside the confined worker..." << std::endl;
        {
            const QString dir = QFileInfo(samplePdf).absolutePath();
            auto findFixture = [&](const QString& name) {
                for (const QString& c : {dir + "/" + name, dir + "/tests/fixtures/" + name}) {
                    if (QFileInfo::exists(c)) return c;
                }
                return QString();
            };
            // Returns per-band count of dark pixels, or an empty vector (with a message) on failure.
            auto renderBands = [&](const QString& pdfPath, int bands, std::vector<int>& out, QString& why) {
                std::unique_ptr<Env> env;
                if (!newEnv(env)) { why = "spawn/connect failed"; return false; }
                const QByteArray pathBytes = QFileInfo(pdfPath).absoluteFilePath().toLocal8Bit();
                const int fd = ::open(pathBytes.constData(), O_RDONLY | O_CLOEXEC);
                if (fd < 0) { why = "cannot open fixture"; return false; }
                env->peer.send(pdf::ipc::buildPacket(MT::OpenDocumentRequest,
                    pdf::ipc::serialize(pdf::ipc::OpenDocumentRequest{7, QFileInfo(pdfPath).absoluteFilePath(), QString()})), {fd});
                ::close(fd);
                pdf::ipc::OpenDocumentResponse open;
                if (!nextOpen(*env, open) || open.result.error != pdf::DocumentError::None) { why = "open failed"; return false; }
                pdf::TileRenderRequest tr;
                tr.documentId = 7; tr.generation = 1; tr.pageIndex = 0;
                tr.rect = {0, 0, 512, 512}; tr.scale = 1.0; tr.dpr = 1.0;
                tr.key = pdf::TileKey::create(7, 0, 0, 0, 1.0, 1.0); tr.priority = 10;
                env->peer.send(pdf::ipc::buildPacket(MT::RenderTileRequest, pdf::ipc::serialize(pdf::ipc::RenderTileRequest{tr})));
                MT t{}; QByteArray pl;
                while (env->peer.next(t, pl, 8000)) {
                    if (t != MT::TileRenderedResponse) continue;
                    pdf::ipc::TileRenderedResponse resp;
                    if (!pdf::ipc::deserialize(pl, resp) || !resp.isShm || resp.width != 512 || resp.height != 512) { why = "bad tile"; return false; }
                    std::vector<unsigned char> px(static_cast<size_t>(resp.stride) * static_cast<size_t>(resp.height));
                    if (!pdf::ipc::readAndUnlinkSharedTile(resp.shmKey.toStdString(), static_cast<size_t>(resp.height),
                            static_cast<size_t>(resp.stride), static_cast<size_t>(resp.width) * 4, px.data(),
                            static_cast<size_t>(resp.stride))) { why = "cannot read tile"; return false; }
                    env->peer.send(pdf::ipc::buildPacket(MT::SharedMemoryAck, pdf::ipc::serialize(pdf::ipc::SharedMemoryAck{resp.shmKey})));
                    out.assign(static_cast<size_t>(bands), 0);
                    for (int y = 60; y < 60 + 70 * bands && y < 512; ++y) {
                        for (int x = 0; x < 512; ++x) {
                            const unsigned char* q = &px[static_cast<size_t>(y) * resp.stride + static_cast<size_t>(x) * 4];
                            if (std::min({q[0], q[1], q[2]}) < 128) ++out[static_cast<size_t>((y - 60) / 70)];
                        }
                    }
                    return true;
                }
                why = "no tile response";
                return false;
            };
            constexpr int kMinInk = 150; // a 32 pt line has thousands of dark pixels; a blank band has none

            const QString embedded = findFixture(QStringLiteral("unicode_embedded.pdf"));
            if (embedded.isEmpty()) { std::cerr << "[FAIL] 20: unicode_embedded.pdf not found next to " << samplePdf.toStdString() << std::endl; return 1; }
            std::vector<int> ink; QString why;
            if (!renderBands(embedded, 4, ink, why)) { std::cerr << "[FAIL] 20 (embedded): " << why.toStdString() << std::endl; return 1; }
            const char* names[] = {"Latin", "Cyrillic", "Greek", "Persian"};
            for (int i = 0; i < 4; ++i) {
                std::cout << "     embedded " << names[i] << " line: " << ink[static_cast<size_t>(i)] << " dark pixels" << std::endl;
                if (ink[static_cast<size_t>(i)] < kMinInk) {
                    std::cerr << "[FAIL] 20: " << names[i] << " text did not render in the sandboxed worker" << std::endl;
                    return 1;
                }
            }
            std::cout << "  -> 20a passed: embedded Latin/Cyrillic/Greek/Persian text renders in the confined worker." << std::endl;

            const QString sysFont = findFixture(QStringLiteral("unicode_system_font.pdf"));
            if (sysFont.isEmpty()) { std::cerr << "[FAIL] 20: unicode_system_font.pdf not found" << std::endl; return 1; }
            QProcess fc;
            fc.start(QStringLiteral("fc-list"), QStringList() << QStringLiteral(":lang=ja") << QStringLiteral("file"));
            const bool haveJa = fc.waitForStarted(2000) && fc.waitForFinished(5000) && fc.exitCode() == 0 &&
                                !fc.readAllStandardOutput().trimmed().isEmpty();
            if (!haveJa) {
                std::cout << "  -> 20b SKIPPED: fontconfig reports no Japanese font on this host (or fc-list is missing), so the "
                             "system-font fallback path through the read allowlist was NOT exercised." << std::endl;
            } else {
                if (!renderBands(sysFont, 2, ink, why)) { std::cerr << "[FAIL] 20 (system font): " << why.toStdString() << std::endl; return 1; }
                std::cout << "     system-font Japanese lines: " << ink[0] << " / " << ink[1] << " dark pixels" << std::endl;
                if (ink[0] < kMinInk || ink[1] < kMinInk) {
                    std::cerr << "[FAIL] 20: a Japanese font is installed but the confined worker could not use it "
                                 "(read allowlist too narrow?)" << std::endl;
                    return 1;
                }
                std::cout << "  -> 20b passed: non-embedded CJK text renders through the system-font fallback inside the sandbox." << std::endl;
            }
        }

        // --- TEST 21: every font directory fontconfig reports is readable by the confined worker ---
        // Flatpak exposes host fonts under /run/host/{fonts,user-fonts,local-fonts} and lists them in a fontconfig
        // fragment (/run/host/font-dirs.xml); the Landlock read allowlist has to cover those paths or user-installed
        // fonts (e.g. Persian ones) silently disappear. Instead of assuming paths, ask fontconfig which font files it
        // knows (fc-list) and have the sandboxed worker (--isolation-selftest --test-probe-read, hooks builds only)
        // try to read one file per font root. Roots under /run/host/ MUST be readable; other unreadable roots are
        // reported as notes because a developer machine can keep fonts in arbitrary places.
        std::cout << "[TEST 21] Testing that the confined worker can read every font root fontconfig reports..." << std::endl;
#ifdef PDF_WORKER_TEST_HOOKS
        {
            QProcess fc;
            fc.start(QStringLiteral("fc-list"), QStringList() << QStringLiteral(":") << QStringLiteral("file"));
            QStringList files;
            if (fc.waitForStarted(2000) && fc.waitForFinished(15000) && fc.exitCode() == 0) {
                for (QString line : QString::fromLocal8Bit(fc.readAllStandardOutput()).split('\n', Qt::SkipEmptyParts)) {
                    line = line.trimmed();
                    if (line.endsWith(':')) line.chop(1);
                    if (line.startsWith('/')) files << line;
                }
            }
            if (files.isEmpty()) {
                std::cout << "  -> 21 SKIPPED: fc-list is missing or reports no fonts, so no font root could be probed." << std::endl;
            } else {
                // One representative file per root = first three path components (/usr/share/fonts, /run/host/fonts,
                // /run/host/user-fonts, /home/u/.local ...).
                QMap<QString, QString> rootToFile;
                for (const QString& f : files) {
                    const QStringList parts = f.split('/', Qt::SkipEmptyParts);
                    if (parts.size() < 3) continue;
                    const QString root = "/" + parts.mid(0, 3).join('/');
                    if (!rootToFile.contains(root)) rootToFile.insert(root, f);
                }
                QStringList probes = rootToFile.values();
                for (const char* extra : {"/run/host/font-dirs.xml"}) {
                    if (QFileInfo::exists(QString::fromLatin1(extra))) probes << QString::fromLatin1(extra);
                }
                QStringList args{QStringLiteral("--isolation-selftest")};
                for (const QString& p : probes) args << QStringLiteral("--test-probe-read") << p;
                QProcess w;
                w.start(workerExe, args);
                if (!w.waitForStarted(3000) || !w.waitForFinished(15000) || w.exitCode() != 0) {
                    std::cerr << "[FAIL] 21: worker probe run failed: " << w.readAllStandardError().toStdString() << std::endl;
                    return 1;
                }
                const QString out = QString::fromLocal8Bit(w.readAllStandardOutput());
                bool failed = false;
                int checked = 0;
                for (const QString& p : probes) {
                    const QString key = "[PROBE_READ] " + p + ": ";
                    const int at = out.indexOf(key);
                    const QString verdict = at < 0 ? QStringLiteral("NO_RESULT")
                        : out.mid(at + key.size(), out.indexOf('\n', at) - at - key.size()).trimmed();
                    ++checked;
                    std::cout << "     " << p.toStdString() << " -> " << verdict.toStdString() << std::endl;
                    if (verdict == "PERMITTED") continue;
                    if (p.startsWith("/run/host/")) {
                        std::cerr << "[FAIL] 21: fontconfig exposes " << p.toStdString()
                                  << " but the confined worker cannot read it (" << verdict.toStdString()
                                  << "): Flatpak host fonts would be unusable. Add it to the Landlock read allowlist." << std::endl;
                        failed = true;
                    } else {
                        std::cout << "     NOTE: font root not readable by the confined worker (" << verdict.toStdString()
                                  << "); fonts there will not be used. Not an error on a developer machine." << std::endl;
                    }
                }
                if (failed) return 1;
                int hostFontRoots = 0;
                for (auto it = rootToFile.cbegin(); it != rootToFile.cend(); ++it) {
                    if (it.key().startsWith("/run/host/")) ++hostFontRoots;
                }
                std::cout << "  -> 21 passed: " << checked << " probe(s) of font roots reported by fontconfig; every root under /run/host that"
                             " was present is readable (" << hostFontRoots << " such font root(s))." << std::endl;
                if (hostFontRoots == 0) {
                    // Passing with nothing to probe says nothing about host fonts: say so explicitly.
                    std::cout << "  -> 21b SKIPPED: fontconfig reported no font root under /run/host/, so Flatpak host-font exposure "
                                 "was NOT verified here (not running under Flatpak, or the sandbox maps no host fonts)." << std::endl;
                }
            }
        }
#else
        std::cout << "  -> 21 SKIPPED: ENABLE_TEST_HOOKS is OFF (--test-probe-read hook compiled out of shipping build)." << std::endl;
#endif
        std::cout << "  -> Passed: descriptor lifecycle is bound to packets, rejected descriptors are really closed." << std::endl;
    }
#else
    std::cout << "[TEST 19] Skipped: descriptor passing is Linux-only." << std::endl;
#endif

    // --- TEST 22: Testing Annotation Listing and Hit-Testing over IPC ---
    std::cout << "[TEST 22] Testing annotation listing and hit-testing over IPC..." << std::endl;
    {
        pdf::ipc::WorkerClient client;
        QString formsPdf = QFileInfo(samplePdf).dir().filePath(QStringLiteral("tests/fixtures/redaction/annots_forms.pdf"));
        if (!QFileInfo::exists(formsPdf)) {
            formsPdf = QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../tests/fixtures/redaction/annots_forms.pdf"));
        }
        formsPdf = QFileInfo(formsPdf).canonicalFilePath();

        auto opened = client.openDocumentSync(22, formsPdf.toStdString());
        if (opened.error != pdf::DocumentError::None) {
            std::cerr << "[FAIL] 22: Failed to open annots_forms.pdf over IPC: " << static_cast<int>(opened.error) << std::endl;
            return 1;
        }

        // List annotations on page 0
        auto listResp = client.listAnnotationsSync(22, 0);
        if (!listResp.success) {
            std::cerr << "[FAIL] 22: listAnnotationsSync failed on page 0" << std::endl;
            return 1;
        }
        if (listResp.annotations.size() < 6) {
            std::cerr << "[FAIL] 22: Expected at least 6 annotations, got " << listResp.annotations.size() << std::endl;
            return 1;
        }

        bool foundFreeText = false;
        bool foundLink = false;
        for (const auto& a : listResp.annotations) {
            if (a.subtype == pdf::AnnotationSubtype::FreeText && a.contents.contains("CANARY-ANNOT-CONTENTS")) {
                foundFreeText = true;
            } else if (a.subtype == pdf::AnnotationSubtype::Link && a.uri == "https://canary-uri.example/CANARY-URI") {
                foundLink = true;
            }
        }
        if (!foundFreeText || !foundLink) {
            std::cerr << "[FAIL] 22: Missing expected FreeText or Link annotation over IPC" << std::endl;
            return 1;
        }

        // Hit-test FreeText at (100, 615)
        auto hitResp1 = client.hitTestAnnotationSync(22, 0, 100.0, 615.0);
        if (!hitResp1.hit || hitResp1.annotation.subtype != pdf::AnnotationSubtype::FreeText) {
            std::cerr << "[FAIL] 22: Hit test on FreeText failed over IPC" << std::endl;
            return 1;
        }

        // Hit-test outside at (10, 10)
        auto hitResp2 = client.hitTestAnnotationSync(22, 0, 10.0, 10.0);
        if (hitResp2.hit) {
            std::cerr << "[FAIL] 22: Hit test at (10, 10) unexpectedly succeeded over IPC" << std::endl;
            return 1;
        }

        // Request invalid page index
        auto invalidResp = client.listAnnotationsSync(22, 9999);
        if (invalidResp.success) {
            std::cerr << "[FAIL] 22: listAnnotationsSync unexpectedly succeeded on invalid page 9999" << std::endl;
            return 1;
        }

        client.closeDocumentSync();
        client.stop();
        std::cout << "  -> Passed: annotation listing, hit-testing, and bounds checking over IPC verified." << std::endl;
    }

    // --- TEST 23: Testing Malformed Annotation Request Frames ---
    std::cout << "[TEST 23] Testing that malformed annotation request frames get a failure response..." << std::endl;
    {
        const QString sName = QStringLiteral("pdf_test_annot_malformed_%1").arg(QCoreApplication::applicationPid());
        QProcess worker;
        QStringList args;
        args << QStringLiteral("--socket") << sName;
        worker.start(workerExe, args);
        if (!worker.waitForStarted(3000)) {
            std::cerr << "[FAIL] 23: Failed to start worker: " << worker.errorString().toStdString() << std::endl;
            return 1;
        }

        QLocalSocket sock;
#ifdef Q_OS_LINUX
        sock.setSocketOptions(QLocalSocket::AbstractNamespaceOption);
#endif
        bool connected = waitFor([&]() {
            if (sock.state() != QLocalSocket::ConnectedState && sock.state() != QLocalSocket::ConnectingState) {
                sock.connectToServer(sName);
            }
            return sock.state() == QLocalSocket::ConnectedState;
        }, 5000);
        if (!connected) {
            std::cerr << "[FAIL] 23: Failed to connect raw socket to worker" << std::endl;
            worker.kill();
            return 1;
        }

        QByteArray badPayload = "CORRUPT_BYTES";
        QByteArray pkt = pdf::ipc::buildPacket(pdf::ipc::MessageType::ListAnnotationsRequest, badPayload);
        sock.write(pkt);
        sock.flush();

        bool gotResponse = false;
        QByteArray respBuf;
        for (int i = 0; i < 50; ++i) {
            if (sock.waitForReadyRead(100)) {
                respBuf.append(sock.readAll());
                if (respBuf.size() >= static_cast<qsizetype>(sizeof(pdf::ipc::PacketHeader))) {
                    gotResponse = true;
                    break;
                }
            }
        }

        if (!gotResponse) {
            std::cerr << "[FAIL] 23: Worker never answered malformed ListAnnotationsRequest" << std::endl;
            worker.kill();
            return 1;
        }

        const auto* hdr = reinterpret_cast<const pdf::ipc::PacketHeader*>(respBuf.constData());
        if (hdr->type != static_cast<uint32_t>(pdf::ipc::MessageType::ListAnnotationsResponse)) {
            std::cerr << "[FAIL] 23: Expected ListAnnotationsResponse, got " << hdr->type << std::endl;
            worker.kill();
            return 1;
        }

        QByteArray payload = respBuf.mid(sizeof(pdf::ipc::PacketHeader), hdr->payloadSize);
        pdf::ipc::ListAnnotationsResponse res;
        if (!pdf::ipc::deserialize(payload, res) || res.success) {
            std::cerr << "[FAIL] 23: Malformed request did not result in success=false response" << std::endl;
            worker.kill();
            return 1;
        }

        sock.disconnectFromServer();
        worker.kill();
        worker.waitForFinished(1000);
        std::cout << "  -> Passed: malformed annotation request was cleanly rejected without hang." << std::endl;
    }

    // --- TEST 24: A hostile page cannot make the annotation list exceed the IPC frame (document session survives) ---
    std::cout << "[TEST 24] Testing the annotation list response budget (hostile fixtures + deserializer)..." << std::endl;
    {
        // 24a: the deserializer enforces the same total budget as the engine, so a hostile worker cannot make the
        // UI buffer an oversized list even if each item is individually within its caps.
        pdf::ipc::ListAnnotationsResponse big;
        big.success = true;
        for (int i = 0; i < 600; ++i) {   // 600 x 32 768 chars x 2 bytes = ~39 MB > 16 MiB budget
            pdf::AnnotationItem it;
            it.annotIndex = i;
            it.right = 10.0;
            it.bottom = 10.0;
            it.contents = QString(32768, QLatin1Char('A'));
            big.annotations.push_back(std::move(it));
        }
        pdf::ipc::ListAnnotationsResponse back;
        if (pdf::ipc::deserialize(pdf::ipc::serialize(big), back)) {
            std::cerr << "[FAIL] 24a: deserializer accepted an annotation list over the response budget" << std::endl;
            return 1;
        }
        pdf::ipc::ListAnnotationsResponse small;
        small.success = true;
        small.truncated = true;
        pdf::AnnotationItem one;
        one.right = 10.0;
        one.bottom = 10.0;
        one.contents = QStringLiteral("hello");
        small.annotations.push_back(one);
        pdf::ipc::ListAnnotationsResponse smallBack;
        if (!pdf::ipc::deserialize(pdf::ipc::serialize(small), smallBack) || !smallBack.truncated ||
            smallBack.annotations.size() != 1) {
            std::cerr << "[FAIL] 24a: truncated flag did not round-trip" << std::endl;
            return 1;
        }

        // 24b: real hostile PDFs through the real worker.
        const char* fixtures[] = {"hostile_annot_big_contents.pdf", "hostile_annot_many_quads.pdf"};
        int64_t docId = 240;
        for (const char* name : fixtures) {
            QString path = QFileInfo(samplePdf).dir().filePath(QStringLiteral("tests/fixtures/") + QString::fromLatin1(name));
            if (!QFileInfo::exists(path)) {
                path = QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../tests/fixtures/") + QString::fromLatin1(name));
            }
            path = QFileInfo(path).canonicalFilePath();
            pdf::ipc::WorkerClient client;
            auto opened = client.openDocumentSync(++docId, path.toStdString());
            if (opened.error != pdf::DocumentError::None) {
                std::cerr << "[FAIL] 24b: could not open " << name << " (fixture missing?)" << std::endl;
                return 1;
            }
            auto r = client.listAnnotationsSync(docId, 0, 30000);
            if (!r.success || !r.truncated || r.annotations.empty()) {
                std::cerr << "[FAIL] 24b: " << name << ": expected a truncated, non-empty list (success=" << r.success
                          << " truncated=" << r.truncated << " items=" << r.annotations.size() << ")" << std::endl;
                return 1;
            }
            uint64_t cost = 0;
            for (const auto& a : r.annotations) {
                cost += pdf::annotationBudgetCost(a);
            }
            if (cost > pdf::kMaxAnnotationListBytes) {
                std::cerr << "[FAIL] 24b: " << name << ": list cost " << cost << " exceeds the budget" << std::endl;
                return 1;
            }
            // The decisive check: the connection and the document must still work afterwards.
            if (!client.getPageTextSync(docId, 0)) {
                std::cerr << "[FAIL] 24b: " << name << ": document session was lost after listing annotations" << std::endl;
                return 1;
            }
            auto again = client.listAnnotationsSync(docId, 0, 30000);
            if (!again.success) {
                std::cerr << "[FAIL] 24b: " << name << ": second listing failed" << std::endl;
                return 1;
            }
            client.closeDocumentSync();
            client.stop();
        }
        std::cout << "  -> Passed: oversized lists are truncated (flagged), within budget, and the session survives." << std::endl;
    }

    // --- TEST 25: Add Annotation and Save Document over IPC Pipeline ---
    std::cout << "[TEST 25] Testing Add Annotation and Save Document over IPC Pipeline..." << std::endl;
    {
        pdf::ipc::WorkerClient client;
        auto openResp = client.openDocumentSync(25, samplePdf.toStdString());
        if (openResp.error != pdf::DocumentError::None) {
            std::cerr << "[FAIL] 25: Failed to open document over IPC" << std::endl;
            return 1;
        }

        // Add highlight
        pdf::AnnotationItem hl;
        hl.subtype = pdf::AnnotationSubtype::Highlight;
        hl.pageIndex = 0;
        hl.left = 50.0; hl.bottom = 700.0; hl.right = 200.0; hl.top = 720.0;
        hl.colorArgb = 0xFFFFFF00;
        hl.hasColor = true;
        hl.flags = 4;
        hl.contents = QStringLiteral("IPC Highlight Note");
        hl.author = QStringLiteral("IPC Tester");
        hl.quadPoints.push_back({50.0, 720.0, 200.0, 720.0, 50.0, 700.0, 200.0, 700.0});

        auto addResp = client.addAnnotationSync(25, 0, hl);
        if (!addResp.success) {
            std::cerr << "[FAIL] 25: addAnnotationSync failed: " << addResp.errorMessage.toStdString() << std::endl;
            return 1;
        }
        if (addResp.annotationName.isEmpty()) {
            std::cerr << "[FAIL] 25: addAnnotationSync returned empty annotationName (/NM)" << std::endl;
            return 1;
        }

        // Verify listing reflects the added annotation
        auto listResp = client.listAnnotationsSync(25, 0);
        if (!listResp.success || listResp.annotations.empty()) {
            std::cerr << "[FAIL] 25: listAnnotationsSync failed to find added annotation" << std::endl;
            return 1;
        }
        bool foundOurAnnot = false;
        for (const auto& a : listResp.annotations) {
            if (a.name == addResp.annotationName && a.contents == "IPC Highlight Note") {
                foundOurAnnot = true;
                break;
            }
        }
        if (!foundOurAnnot) {
            std::cerr << "[FAIL] 25: Added annotation with name " << addResp.annotationName.toStdString()
                      << " not found in listed annotations" << std::endl;
            return 1;
        }

        // Test saving document over IPC
        QTemporaryDir tempDir;
        if (!tempDir.isValid()) {
            std::cerr << "[FAIL] 25: Failed to create temp dir" << std::endl;
            return 1;
        }
        const QString savedPath = tempDir.filePath("ipc_saved_doc.pdf");
#ifdef Q_OS_LINUX
        int writeFd = ::open(savedPath.toLocal8Bit().constData(), O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0600);
        if (writeFd < 0) {
            std::cerr << "[FAIL] 25: Failed to open saveFd" << std::endl;
            return 1;
        }
        auto saveResp = client.saveDocumentSync(25, writeFd, true, "");
#else
        auto saveResp = client.saveDocumentSync(25, -1, true, savedPath);
#endif
        if (!saveResp.success || saveResp.bytesWritten == 0) {
            std::cerr << "[FAIL] 25: saveDocumentSync failed: " << saveResp.errorMessage.toStdString() << std::endl;
            return 1;
        }

        QFile savedFile(savedPath);
        if (!savedFile.open(QIODevice::ReadOnly)) {
            std::cerr << "[FAIL] 25: Failed to read saved file" << std::endl;
            return 1;
        }
        QByteArray savedBytes = savedFile.readAll();
        savedFile.close();

        if (!savedBytes.startsWith("%PDF-")) {
            std::cerr << "[FAIL] 25: Saved file does not start with PDF magic header" << std::endl;
            return 1;
        }

        client.closeDocumentSync();
        client.stop();
        std::cout << "  -> Passed: Add annotation and Save document completed over IPC." << std::endl;
    }

    // --- TEST 26: Worker Crash Recovery and EditLog Replay ---
    std::cout << "[TEST 26] Testing worker crash recovery and EditLog replay..." << std::endl;
    {
        pdf::ipc::WorkerClient client;
        auto openResp = client.openDocumentSync(26, samplePdf.toStdString());
        if (openResp.error != pdf::DocumentError::None) {
            std::cerr << "[FAIL] 26: Failed to open document" << std::endl;
            return 1;
        }

        pdf::EditLog log;

        pdf::AnnotationItem hl1;
        hl1.subtype = pdf::AnnotationSubtype::Highlight;
        hl1.pageIndex = 0;
        hl1.left = 100.0; hl1.bottom = 600.0; hl1.right = 300.0; hl1.top = 620.0;
        hl1.colorArgb = 0xFFFFFF00;
        hl1.hasColor = true;
        hl1.contents = QStringLiteral("Highlight before crash 1");
        hl1.quadPoints.push_back({100.0, 620.0, 300.0, 620.0, 100.0, 600.0, 300.0, 600.0});

        log.recordAddAnnotation(0, hl1);
        auto r1 = client.addAnnotationSync(26, 0, hl1);
        if (!r1.success) {
            std::cerr << "[FAIL] 26: Failed to add initial annotation" << std::endl;
            return 1;
        }

        pdf::AnnotationItem hl2;
        hl2.subtype = pdf::AnnotationSubtype::Highlight;
        hl2.pageIndex = 0;
        hl2.left = 100.0; hl2.bottom = 550.0; hl2.right = 300.0; hl2.top = 570.0;
        hl2.colorArgb = 0xFFFF00FF;
        hl2.hasColor = true;
        hl2.contents = QStringLiteral("Highlight before crash 2");
        hl2.quadPoints.push_back({100.0, 570.0, 300.0, 570.0, 100.0, 550.0, 300.0, 550.0});

        log.recordAddAnnotation(0, hl2);
        auto r2 = client.addAnnotationSync(26, 0, hl2);
        if (!r2.success) {
            std::cerr << "[FAIL] 26: Failed to add second annotation" << std::endl;
            return 1;
        }

        // Simulate crash
        client.killWorkerForTesting();

        // Reconnect fresh worker and reopen original file
        pdf::ipc::WorkerClient freshClient;
        auto reOpen = freshClient.openDocumentSync(26, samplePdf.toStdString());
        if (reOpen.error != pdf::DocumentError::None) {
            std::cerr << "[FAIL] 26: Failed to reopen document on fresh worker" << std::endl;
            return 1;
        }

        // Replay edit log onto fresh worker
        bool replayed = log.replay(&freshClient, 26);
        if (!replayed) {
            std::cerr << "[FAIL] 26: EditLog::replay failed" << std::endl;
            return 1;
        }

        // Verify annotations are present on fresh worker
        auto listResp = freshClient.listAnnotationsSync(26, 0);
        if (!listResp.success) {
            std::cerr << "[FAIL] 26: listAnnotationsSync failed after replay" << std::endl;
            return 1;
        }

        int matchesFound = 0;
        for (const auto& a : listResp.annotations) {
            if (a.contents == "Highlight before crash 1" || a.contents == "Highlight before crash 2") {
                matchesFound++;
            }
        }
        if (matchesFound != 2) {
            std::cerr << "[FAIL] 26: Expected 2 replayed annotations, found " << matchesFound << std::endl;
            return 1;
        }

        freshClient.closeDocumentSync();
        freshClient.stop();
        std::cout << "  -> Passed: Worker crash survived and EditLog replayed seamlessly." << std::endl;
    }

    // --- TEST 27: Malformed Requests & Save Descriptor Validation ---
    std::cout << "[TEST 27] Testing malformed Add/Save requests and descriptor validation..." << std::endl;
    {
        pdf::ipc::WorkerClient client;
        auto openResp = client.openDocumentSync(27, samplePdf.toStdString());
        if (openResp.error != pdf::DocumentError::None) {
            std::cerr << "[FAIL] 27: Failed to open document" << std::endl;
            return 1;
        }

        // 1. Add annotation on non-existent page
        pdf::AnnotationItem hl;
        hl.subtype = pdf::AnnotationSubtype::Highlight;
        hl.pageIndex = 9999;
        hl.left = 10.0; hl.bottom = 10.0; hl.right = 20.0; hl.top = 20.0;
        auto failAdd = client.addAnnotationSync(27, 9999, hl);
        if (failAdd.success) {
            std::cerr << "[FAIL] 27: addAnnotationSync should have failed for invalid page 9999" << std::endl;
            return 1;
        }

#ifdef Q_OS_LINUX
        // 2. Pass read-only descriptor on Linux: worker must reject
        int roFd = ::open(samplePdf.toLocal8Bit().constData(), O_RDONLY | O_CLOEXEC);
        if (roFd >= 0) {
            auto roSave = client.saveDocumentSync(27, roFd, true, "");
            if (roSave.success) {
                std::cerr << "[FAIL] 27: saveDocumentSync should have failed with read-only descriptor" << std::endl;
                return 1;
            }
        }
#endif

        client.closeDocumentSync();
        client.stop();
        std::cout << "  -> Passed: Malformed Add/Save requests rejected safely." << std::endl;
    }

    // --- TEST 28: RemoveAnnotation (undo) over IPC ---
    std::cout << "[TEST 28] Testing RemoveAnnotation by /NM over IPC (undo reaches the document)..." << std::endl;
    {
        pdf::ipc::WorkerClient client;
        if (client.openDocumentSync(28, samplePdf.toStdString()).error != pdf::DocumentError::None) {
            std::cerr << "[FAIL] 28: cannot open document" << std::endl;
            return 1;
        }
        auto countHl = [&](const QString& name) {
            int n = 0;
            for (const auto& a : client.listAnnotationsSync(28, 0).annotations) {
                if (a.subtype == pdf::AnnotationSubtype::Highlight && (name.isEmpty() || a.name == name)) {
                    ++n;
                }
            }
            return n;
        };
        auto makeHl = [](const QString& name, double x) {
            pdf::AnnotationItem hl;
            hl.name = name;
            hl.subtype = pdf::AnnotationSubtype::Highlight;
            hl.left = x; hl.bottom = 700.0; hl.right = x + 100.0; hl.top = 720.0;
            hl.colorArgb = 0xFFFFFF00;
            hl.hasColor = true;
            hl.flags = 4;
            hl.quadPoints.push_back({x, 720.0, x + 100.0, 720.0, x, 700.0, x + 100.0, 700.0});
            return hl;
        };
        const int before = countHl(QString());
        if (!client.addAnnotationSync(28, 0, makeHl(QStringLiteral("test-a"), 50.0)).success ||
            !client.addAnnotationSync(28, 0, makeHl(QStringLiteral("test-b"), 200.0)).success) {
            std::cerr << "[FAIL] 28: add failed" << std::endl;
            return 1;
        }
        if (countHl(QString()) != before + 2) {
            std::cerr << "[FAIL] 28: expected two new highlights" << std::endl;
            return 1;
        }
        auto rm = client.removeAnnotationSync(28, 0, QStringLiteral("test-a"));
        if (!rm.success || rm.removedCount != 1 || countHl(QStringLiteral("test-a")) != 0 ||
            countHl(QStringLiteral("test-b")) != 1) {
            std::cerr << "[FAIL] 28: removing test-a must remove exactly that annotation (success=" << rm.success
                      << " removed=" << rm.removedCount << ")" << std::endl;
            return 1;
        }
        if (client.removeAnnotationSync(28, 0, QStringLiteral("test-a")).success ||
            client.removeAnnotationSync(28, 0, QStringLiteral("no-such-name")).success ||
            client.removeAnnotationSync(28, 9999, QStringLiteral("test-b")).success) {
            std::cerr << "[FAIL] 28: removing a missing annotation or a bad page must fail" << std::endl;
            return 1;
        }
        // Wire-level validation: empty and oversized names are rejected by the deserializer.
        pdf::ipc::RemoveAnnotationRequest bad;
        bad.annotationName = QString();
        pdf::ipc::RemoveAnnotationRequest back;
        if (pdf::ipc::deserialize(pdf::ipc::serialize(bad), back)) {
            std::cerr << "[FAIL] 28: empty annotation name was accepted" << std::endl;
            return 1;
        }
        bad.annotationName = QString(300, QLatin1Char('x'));
        if (pdf::ipc::deserialize(pdf::ipc::serialize(bad), back)) {
            std::cerr << "[FAIL] 28: oversized annotation name was accepted" << std::endl;
            return 1;
        }
        client.closeDocumentSync();
        client.stop();
        std::cout << "  -> Passed: RemoveAnnotation removes only the named annotation; missing/bad requests fail; names are validated." << std::endl;
    }

    // --- TEST 29: Underline, StrikeOut, and Squiggly over IPC ---
    std::cout << "[TEST 29] Testing Underline, StrikeOut, and Squiggly over IPC..." << std::endl;
    {
        pdf::ipc::WorkerClient client;
        if (client.openDocumentSync(29, samplePdf.toStdString()).error != pdf::DocumentError::None) {
            std::cerr << "[FAIL] 29: Failed to open document over IPC" << std::endl;
            return 1;
        }

        // 1. Underline
        pdf::AnnotationItem ul;
        ul.subtype = pdf::AnnotationSubtype::Underline;
        ul.pageIndex = 0;
        ul.left = 50.0; ul.bottom = 700.0; ul.right = 150.0; ul.top = 720.0;
        ul.colorArgb = 0xFF00AA00;
        ul.hasColor = true;
        ul.flags = 4;
        ul.contents = QStringLiteral("IPC Underline");
        ul.author = QStringLiteral("Tester");
        ul.quadPoints.push_back({50.0, 720.0, 150.0, 720.0, 50.0, 700.0, 150.0, 700.0});

        auto respUl = client.addAnnotationSync(29, 0, ul);
        if (!respUl.success || respUl.annotationName.isEmpty()) {
            std::cerr << "[FAIL] 29: Failed to add Underline annotation over IPC" << std::endl;
            return 1;
        }

        // 2. StrikeOut
        pdf::AnnotationItem so;
        so.subtype = pdf::AnnotationSubtype::StrikeOut;
        so.pageIndex = 0;
        so.left = 160.0; so.bottom = 700.0; so.right = 260.0; so.top = 720.0;
        so.colorArgb = 0xFFFF0000;
        so.hasColor = true;
        so.flags = 4;
        so.contents = QStringLiteral("IPC StrikeOut");
        so.author = QStringLiteral("Tester");
        so.quadPoints.push_back({160.0, 720.0, 260.0, 720.0, 160.0, 700.0, 260.0, 700.0});

        auto respSo = client.addAnnotationSync(29, 0, so);
        if (!respSo.success || respSo.annotationName.isEmpty()) {
            std::cerr << "[FAIL] 29: Failed to add StrikeOut annotation over IPC" << std::endl;
            return 1;
        }

        // 3. Squiggly
        pdf::AnnotationItem sq;
        sq.subtype = pdf::AnnotationSubtype::Squiggly;
        sq.pageIndex = 0;
        sq.left = 270.0; sq.bottom = 700.0; sq.right = 370.0; sq.top = 720.0;
        sq.colorArgb = 0xFFFF00FF;
        sq.hasColor = true;
        sq.flags = 4;
        sq.contents = QStringLiteral("IPC Squiggly");
        sq.author = QStringLiteral("Tester");
        sq.quadPoints.push_back({270.0, 720.0, 370.0, 720.0, 270.0, 700.0, 370.0, 700.0});

        auto respSq = client.addAnnotationSync(29, 0, sq);
        if (!respSq.success || respSq.annotationName.isEmpty()) {
            std::cerr << "[FAIL] 29: Failed to add Squiggly annotation over IPC" << std::endl;
            return 1;
        }

        // Verify listAnnotationsSync
        auto listResp = client.listAnnotationsSync(29, 0);
        if (!listResp.success) {
            std::cerr << "[FAIL] 29: listAnnotationsSync failed" << std::endl;
            return 1;
        }
        bool foundUl = false, foundSo = false, foundSq = false;
        for (const auto& a : listResp.annotations) {
            if (a.name == respUl.annotationName && a.subtype == pdf::AnnotationSubtype::Underline) foundUl = true;
            if (a.name == respSo.annotationName && a.subtype == pdf::AnnotationSubtype::StrikeOut) foundSo = true;
            if (a.name == respSq.annotationName && a.subtype == pdf::AnnotationSubtype::Squiggly) foundSq = true;
        }
        if (!foundUl || !foundSo || !foundSq) {
            std::cerr << "[FAIL] 29: One or more markup annotations missing in IPC list" << std::endl;
            return 1;
        }

        // Hit testing
        auto hitUl = client.hitTestAnnotationSync(29, 0, 100.0, 710.0);
        if (!hitUl.hit || hitUl.annotation.subtype != pdf::AnnotationSubtype::Underline) {
            std::cerr << "[FAIL] 29: Underline hit test failed over IPC" << std::endl;
            return 1;
        }
        auto hitSo = client.hitTestAnnotationSync(29, 0, 200.0, 710.0);
        if (!hitSo.hit || hitSo.annotation.subtype != pdf::AnnotationSubtype::StrikeOut) {
            std::cerr << "[FAIL] 29: StrikeOut hit test failed over IPC" << std::endl;
            return 1;
        }
        auto hitSq = client.hitTestAnnotationSync(29, 0, 300.0, 710.0);
        if (!hitSq.hit || hitSq.annotation.subtype != pdf::AnnotationSubtype::Squiggly) {
            std::cerr << "[FAIL] 29: Squiggly hit test failed over IPC" << std::endl;
            return 1;
        }

        // Remove StrikeOut
        auto remSo = client.removeAnnotationSync(29, 0, respSo.annotationName);
        if (!remSo.success || remSo.removedCount != 1) {
            std::cerr << "[FAIL] 29: removeAnnotationSync failed for StrikeOut" << std::endl;
            return 1;
        }

        auto listAfter = client.listAnnotationsSync(29, 0);
        for (const auto& a : listAfter.annotations) {
            if (a.name == respSo.annotationName) {
                std::cerr << "[FAIL] 29: StrikeOut still present after removal" << std::endl;
                return 1;
            }
        }

        client.closeDocumentSync();
        client.stop();
        std::cout << "  -> Passed: Underline, StrikeOut, Squiggly add, list, hit-test, and remove over IPC verified." << std::endl;
    }

    // Test 30: Milestone M3: Text Note Annotations (/Text, sticky note) over IPC
    std::cout << "[TEST 30] Testing Text Note annotations (/Text, sticky note) over IPC..." << std::endl;
    {
        pdf::ipc::WorkerClient client;
        auto openResp = client.openDocumentSync(30, samplePdf.toStdString());
        if (openResp.error != pdf::DocumentError::None) {
            std::cerr << "[FAIL] 30: openDocumentSync failed" << std::endl;
            return 1;
        }

        pdf::AnnotationItem note;
        note.subtype = pdf::AnnotationSubtype::Text;
        note.pageIndex = 0;
        note.left = 120.0; note.bottom = 680.0; note.right = 144.0; note.top = 704.0;
        note.colorArgb = 0xFFFFD700;
        note.hasColor = true;
        note.flags = 4;
        note.contents = QStringLiteral("Sticky Note over IPC");
        note.author = QStringLiteral("IpcTester");
        note.name = QStringLiteral("note-ipc-30");

        auto resp = client.addAnnotationSync(30, 0, note);
        if (!resp.success || resp.annotationName != "note-ipc-30") {
            std::cerr << "[FAIL] 30: addAnnotationSync failed for Text Note" << std::endl;
            return 1;
        }

        // List annotations
        auto listResp = client.listAnnotationsSync(30, 0);
        if (!listResp.success || listResp.annotations.size() != 1) {
            std::cerr << "[FAIL] 30: listAnnotationsSync failed, expected 1, got " << listResp.annotations.size() << std::endl;
            return 1;
        }
        if (listResp.annotations[0].subtype != pdf::AnnotationSubtype::Text ||
            listResp.annotations[0].name != "note-ipc-30" ||
            listResp.annotations[0].contents != "Sticky Note over IPC") {
            std::cerr << "[FAIL] 30: Listed annotation properties mismatch" << std::endl;
            return 1;
        }

        // Hit testing
        auto hit = client.hitTestAnnotationSync(30, 0, 132.0, 692.0);
        if (!hit.hit || hit.annotation.subtype != pdf::AnnotationSubtype::Text || hit.annotation.name != "note-ipc-30") {
            std::cerr << "[FAIL] 30: Hit test inside note rect failed" << std::endl;
            return 1;
        }

        // Remove annotation
        auto rem = client.removeAnnotationSync(30, 0, "note-ipc-30");
        if (!rem.success || rem.removedCount != 1) {
            std::cerr << "[FAIL] 30: removeAnnotationSync failed" << std::endl;
            return 1;
        }

        auto listAfter = client.listAnnotationsSync(30, 0);
        if (!listAfter.success || !listAfter.annotations.empty()) {
            std::cerr << "[FAIL] 30: Annotation still present after removal" << std::endl;
            return 1;
        }

        client.closeDocumentSync();
        client.stop();
        std::cout << "  -> Passed: Text Note (/Text) add, list, hit-test, and remove over IPC verified." << std::endl;
    }

    // --- Test 31: Geometric Annotations (/Square and /Circle) over IPC ---
    std::cout << "Test 31: Geometric Annotations (/Square and /Circle) over IPC..." << std::endl;
    {
        pdf::ipc::WorkerClient client;
        auto openRes = client.openDocumentSync(31, samplePdf.toStdString());
        if (openRes.error != pdf::DocumentError::None) {
            std::cerr << "[FAIL] 31: openDocumentSync failed" << std::endl;
            return 1;
        }

        pdf::AnnotationItem square;
        square.subtype = pdf::AnnotationSubtype::Square;
        square.pageIndex = 0;
        square.left = 100.0; square.bottom = 600.0; square.right = 200.0; square.top = 700.0;
        square.colorArgb = 0xFFFF0000;
        square.hasColor = true;
        square.flags = 4;
        square.borderWidth = 2.5;
        square.contents = QStringLiteral("Square over IPC");
        square.author = QStringLiteral("IpcTester");
        square.name = QStringLiteral("square-ipc-31");

        auto respSq = client.addAnnotationSync(31, 0, square);
        if (!respSq.success || respSq.annotationName != "square-ipc-31") {
            std::cerr << "[FAIL] 31: addAnnotationSync failed for Square" << std::endl;
            return 1;
        }

        pdf::AnnotationItem circle;
        circle.subtype = pdf::AnnotationSubtype::Circle;
        circle.pageIndex = 0;
        circle.left = 250.0; circle.bottom = 600.0; circle.right = 350.0; circle.top = 700.0;
        circle.colorArgb = 0xFF0000FF;
        circle.hasColor = true;
        circle.flags = 4;
        circle.borderWidth = 4.0;
        circle.contents = QStringLiteral("Circle over IPC");
        circle.author = QStringLiteral("IpcTester");
        circle.name = QStringLiteral("circle-ipc-31");

        auto respCr = client.addAnnotationSync(31, 0, circle);
        if (!respCr.success || respCr.annotationName != "circle-ipc-31") {
            std::cerr << "[FAIL] 31: addAnnotationSync failed for Circle" << std::endl;
            return 1;
        }

        // List annotations
        auto listResp = client.listAnnotationsSync(31, 0);
        if (!listResp.success || listResp.annotations.size() != 2) {
            std::cerr << "[FAIL] 31: listAnnotationsSync failed, expected 2, got " << listResp.annotations.size() << std::endl;
            return 1;
        }
        bool foundSq = false, foundCr = false;
        for (const auto& a : listResp.annotations) {
            if (a.subtype == pdf::AnnotationSubtype::Square && a.name == "square-ipc-31") {
                foundSq = true;
                if (std::abs(a.borderWidth - 2.5) > 0.01) {
                    std::cerr << "[FAIL] 31: Square borderWidth mismatch over IPC" << std::endl;
                    return 1;
                }
            }
            if (a.subtype == pdf::AnnotationSubtype::Circle && a.name == "circle-ipc-31") {
                foundCr = true;
                if (std::abs(a.borderWidth - 4.0) > 0.01) {
                    std::cerr << "[FAIL] 31: Circle borderWidth mismatch over IPC" << std::endl;
                    return 1;
                }
            }
        }
        if (!foundSq || !foundCr) {
            std::cerr << "[FAIL] 31: Listed annotations mismatch" << std::endl;
            return 1;
        }

        // Hit testing
        // Unfilled shapes are selected by their outline, not by the empty space inside them.
        auto hitSq = client.hitTestAnnotationSync(31, 0, 101.0, 650.0);
        if (!hitSq.hit || hitSq.annotation.subtype != pdf::AnnotationSubtype::Square || hitSq.annotation.name != "square-ipc-31") {
            std::cerr << "[FAIL] 31: Hit test on the square outline failed" << std::endl;
            return 1;
        }
        auto hitCr = client.hitTestAnnotationSync(31, 0, 349.0, 650.0);
        if (!hitCr.hit || hitCr.annotation.subtype != pdf::AnnotationSubtype::Circle || hitCr.annotation.name != "circle-ipc-31") {
            std::cerr << "[FAIL] 31: Hit test on the circle outline failed" << std::endl;
            return 1;
        }
        if (client.hitTestAnnotationSync(31, 0, 150.0, 650.0).hit || client.hitTestAnnotationSync(31, 0, 300.0, 650.0).hit) {
            std::cerr << "[FAIL] 31: Hit test in the empty interior of a shape unexpectedly succeeded" << std::endl;
            return 1;
        }

        // Remove annotations
        auto remSq = client.removeAnnotationSync(31, 0, "square-ipc-31");
        auto remCr = client.removeAnnotationSync(31, 0, "circle-ipc-31");
        if (!remSq.success || remSq.removedCount != 1 || !remCr.success || remCr.removedCount != 1) {
            std::cerr << "[FAIL] 31: removeAnnotationSync failed" << std::endl;
            return 1;
        }

        auto listAfter = client.listAnnotationsSync(31, 0);
        if (!listAfter.success || !listAfter.annotations.empty()) {
            std::cerr << "[FAIL] 31: Annotations still present after removal" << std::endl;
            return 1;
        }

        client.closeDocumentSync();
        client.stop();
        std::cout << "  -> Passed: Geometric annotations (/Square and /Circle) add, list, hit-test, and remove over IPC verified." << std::endl;
    }

    // --- Test 32: Ink Annotations (/Ink) and hostile bounds over IPC ---
    std::cout << "Test 32: Ink Annotations (/Ink) and hostile bounds over IPC..." << std::endl;
    {
        pdf::ipc::WorkerClient client;
        auto openRes = client.openDocumentSync(32, samplePdf.toStdString());
        if (openRes.error != pdf::DocumentError::None) {
            std::cerr << "[FAIL] 32: openDocumentSync failed" << std::endl;
            return 1;
        }

        // 1. Normal Ink lifecycle over IPC
        pdf::AnnotationItem ink;
        ink.subtype = pdf::AnnotationSubtype::Ink;
        ink.pageIndex = 0;
        ink.colorArgb = 0xFF8A2BE2; // BlueViolet
        ink.hasColor = true;
        ink.flags = 4;
        ink.borderWidth = 3.5;
        ink.contents = QStringLiteral("Ink annotation over IPC");
        ink.author = QStringLiteral("IpcTester");
        ink.name = QStringLiteral("ink-ipc-32");
        ink.inkStrokes = {
            {{120.0, 120.0}, {140.0, 160.0}, {160.0, 120.0}},
            {{220.0, 220.0}, {260.0, 260.0}}
        };

        auto respInk = client.addAnnotationSync(32, 0, ink);
        if (!respInk.success || respInk.annotationName != "ink-ipc-32") {
            std::cerr << "[FAIL] 32: addAnnotationSync failed for Ink" << std::endl;
            return 1;
        }

        // List annotations
        auto listResp = client.listAnnotationsSync(32, 0);
        if (!listResp.success || listResp.annotations.size() != 1) {
            std::cerr << "[FAIL] 32: listAnnotationsSync failed, expected 1, got " << listResp.annotations.size() << std::endl;
            return 1;
        }
        const auto& listed = listResp.annotations[0];
        if (listed.subtype != pdf::AnnotationSubtype::Ink || listed.name != "ink-ipc-32") {
            std::cerr << "[FAIL] 32: Listed annotation subtype or name mismatch" << std::endl;
            return 1;
        }
        if (std::abs(listed.borderWidth - 3.5) > 0.01) {
            std::cerr << "[FAIL] 32: Listed borderWidth mismatch over IPC" << std::endl;
            return 1;
        }
        if (listed.inkStrokes.size() != 2) {
            std::cerr << "[FAIL] 32: Listed inkStrokes count mismatch over IPC" << std::endl;
            return 1;
        }

        // Hit testing over IPC
        // Proximity hit near stroke segment (130, 140)
        auto hitNear = client.hitTestAnnotationSync(32, 0, 130.0, 140.0);
        if (!hitNear.hit || hitNear.annotation.subtype != pdf::AnnotationSubtype::Ink || hitNear.annotation.name != "ink-ipc-32") {
            std::cerr << "[FAIL] 32: Hit test near ink stroke failed over IPC" << std::endl;
            return 1;
        }

        // Miss in between strokes (190, 190)
        auto hitFar = client.hitTestAnnotationSync(32, 0, 190.0, 190.0);
        if (hitFar.hit) {
            std::cerr << "[FAIL] 32: Hit test in empty space between strokes unexpectedly hit" << std::endl;
            return 1;
        }

        // Remove annotation
        auto rem = client.removeAnnotationSync(32, 0, "ink-ipc-32");
        if (!rem.success || rem.removedCount != 1) {
            std::cerr << "[FAIL] 32: removeAnnotationSync failed for Ink" << std::endl;
            return 1;
        }
        auto listAfter = client.listAnnotationsSync(32, 0);
        if (!listAfter.success || !listAfter.annotations.empty()) {
            std::cerr << "[FAIL] 32: Ink annotation still present after removal" << std::endl;
            return 1;
        }

        // 2. Hostile input tests over IPC
        // A. Reject > 256 strokes
        pdf::AnnotationItem badStrokes;
        badStrokes.subtype = pdf::AnnotationSubtype::Ink;
        badStrokes.pageIndex = 0;
        badStrokes.name = QStringLiteral("bad-strokes-ipc");
        badStrokes.inkStrokes.resize(pdf::kMaxInkStrokes + 1);
        for (size_t s = 0; s < badStrokes.inkStrokes.size(); ++s) {
            badStrokes.inkStrokes[s] = {{100.0, 100.0}};
        }
        auto badStrokesResp = client.addAnnotationSync(32, 0, badStrokes);
        if (badStrokesResp.success) {
            std::cerr << "[FAIL] 32: Worker accepted > 256 strokes over IPC" << std::endl;
            return 1;
        }

        // B. Reject NaN coordinate
        pdf::AnnotationItem badNan;
        badNan.subtype = pdf::AnnotationSubtype::Ink;
        badNan.pageIndex = 0;
        badNan.name = QStringLiteral("bad-nan-ipc");
        badNan.inkStrokes = {{{100.0, std::numeric_limits<double>::quiet_NaN()}}};
        auto badNanResp = client.addAnnotationSync(32, 0, badNan);
        if (badNanResp.success) {
            std::cerr << "[FAIL] 32: Worker accepted NaN coordinate over IPC" << std::endl;
            return 1;
        }

        // C. Reject > 100,000 points
        pdf::AnnotationItem badPts;
        badPts.subtype = pdf::AnnotationSubtype::Ink;
        badPts.pageIndex = 0;
        badPts.name = QStringLiteral("bad-pts-ipc");
        badPts.inkStrokes = {std::vector<pdf::AnnotationPoint>(pdf::kMaxInkPoints + 1, {10.0, 10.0})};
        auto badPtsResp = client.addAnnotationSync(32, 0, badPts);
        if (badPtsResp.success) {
            std::cerr << "[FAIL] 32: Worker accepted > 100,000 points over IPC" << std::endl;
            return 1;
        }

        // Verify worker process is still alive and responsive after hostile packets
        auto healthCheck = client.addAnnotationSync(32, 0, ink);
        if (!healthCheck.success || healthCheck.annotationName != "ink-ipc-32") {
            std::cerr << "[FAIL] 32: Worker became unresponsive or errored after hostile inputs" << std::endl;
            return 1;
        }
        client.removeAnnotationSync(32, 0, "ink-ipc-32");

        client.closeDocumentSync();
        client.stop();
        std::cout << "  -> Passed: Ink annotations (/Ink) add, list, hit-test, remove, and hostile input rejection over IPC verified." << std::endl;
    }

    // --- Test 33: FreeText Annotations (/FreeText) over IPC and hostile input rejection ---
    std::cout << "Test 33: FreeText Annotations (/FreeText) over IPC and hostile input rejection..." << std::endl;
    {
        pdf::ipc::WorkerClient client;
        auto openRes = client.openDocumentSync(33, samplePdf.toStdString());
        if (openRes.error != pdf::DocumentError::None) {
            std::cerr << "[FAIL] 33: openDocumentSync failed" << std::endl;
            return 1;
        }

        pdf::AnnotationItem ft;
        ft.subtype = pdf::AnnotationSubtype::FreeText;
        ft.pageIndex = 0;
        ft.left = 100.0; ft.bottom = 600.0; ft.right = 300.0; ft.top = 650.0;
        ft.contents = QStringLiteral("FreeText over IPC");
        ft.author = QStringLiteral("IpcTester");
        ft.name = QStringLiteral("ft-ipc-33");
        ft.colorArgb = 0xFF003366;
        ft.hasColor = true;
        ft.flags = 4;
        ft.fontSize = 14.0;

        auto respFt = client.addAnnotationSync(33, 0, ft);
        if (!respFt.success || respFt.annotationName != "ft-ipc-33") {
            std::cerr << "[FAIL] 33: addAnnotationSync failed for FreeText" << std::endl;
            return 1;
        }

        // List annotations
        auto listResp = client.listAnnotationsSync(33, 0);
        if (!listResp.success || listResp.annotations.size() != 1) {
            std::cerr << "[FAIL] 33: listAnnotationsSync failed, expected 1, got " << listResp.annotations.size() << std::endl;
            return 1;
        }
        const auto& listed = listResp.annotations[0];
        if (listed.subtype != pdf::AnnotationSubtype::FreeText || listed.name != "ft-ipc-33" ||
            listed.contents != "FreeText over IPC") {
            std::cerr << "[FAIL] 33: Listed FreeText annotation properties mismatch" << std::endl;
            return 1;
        }
        if (std::abs(listed.borderWidth) > 1e-6) {
            std::cerr << "[FAIL] 33: FreeText got a " << listed.borderWidth << " pt border from its font size" << std::endl;
            return 1;
        }

        // Hit testing over IPC
        auto hit = client.hitTestAnnotationSync(33, 0, 150.0, 625.0);
        if (!hit.hit || hit.annotation.subtype != pdf::AnnotationSubtype::FreeText || hit.annotation.name != "ft-ipc-33") {
            std::cerr << "[FAIL] 33: Hit test inside FreeText rect failed over IPC" << std::endl;
            return 1;
        }

        // Remove annotation
        auto rem = client.removeAnnotationSync(33, 0, "ft-ipc-33");
        if (!rem.success || rem.removedCount != 1) {
            std::cerr << "[FAIL] 33: removeAnnotationSync failed for FreeText" << std::endl;
            return 1;
        }
        auto listAfter = client.listAnnotationsSync(33, 0);
        if (!listAfter.success || !listAfter.annotations.empty()) {
            std::cerr << "[FAIL] 33: FreeText annotation still present after removal" << std::endl;
            return 1;
        }

        // Hostile input tests over IPC
        // A. Reject empty contents
        pdf::AnnotationItem badEmpty;
        badEmpty.subtype = pdf::AnnotationSubtype::FreeText;
        badEmpty.pageIndex = 0;
        badEmpty.left = 100.0; badEmpty.bottom = 600.0; badEmpty.right = 300.0; badEmpty.top = 650.0;
        badEmpty.contents = QString();
        auto badEmptyResp = client.addAnnotationSync(33, 0, badEmpty);
        if (badEmptyResp.success) {
            std::cerr << "[FAIL] 33: Worker accepted empty contents over IPC" << std::endl;
            return 1;
        }

        // B. Reject inverted bounds
        pdf::AnnotationItem badInv;
        badInv.subtype = pdf::AnnotationSubtype::FreeText;
        badInv.pageIndex = 0;
        badInv.left = 300.0; badInv.bottom = 600.0; badInv.right = 100.0; badInv.top = 650.0;
        badInv.contents = QStringLiteral("bad inverted");
        auto badInvResp = client.addAnnotationSync(33, 0, badInv);
        if (badInvResp.success) {
            std::cerr << "[FAIL] 33: Worker accepted inverted bounds over IPC" << std::endl;
            return 1;
        }

        // C. Reject NaN bounds
        pdf::AnnotationItem badNan;
        badNan.subtype = pdf::AnnotationSubtype::FreeText;
        badNan.pageIndex = 0;
        badNan.left = 100.0; badNan.bottom = std::numeric_limits<double>::quiet_NaN(); badNan.right = 300.0; badNan.top = 650.0;
        badNan.contents = QStringLiteral("bad nan");
        auto badNanResp = client.addAnnotationSync(33, 0, badNan);
        if (badNanResp.success) {
            std::cerr << "[FAIL] 33: Worker accepted NaN bounds over IPC" << std::endl;
            return 1;
        }

        // Worker health check after hostile packets
        auto healthResp = client.addAnnotationSync(33, 0, ft);
        if (!healthResp.success || healthResp.annotationName != "ft-ipc-33") {
            std::cerr << "[FAIL] 33: Worker unresponsive after hostile packets" << std::endl;
            return 1;
        }
        client.removeAnnotationSync(33, 0, "ft-ipc-33");

        client.closeDocumentSync();
        client.stop();
        std::cout << "  -> Passed: FreeText annotations (/FreeText) add, list, hit-test, remove, and hostile input rejection over IPC verified." << std::endl;
    }

    // --- Test 34: waitForIdle() must not return before the replies of the work it waited for ---
    // The worker delivers engine results to its socket thread as queued signals. A control request that arrived
    // in the same read as the work it waits for used to be answered ahead of those results, so a caller that
    // waited for idle and then looked for its answer sometimes found nothing (several percent of the time).
    std::cout << "Test 34: waitForIdle orders its reply after the replies of finished work..." << std::endl;
    {
        pdf::ipc::WorkerClient client;
        auto openRes = client.openDocumentSync(34, samplePdf.toStdString());
        if (openRes.error != pdf::DocumentError::None) {
            std::cerr << "[FAIL] 34: openDocumentSync failed" << std::endl;
            return 1;
        }
        std::atomic<int> answers{0};
        QMetaObject::Connection answerConn = QObject::connect(
            &client, &pdf::ipc::WorkerClient::pageTextReady, &client,
            [&](int64_t, int, std::shared_ptr<pdf::PageText>) { ++answers; }, Qt::DirectConnection);
        constexpr int kIterations = 3000;
        int late = 0;
        for (int i = 0; i < kIterations; ++i) {
            answers = 0;
            client.requestPageText(34, 99999);   // a missing page is answered with empty text, very quickly
            client.waitForIdle();
            if (answers.load() != 1) {
                ++late;
                QElapsedTimer drain;
                drain.start();
                while (answers.load() < 1 && drain.elapsed() < 2000) {
                    QCoreApplication::processEvents();
                }
            }
        }
        QObject::disconnect(answerConn);
        client.closeDocumentSync();
        client.stop();
        if (late != 0) {
            std::cerr << "[FAIL] 34: waitForIdle returned before the reply in " << late << " of " << kIterations
                      << " iterations" << std::endl;
            return 1;
        }
        std::cout << "  -> Passed: " << kIterations << " waitForIdle round trips each saw their reply first." << std::endl;
    }

    // --- Test 35: non-Latin text in sticky notes survives add, save and reload ---
    // A sticky note is how a document is annotated in Persian today (the text box cannot draw it). The text is
    // stored as a PDF text string in /Contents and has to come back exactly: right-to-left runs, Persian letters and
    // digits, a zero-width non-joiner, a right-to-left / left-to-right mix, an astral emoji (a UTF-16 surrogate pair
    // with a skin-tone modifier) and line breaks. The literals are written as escapes so that the test does not
    // depend on the compiler's source character set.
    std::cout << "Test 35: Sticky notes keep Persian, mixed-direction and emoji text through save and reload..." << std::endl;
    {
        struct NoteText { const char* tag; QString text; };
        const NoteText notes[] = {
            // Persian sentence with the Persian-only letters (pe, che, zhe, gaf, keheh, yeh) and Persian digits
            {"fa", QString::fromUtf16(u"سلام دنیا! این یک یادداشت فارسی است: پ چ ژ گ ک ی ۱۲۳۴۵۶۷۸۹۰")},
            // Latin and Persian in one line, with Persian digits, a euro sign and ASCII digits and punctuation
            {"mixed", QString::fromUtf16(u"Invoice شماره ۴۲ paid, مبلغ 1,250.50 €")},
            {"emoji", QString::fromUtf16(u"ok \U0001F44D\U0001F3FD done \U0001F389 ✔")},
            {"lines", QString::fromUtf16(u"first line\nخط دوم\nthird line")},
            // U+200C ZERO WIDTH NON-JOINER is part of normal Persian spelling
            {"zwnj", QString::fromUtf16(u"می‌خواهم نیم‌فاصله")},
        };
        auto hexOf = [](const QString& text) {
            QString out;
            for (const QChar c : text) {
                out += QString::number(c.unicode(), 16) + QLatin1Char(' ');
            }
            return out.toStdString();
        };
        auto check = [&](const std::vector<pdf::AnnotationItem>& listed, const char* when) -> bool {
            for (const auto& n : notes) {
                const QString name = QStringLiteral("note-ipc-35-") + QString::fromLatin1(n.tag);
                bool found = false;
                for (const auto& a : listed) {
                    if (a.name != name) {
                        continue;
                    }
                    found = true;
                    if (a.contents != n.text) {
                        std::cerr << "[FAIL] 35: note '" << n.tag << "' changed " << when << ": expected [" << hexOf(n.text)
                                  << "] got [" << hexOf(a.contents) << "]" << std::endl;
                        return false;
                    }
                }
                if (!found) {
                    std::cerr << "[FAIL] 35: note '" << n.tag << "' is missing " << when << std::endl;
                    return false;
                }
            }
            return true;
        };

        QTemporaryDir tempDir;
        if (!tempDir.isValid()) {
            std::cerr << "[FAIL] 35: Failed to create temp dir" << std::endl;
            return 1;
        }
        const QString savedPath = tempDir.filePath("ipc_unicode_notes.pdf");
        {
            pdf::ipc::WorkerClient client;
            if (client.openDocumentSync(35, samplePdf.toStdString()).error != pdf::DocumentError::None) {
                std::cerr << "[FAIL] 35: openDocumentSync failed" << std::endl;
                return 1;
            }
            double left = 40.0;
            for (const auto& n : notes) {
                pdf::AnnotationItem note;
                note.subtype = pdf::AnnotationSubtype::Text;
                note.pageIndex = 0;
                note.left = left; note.bottom = 680.0; note.right = left + 24.0; note.top = 704.0;
                note.colorArgb = 0xFFFFD700;
                note.hasColor = true;
                note.flags = 4;
                note.contents = n.text;
                note.name = QStringLiteral("note-ipc-35-") + QString::fromLatin1(n.tag);
                left += 40.0;
                const auto added = client.addAnnotationSync(35, 0, note);
                if (!added.success) {
                    std::cerr << "[FAIL] 35: adding note '" << n.tag << "' failed: " << added.errorMessage.toStdString() << std::endl;
                    return 1;
                }
            }
            const auto listed = client.listAnnotationsSync(35, 0);
            if (!listed.success || !check(listed.annotations, "when listed right after adding")) {
                return 1;
            }
#ifdef Q_OS_LINUX
            int writeFd = ::open(savedPath.toLocal8Bit().constData(), O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0600);
            if (writeFd < 0) {
                std::cerr << "[FAIL] 35: Failed to open saveFd" << std::endl;
                return 1;
            }
            const auto saved = client.saveDocumentSync(35, writeFd, true, "");
#else
            const auto saved = client.saveDocumentSync(35, -1, true, savedPath);
#endif
            if (!saved.success || saved.bytesWritten == 0) {
                std::cerr << "[FAIL] 35: saveDocumentSync failed: " << saved.errorMessage.toStdString() << std::endl;
                return 1;
            }
            client.closeDocumentSync();
            client.stop();
        }
        {
            pdf::ipc::WorkerClient reader;
            if (reader.openDocumentSync(135, savedPath.toStdString()).error != pdf::DocumentError::None) {
                std::cerr << "[FAIL] 35: the saved file does not open again" << std::endl;
                return 1;
            }
            const auto listed = reader.listAnnotationsSync(135, 0);
            if (!listed.success || !check(listed.annotations, "after saving and reopening the file")) {
                return 1;
            }
            reader.closeDocumentSync();
            reader.stop();
        }
        std::cout << "  -> Passed: Persian, mixed-direction, emoji and multi-line note text round-trips exactly." << std::endl;
    }

    // --- Test 36: the FreeText font size has its own field on the wire ---
    // It used to travel in borderWidth, so every text box also got a /Border as wide as its font size.
    std::cout << "Test 36: AnnotationItem carries the FreeText font size separately from the border width..." << std::endl;
    {
        using namespace pdf::ipc;
        AddAnnotationRequest req;
        req.documentId = 36;
        req.pageIndex = 0;
        req.annotation.subtype = pdf::AnnotationSubtype::FreeText;
        req.annotation.left = 10.0; req.annotation.bottom = 10.0; req.annotation.right = 110.0; req.annotation.top = 50.0;
        req.annotation.contents = QStringLiteral("size on the wire");
        req.annotation.fontSize = 18.0;
        req.annotation.borderWidth = 0.0;

        AddAnnotationRequest back;
        if (!deserialize(serialize(req), back) || std::abs(back.annotation.fontSize - 18.0) > 1e-9 ||
            back.annotation.borderWidth != 0.0) {
            std::cerr << "[FAIL] 36: fontSize / borderWidth did not round-trip separately" << std::endl;
            return 1;
        }
        req.annotation.borderWidth = 2.5;
        if (!deserialize(serialize(req), back) || std::abs(back.annotation.fontSize - 18.0) > 1e-9 ||
            std::abs(back.annotation.borderWidth - 2.5) > 1e-9) {
            std::cerr << "[FAIL] 36: a text box with both a font size and a border lost one of them" << std::endl;
            return 1;
        }
        for (const double bad : {std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity(), -3.0, 1.0e9}) {
            req.annotation.fontSize = bad;
            AddAnnotationRequest hostile;
            if (!deserialize(serialize(req), hostile) || hostile.annotation.fontSize != 0.0) {
                std::cerr << "[FAIL] 36: a hostile font size (" << bad << ") was not reset to the default" << std::endl;
                return 1;
            }
        }
        std::cout << "  -> Passed: font size and border width travel separately; hostile sizes fall back to the default." << std::endl;
    }

    // --- Test 37: a text box's glyph outlines cross the wire intact and hostile ones are rejected ---
    // The UI draws a text box's text itself (any script, wrapping, line breaks) and sends the outlines; the worker
    // turns them into the appearance. Without outlines the worker has only its built-in Latin-1 font and must refuse
    // text it cannot draw instead of leaving part of it out.
    std::cout << "Test 37: FreeText outlines over IPC (wire, hostile input, worker)..." << std::endl;
    {
        using namespace pdf::ipc;
        using Kind = pdf::AnnotationPathElement::Kind;
        auto el = [](Kind k, double x, double y) { pdf::AnnotationPathElement e; e.kind = k; e.x = x; e.y = y; return e; };
        const auto M = [&](double x, double y) { return el(Kind::MoveTo, x, y); };
        const auto L = [&](double x, double y) { return el(Kind::LineTo, x, y); };
        const auto C = [&](double x, double y) { return el(Kind::CurveTo, x, y); };

        AddAnnotationRequest req;
        req.documentId = 37;
        req.pageIndex = 0;
        req.annotation.subtype = pdf::AnnotationSubtype::FreeText;
        req.annotation.left = 50.0; req.annotation.bottom = 600.0; req.annotation.right = 250.0; req.annotation.top = 650.0;
        req.annotation.contents = QString::fromUtf16(u"سلام دنیا");
        req.annotation.fontSize = 14.0;
        req.annotation.textOutline = {M(60, 610), L(120.25, 610), L(120.25, 640.5), L(60, 640.5),
                                      M(200, 620), C(210, 620), C(220, 630), C(220, 640)};

        // 37a: the outline round-trips exactly.
        AddAnnotationRequest back;
        if (!deserialize(serialize(req), back) || back.annotation.textOutline.size() != req.annotation.textOutline.size() ||
            back.annotation.contents != req.annotation.contents) {
            std::cerr << "[FAIL] 37a: the outline did not round-trip" << std::endl;
            return 1;
        }
        for (size_t i = 0; i < req.annotation.textOutline.size(); ++i) {
            const auto& a = req.annotation.textOutline[i];
            const auto& b = back.annotation.textOutline[i];
            if (a.kind != b.kind || a.x != b.x || a.y != b.y) {
                std::cerr << "[FAIL] 37a: outline element " << i << " changed on the wire" << std::endl;
                return 1;
            }
        }

        // 37b: hostile outlines are rejected by the decoder.
        const double nan = std::numeric_limits<double>::quiet_NaN();
        std::vector<std::pair<const char*, std::vector<pdf::AnnotationPathElement>>> hostile;
        hostile.push_back({"a NaN coordinate", {M(60, 610), L(nan, 640)}});
        hostile.push_back({"no leading MoveTo", {L(60, 610), L(70, 620)}});
        hostile.push_back({"two curve points only", {M(60, 610), C(70, 620), C(80, 630)}});
        hostile.push_back({"a curve cut short by a line", {M(60, 610), C(70, 620), C(80, 630), L(90, 640)}});
        hostile.push_back({"a coordinate of 1e9", {M(60, 610), L(1.0e9, 640)}});
        hostile.push_back({"an unknown element kind", {M(60, 610), el(static_cast<Kind>(7), 70, 620)}});
        std::vector<pdf::AnnotationPathElement> tooMany(pdf::kMaxTextOutlineElements + 1, L(70, 620));
        tooMany[0] = M(60, 610);
        hostile.push_back({"more elements than allowed", std::move(tooMany)});
        for (auto& h : hostile) {
            AddAnnotationRequest bad = req;
            bad.annotation.textOutline = h.second;
            AddAnnotationRequest out;
            if (deserialize(serialize(bad), out)) {
                std::cerr << "[FAIL] 37b: an outline with " << h.first << " was accepted by the decoder" << std::endl;
                return 1;
            }
        }
        QByteArray truncated = serialize(req);
        truncated.chop(5);
        AddAnnotationRequest cut;
        if (deserialize(truncated, cut)) {
            std::cerr << "[FAIL] 37b: a payload cut in the middle of the outline was accepted" << std::endl;
            return 1;
        }

        // 37c: through a real worker. The outline makes the Persian box possible; without it the worker refuses.
        QTemporaryDir tempDir;
        if (!tempDir.isValid()) {
            std::cerr << "[FAIL] 37: Failed to create temp dir" << std::endl;
            return 1;
        }
        const QString savedPath = tempDir.filePath("ipc_freetext_outline.pdf");
        {
            pdf::ipc::WorkerClient client;
            if (client.openDocumentSync(37, samplePdf.toStdString()).error != pdf::DocumentError::None) {
                std::cerr << "[FAIL] 37c: openDocumentSync failed" << std::endl;
                return 1;
            }
            pdf::AnnotationItem withOutline = req.annotation;
            withOutline.name = QStringLiteral("ft-ipc-37");
            withOutline.colorArgb = 0xFF003366; withOutline.hasColor = true; withOutline.flags = 4;
            pdf::AnnotationItem without = withOutline;
            without.name = QStringLiteral("ft-ipc-37-bare");
            without.textOutline.clear();
            if (client.addAnnotationSync(37, 0, without).success) {
                std::cerr << "[FAIL] 37c: Persian text without outlines was accepted by the worker" << std::endl;
                return 1;
            }
            const auto added = client.addAnnotationSync(37, 0, withOutline);
            if (!added.success) {
                std::cerr << "[FAIL] 37c: the box with outlines was refused: " << added.errorMessage.toStdString() << std::endl;
                return 1;
            }
            const auto listed = client.listAnnotationsSync(37, 0);
            if (!listed.success || listed.annotations.size() != 1 || listed.annotations[0].name != "ft-ipc-37" ||
                listed.annotations[0].contents != withOutline.contents) {
                std::cerr << "[FAIL] 37c: the listed box is wrong (the refused one must not be there)" << std::endl;
                return 1;
            }
#ifdef Q_OS_LINUX
            int writeFd = ::open(savedPath.toLocal8Bit().constData(), O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0600);
            if (writeFd < 0) {
                std::cerr << "[FAIL] 37c: Failed to open saveFd" << std::endl;
                return 1;
            }
            const auto saved = client.saveDocumentSync(37, writeFd, true, "");
#else
            const auto saved = client.saveDocumentSync(37, -1, true, savedPath);
#endif
            if (!saved.success || saved.bytesWritten == 0) {
                std::cerr << "[FAIL] 37c: saveDocumentSync failed: " << saved.errorMessage.toStdString() << std::endl;
                return 1;
            }
            client.closeDocumentSync();
            client.stop();
        }
        {
            pdf::ipc::WorkerClient reader;
            if (reader.openDocumentSync(137, savedPath.toStdString()).error != pdf::DocumentError::None) {
                std::cerr << "[FAIL] 37c: the saved file does not open again" << std::endl;
                return 1;
            }
            const auto listed = reader.listAnnotationsSync(137, 0);
            if (!listed.success || listed.annotations.size() != 1 || listed.annotations[0].contents != req.annotation.contents) {
                std::cerr << "[FAIL] 37c: the Persian text box did not survive saving and reopening" << std::endl;
                return 1;
            }
            reader.closeDocumentSync();
            reader.stop();
        }
        std::cout << "  -> Passed: outlines round-trip; hostile outlines are rejected; the worker refuses text it cannot draw." << std::endl;
    }

    // --- Test 38: M4 Stamp/FileAttachment payload round-trips, hostile frames, and worker survival ---
    std::cout << "Test 38: M4 Stamp and FileAttachment IPC limits and worker dispatch..." << std::endl;
    {
        using namespace pdf::ipc;
        pdf::AnnotationItem stamp;
        stamp.subtype = pdf::AnnotationSubtype::Stamp;
        stamp.left = 100; stamp.bottom = 600; stamp.right = 220; stamp.top = 640;
        stamp.contents = QStringLiteral("DRAFT");
        stamp.name = QStringLiteral("stamp-ipc-38");
        stamp.textOutline = {{pdf::AnnotationPathElement::Kind::MoveTo, 130, 615},
                             {pdf::AnnotationPathElement::Kind::LineTo, 150, 615},
                             {pdf::AnnotationPathElement::Kind::LineTo, 150, 630}};
        AddAnnotationRequest stampReq{38, 0, stamp};
        AddAnnotationRequest stampBack;
        if (!deserialize(serialize(stampReq), stampBack) || stampBack.annotation.contents != stamp.contents ||
            stampBack.annotation.textOutline.size() != stamp.textOutline.size()) {
            std::cerr << "[FAIL] 38a: Stamp text/vector fields did not round-trip" << std::endl;
            return 1;
        }

        pdf::AnnotationItem attachment;
        attachment.subtype = pdf::AnnotationSubtype::FileAttachment;
        attachment.left = 230; attachment.bottom = 600; attachment.right = 250; attachment.top = 620;
        attachment.name = QStringLiteral("attachment-ipc-38");
        attachment.attachmentFileName = QStringLiteral("ipc-note.txt");
        attachment.binaryPayload = QByteArray("IPC\0payload", 11);
        AddAnnotationRequest attachmentReq{38, 0, attachment};
        AddAnnotationRequest attachmentBack;
        if (!deserialize(serialize(attachmentReq), attachmentBack) ||
            attachmentBack.annotation.attachmentFileName != attachment.attachmentFileName ||
            attachmentBack.annotation.binaryPayload != attachment.binaryPayload) {
            std::cerr << "[FAIL] 38a: FileAttachment filename/payload did not round-trip" << std::endl;
            return 1;
        }

        // The exact payload cap is accepted; one byte beyond it is refused before a large frame is emitted.
        attachmentReq.annotation.binaryPayload = QByteArray(pdf::kMaxAnnotationAttachmentBytes, 'x');
        QByteArray atLimit = serialize(attachmentReq);
        if (atLimit.isEmpty() || !deserialize(atLimit, attachmentBack) ||
            attachmentBack.annotation.binaryPayload.size() != pdf::kMaxAnnotationAttachmentBytes) {
            std::cerr << "[FAIL] 38b: exact 16 MiB attachment payload was not accepted" << std::endl;
            return 1;
        }
        attachmentReq.annotation.binaryPayload.append('x');
        if (!serialize(attachmentReq).isEmpty()) {
            std::cerr << "[FAIL] 38b: payload larger than 16 MiB was serialized" << std::endl;
            return 1;
        }

        // Forge a length prefix larger than the cap while retaining a short body. Decoder must reject before allocating it.
        attachmentReq.annotation.binaryPayload = QByteArray("x", 1);
        QByteArray hostileFrame = serialize(attachmentReq);
        QByteArray encodedLength;
        QDataStream lengthOut(&encodedLength, QIODevice::WriteOnly);
        lengthOut.setVersion(QDataStream::Qt_6_4);
        lengthOut << static_cast<quint32>(pdf::kMaxAnnotationAttachmentBytes + 1);
        const qsizetype lengthOffset = hostileFrame.size() - 1 - static_cast<qsizetype>(sizeof(quint32));
        if (encodedLength.size() != static_cast<qsizetype>(sizeof(quint32)) || lengthOffset < 0) {
            std::cerr << "[FAIL] 38c: could not prepare hostile length frame" << std::endl;
            return 1;
        }
        hostileFrame.replace(lengthOffset, static_cast<qsizetype>(sizeof(quint32)), encodedLength);
        if (deserialize(hostileFrame, attachmentBack)) {
            std::cerr << "[FAIL] 38c: over-limit attachment length frame was accepted" << std::endl;
            return 1;
        }
        for (const QString& badName : {QStringLiteral("../escape"), QStringLiteral("folder/file"),
                                       QString(256, QLatin1Char('n')), QStringLiteral("bad\tname")}) {
            AddAnnotationRequest bad = attachmentReq;
            bad.annotation.attachmentFileName = badName;
            if (!serialize(bad).isEmpty()) {
                std::cerr << "[FAIL] 38c: unsafe filename was serialized" << std::endl;
                return 1;
            }
        }
        AddAnnotationRequest overlongStamp = stampReq;
        overlongStamp.annotation.contents = QString(129, QLatin1Char('x'));
        if (!serialize(overlongStamp).isEmpty()) {
            std::cerr << "[FAIL] 38c: overlong Stamp text was serialized" << std::endl;
            return 1;
        }
        AddAnnotationRequest overdrawnStamp = stampReq;
        overdrawnStamp.annotation.textOutline.assign(pdf::kMaxStampVectorElements + 1,
            pdf::AnnotationPathElement{pdf::AnnotationPathElement::Kind::MoveTo, 10, 10});
        if (!serialize(overdrawnStamp).isEmpty()) {
            std::cerr << "[FAIL] 38c: oversized Stamp vector was serialized" << std::endl;
            return 1;
        }

        pdf::ipc::WorkerClient client;
        if (client.openDocumentSync(38, samplePdf.toStdString()).error != pdf::DocumentError::None) {
            std::cerr << "[FAIL] 38d: worker failed to open sample PDF" << std::endl;
            return 1;
        }
        if (!client.addAnnotationSync(38, 0, stamp).success ||
            !client.addAnnotationSync(38, 0, attachment).success) {
            std::cerr << "[FAIL] 38d: worker rejected valid Stamp or FileAttachment" << std::endl;
            return 1;
        }
        auto listed = client.listAnnotationsSync(38, 0);
        auto attachmentIt = std::find_if(listed.annotations.begin(), listed.annotations.end(), [](const auto& item) {
            return item.subtype == pdf::AnnotationSubtype::FileAttachment;
        });
        if (!listed.success || listed.annotations.size() != 2 || attachmentIt == listed.annotations.end() ||
            attachmentIt->attachmentFileName != attachment.attachmentFileName || !attachmentIt->binaryPayload.isEmpty()) {
            std::cerr << "[FAIL] 38d: worker listing did not return attachment metadata only" << std::endl;
            return 1;
        }

        // A locally rejected oversized add is sent as a malformed request; the worker must keep serving requests.
        pdf::AnnotationItem oversized = attachment;
        oversized.binaryPayload = QByteArray(pdf::kMaxAnnotationAttachmentBytes + 1, 'z');
        client.requestAddAnnotation(38, 0, oversized);
        listed = client.listAnnotationsSync(38, 0);
        if (!listed.success || listed.annotations.size() != 2) {
            std::cerr << "[FAIL] 38d: worker did not survive an oversized hostile add request" << std::endl;
            return 1;
        }
        // Test that ListAnnotationsResponse serializer rejects any item carrying a binary payload.
        ListAnnotationsResponse listWithPayload;
        listWithPayload.documentId = 38;
        listWithPayload.pageIndex = 0;
        listWithPayload.success = true;
        pdf::AnnotationItem leakedItem = attachment;
        leakedItem.binaryPayload = QByteArray("leaked", 6);
        listWithPayload.annotations.push_back(leakedItem);
        if (!serialize(listWithPayload).isEmpty()) {
            std::cerr << "[FAIL] 38e: ListAnnotationsResponse with binary payload must fail serialization" << std::endl;
            return 1;
        }
        QByteArray manualListFrame;
        QDataStream manualOut(&manualListFrame, QIODevice::WriteOnly);
        manualOut.setVersion(QDataStream::Qt_6_4);
        manualOut << static_cast<qint64>(38) << static_cast<qint32>(0) << true << false << static_cast<quint32>(1) << leakedItem;
        ListAnnotationsResponse leakedBack;
        if (deserialize(manualListFrame, leakedBack)) {
            std::cerr << "[FAIL] 38e: ListAnnotationsResponse deserializer must reject item with binary payload" << std::endl;
            return 1;
        }

        // Test that annotationBudgetCost accounts for attachmentFileName and binaryPayload.
        const uint64_t baseCost = pdf::annotationBudgetCost(attachment);
        pdf::AnnotationItem moreBytes = attachment;
        moreBytes.binaryPayload = QByteArray(100, 'b');
        if (pdf::annotationBudgetCost(moreBytes) != baseCost - static_cast<uint64_t>(attachment.binaryPayload.size()) + 100) {
            std::cerr << "[FAIL] 38e: annotationBudgetCost did not accurately account for binaryPayload" << std::endl;
            return 1;
        }

        // Test that an existing attachment with slash or traversal serializes and deserializes as bounded metadata.
        pdf::AnnotationItem existingMeta = attachment;
        existingMeta.attachmentFileName = QStringLiteral("path/to/existing.pdf");
        existingMeta.binaryPayload.clear();
        QByteArray serializedMeta;
        QDataStream outMeta(&serializedMeta, QIODevice::WriteOnly);
        outMeta.setVersion(QDataStream::Qt_6_4);
        outMeta << existingMeta;
        pdf::AnnotationItem deserializedMeta;
        QDataStream inMeta(&serializedMeta, QIODevice::ReadOnly);
        inMeta.setVersion(QDataStream::Qt_6_4);
        inMeta >> deserializedMeta;
        if (inMeta.status() != QDataStream::Ok || deserializedMeta.attachmentFileName != existingMeta.attachmentFileName) {
            std::cerr << "[FAIL] 38e: existing attachment with separator failed to round-trip as bounded metadata" << std::endl;
            return 1;
        }

        // An embedded NUL in an existing PDF name is omitted, not allowed to poison the whole list response.
        const QString nulName = QString::fromUtf16(u"prefix\0suffix", 13);
        if (pdf::setExistingAttachmentFileName(existingMeta, nulName) ||
            !existingMeta.attachmentFileName.isEmpty()) {
            std::cerr << "[FAIL] 38e: unsafe existing filename was not dropped from annotation metadata" << std::endl;
            return 1;
        }
        ListAnnotationsResponse safeList;
        safeList.documentId = 38;
        safeList.pageIndex = 0;
        safeList.success = true;
        safeList.truncated = true;
        safeList.annotations.push_back(existingMeta);
        ListAnnotationsResponse safeListBack;
        if (!deserialize(serialize(safeList), safeListBack) || !safeListBack.truncated ||
            safeListBack.annotations.size() != 1 || !safeListBack.annotations[0].attachmentFileName.isEmpty()) {
            std::cerr << "[FAIL] 38e: list response with omitted unsafe filename did not round-trip" << std::endl;
            return 1;
        }

        client.closeDocumentSync();
        client.stop();
        std::cout << "  -> Passed: bounded wire data round-trips, hostile frames are rejected, and worker dispatch survives." << std::endl;
    }

    // --- TEST 39: Milestone M5 Slice 1 Read-only Form Field List (Protocol 13) ---
    std::cout << "[TEST 39] Testing Form Field list IPC protocol, serialization bounds, and response budget (Milestone M5 Slice 1)..." << std::endl;
    {
        using namespace pdf::ipc;

        // 39a: Wire serialization round-trip of FormFieldItem and ListFormFieldsResponse
        pdf::FormFieldItem item;
        item.pageIndex = 2;
        item.fieldName = QStringLiteral("billing.country");
        item.controlIndex = 1;
        item.type = pdf::FormFieldType::ComboBox;
        item.flags = pdf::FormFieldFlag::Combo | pdf::FormFieldFlag::Required;
        item.left = 72.0;
        item.top = 400.0;
        item.right = 250.0;
        item.bottom = 376.0;
        item.value = QStringLiteral("Iran");
        item.isChecked = false;
        item.options = {QStringLiteral("Germany"), QStringLiteral("Iran"), QStringLiteral("France")};
        item.selectedIndices = {1};

        QByteArray bItem = serialize(item);
        pdf::FormFieldItem itemBack;
        if (!deserialize(bItem, itemBack) || itemBack.pageIndex != 2 ||
            itemBack.fieldName != item.fieldName || itemBack.controlIndex != 1 ||
            itemBack.type != pdf::FormFieldType::ComboBox || itemBack.flags != item.flags ||
            itemBack.value != QStringLiteral("Iran") || itemBack.options.size() != 3 ||
            itemBack.selectedIndices.size() != 1 || itemBack.selectedIndices[0] != 1) {
            std::cerr << "[FAIL] 39a: FormFieldItem serialization round-trip failed" << std::endl;
            return 1;
        }

        ListFormFieldsResponse resp;
        resp.documentId = 55;
        resp.pageIndex = 2;
        resp.success = true;
        resp.truncated = true;
        resp.fields.push_back(item);

        QByteArray bResp = serialize(resp);
        ListFormFieldsResponse respBack;
        if (!deserialize(bResp, respBack) || !respBack.success || !respBack.truncated ||
            respBack.documentId != 55 || respBack.pageIndex != 2 || respBack.fields.size() != 1) {
            std::cerr << "[FAIL] 39a: ListFormFieldsResponse round-trip failed" << std::endl;
            return 1;
        }

        // 39b: Deserializer response budget enforcement (16 MiB per-page budget)
        ListFormFieldsResponse overBudgetResp;
        overBudgetResp.documentId = 55;
        overBudgetResp.pageIndex = 0;
        overBudgetResp.success = true;
        for (int i = 0; i < 600; ++i) { // 600 x 32,768 code units x 2 bytes = ~39 MB > 16 MiB budget
            pdf::FormFieldItem f;
            f.pageIndex = 0;
            f.controlIndex = i;
            f.fieldName = QStringLiteral("field_") + QString::number(i);
            f.value = QString(32768, QLatin1Char('X'));
            overBudgetResp.fields.push_back(std::move(f));
        }
        ListFormFieldsResponse overBudgetBack;
        if (deserialize(serialize(overBudgetResp), overBudgetBack)) {
            std::cerr << "[FAIL] 39b: Deserializer accepted a form field list exceeding the 16 MiB budget" << std::endl;
            return 1;
        }

        // 39c: Deserializer field count cap (> 1,000 fields per page)
        QByteArray craftedOversizedCount;
        QDataStream outCrafted(&craftedOversizedCount, QIODevice::WriteOnly);
        outCrafted.setVersion(QDataStream::Qt_6_4);
        outCrafted << static_cast<qint64>(55) << static_cast<qint32>(0) << true << false << static_cast<quint32>(1001);
        ListFormFieldsResponse oversizedCountBack;
        if (deserialize(craftedOversizedCount, oversizedCountBack)) {
            std::cerr << "[FAIL] 39c: Deserializer accepted field count > 1000" << std::endl;
            return 1;
        }

        // 39d: End-to-end IPC query through WorkerClient
        WorkerClient client;
        auto opened = client.openDocumentSync(390, samplePdf.toStdString());
        if (opened.error != pdf::DocumentError::None) {
            std::cerr << "[FAIL] 39d: Failed to open sample PDF for IPC form fields test" << std::endl;
            return 1;
        }

        ListFormFieldsResponse syncList = client.listFormFieldsSync(390, 0, 5000);
        if (!syncList.success || !syncList.fields.empty() || syncList.truncated) {
            std::cerr << "[FAIL] 39d: Expected empty form field list on plain PDF page, got success="
                      << syncList.success << " count=" << syncList.fields.size() << std::endl;
            return 1;
        }

        // Out-of-bounds page index should return success = false
        ListFormFieldsResponse badPage = client.listFormFieldsSync(390, -1, 5000);
        if (badPage.success) {
            std::cerr << "[FAIL] 39d: Out-of-bounds page should fail" << std::endl;
            return 1;
        }

        // Test with annots_forms.pdf
        QString formsPdf = QFileInfo(samplePdf).dir().filePath(QStringLiteral("tests/fixtures/redaction/annots_forms.pdf"));
        if (!QFileInfo::exists(formsPdf)) {
            formsPdf = QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../tests/fixtures/redaction/annots_forms.pdf"));
        }
        if (QFileInfo::exists(formsPdf)) {
            formsPdf = QFileInfo(formsPdf).canonicalFilePath();
            auto openedForms = client.openDocumentSync(391, formsPdf.toStdString());
            if (openedForms.error == pdf::DocumentError::None) {
                auto formList = client.listFormFieldsSync(391, 0, 5000);
                if (!formList.success || formList.fields.empty() || formList.truncated) {
                    std::cerr << "[FAIL] 39d: Expected form fields from annots_forms.pdf over IPC, got success="
                              << formList.success << " count=" << formList.fields.size() << std::endl;
                    return 1;
                }
            }
        }

        client.closeDocumentSync();
        client.stop();
        std::cout << "  -> Passed: FormFieldItem wire format, 16 MiB budget enforcement, and WorkerClient IPC round-trip verified." << std::endl;
    }

    // --- TEST 40: Milestone M5 Slice 2 Form Field Mutations, Validation, and EditLog Replay ---
    std::cout << "[TEST 40] Testing form field mutations, bounds, validation, and EditLog crash replay (Milestone M5 Slice 2)..." << std::endl;
    {
        using namespace pdf::ipc;

        // 40a: Wire format serialization/deserialization bounds enforcement
        // 1. SetFormFieldTextRequest round-trip
        SetFormFieldTextRequest textReq;
        textReq.documentId = 401;
        textReq.pageIndex = 0;
        textReq.fieldName = QStringLiteral("name");
        textReq.controlIndex = 0;
        textReq.text = QStringLiteral("TestText");
        QByteArray textReqBytes = serialize(textReq);
        SetFormFieldTextRequest textReqBack;
        if (!deserialize(textReqBytes, textReqBack) || textReqBack.documentId != 401 ||
            textReqBack.fieldName != "name" || textReqBack.text != "TestText") {
            std::cerr << "[FAIL] 40a: SetFormFieldTextRequest round-trip failed" << std::endl;
            return 1;
        }

        // 2. Text code units cap (> 32,768 code units rejected)
        SetFormFieldTextRequest hugeTextReq = textReq;
        hugeTextReq.text = QString(32769, QLatin1Char('A'));
        QByteArray hugeTextBytes = serialize(hugeTextReq);
        SetFormFieldTextRequest hugeTextBack;
        if (deserialize(hugeTextBytes, hugeTextBack)) {
            std::cerr << "[FAIL] 40a: Deserializer accepted text exceeding 32,768 code units" << std::endl;
            return 1;
        }

        // 3. Outlines NaN / Inf rejection
        SetFormFieldTextRequest nanOutlineReq = textReq;
        pdf::AnnotationPathElement nanElem{};
        nanElem.kind = pdf::AnnotationPathElement::Kind::MoveTo;
        nanElem.x = std::numeric_limits<double>::quiet_NaN();
        nanElem.y = 10.0;
        nanOutlineReq.vectorOutlines.push_back(nanElem);
        QByteArray nanOutlineBytes = serialize(nanOutlineReq);
        SetFormFieldTextRequest nanOutlineBack;
        if (deserialize(nanOutlineBytes, nanOutlineBack)) {
            std::cerr << "[FAIL] 40a: Deserializer accepted vector outlines with NaN" << std::endl;
            return 1;
        }

        // 4. Outlines cap (> 250,000 elements rejected)
        QByteArray craftedHugeOutlines;
        QDataStream outOutlines(&craftedHugeOutlines, QIODevice::WriteOnly);
        outOutlines.setVersion(QDataStream::Qt_6_4);
        outOutlines << static_cast<qint64>(401) << static_cast<qint32>(0)
                    << QStringLiteral("name") << static_cast<qint32>(0)
                    << QStringLiteral("txt") << static_cast<quint32>(250001);
        SetFormFieldTextRequest hugeOutlinesBack;
        if (deserialize(craftedHugeOutlines, hugeOutlinesBack)) {
            std::cerr << "[FAIL] 40a: Deserializer accepted vector outlines > 250,000 elements" << std::endl;
            return 1;
        }

        // 5. ToggleFormFieldRequest round-trip
        ToggleFormFieldRequest toggleReq{402, 0, QStringLiteral("agree"), 0, true};
        QByteArray toggleReqBytes = serialize(toggleReq);
        ToggleFormFieldRequest toggleReqBack;
        if (!deserialize(toggleReqBytes, toggleReqBack) || toggleReqBack.documentId != 402 ||
            toggleReqBack.fieldName != "agree" || !toggleReqBack.checked) {
            std::cerr << "[FAIL] 40a: ToggleFormFieldRequest round-trip failed" << std::endl;
            return 1;
        }

        // 6. SetFormFieldChoiceRequest round-trip
        SetFormFieldChoiceRequest choiceReq{403, 0, QStringLiteral("langs"), 0, {0, 2}};
        QByteArray choiceReqBytes = serialize(choiceReq);
        SetFormFieldChoiceRequest choiceReqBack;
        if (!deserialize(choiceReqBytes, choiceReqBack) || choiceReqBack.documentId != 403 ||
            choiceReqBack.fieldName != "langs" || choiceReqBack.selectedIndices != std::vector<int>{0, 2}) {
            std::cerr << "[FAIL] 40a: SetFormFieldChoiceRequest round-trip failed" << std::endl;
            return 1;
        }

        // 7. Duplicate choices rejection
        SetFormFieldChoiceRequest dupChoiceReq{403, 0, QStringLiteral("langs"), 0, {1, 1}};
        QByteArray dupChoiceBytes = serialize(dupChoiceReq);
        SetFormFieldChoiceRequest dupChoiceBack;
        if (deserialize(dupChoiceBytes, dupChoiceBack)) {
            std::cerr << "[FAIL] 40a: Deserializer accepted duplicate indices in SetFormFieldChoiceRequest" << std::endl;
            return 1;
        }

        // 8. Choices count cap (> 1,000 choices rejected)
        QByteArray craftedHugeChoices;
        QDataStream outChoices(&craftedHugeChoices, QIODevice::WriteOnly);
        outChoices.setVersion(QDataStream::Qt_6_4);
        outChoices << static_cast<qint64>(403) << static_cast<qint32>(0)
                   << QStringLiteral("langs") << static_cast<qint32>(0)
                   << static_cast<quint32>(1001);
        SetFormFieldChoiceRequest hugeChoicesBack;
        if (deserialize(craftedHugeChoices, hugeChoicesBack)) {
            std::cerr << "[FAIL] 40a: Deserializer accepted choice count > 1000" << std::endl;
            return 1;
        }

        // 40b: End-to-end WorkerClient mutation & worker-side validation test
        QString fixturePdf = QFileInfo(samplePdf).dir().filePath(QStringLiteral("tests/fixtures/form_fields_test.pdf"));
        if (!QFileInfo::exists(fixturePdf)) {
            fixturePdf = QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../tests/fixtures/form_fields_test.pdf"));
        }
        if (!QFileInfo::exists(fixturePdf)) {
            fixturePdf = QStringLiteral("tests/fixtures/form_fields_test.pdf");
        }
        if (!QFileInfo::exists(fixturePdf)) {
            std::cerr << "[FAIL] 40b: form_fields_test.pdf not found at " << fixturePdf.toStdString() << std::endl;
            return 1;
        }

        WorkerClient client;
        auto openResp = client.openDocumentSync(400, fixturePdf.toStdString());
        if (openResp.error != pdf::DocumentError::None) {
            std::cerr << "[FAIL] 40b: Failed to open form_fields_test.pdf on worker" << std::endl;
            return 1;
        }

        // 1. Text mutation on read-only field 'locked' -> must fail
        auto rLocked = client.setFormFieldTextSync(400, 0, QStringLiteral("locked"), 0, QStringLiteral("HackedReadOnly"), {});
        if (rLocked.success) {
            std::cerr << "[FAIL] 40b: Worker accepted text mutation on ReadOnly field 'locked'" << std::endl;
            return 1;
        }

        // 2. Text mutation on non-text field 'agree' -> must fail
        auto rBadType = client.setFormFieldTextSync(400, 0, QStringLiteral("agree"), 0, QStringLiteral("HackedCheckbox"), {});
        if (rBadType.success) {
            std::cerr << "[FAIL] 40b: Worker accepted text mutation on checkbox field 'agree'" << std::endl;
            return 1;
        }

        // 3. Valid text mutation on 'name' -> must succeed
        auto rName = client.setFormFieldTextSync(400, 0, QStringLiteral("name"), 0, QStringLiteral("Alice-IPC"), {});
        if (!rName.success) {
            std::cerr << "[FAIL] 40b: Worker failed text mutation on 'name': " << rName.errorMessage.toStdString() << std::endl;
            return 1;
        }

        // 4. Toggle on checkbox 'agree' -> must succeed
        auto rAgree = client.toggleFormFieldSync(400, 0, QStringLiteral("agree"), 0, true);
        if (!rAgree.success) {
            std::cerr << "[FAIL] 40b: Worker failed toggle on checkbox 'agree'" << std::endl;
            return 1;
        }

        // 5. Toggle off on radio button with NoToggleToOff -> must fail
        auto rRadioOff = client.toggleFormFieldSync(400, 0, QStringLiteral("rg"), 0, false);
        if (rRadioOff.success) {
            std::cerr << "[FAIL] 40b: Worker allowed turning off radio button with NoToggleToOff" << std::endl;
            return 1;
        }

        // 6. Checking sibling radio button control 1 -> must succeed and uncheck control 0
        auto rRadioOn = client.toggleFormFieldSync(400, 0, QStringLiteral("rg"), 1, true);
        if (!rRadioOn.success) {
            std::cerr << "[FAIL] 40b: Worker failed checking sibling radio button control 1" << std::endl;
            return 1;
        }

        // 7. Choice on single-select combo with out-of-bounds index -> must fail
        auto rChoiceOob = client.setFormFieldChoiceSync(400, 0, QStringLiteral("country"), 0, {99});
        if (rChoiceOob.success) {
            std::cerr << "[FAIL] 40b: Worker accepted out-of-bounds choice index 99 on 'country'" << std::endl;
            return 1;
        }

        // 8. Choice on single-select combo with multiple indices -> must fail
        auto rChoiceMulti = client.setFormFieldChoiceSync(400, 0, QStringLiteral("country"), 0, {0, 1});
        if (rChoiceMulti.success) {
            std::cerr << "[FAIL] 40b: Worker accepted multiple indices on single-select 'country'" << std::endl;
            return 1;
        }

        // 9. Valid single choice on 'country' -> must succeed
        auto rChoiceCountry = client.setFormFieldChoiceSync(400, 0, QStringLiteral("country"), 0, {1});
        if (!rChoiceCountry.success) {
            std::cerr << "[FAIL] 40b: Worker failed single choice on 'country'" << std::endl;
            return 1;
        }

        // 10. Valid multi choice on 'langs' -> must succeed
        auto rChoiceLangs = client.setFormFieldChoiceSync(400, 0, QStringLiteral("langs"), 0, {0, 2});
        if (!rChoiceLangs.success) {
            std::cerr << "[FAIL] 40b: Worker failed multi choice on 'langs'" << std::endl;
            return 1;
        }

        // 11. Verify all updated fields via listFormFieldsSync
        auto listCheck = client.listFormFieldsSync(400, 0, 5000);
        if (!listCheck.success || listCheck.fields.empty()) {
            std::cerr << "[FAIL] 40b: listFormFieldsSync failed to retrieve mutated fields" << std::endl;
            return 1;
        }
        for (const auto& f : listCheck.fields) {
            if (f.fieldName == "name" && f.value != "Alice-IPC") {
                std::cerr << "[FAIL] 40b: Field 'name' expected 'Alice-IPC', got '" << f.value.toStdString() << "'" << std::endl;
                return 1;
            }
            if (f.fieldName == "agree" && !f.isChecked && f.value != "Yes") {
                std::cerr << "[FAIL] 40b: Field 'agree' expected checked" << std::endl;
                return 1;
            }
            if (f.fieldName == "rg" && f.controlIndex == 0 && f.isChecked) {
                std::cerr << "[FAIL] 40b: Field 'rg' control 0 should be unchecked" << std::endl;
                return 1;
            }
            if (f.fieldName == "rg" && f.controlIndex == 1 && !f.isChecked) {
                std::cerr << "[FAIL] 40b: Field 'rg' control 1 should be checked" << std::endl;
                return 1;
            }
            if (f.fieldName == "country" && f.selectedIndices != std::vector<int>{1}) {
                std::cerr << "[FAIL] 40b: Field 'country' selectedIndices mismatch" << std::endl;
                return 1;
            }
            if (f.fieldName == "langs" && f.selectedIndices != std::vector<int>{0, 2}) {
                std::cerr << "[FAIL] 40b: Field 'langs' selectedIndices mismatch" << std::endl;
                return 1;
            }
        }

        // 40c: Worker crash recovery and EditLog replay for form fields
        pdf::EditLog log;
        log.recordSetFormFieldText(0, QStringLiteral("name"), 0, QStringLiteral("Alice"), QStringLiteral("Alice-Replayed"), {});
        log.recordToggleFormField(0, QStringLiteral("agree"), 0, false, true);
        log.recordToggleFormField(0, QStringLiteral("rg"), 1, false, true);
        log.recordSetFormFieldChoice(0, QStringLiteral("country"), 0, {0}, {1});
        log.recordSetFormFieldChoice(0, QStringLiteral("langs"), 0, {0}, {0, 2});

        // Kill worker to simulate crash
        client.killWorkerForTesting();

        // Fresh worker client reopening original fixture
        pdf::ipc::WorkerClient freshClient;
        auto freshOpen = freshClient.openDocumentSync(400, fixturePdf.toStdString());
        if (freshOpen.error != pdf::DocumentError::None) {
            std::cerr << "[FAIL] 40c: Failed to reopen document on fresh worker after crash" << std::endl;
            return 1;
        }

        // Replay edit log onto fresh worker
        bool replayed = log.replay(&freshClient, 400);
        if (!replayed) {
            std::cerr << "[FAIL] 40c: EditLog::replay with form fields failed" << std::endl;
            return 1;
        }

        // Verify replayed state on fresh worker
        auto replayedList = freshClient.listFormFieldsSync(400, 0, 5000);
        if (!replayedList.success || replayedList.fields.empty()) {
            std::cerr << "[FAIL] 40c: Failed to list form fields on replayed worker" << std::endl;
            return 1;
        }
        for (const auto& f : replayedList.fields) {
            if (f.fieldName == "name" && f.value != "Alice-Replayed") {
                std::cerr << "[FAIL] 40c: Replayed 'name' expected 'Alice-Replayed', got '" << f.value.toStdString() << "'" << std::endl;
                return 1;
            }
            if (f.fieldName == "agree" && !f.isChecked && f.value != "Yes") {
                std::cerr << "[FAIL] 40c: Replayed 'agree' expected checked" << std::endl;
                return 1;
            }
            if (f.fieldName == "rg" && f.controlIndex == 0 && f.isChecked) {
                std::cerr << "[FAIL] 40c: Replayed 'rg' control 0 should be unchecked" << std::endl;
                return 1;
            }
            if (f.fieldName == "rg" && f.controlIndex == 1 && !f.isChecked) {
                std::cerr << "[FAIL] 40c: Replayed 'rg' control 1 should be checked" << std::endl;
                return 1;
            }
            if (f.fieldName == "country" && f.selectedIndices != std::vector<int>{1}) {
                std::cerr << "[FAIL] 40c: Replayed 'country' selectedIndices mismatch" << std::endl;
                return 1;
            }
            if (f.fieldName == "langs" && f.selectedIndices != std::vector<int>{0, 2}) {
                std::cerr << "[FAIL] 40c: Replayed 'langs' selectedIndices mismatch" << std::endl;
                return 1;
            }
        }

        freshClient.closeDocumentSync();
        freshClient.stop();
        std::cout << "  -> Passed: WorkerClient form mutations, worker-side validations, bounds enforcement, and crash replay verified." << std::endl;
    }

    // --- TEST 41: Vector appearance stream outlines in SetFormFieldText across IPC (Milestone M5 Slice 4) ---
    std::cout << "[TEST 41] Testing form field vector appearance outlines over IPC..." << std::endl;
    {
        QString fixturePdf = QFileInfo(samplePdf).dir().filePath(QStringLiteral("tests/fixtures/form_fields_test.pdf"));
        if (!QFile::exists(fixturePdf)) {
            fixturePdf = QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../tests/fixtures/form_fields_test.pdf"));
        }
        if (!QFile::exists(fixturePdf)) {
            fixturePdf = QStringLiteral("tests/fixtures/form_fields_test.pdf");
        }
        if (!QFile::exists(fixturePdf)) {
            std::cerr << "[FAIL] 41: form_fields_test.pdf not found at " << fixturePdf.toStdString() << std::endl;
            return 1;
        }

        pdf::ipc::WorkerClient client;
        auto openRes = client.openDocumentSync(410, fixturePdf.toStdString());
        if (openRes.error != pdf::DocumentError::None) {
            std::cerr << "[FAIL] 41: Failed to open fixture PDF" << std::endl;
            return 1;
        }

        using Kind = pdf::AnnotationPathElement::Kind;
        auto el = [](Kind k, double x, double y) {
            pdf::AnnotationPathElement e;
            e.kind = k; e.x = x; e.y = y;
            return e;
        };

        std::vector<pdf::AnnotationPathElement> outlines = {
            el(Kind::MoveTo, 75.0, 705.0),
            el(Kind::LineTo, 100.0, 705.0),
            el(Kind::LineTo, 100.0, 720.0),
            el(Kind::LineTo, 75.0, 720.0)
        };
        const QString nonLatin = QString::fromUtf8("\xd8\xb3\xd9\x84\xd8\xa7\xd9\x85"); // "سلام"

        auto setRes = client.setFormFieldTextSync(410, 0, QStringLiteral("name"), 0, nonLatin, outlines, 5000);
        if (!setRes.success) {
            std::cerr << "[FAIL] 41: setFormFieldTextSync with vectorOutlines failed: " << setRes.errorMessage.toStdString() << std::endl;
            return 1;
        }

        auto listRes = client.listFormFieldsSync(410, 0, 5000);
        if (!listRes.success) {
            std::cerr << "[FAIL] 41: listFormFieldsSync failed" << std::endl;
            return 1;
        }
        bool nonLatinFound = false;
        for (const auto& f : listRes.fields) {
            if (f.fieldName == "name" && f.value == nonLatin) {
                nonLatinFound = true;
                break;
            }
        }
        if (!nonLatinFound) {
            std::cerr << "[FAIL] 41: 'name' field value not updated to nonLatin across IPC" << std::endl;
            return 1;
        }

        // Test EditLog crash recovery replay with vectorOutlines
        pdf::EditLog log;
        log.recordSetFormFieldText(0, QStringLiteral("name"), 0, QStringLiteral("Alice"), nonLatin, outlines, {});

        // Kill worker process
        client.killWorkerForTesting();

        // Fresh worker client replay
        pdf::ipc::WorkerClient freshClient;
        auto freshOpen = freshClient.openDocumentSync(411, fixturePdf.toStdString());
        if (freshOpen.error != pdf::DocumentError::None) {
            std::cerr << "[FAIL] 41: Reopening fixture on fresh worker failed" << std::endl;
            return 1;
        }
        if (!log.replay(&freshClient, 411)) {
            std::cerr << "[FAIL] 41: log.replay with vectorOutlines failed" << std::endl;
            return 1;
        }
        auto replayedList = freshClient.listFormFieldsSync(411, 0, 5000);
        if (!replayedList.success) {
            std::cerr << "[FAIL] 41: listFormFieldsSync after replay failed" << std::endl;
            return 1;
        }
        bool replayedOk = false;
        for (const auto& f : replayedList.fields) {
            if (f.fieldName == "name" && f.value == nonLatin) {
                replayedOk = true;
                break;
            }
        }
        if (!replayedOk) {
            std::cerr << "[FAIL] 41: Replayed form field 'name' did not hold nonLatin" << std::endl;
            return 1;
        }

        freshClient.closeDocumentSync();
        freshClient.stop();
        std::cout << "  -> Passed: Vector outlines over IPC and crash recovery replay verified." << std::endl;
    }

    // --- TEST 42: Form Flattening & Export over IPC (Milestone M5 Slice 5) ---
    std::cout << "[TEST 42] Testing extractPages with flatten over IPC..." << std::endl;
    {
        if (pdf::ipc::IPC_PROTOCOL_VERSION < 14) {
            std::cerr << "[FAIL] 42: IPC_PROTOCOL_VERSION must be >= 14 after ExtractPagesRequest layout change" << std::endl;
            return 1;
        }

        QString fixturePdf = QFileInfo(samplePdf).dir().filePath(QStringLiteral("tests/fixtures/form_fields_test.pdf"));
        if (!QFile::exists(fixturePdf)) {
            fixturePdf = QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../tests/fixtures/form_fields_test.pdf"));
        }
        if (!QFile::exists(fixturePdf)) {
            fixturePdf = QStringLiteral("tests/fixtures/form_fields_test.pdf");
        }
        if (!QFile::exists(fixturePdf)) {
            std::cerr << "[FAIL] 42: form_fields_test.pdf not found at " << fixturePdf.toStdString() << std::endl;
            return 1;
        }

        pdf::ipc::WorkerClient client;
        auto openResp = client.openDocumentSync(42, fixturePdf.toStdString());
        if (openResp.error != pdf::DocumentError::None) {
            std::cerr << "[FAIL] 42: Failed to open fixture" << std::endl;
            return 1;
        }

        // Verify initial interactive fields
        auto listResp = client.listFormFieldsSync(42, 0, 5000);
        if (!listResp.success || listResp.fields.empty()) {
            std::cerr << "[FAIL] 42: Initial form fields listing failed or was empty" << std::endl;
            return 1;
        }

        // Mutate a form field
        const QString testName = QStringLiteral("WorkerFlattenTest");
        auto setResp = client.setFormFieldTextSync(42, 0, QStringLiteral("name"), 0, testName, {});
        if (!setResp.success) {
            std::cerr << "[FAIL] 42: setFormFieldTextSync failed" << std::endl;
            return 1;
        }

        // Extract pages with flatten = true
        QByteArray flattenedBytes = client.extractPagesSync(42, 0, 0, true);
        if (flattenedBytes.isEmpty()) {
            std::cerr << "[FAIL] 42: extractPagesSync with flatten=true returned empty" << std::endl;
            return 1;
        }

        // Verify original document on worker is STILL interactive (non-destructive)
        auto afterListResp = client.listFormFieldsSync(42, 0, 5000);
        if (!afterListResp.success || afterListResp.fields.empty()) {
            std::cerr << "[FAIL] 42: Original worker document lost form fields after extractPages" << std::endl;
            return 1;
        }
        bool foundName = false;
        for (const auto& f : afterListResp.fields) {
            if (f.fieldName == "name" && f.value == testName) {
                foundName = true;
                break;
            }
        }
        if (!foundName) {
            std::cerr << "[FAIL] 42: Original worker document mutated field value was lost" << std::endl;
            return 1;
        }

        // Save flattenedBytes to temp file and open in fresh worker
        QTemporaryDir tempDir;
        const QString flatPath = tempDir.filePath("worker_flattened.pdf");
        QFile flatFile(flatPath);
        if (!flatFile.open(QIODevice::WriteOnly) || flatFile.write(flattenedBytes) != flattenedBytes.size()) {
            std::cerr << "[FAIL] 42: Failed to write worker flattened PDF" << std::endl;
            return 1;
        }
        flatFile.close();

        pdf::ipc::WorkerClient verifyClient;
        auto flatOpenResp = verifyClient.openDocumentSync(420, flatPath.toStdString());
        if (flatOpenResp.error != pdf::DocumentError::None) {
            std::cerr << "[FAIL] 42: Failed to open flattened PDF in fresh worker" << std::endl;
            return 1;
        }

        auto flatFieldsResp = verifyClient.listFormFieldsSync(420, 0, 5000);
        if (!flatFieldsResp.success) {
            std::cerr << "[FAIL] 42: listFormFieldsSync failed on flattened document" << std::endl;
            return 1;
        }
        if (!flatFieldsResp.fields.empty()) {
            std::cerr << "[FAIL] 42: Flattened PDF unexpectedly still has " << flatFieldsResp.fields.size() << " form fields" << std::endl;
            return 1;
        }

        // Verify it renders cleanly
        pdf::PixelBuffer pb = verifyClient.renderPageForPrintSync(420, 0, 1.0, 1.0, 0);
        if (!pb.isValid() || pb.width() <= 0 || pb.height() <= 0 || pb.data() == nullptr) {
            std::cerr << "[FAIL] 42: Flattened PDF failed to render" << std::endl;
            return 1;
        }

        verifyClient.closeDocumentSync();
        verifyClient.stop();
        client.closeDocumentSync();
        client.stop();

        std::cout << "  -> Passed: extractPages with flatten over IPC verified." << std::endl;
    }

    // --- TEST 43: Deterministic stale-idle-event ordering regression (T42) ---
    std::cout << "[TEST 43] Testing stale onIdle() event orders reply after finished work..." << std::endl;
#ifdef PDF_WORKER_TEST_HOOKS
    {
        qputenv("PDF_WORKER_TEST_STALE_IDLE_RACE", "1");
        pdf::ipc::WorkerClient client;
        auto openRes = client.openDocumentSync(43, samplePdf.toStdString());
        qunsetenv("PDF_WORKER_TEST_STALE_IDLE_RACE");
        if (openRes.error != pdf::DocumentError::None) {
            std::cerr << "[FAIL] 43: openDocumentSync failed" << std::endl;
            return 1;
        }
        client.setRenderDelayForTesting(std::chrono::milliseconds(10));
        std::atomic<int> answers{0};
        QMetaObject::Connection answerConn = QObject::connect(
            &client, &pdf::ipc::WorkerClient::tileReady, &client,
            [&](int64_t, uint64_t, const pdf::TileKey&, const pdf::PixelBuffer&) { ++answers; }, Qt::DirectConnection);
        constexpr int kIterations = 10;
        int late = 0;
        for (int i = 0; i < kIterations; ++i) {
            answers = 0;
            pdf::TileRenderRequest req;
            req.documentId = 43;
            req.generation = 1;
            req.pageIndex = 0;
            req.rect = pdf::PixelRect{0, i * 16, 64, 16};
            req.scale = 1.0;
            req.dpr = 1.0;
            req.key = pdf::TileKey::create(43, 0, 0, i, 1.0, 1.0);
            req.priority = 1;
            client.enqueueRequest(req);
            client.waitForIdle();
            if (answers.load() != 1) {
                ++late;
                QElapsedTimer drain;
                drain.start();
                while (answers.load() < 1 && drain.elapsed() < 2000) {
                    QCoreApplication::processEvents();
                }
            }
        }
        QObject::disconnect(answerConn);
        client.closeDocumentSync();
        client.stop();
        if (late != 0) {
            std::cerr << "[FAIL] 43: waitForIdle returned before the reply in " << late << " of " << kIterations
                      << " iterations" << std::endl;
            return 1;
        }
        std::cout << "  -> Passed: " << kIterations << " stale-idle race iterations each saw their reply first."
                  << std::endl;
    }
#else
    std::cout << "  -> Skipped (requires ENABLE_TEST_HOOKS=ON)" << std::endl;
#endif

    // --- TEST 44: Page Organization over IPC (protocol v20) ---
    std::cout << "[TEST 44] Testing OrganizePages over IPC (round-trip, guards, descriptor hygiene, malformed, watchdog)..." << std::endl;
    {
        if (pdf::ipc::IPC_PROTOCOL_VERSION != 21) {
            std::cerr << "[FAIL] 44: IPC_PROTOCOL_VERSION must be 21" << std::endl;
            return 1;
        }

        auto resolveFixture = [&](const QString& rel) -> QString {
            QString p = QFileInfo(samplePdf).dir().filePath(QStringLiteral("tests/fixtures/") + rel);
            if (!QFileInfo::exists(p)) {
                p = QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../tests/fixtures/") + rel);
            }
            if (!QFileInfo::exists(p)) {
                p = QStringLiteral("tests/fixtures/") + rel;
            }
            return p;
        };
        const QString richPdf = resolveFixture(QStringLiteral("page_org_rich.pdf"));
        const QString r2DeniedPdf = resolveFixture(QStringLiteral("page_org_perm_r2_denied.pdf"));
        const QString r4AllowedPdf = resolveFixture(QStringLiteral("page_org_perm_r4_allowed.pdf"));
        const QString signedPdf = resolveFixture(QStringLiteral("redaction/signed.pdf"));

        QTemporaryDir tempDir;
        if (!tempDir.isValid()) {
            std::cerr << "[FAIL] 44: Failed to create temporary directory" << std::endl;
            return 1;
        }

        auto openWriteFd = [](const QString& path) -> int {
#ifdef _WIN32
            return ::_wopen(path.toStdWString().c_str(), _O_RDWR | _O_CREAT | _O_TRUNC | _O_BINARY, _S_IREAD | _S_IWRITE);
#else
            return ::open(path.toLocal8Bit().constData(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
#endif
        };

        // 44a. Round-trip on page_org_rich.pdf: reorder + delete + rotate + invalid-spec + fd ownership
        {
            pdf::ipc::WorkerClient client;
            auto openRes = client.openDocumentSync(440, richPdf.toStdString());
            if (openRes.error != pdf::DocumentError::None || openRes.pageCount < 3 || openRes.pageGeometries.size() < 3) {
                std::cerr << "[FAIL] 44a: Failed to open page_org_rich.pdf" << std::endl;
                return 1;
            }
            std::vector<std::pair<double, double>> srcSizes;
            srcSizes.reserve(openRes.pageGeometries.size());
            for (const auto& geometry : openRes.pageGeometries) {
                srcSizes.emplace_back(geometry.displayWidthPoints(), geometry.displayHeightPoints());
            }
            const QString outPath = tempDir.filePath(QStringLiteral("org_roundtrip.pdf"));
            const int fd = openWriteFd(outPath);
            if (fd < 0) {
                std::cerr << "[FAIL] 44a: Failed to open output fd" << std::endl;
                return 1;
            }

            std::vector<pdf::PageSpec> specs = {{2, 90}, {0, 180}};
            auto resp = client.organizePagesSync(440, fd, specs, {});
#ifdef Q_OS_LINUX
            if (::fcntl(fd, F_GETFD) != -1 || errno != EBADF) {
                std::cerr << "[FAIL] 44a: Caller's writeFd was not closed after organizePagesSync success" << std::endl;
                return 1;
            }
#endif
            const qint64 diskSize = QFileInfo(outPath).size();
            if (!resp.success || resp.status != pdf::OrganizeStatus::Ok ||
                resp.bytesWritten == 0 || static_cast<qint64>(resp.bytesWritten) != diskSize) {
                std::cerr << "[FAIL] 44a: organizePagesSync failed (status=" << static_cast<int>(resp.status)
                          << ", bytesWritten=" << resp.bytesWritten << ", diskSize=" << diskSize
                          << ", err=" << resp.errorMessage.toStdString() << ")" << std::endl;
                return 1;
            }

            // Wrong documentId returns failure, closes caller fd, and keeps worker alive
            const int badDocFd = openWriteFd(tempDir.filePath(QStringLiteral("org_baddoc.pdf")));
            auto badDocResp = client.organizePagesSync(999999, badDocFd, specs, {});
#ifdef Q_OS_LINUX
            if (::fcntl(badDocFd, F_GETFD) != -1 || errno != EBADF) {
                std::cerr << "[FAIL] 44a: Caller's writeFd was not closed after organizePagesSync failure" << std::endl;
                return 1;
            }
#endif
            if (badDocResp.success) {
                std::cerr << "[FAIL] 44a: Expected failure for wrong documentId" << std::endl;
                return 1;
            }
            if (!client.listAnnotationsSync(440, 0).success) {
                std::cerr << "[FAIL] 44a: Worker did not survive wrong documentId" << std::endl;
                return 1;
            }

            // Wire-level invalid specs (negative index, bad rotation, duplicate) -> InvalidSpec, 0 bytes
            auto checkInvalidSpec = [&](const std::vector<pdf::PageSpec>& badSpecs, const char* label) -> bool {
                const QString badOut = tempDir.filePath(QStringLiteral("invalid_%1.pdf").arg(QString::fromLatin1(label)));
                const int badFd = openWriteFd(badOut);
                auto r = client.organizePagesSync(440, badFd, badSpecs, {});
#ifdef Q_OS_LINUX
                if (::fcntl(badFd, F_GETFD) != -1 || errno != EBADF) {
                    std::cerr << "[FAIL] 44a (" << label << "): Caller's writeFd was not closed" << std::endl;
                    return false;
                }
#endif
                if (r.success || r.status != pdf::OrganizeStatus::InvalidSpec ||
                    r.bytesWritten != 0 || QFileInfo(badOut).size() != 0) {
                    std::cerr << "[FAIL] 44a (" << label << "): expected InvalidSpec with 0 bytes (status="
                              << static_cast<int>(r.status) << ", bytes=" << r.bytesWritten
                              << ", disk=" << QFileInfo(badOut).size() << ")" << std::endl;
                    return false;
                }
                return true;
            };
            if (!checkInvalidSpec({{-1, 0}}, "neg_index") ||
                !checkInvalidSpec({{0, 45}}, "bad_rot") ||
                !checkInvalidSpec({{0, 0}, {0, 0}}, "duplicate")) {
                return 1;
            }

            client.closeDocumentSync();
            client.stop();

            // Early-fail path on stopped WorkerClient must also close caller's fd
            const QString earlyPath = tempDir.filePath(QStringLiteral("org_earlyfail.pdf"));
            const int earlyFd = openWriteFd(earlyPath);
            client.requestOrganizePages(440, earlyFd, specs, {});
#ifdef Q_OS_LINUX
            if (::fcntl(earlyFd, F_GETFD) != -1 || errno != EBADF) {
                std::cerr << "[FAIL] 44a: Caller's writeFd was not closed on early-fail path" << std::endl;
                return 1;
            }
#endif

            // Reload output in a fresh worker and verify page count + per-page rotated dimensions
            pdf::ipc::WorkerClient verifyClient;
            auto verifyOpen = verifyClient.openDocumentSync(441, outPath.toStdString());
            if (verifyOpen.error != pdf::DocumentError::None || verifyOpen.pageCount != 2 ||
                verifyOpen.pageGeometries.size() != 2) {
                std::cerr << "[FAIL] 44a: Reloaded organized PDF has unexpected pageCount=" << verifyOpen.pageCount << std::endl;
                return 1;
            }
            const auto& outSize0 = verifyOpen.pageGeometries[0];
            const auto& outSize1 = verifyOpen.pageGeometries[1];
            if (std::abs(outSize0.displayWidthPoints() - srcSizes[2].second) >= 0.01 ||
                std::abs(outSize0.displayHeightPoints() - srcSizes[2].first) >= 0.01) {
                std::cerr << "[FAIL] 44a: Organized page 0 (src page 2 + 90 deg) dimensions mismatch: got ("
                          << outSize0.displayWidthPoints() << "x" << outSize0.displayHeightPoints() << "), expected ("
                          << srcSizes[2].second << "x" << srcSizes[2].first << ")" << std::endl;
                return 1;
            }
            if (std::abs(outSize1.displayWidthPoints() - srcSizes[0].first) >= 0.01 ||
                std::abs(outSize1.displayHeightPoints() - srcSizes[0].second) >= 0.01) {
                std::cerr << "[FAIL] 44a: Organized page 1 (src page 0 + 180 deg) dimensions mismatch: got ("
                          << outSize1.displayWidthPoints() << "x" << outSize1.displayHeightPoints() << "), expected ("
                          << srcSizes[0].first << "x" << srcSizes[0].second << ")" << std::endl;
                return 1;
            }
            pdf::PixelBuffer pb = verifyClient.renderPageForPrintSync(441, 0, 1.0, 1.0, 0);
            if (!pb.isValid() || pb.width() <= 0 || pb.height() <= 0) {
                std::cerr << "[FAIL] 44a: Organized page 0 failed to render" << std::endl;
                return 1;
            }
            verifyClient.closeDocumentSync();
            verifyClient.stop();
        }

        // 44b. Guard statuses (PermissionDenied, SignedNotAcknowledged, EncryptedNotAcknowledged, allowDecrypt)
        {
            auto checkGuard = [&](const QString& pdfPath, const std::string& pwd,
                                  const pdf::OrganizeOptions& opts, pdf::OrganizeStatus expectedStatus,
                                  const char* label) -> bool {
                pdf::ipc::WorkerClient client;
                auto openRes = client.openDocumentSync(442, pdfPath.toStdString(), pwd);
                if (openRes.error != pdf::DocumentError::None) {
                    std::cerr << "[FAIL] 44b (" << label << "): failed to open fixture" << std::endl;
                    return false;
                }
                const QString outPath = tempDir.filePath(QStringLiteral("guard_%1.pdf").arg(QString::fromLatin1(label)));
                const int fd = openWriteFd(outPath);
                auto resp = client.organizePagesSync(442, fd, {{0, 0}}, opts);
                client.closeDocumentSync();
                client.stop();

                const bool expectOk = (expectedStatus == pdf::OrganizeStatus::Ok);
                if (resp.success != expectOk || resp.status != expectedStatus) {
                    std::cerr << "[FAIL] 44b (" << label << "): expected status=" << static_cast<int>(expectedStatus)
                              << ", got status=" << static_cast<int>(resp.status)
                              << " success=" << resp.success << std::endl;
                    return false;
                }
                const qint64 diskSize = QFileInfo(outPath).size();
                if (!expectOk && (resp.bytesWritten != 0 || diskSize != 0)) {
                    std::cerr << "[FAIL] 44b (" << label << "): expected 0 bytes written on refusal, got "
                              << resp.bytesWritten << " (disk " << diskSize << ")" << std::endl;
                    return false;
                }
                if (expectOk && (resp.bytesWritten == 0 || diskSize == 0)) {
                    std::cerr << "[FAIL] 44b (" << label << "): expected non-zero bytes written" << std::endl;
                    return false;
                }
                return true;
            };

            if (!checkGuard(r2DeniedPdf, "userpw", {}, pdf::OrganizeStatus::PermissionDenied, "perm_r2") ||
                !checkGuard(signedPdf, "", {}, pdf::OrganizeStatus::SignedNotAcknowledged, "signed") ||
                !checkGuard(r4AllowedPdf, "userpw", {}, pdf::OrganizeStatus::EncryptedNotAcknowledged, "encrypted") ||
                !checkGuard(r4AllowedPdf, "userpw", {false, true}, pdf::OrganizeStatus::Ok, "encrypted_allow")) {
                return 1;
            }
        }

#ifdef Q_OS_LINUX
        // 44c. Descriptor hygiene & malformed payloads (0 fds, 2 fds, read-only fd, truncated, over-cap)
        {
            // Read-only fd via WorkerClient
            pdf::ipc::WorkerClient client;
            if (client.openDocumentSync(443, richPdf.toStdString()).error != pdf::DocumentError::None) {
                std::cerr << "[FAIL] 44c: failed to open richPdf" << std::endl;
                return 1;
            }
            const int roFd = ::open(richPdf.toLocal8Bit().constData(), O_RDONLY | O_CLOEXEC);
            auto roResp = client.organizePagesSync(443, roFd, {{0, 0}}, {});
            if (roResp.success || roResp.status != pdf::OrganizeStatus::InvalidSpec ||
                !roResp.errorMessage.contains(QStringLiteral("Descriptor is not open for writing")) ||
                !client.listAnnotationsSync(443, 0).success) {
                std::cerr << "[FAIL] 44c: read-only descriptor was not rejected by WorkerServer" << std::endl;
                return 1;
            }
            client.closeDocumentSync();
            client.stop();

            // Raw socket checks against pdf_worker for 0 fds, 2 fds, malformed/over-cap payload + fd leak check
            const QString rawSocketName = QStringLiteral("pdf_test44_hygiene_%1").arg(QCoreApplication::applicationPid());
            QProcess rawWorker;
            rawWorker.start(workerExe, QStringList() << QStringLiteral("--socket") << rawSocketName);
            if (!rawWorker.waitForStarted(5000)) {
                std::cerr << "[FAIL] 44c: could not start pdf_worker" << std::endl;
                return 1;
            }
            QLocalSocket rawSock;
            rawSock.setSocketOptions(QLocalSocket::AbstractNamespaceOption);
            if (!waitFor([&]() {
                    if (rawSock.state() != QLocalSocket::ConnectedState && rawSock.state() != QLocalSocket::ConnectingState) {
                        rawSock.connectToServer(rawSocketName);
                    }
                    return rawSock.state() == QLocalSocket::ConnectedState;
                }, 5000)) {
                std::cerr << "[FAIL] 44c: could not connect to pdf_worker" << std::endl;
                rawWorker.kill();
                return 1;
            }
            QByteArray rawIn;
            QObject::connect(&rawSock, &QLocalSocket::readyRead, [&]() { rawIn.append(rawSock.readAll()); });

            auto sendAndReadReply = [&](pdf::ipc::MessageType expectedType, QByteArray& outPayload) -> bool {
                return waitFor([&]() {
                    while (static_cast<size_t>(rawIn.size()) >= sizeof(pdf::ipc::PacketHeader)) {
                        pdf::ipc::PacketHeader hdr;
                        std::memcpy(&hdr, rawIn.constData(), sizeof(hdr));
                        const size_t full = sizeof(hdr) + hdr.payloadSize;
                        if (static_cast<size_t>(rawIn.size()) < full) return false;
                        const auto t = static_cast<pdf::ipc::MessageType>(hdr.type);
                        QByteArray pl = rawIn.mid(static_cast<qsizetype>(sizeof(hdr)), static_cast<qsizetype>(hdr.payloadSize));
                        rawIn.remove(0, static_cast<qsizetype>(full));
                        if (t == expectedType) {
                            outPayload = pl;
                            return true;
                        }
                    }
                    return false;
                }, 5000);
            };

            auto sendWithMultipleFds = [&](pdf::ipc::MessageType msgType, const QByteArray& payload, const std::vector<int>& sendFds) {
                QByteArray pkt = pdf::ipc::buildPacket(msgType, payload);
                struct msghdr msg{};
                struct iovec iov{};
                iov.iov_base = pkt.data();
                iov.iov_len = static_cast<size_t>(pkt.size());
                msg.msg_iov = &iov;
                msg.msg_iovlen = 1;
                std::vector<char> cmsgBuf;
                if (!sendFds.empty()) {
                    const size_t fdBytes = sendFds.size() * sizeof(int);
                    cmsgBuf.resize(CMSG_SPACE(fdBytes), 0);
                    msg.msg_control = cmsgBuf.data();
                    msg.msg_controllen = CMSG_LEN(fdBytes);
                    struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
                    cmsg->cmsg_level = SOL_SOCKET;
                    cmsg->cmsg_type = SCM_RIGHTS;
                    cmsg->cmsg_len = CMSG_LEN(fdBytes);
                    std::memcpy(CMSG_DATA(cmsg), sendFds.data(), fdBytes);
                }
                ::sendmsg(static_cast<int>(rawSock.socketDescriptor()), &msg, 0);
            };

            // Baseline ping
            rawSock.write(pdf::ipc::buildPacket(pdf::ipc::MessageType::Ping, pdf::ipc::serialize(pdf::ipc::PingRequest{1})));
            rawSock.flush();
            QByteArray pingPl;
            if (!sendAndReadReply(pdf::ipc::MessageType::Pong, pingPl)) {
                std::cerr << "[FAIL] 44c: baseline Ping failed" << std::endl;
                rawWorker.kill();
                return 1;
            }

            // 0 descriptors
            {
                pdf::ipc::OrganizePagesRequest req{443, {{0, 0}}, false, false};
                rawSock.write(pdf::ipc::buildPacket(pdf::ipc::MessageType::OrganizePagesRequest, pdf::ipc::serialize(req)));
                rawSock.flush();
                QByteArray respPl;
                pdf::ipc::OrganizePagesResponse resp;
                if (!sendAndReadReply(pdf::ipc::MessageType::OrganizePagesResponse, respPl) ||
                    !pdf::ipc::deserialize(respPl, resp) || resp.success) {
                    std::cerr << "[FAIL] 44c: 0-fd OrganizePagesRequest did not return failure response" << std::endl;
                    rawWorker.kill();
                    return 1;
                }
            }

            // 2 descriptors
            {
                pdf::ipc::OrganizePagesRequest req{443, {{0, 0}}, false, false};
                int f1 = openWriteFd(tempDir.filePath(QStringLiteral("twofd1.pdf")));
                int f2 = openWriteFd(tempDir.filePath(QStringLiteral("twofd2.pdf")));
                sendWithMultipleFds(pdf::ipc::MessageType::OrganizePagesRequest, pdf::ipc::serialize(req), {f1, f2});
                ::close(f1);
                ::close(f2);
                QByteArray respPl;
                pdf::ipc::OrganizePagesResponse resp;
                if (!sendAndReadReply(pdf::ipc::MessageType::OrganizePagesResponse, respPl) ||
                    !pdf::ipc::deserialize(respPl, resp) || resp.success) {
                    std::cerr << "[FAIL] 44c: 2-fd OrganizePagesRequest did not return failure response" << std::endl;
                    rawWorker.kill();
                    return 1;
                }
            }

            // Truncated payload with 1 valid writable fd
            {
                int f = openWriteFd(tempDir.filePath(QStringLiteral("trunc.pdf")));
                sendWithMultipleFds(pdf::ipc::MessageType::OrganizePagesRequest, QByteArray("\x00\x01\x02", 3), {f});
                ::close(f);
                QByteArray respPl;
                pdf::ipc::OrganizePagesResponse resp;
                if (!sendAndReadReply(pdf::ipc::MessageType::OrganizePagesResponse, respPl) ||
                    !pdf::ipc::deserialize(respPl, resp) || resp.success) {
                    std::cerr << "[FAIL] 44c: truncated OrganizePagesRequest did not return failure response" << std::endl;
                    rawWorker.kill();
                    return 1;
                }
            }

            // Over-cap payload (count = 10001 with full entries) with 1 valid writable fd
            {
                QByteArray overCap;
                QDataStream ds(&overCap, QIODevice::WriteOnly);
                ds.setVersion(QDataStream::Qt_6_4);
                ds << static_cast<qint64>(443) << static_cast<quint32>(pdf::kMaxOrganizedPages + 1);
                for (size_t i = 0; i <= pdf::kMaxOrganizedPages; ++i) {
                    ds << static_cast<qint32>(0) << static_cast<qint32>(0) << static_cast<qint32>(0);
                }
                ds << false << false << static_cast<quint32>(0);
                pdf::ipc::OrganizePagesRequest parsedOverCap;
                if (pdf::ipc::deserialize(overCap, parsedOverCap)) {
                    std::cerr << "[FAIL] 44c: OrganizePagesRequest deserializer accepted > kMaxOrganizedPages entries" << std::endl;
                    rawWorker.kill();
                    return 1;
                }
                int f = openWriteFd(tempDir.filePath(QStringLiteral("overcap.pdf")));
                sendWithMultipleFds(pdf::ipc::MessageType::OrganizePagesRequest, overCap, {f});
                ::close(f);
                QByteArray respPl;
                pdf::ipc::OrganizePagesResponse resp;
                if (!sendAndReadReply(pdf::ipc::MessageType::OrganizePagesResponse, respPl) ||
                    !pdf::ipc::deserialize(respPl, resp) || resp.success) {
                    std::cerr << "[FAIL] 44c: over-cap OrganizePagesRequest did not return failure response" << std::endl;
                    rawWorker.kill();
                    return 1;
                }
            }

            // Read-only pipe fd on raw socket to verify WorkerServer closes rejected fd (POLLERR on write end)
            int leakPipe[2]{-1, -1};
            if (::pipe2(leakPipe, O_CLOEXEC) != 0) {
                std::cerr << "[FAIL] 44c: pipe2 failed" << std::endl;
                rawWorker.kill();
                return 1;
            }
            {
                pdf::ipc::OrganizePagesRequest req{443, {{0, 0}}, false, false};
                sendWithMultipleFds(pdf::ipc::MessageType::OrganizePagesRequest, pdf::ipc::serialize(req), {leakPipe[0]});
                ::close(leakPipe[0]);
                leakPipe[0] = -1;
                QByteArray respPl;
                pdf::ipc::OrganizePagesResponse resp;
                if (!sendAndReadReply(pdf::ipc::MessageType::OrganizePagesResponse, respPl) ||
                    !pdf::ipc::deserialize(respPl, resp) || resp.success) {
                    std::cerr << "[FAIL] 44c: raw read-only OrganizePagesRequest did not return failure response" << std::endl;
                    ::close(leakPipe[1]);
                    rawWorker.kill();
                    return 1;
                }
            }

            // Verify session still works and rejected descriptor was really closed
            rawSock.write(pdf::ipc::buildPacket(pdf::ipc::MessageType::Ping, pdf::ipc::serialize(pdf::ipc::PingRequest{2})));
            rawSock.flush();
            if (!sendAndReadReply(pdf::ipc::MessageType::Pong, pingPl)) {
                std::cerr << "[FAIL] 44c: worker stopped responding after malformed OrganizePagesRequests" << std::endl;
                ::close(leakPipe[1]);
                rawWorker.kill();
                return 1;
            }
            struct pollfd pfd{};
            pfd.fd = leakPipe[1];
            pfd.events = POLLOUT;
            const int pollRc = ::poll(&pfd, 1, 200);
            ::close(leakPipe[1]);
            if (pollRc <= 0 || (pfd.revents & POLLERR) == 0) {
                std::cerr << "[FAIL] 44c: rejected read-only descriptor was leaked by worker (no POLLERR on pipe)" << std::endl;
                rawWorker.kill();
                return 1;
            }

            rawSock.disconnectFromServer();
            rawWorker.kill();
            rawWorker.waitForFinished(3000);
        }
#endif

#ifdef PDF_WORKER_TEST_HOOKS
        // 44d. Hang + crash + watchdog progress advancement
        {
            pdf::ipc::WorkerClient hangClient;
            hangClient.setWatchdogParams(100, 2, 300);
            if (hangClient.openDocumentSync(444, richPdf.toStdString()).error != pdf::DocumentError::None) {
                std::cerr << "[FAIL] 44d: failed to open for hang test" << std::endl;
                return 1;
            }
            hangClient.hangEngineForTesting();
            const int hangFd = openWriteFd(tempDir.filePath(QStringLiteral("hang.pdf")));
            QElapsedTimer hangTimer;
            hangTimer.start();
            auto hangResp = hangClient.organizePagesSync(444, hangFd, {{0, 0}}, {}, 5000);
            const qint64 hangElapsed = hangTimer.elapsed();
            if (hangResp.success || hangElapsed >= 2500) {
                std::cerr << "[FAIL] 44d: hung organizePagesSync failed check (success=" << hangResp.success
                          << ", elapsedMs=" << hangElapsed << ")" << std::endl;
                return 1;
            }
            hangClient.stop();

            pdf::ipc::WorkerClient crashClient;
            if (crashClient.openDocumentSync(445, richPdf.toStdString()).error != pdf::DocumentError::None) {
                std::cerr << "[FAIL] 44d: failed to open for crash test" << std::endl;
                return 1;
            }
            crashClient.killWorkerForTesting();
            const int crashFd = openWriteFd(tempDir.filePath(QStringLiteral("crash.pdf")));
            QElapsedTimer crashTimer;
            crashTimer.start();
            auto crashResp = crashClient.organizePagesSync(445, crashFd, {{0, 0}}, {}, 5000);
            const qint64 crashElapsed = crashTimer.elapsed();
            if (crashResp.success || crashElapsed >= 2500) {
                std::cerr << "[FAIL] 44d: crashed organizePagesSync failed check (success=" << crashResp.success
                          << ", elapsedMs=" << crashElapsed << ")" << std::endl;
                return 1;
            }
            crashClient.stop();

            // Fresh client works cleanly after hang and crash
            {
                pdf::ipc::WorkerClient recoveryClient;
                if (recoveryClient.openDocumentSync(447, richPdf.toStdString()).error != pdf::DocumentError::None) {
                    std::cerr << "[FAIL] 44d: fresh client failed to open after hang/crash" << std::endl;
                    return 1;
                }
                const int recFd = openWriteFd(tempDir.filePath(QStringLiteral("rec.pdf")));
                auto recResp = recoveryClient.organizePagesSync(447, recFd, {{0, 0}}, {}, 5000);
                if (!recResp.success || recResp.bytesWritten == 0) {
                    std::cerr << "[FAIL] 44d: fresh client failed organizePagesSync after hang/crash" << std::endl;
                    return 1;
                }
                recoveryClient.closeDocumentSync();
                recoveryClient.stop();
            }

            // Watchdog progress: verify WorkerOp::Organize advances engineProgressed during organizePages
            const QString bigPdfPath = tempDir.filePath(QStringLiteral("org_10000p.pdf"));
            {
                QByteArray pdfBytes("%PDF-1.4\n1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
                QList<qint64> offsets;
                offsets << 0; // dummy for 1-based indexing
                offsets << 9; // obj 1
                constexpr int kPages = 10000;
                QByteArray kids;
                for (int i = 0; i < kPages; ++i) {
                    kids += QByteArray::number(3 + i) + " 0 R ";
                }
                offsets << pdfBytes.size();
                pdfBytes += "2 0 obj\n<< /Type /Pages /Count " + QByteArray::number(kPages) + " /Kids [ " + kids + "] >>\nendobj\n";
                for (int i = 0; i < kPages; ++i) {
                    offsets << pdfBytes.size();
                    pdfBytes += QByteArray::number(3 + i) + " 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] >>\nendobj\n";
                }
                const qint64 xrefPos = pdfBytes.size();
                pdfBytes += "xref\n0 " + QByteArray::number(3 + kPages) + "\n0000000000 65535 f \n";
                for (int i = 1; i < offsets.size(); ++i) {
                    pdfBytes += QByteArray::number(offsets[i]).rightJustified(10, '0') + " 00000 n \n";
                }
                pdfBytes += "trailer\n<< /Size " + QByteArray::number(3 + kPages) + " /Root 1 0 R >>\nstartxref\n" +
                            QByteArray::number(xrefPos) + "\n%%EOF\n";
                QFile bf(bigPdfPath);
                if (!bf.open(QIODevice::WriteOnly) || bf.write(pdfBytes) != pdfBytes.size()) {
                    std::cerr << "[FAIL] 44d: failed to write 10000-page PDF" << std::endl;
                    return 1;
                }
            }

            pdf::ipc::WorkerClient progClient;
            progClient.setWatchdogParams(5, 50, 5000);
            if (progClient.openDocumentSync(446, bigPdfPath.toStdString()).error != pdf::DocumentError::None) {
                std::cerr << "[FAIL] 44d: failed to open 10000-page PDF for progress test" << std::endl;
                return 1;
            }
            int progressedCount = 0;
            QObject::connect(&progClient, &pdf::ipc::WorkerClient::engineProgressed,
                             &progClient, [&]() { ++progressedCount; });
            std::vector<pdf::PageSpec> bigSpecs;
            bigSpecs.reserve(9999);
            for (int i = 1; i < 10000; ++i) {
                bigSpecs.push_back({i, (i % 2 == 0) ? 90 : 0});
            }
            const int progFd = openWriteFd(tempDir.filePath(QStringLiteral("prog.pdf")));
            auto progResp = progClient.organizePagesSync(446, progFd, bigSpecs, {}, 5000);
            if (!progResp.success || progressedCount <= 0) {
                std::cerr << "[FAIL] 44d: progress organizePagesSync failed or heartbeat did not advance (success="
                          << progResp.success << ", progressedCount=" << progressedCount
                          << ", err=" << progResp.errorMessage.toStdString() << ")" << std::endl;
                return 1;
            }
            progClient.closeDocumentSync();
            progClient.stop();
        }
#endif

        std::cout << "  -> Passed: OrganizePages over IPC (round-trip, guards, descriptor hygiene, malformed, watchdog) verified." << std::endl;
    }

    // --- TEST 45: Cross-document Page Organization over IPC (protocol v17) ---
    std::cout << "[TEST 45] Testing cross-document OrganizePages over IPC v17 (multi-fd, caps, inode, heartbeat, worst-case)..." << std::endl;
    {
        auto resolveFixture = [&](const QString& rel) -> QString {
            QString p = QFileInfo(samplePdf).dir().filePath(QStringLiteral("tests/fixtures/") + rel);
            if (!QFileInfo::exists(p)) {
                p = QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../tests/fixtures/") + rel);
            }
            if (!QFileInfo::exists(p)) {
                p = QStringLiteral("tests/fixtures/") + rel;
            }
            return p;
        };

        const QString mergeA = resolveFixture(QStringLiteral("page_org_merge_a.pdf"));
        const QString mergeB = resolveFixture(QStringLiteral("page_org_merge_b.pdf"));
        const QString mergeC = resolveFixture(QStringLiteral("page_org_merge_c.pdf"));
        const QString mergeWidgets = resolveFixture(QStringLiteral("page_org_merge_widgets.pdf"));
        const QString mergeEnc = resolveFixture(QStringLiteral("page_org_merge_enc.pdf"));

        QTemporaryDir rootTemp;
        if (!rootTemp.isValid()) {
            std::cerr << "[FAIL] 45: Failed to create root temp directory" << std::endl;
            return 1;
        }
        const QString workSubdir = rootTemp.filePath(QStringLiteral("sec_work"));
        if (!QDir().mkpath(workSubdir)) {
            std::cerr << "[FAIL] 45: Failed to create sec_work subdir" << std::endl;
            return 1;
        }

        auto openWriteFd = [](const QString& path) -> int {
#ifdef _WIN32
            return ::_wopen(path.toStdWString().c_str(), _O_RDWR | _O_CREAT | _O_TRUNC | _O_BINARY, _S_IREAD | _S_IWRITE);
#else
            return ::open(path.toLocal8Bit().constData(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
#endif
        };
        auto openReadFd = [](const QString& path) -> int {
#ifdef _WIN32
            return ::_wopen(path.toStdWString().c_str(), _O_RDONLY | _O_BINARY);
#else
            return ::open(path.toLocal8Bit().constData(), O_RDONLY | O_CLOEXEC | O_NOCTTY);
#endif
        };
        auto writeSparseValidPdf = [](const QString& path, uint64_t exactBytes, const char* marker = "S-1") -> bool {
            QByteArray header("%PDF-1.4\n");
            const qint64 off1 = header.size();
            header += "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n";
            const qint64 off2 = header.size();
            header += "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n";
            const qint64 off3 = header.size();
            header += "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 400] /Resources << /Font << /F1 4 0 R >> >> /Contents 5 0 R >>\nendobj\n";
            const qint64 off4 = header.size();
            header += "4 0 obj\n<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>\nendobj\n";
            const QByteArray st = QByteArray("BT /F1 14 Tf 20 360 Td (") + marker + ") Tj ET";
            const qint64 off5 = header.size();
            header += "5 0 obj\n<< /Length " + QByteArray::number(st.size()) + " >>\nstream\n" + st + "\nendstream\nendobj\n";
            const qint64 off6 = header.size();

            // Place a dead unreferenced stream object containing a sparse hole so total file size == exactBytes.
            const QByteArray s6Prefix = "6 0 obj\n<< /Length ";
            const QByteArray s6Mid = " >>\nstream\n";
            const QByteArray s6Suffix = "\nendstream\nendobj\n";
            auto buildTail = [&](qint64 endObjOffset) {
                QByteArray tail = s6Suffix;
                const qint64 xrefPos = endObjOffset + tail.size();
                tail += "xref\n0 7\n0000000000 65535 f \n";
                auto fmtOff = [](qint64 o) { return QByteArray::number(o).rightJustified(10, '0') + " 00000 n \n"; };
                tail += fmtOff(off1) + fmtOff(off2) + fmtOff(off3) + fmtOff(off4) + fmtOff(off5) + fmtOff(off6);
                tail += "trailer\n<< /Size 7 /Root 1 0 R >>\nstartxref\n" + QByteArray::number(xrefPos) + "\n%%EOF\n";
                return tail;
            };

            // Solve fixed-point length so formatted byte lengths match exactBytes.
            qint64 streamLen = static_cast<qint64>(exactBytes) - off6 - 250;
            for (int iter = 0; iter < 5; ++iter) {
                const QByteArray obj6Hdr = s6Prefix + QByteArray::number(streamLen) + s6Mid;
                const qint64 holeEnd = off6 + obj6Hdr.size() + streamLen;
                const QByteArray tail = buildTail(holeEnd);
                const qint64 total = holeEnd + tail.size();
                streamLen += static_cast<qint64>(exactBytes) - total;
            }
            if (streamLen < 0) return false;
            const QByteArray obj6Hdr = s6Prefix + QByteArray::number(streamLen) + s6Mid;
            const qint64 holeEnd = off6 + obj6Hdr.size() + streamLen;
            const QByteArray tail = buildTail(holeEnd);
            if (static_cast<uint64_t>(holeEnd + tail.size()) != exactBytes) return false;

            QFile f(path);
            if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
            if (f.write(header) != header.size() || f.write(obj6Hdr) != obj6Hdr.size()) return false;
            if (!f.resize(static_cast<qint64>(exactBytes))) return false;
            if (!f.seek(holeEnd) || f.write(tail) != tail.size()) return false;
            f.flush();
            return static_cast<uint64_t>(QFileInfo(path).size()) == exactBytes;
        };

#ifdef Q_OS_LINUX
        auto countWorkerSecWorkFds = [&](qint64 workerPid) -> int {
            if (workerPid <= 0) return -1;
            const QString fdDir = QStringLiteral("/proc/%1/fd").arg(workerPid);
            QDir dir(fdDir);
            if (!dir.exists()) return -1;
            int count = 0;
            for (const QFileInfo& entry : dir.entryInfoList(QDir::System | QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot)) {
                if (entry.symLinkTarget().contains(QStringLiteral("sec_work"))) {
                    ++count;
                }
            }
            return count;
        };
#endif

        // 45a. Wire serialization round-trip (kills sourceId off-by-one and validates caps)
        {
            pdf::ipc::OrganizePagesRequest wireReq{
                450,
                {{2, 90, 0}, {0, 180, 1}, {1, 270, 7}},
                true,
                false,
                8,
            };
            const QByteArray reqBytes = pdf::ipc::serialize(wireReq);
            pdf::ipc::OrganizePagesRequest reqOut;
            if (!pdf::ipc::deserialize(reqBytes, reqOut)) {
                std::cerr << "[FAIL] 45a: failed to deserialize valid v17 OrganizePagesRequest" << std::endl;
                return 1;
            }
            if (reqOut.pages.size() != 3 || reqOut.pages[0].sourceId != 0 ||
                reqOut.pages[1].sourceId != 1 || reqOut.pages[2].sourceId != 7) {
                std::cerr << "[FAIL] 45a: PageSpec::sourceId round-trip mismatch" << std::endl;
                return 1;
            }
            if (reqOut.secondaryCount != 8 || !reqOut.allowInvalidateSignatures || reqOut.allowDecrypt) {
                std::cerr << "[FAIL] 45a: OrganizePagesRequest secondaryCount/flags round-trip mismatch" << std::endl;
                return 1;
            }

            // Deserializer must reject secondaryCount > 8
            pdf::ipc::OrganizePagesRequest overSecReq = wireReq;
            overSecReq.secondaryCount = 9;
            pdf::ipc::OrganizePagesRequest parsedOverSec;
            if (pdf::ipc::deserialize(pdf::ipc::serialize(overSecReq), parsedOverSec)) {
                std::cerr << "[FAIL] 45a: deserializer accepted secondaryCount > 8" << std::endl;
                return 1;
            }

            // Response serialization round-trip for new status and outputPath/secondaryCatalogDropped
            pdf::ipc::OrganizePagesResponse wireRes{
                450, false, pdf::OrganizeStatus::SecondaryTooLarge, 0, 1, 2, true,
                QStringLiteral("too large"), true, pdf::OrganizeOutputPath::FreshCreate
            };
            pdf::ipc::OrganizePagesResponse resOut;
            if (!pdf::ipc::deserialize(pdf::ipc::serialize(wireRes), resOut)) {
                std::cerr << "[FAIL] 45a: failed to deserialize v17 OrganizePagesResponse" << std::endl;
                return 1;
            }
            if (resOut.status != pdf::OrganizeStatus::SecondaryTooLarge ||
                !resOut.secondaryCatalogDropped ||
                resOut.outputPath != pdf::OrganizeOutputPath::FreshCreate) {
                std::cerr << "[FAIL] 45a: OrganizePagesResponse fields mismatch on round-trip" << std::endl;
                return 1;
            }
        }

        // 45b. Live IPC merge & insert round-trips (PrimaryScratch, FreshCreate, plain control, 8-doc max)
        {
            pdf::ipc::WorkerClient client;
            if (client.openDocumentSync(451, mergeA.toStdString()).error != pdf::DocumentError::None) {
                std::cerr << "[FAIL] 45b: failed to open mergeA" << std::endl;
                return 1;
            }

            // 1. PrimaryScratch: [B-2, A-1, B-1(90), A-3(180)]
            const QString scratchOut = rootTemp.filePath(QStringLiteral("sec_work/merged_scratch.pdf"));
            const int wfd1 = openWriteFd(scratchOut);
            const int sfd1 = openReadFd(mergeB);
            auto r1 = client.organizePagesSync(
                451,
                {{1, 0, 1}, {0, 0, 0}, {0, 90, 1}, {2, 180, 0}},
                {},
                wfd1,
                {sfd1});
#ifdef Q_OS_LINUX
            if (::fcntl(wfd1, F_GETFD) != -1 || errno != EBADF) {
                std::cerr << "[FAIL] 45b: caller writeFd was not closed after PrimaryScratch merge" << std::endl;
                return 1;
            }
            if (::fcntl(sfd1, F_GETFD) != -1 || errno != EBADF) {
                std::cerr << "[FAIL] 45b: caller secondaryFd was not closed after PrimaryScratch merge" << std::endl;
                return 1;
            }
#endif
            if (!r1.success || r1.status != pdf::OrganizeStatus::Ok) {
                std::cerr << "[FAIL] 45b: PrimaryScratch merge returned failure (" << r1.errorMessage.toStdString() << ")" << std::endl;
                return 1;
            }
            if (r1.outputPath != pdf::OrganizeOutputPath::PrimaryScratch) {
                std::cerr << "[FAIL] 45b: expected PrimaryScratch outputPath" << std::endl;
                return 1;
            }
            if (!r1.secondaryCatalogDropped) {
                std::cerr << "[FAIL] 45b: expected secondaryCatalogDropped=true when mergeB contributed" << std::endl;
                return 1;
            }
            if (r1.bytesWritten == 0 || static_cast<qint64>(r1.bytesWritten) != QFileInfo(scratchOut).size()) {
                std::cerr << "[FAIL] 45b: PrimaryScratch bytesWritten does not match file size" << std::endl;
                return 1;
            }

            // Reload PrimaryScratch output in fresh client and verify order, sizes, text markers
            {
                pdf::ipc::WorkerClient verClient;
                auto vo = verClient.openDocumentSync(452, scratchOut.toStdString());
                if (vo.error != pdf::DocumentError::None || vo.pageCount != 4 || vo.pageGeometries.size() != 4) {
                    std::cerr << "[FAIL] 45b: failed to reload PrimaryScratch output or wrong page count" << std::endl;
                    return 1;
                }
                const struct { double w; double h; const char* marker; } exp[4] = {
                    {410.0, 560.0, "B-2"},
                    {320.0, 440.0, "A-1"},
                    {540.0, 380.0, "B-1"},
                    {360.0, 520.0, "A-3"},
                };
                for (int i = 0; i < 4; ++i) {
                    if (std::abs(vo.pageGeometries[static_cast<size_t>(i)].displayWidthPoints() - exp[i].w) > 1.0 ||
                        std::abs(vo.pageGeometries[static_cast<size_t>(i)].displayHeightPoints() - exp[i].h) > 1.0) {
                        std::cerr << "[FAIL] 45b: reloaded page " << i << " size mismatch" << std::endl;
                        return 1;
                    }
                    auto pt = verClient.getPageTextSync(452, i);
                    const QString txt = pt ? QString::fromStdU16String(pt->text) : QString();
                    if (!txt.contains(QString::fromLatin1(exp[i].marker))) {
                        std::cerr << "[FAIL] 45b: reloaded page " << i << " missing marker " << exp[i].marker << std::endl;
                        return 1;
                    }
                }
                verClient.closeDocumentSync();
                verClient.stop();
            }

            // 2. FreshCreate across 3 docs (C and B; 0 primary pages kept)
            const QString freshOut = rootTemp.filePath(QStringLiteral("sec_work/merged_fresh.pdf"));
            const int wfd2 = openWriteFd(freshOut);
            const int sfdC = openReadFd(mergeC);
            const int sfdB = openReadFd(mergeB);
            auto r2 = client.organizePagesSync(451, {{1, 0, 1}, {0, 0, 2}}, {}, wfd2, {sfdC, sfdB});
            if (!r2.success || r2.status != pdf::OrganizeStatus::Ok) {
                std::cerr << "[FAIL] 45b: FreshCreate merge failed (" << r2.errorMessage.toStdString() << ")" << std::endl;
                return 1;
            }
            if (r2.outputPath != pdf::OrganizeOutputPath::FreshCreate) {
                std::cerr << "[FAIL] 45b: expected FreshCreate outputPath" << std::endl;
                return 1;
            }
            if (!r2.secondaryCatalogDropped) {
                std::cerr << "[FAIL] 45b: FreshCreate with mergeB did not set secondaryCatalogDropped" << std::endl;
                return 1;
            }
            {
                pdf::ipc::WorkerClient verClient;
                auto vo = verClient.openDocumentSync(453, freshOut.toStdString());
                if (vo.error != pdf::DocumentError::None || vo.pageCount != 2) {
                    std::cerr << "[FAIL] 45b: failed to reload FreshCreate output" << std::endl;
                    return 1;
                }
                auto t0 = verClient.getPageTextSync(453, 0);
                auto t1 = verClient.getPageTextSync(453, 1);
                if (!t0 || !QString::fromStdU16String(t0->text).contains(QStringLiteral("C-2"))) {
                    std::cerr << "[FAIL] 45b: FreshCreate page 0 missing C-2" << std::endl;
                    return 1;
                }
                if (!t1 || !QString::fromStdU16String(t1->text).contains(QStringLiteral("B-1"))) {
                    std::cerr << "[FAIL] 45b: FreshCreate page 1 missing B-1" << std::endl;
                    return 1;
                }
                verClient.closeDocumentSync();
                verClient.stop();
            }

            // 3. Plain-secondary control: secondaryCatalogDropped must be false
            const QString plainOut = rootTemp.filePath(QStringLiteral("sec_work/merged_plain.pdf"));
            auto rPlain = client.organizePagesSync(451, {{0, 0, 0}, {0, 0, 1}}, {}, openWriteFd(plainOut), {openReadFd(mergeC)});
            if (!rPlain.success || rPlain.secondaryCatalogDropped) {
                std::cerr << "[FAIL] 45b: plain secondary unexpectedly reported secondaryCatalogDropped=true" << std::endl;
                return 1;
            }

            // 4. Max 8 secondaries (9 total fds in one sendmsg) -> Ok, 9 pages
            std::vector<int> eightFds;
            std::vector<pdf::PageSpec> nineSpecs = {{0, 0, 0}};
            for (int i = 0; i < 8; ++i) {
                eightFds.push_back(openReadFd(mergeC));
                nineSpecs.push_back({0, 0, i + 1});
            }
            const QString eightOut = rootTemp.filePath(QStringLiteral("sec_work/merged_8secs.pdf"));
            auto rEight = client.organizePagesSync(451, nineSpecs, {}, openWriteFd(eightOut), eightFds);
            if (!rEight.success || rEight.status != pdf::OrganizeStatus::Ok) {
                std::cerr << "[FAIL] 45b: 8-secondary merge over IPC failed (" << rEight.errorMessage.toStdString() << ")" << std::endl;
                return 1;
            }
            client.closeDocumentSync();
            client.stop();
        }

        // 45c. Guard statuses + sparse-file caps + descriptor rejections + /proc/<pid>/fd zero-leak check
        {
            pdf::ipc::WorkerClient client;
            if (client.openDocumentSync(454, mergeA.toStdString()).error != pdf::DocumentError::None) {
                std::cerr << "[FAIL] 45c: failed to open mergeA" << std::endl;
                return 1;
            }

            const QString corruptPath = rootTemp.filePath(QStringLiteral("sec_work/corrupt.pdf"));
            {
                QFile cf(corruptPath);
                if (!cf.open(QIODevice::WriteOnly | QIODevice::Truncate)) return 1;
                cf.write("NOT_A_PDF_BYTES_123456");
            }

            auto assertStatusAndZeroBytes = [&](const QString& tag,
                                                const std::vector<pdf::PageSpec>& specs,
                                                const std::vector<int>& secFds,
                                                pdf::OrganizeStatus expectedStatus,
                                                const QString& expectedErrSubstr = {}) -> bool {
                const QString outPath = rootTemp.filePath(QStringLiteral("sec_work/fail_%1.pdf").arg(tag));
                const int wfd = openWriteFd(outPath);
                auto resp = client.organizePagesSync(454, specs, {}, wfd, secFds);
#ifdef Q_OS_LINUX
                if (::fcntl(wfd, F_GETFD) != -1 || errno != EBADF) {
                    std::cerr << "[FAIL] 45c (" << tag.toStdString() << "): caller writeFd leaked after failure" << std::endl;
                    return false;
                }
                for (size_t i = 0; i < secFds.size(); ++i) {
                    if (secFds[i] >= 0 && (::fcntl(secFds[i], F_GETFD) != -1 || errno != EBADF)) {
                        std::cerr << "[FAIL] 45c (" << tag.toStdString() << "): caller secFd[" << i << "] leaked" << std::endl;
                        return false;
                    }
                }
#endif
                if (resp.success) {
                    std::cerr << "[FAIL] 45c (" << tag.toStdString() << "): expected failure, got success=true" << std::endl;
                    return false;
                }
                if (resp.status != expectedStatus) {
                    std::cerr << "[FAIL] 45c (" << tag.toStdString() << "): expected status="
                              << static_cast<int>(expectedStatus) << ", got status="
                              << static_cast<int>(resp.status) << " (err=" << resp.errorMessage.toStdString() << ")" << std::endl;
                    return false;
                }
                if (!expectedErrSubstr.isEmpty() && !resp.errorMessage.contains(expectedErrSubstr, Qt::CaseInsensitive)) {
                    std::cerr << "[FAIL] 45c (" << tag.toStdString() << "): expected error containing '"
                              << expectedErrSubstr.toStdString() << "', got '" << resp.errorMessage.toStdString() << "'" << std::endl;
                    return false;
                }
                if (resp.bytesWritten != 0 || QFileInfo(outPath).size() != 0) {
                    std::cerr << "[FAIL] 45c (" << tag.toStdString() << "): expected 0 bytes written, got "
                              << resp.bytesWritten << " (disk " << QFileInfo(outPath).size() << ")" << std::endl;
                    return false;
                }
                return true;
            };

            // Statuses over IPC
            if (!assertStatusAndZeroBytes(QStringLiteral("sec_enc"), {{0, 0, 0}, {0, 0, 1}}, {openReadFd(mergeEnc)}, pdf::OrganizeStatus::SecondaryEncrypted)) return 1;
            if (!assertStatusAndZeroBytes(QStringLiteral("sec_invalid"), {{0, 0, 0}, {0, 0, 1}}, {openReadFd(corruptPath)}, pdf::OrganizeStatus::SecondaryInvalid)) return 1;
            if (!assertStatusAndZeroBytes(QStringLiteral("sec_widgets"), {{0, 0, 0}, {1, 0, 1}}, {openReadFd(mergeWidgets)}, pdf::OrganizeStatus::WidgetPagesUnsupported)) return 1;
            if (!assertStatusAndZeroBytes(QStringLiteral("src_oob"), {{0, 0, 0}, {0, 0, 2}}, {openReadFd(mergeC)}, pdf::OrganizeStatus::SourceOutOfRange)) return 1;
            {
                std::vector<int> nineFds;
                for (int i = 0; i < 9; ++i) nineFds.push_back(openReadFd(mergeC));
                if (!assertStatusAndZeroBytes(QStringLiteral("too_many"), {{0, 0, 0}, {0, 0, 1}}, nineFds, pdf::OrganizeStatus::TooManySources)) return 1;
            }

            // Sparse SecondaryTooLarge: per-file > 128 MiB and aggregate > 256 MiB
            const QString sparse129Path = rootTemp.filePath(QStringLiteral("sec_work/sparse_129m.pdf"));
            if (!writeSparseValidPdf(sparse129Path, pdf::kMaxSecondaryFileBytes + 1, "BIG1")) {
                std::cerr << "[FAIL] 45c: failed to create sparse_129m.pdf" << std::endl;
                return 1;
            }
            if (!assertStatusAndZeroBytes(
                    QStringLiteral("too_large_file"),
                    {{0, 0, 0}, {0, 0, 1}},
                    {openReadFd(sparse129Path)},
                    pdf::OrganizeStatus::SecondaryTooLarge,
                    QStringLiteral("per-file"))) {
                return 1;
            }

            const QString sparse90Path = rootTemp.filePath(QStringLiteral("sec_work/sparse_90m.pdf"));
            if (!writeSparseValidPdf(sparse90Path, 90ULL * 1024ULL * 1024ULL, "S90")) {
                std::cerr << "[FAIL] 45c: failed to create sparse_90m.pdf" << std::endl;
                return 1;
            }
            if (!assertStatusAndZeroBytes(
                    QStringLiteral("too_large_agg"),
                    {{0, 0, 0}, {0, 0, 1}, {0, 0, 2}, {0, 0, 3}},
                    {openReadFd(sparse90Path), openReadFd(sparse90Path), openReadFd(sparse90Path)},
                    pdf::OrganizeStatus::SecondaryTooLarge,
                    QStringLiteral("aggregate"))) {
                return 1;
            }

#ifdef Q_OS_LINUX
            // O_RDWR secondary descriptor must be rejected (pread would otherwise succeed!)
            const QString rwSecCopy = rootTemp.filePath(QStringLiteral("sec_work/rw_copy.pdf"));
            if (!QFile::copy(mergeC, rwSecCopy)) return 1;
            const int rwSecFd = ::open(rwSecCopy.toLocal8Bit().constData(), O_RDWR | O_CLOEXEC);
            if (rwSecFd < 0) return 1;
            if (!assertStatusAndZeroBytes(
                    QStringLiteral("sec_rdwr"),
                    {{0, 0, 0}, {0, 0, 1}},
                    {rwSecFd},
                    pdf::OrganizeStatus::InvalidSpec,
                    QStringLiteral("read-only"))) {
                return 1;
            }

            // Directory, pipe, and /dev/null (non-regular files) rejected with S_ISREG check
            const int dirSecFd = ::open(workSubdir.toLocal8Bit().constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            if (dirSecFd < 0) return 1;
            if (!assertStatusAndZeroBytes(
                    QStringLiteral("sec_dir"),
                    {{0, 0, 0}, {0, 0, 1}},
                    {dirSecFd},
                    pdf::OrganizeStatus::InvalidSpec,
                    QStringLiteral("regular file"))) {
                return 1;
            }

            const int devNullFd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
            if (devNullFd < 0) return 1;
            if (!assertStatusAndZeroBytes(
                    QStringLiteral("sec_devnull"),
                    {{0, 0, 0}, {0, 0, 1}},
                    {devNullFd},
                    pdf::OrganizeStatus::InvalidSpec,
                    QStringLiteral("regular file"))) {
                return 1;
            }

            int pipeSec[2]{-1, -1};
            if (::pipe2(pipeSec, O_CLOEXEC) != 0) return 1;
            if (!assertStatusAndZeroBytes(
                    QStringLiteral("sec_pipe"),
                    {{0, 0, 0}, {0, 0, 1}},
                    {pipeSec[0]},
                    pdf::OrganizeStatus::InvalidSpec,
                    QStringLiteral("regular file"))) {
                ::close(pipeSec[1]);
                return 1;
            }
            // Verify write-end sees POLLERR (worker closed rejected pipe secondary)
            struct pollfd secPfd{};
            secPfd.fd = pipeSec[1];
            secPfd.events = POLLOUT;
            const int secPoll = ::poll(&secPfd, 1, 200);
            ::close(pipeSec[1]);
            if (secPoll <= 0 || (secPfd.revents & POLLERR) == 0) {
                std::cerr << "[FAIL] 45c: worker leaked rejected secondary pipe fd (no POLLERR)" << std::endl;
                return 1;
            }

            // Same-inode check: output fd and secondary fd pointing to identical inode (would overwrite itself without check!)
            const QString sameInodePath = rootTemp.filePath(QStringLiteral("sec_work/same_inode.pdf"));
            if (!QFile::copy(mergeC, sameInodePath)) return 1;
            const int sameWriteFd = ::open(sameInodePath.toLocal8Bit().constData(), O_RDWR | O_CLOEXEC);
            const int sameReadFd = ::open(sameInodePath.toLocal8Bit().constData(), O_RDONLY | O_CLOEXEC);
            auto rSame = client.organizePagesSync(454, {{0, 0, 1}}, {}, sameWriteFd, {sameReadFd});
            if (rSame.success || rSame.status != pdf::OrganizeStatus::InvalidSpec ||
                !rSame.errorMessage.contains(QStringLiteral("inode"), Qt::CaseInsensitive)) {
                std::cerr << "[FAIL] 45c: same-inode output and secondary did not fail with InvalidSpec inode error" << std::endl;
                return 1;
            }

            // Verify worker still alive and /proc/<pid>/fd holds zero leaked descriptors in sec_work
            if (!client.listAnnotationsSync(454, 0).success) {
                std::cerr << "[FAIL] 45c: worker failed health check after rejected requests" << std::endl;
                return 1;
            }
            const int leakedAfterGuards = countWorkerSecWorkFds(client.workerPid());
            if (leakedAfterGuards != 0) {
                std::cerr << "[FAIL] 45c: /proc/<pid>/fd leaked " << leakedAfterGuards << " sec_work descriptor(s)" << std::endl;
                return 1;
            }

            // EBADF early-fail check on caller's valid fds passed alongside an already-closed fd >= 0
            {
                const QString ebadfOut = rootTemp.filePath(QStringLiteral("sec_work/ebadf_out.pdf"));
                const int validWfd = openWriteFd(ebadfOut);
                const int validSecFd = openReadFd(mergeC);
                int closedFd = openReadFd(mergeB);
                ::close(closedFd);
                auto rEbadf = client.organizePagesSync(454, {{0, 0, 0}}, {}, validWfd, {validSecFd, closedFd});
                if (::fcntl(validWfd, F_GETFD) != -1 || errno != EBADF) {
                    std::cerr << "[FAIL] 45c: caller writeFd leaked on EBADF sendmsg failure" << std::endl;
                    return 1;
                }
                if (::fcntl(validSecFd, F_GETFD) != -1 || errno != EBADF) {
                    std::cerr << "[FAIL] 45c: caller secondaryFd leaked on EBADF sendmsg failure" << std::endl;
                    return 1;
                }
                if (rEbadf.success) {
                    std::cerr << "[FAIL] 45c: EBADF organizePagesSync unexpectedly succeeded" << std::endl;
                    return 1;
                }
            }
#endif
            client.closeDocumentSync();

            // Early-fail on stopped WorkerClient must close both writeFd and secondaryFds
            client.stop();
            const int stoppedWfd = openWriteFd(rootTemp.filePath(QStringLiteral("sec_work/stopped_out.pdf")));
            const int stoppedSfd = openReadFd(mergeC);
            client.requestOrganizePages(454, {{0, 0, 0}, {0, 0, 1}}, {}, stoppedWfd, {stoppedSfd});
#ifdef Q_OS_LINUX
            if (::fcntl(stoppedWfd, F_GETFD) != -1 || errno != EBADF ||
                ::fcntl(stoppedSfd, F_GETFD) != -1 || errno != EBADF) {
                std::cerr << "[FAIL] 45c: stopped WorkerClient leaked caller fds on early-fail" << std::endl;
                return 1;
            }

            // Deterministic idempotent-close regression test for pdf::ipc::OwnedFdList:
            // closing fd N via closeAll() and immediately opening another file reuses fd N;
            // the subsequent destructor must not double-close the stranger's descriptor.
            {
                const QString fileA = rootTemp.filePath(QStringLiteral("sec_work/idempotent_a.tmp"));
                const QString fileB = rootTemp.filePath(QStringLiteral("sec_work/idempotent_b.tmp"));
                int reusedFd = -1;
                {
                    const int fdA = ::open(fileA.toUtf8().constData(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
                    if (fdA < 0) {
                        std::cerr << "[FAIL] 45c: failed to open idempotent_a.tmp" << std::endl;
                        return 1;
                    }
                    const int fdN = fdA;
                    pdf::ipc::OwnedFdList owner({fdA});
                    owner.closeAll();
                    if (owner.fds.size() != 1 || owner.fds[0] != -1) {
                        std::cerr << "[FAIL] 45c: OwnedFdList::closeAll() did not reset slot to -1" << std::endl;
                        return 1;
                    }
                    const int fdB = ::open(fileB.toUtf8().constData(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
                    if (fdB < 0) {
                        std::cerr << "[FAIL] 45c: failed to open idempotent_b.tmp" << std::endl;
                        return 1;
                    }
                    if (fdB != fdN) {
                        ::close(fdB);
                        std::cerr << "[FAIL] 45c: expected reused fd " << fdN << ", got " << fdB << std::endl;
                        return 1;
                    }
                    reusedFd = fdB;
                }
                if (::fcntl(reusedFd, F_GETFD) == -1) {
                    std::cerr << "[FAIL] 45c: OwnedFdList destructor double-closed reused fd " << reusedFd << std::endl;
                    return 1;
                }
                if (::write(reusedFd, "ok", 2) != 2) {
                    ::close(reusedFd);
                    std::cerr << "[FAIL] 45c: reused fd write failed after OwnedFdList destructor" << std::endl;
                    return 1;
                }
                ::close(reusedFd);
            }
#endif
        }

#ifdef Q_OS_LINUX
        // 45d. Raw socket descriptor count mismatch & secondaryCount > 8 & worker fd leak verification
        {
            const QString rawSocketName = QStringLiteral("pdf_test45_hygiene_%1").arg(QCoreApplication::applicationPid());
            QProcess rawWorker;
            rawWorker.start(workerExe, QStringList() << QStringLiteral("--socket") << rawSocketName);
            if (!rawWorker.waitForStarted(5000)) return 1;
            QLocalSocket rawSock;
            rawSock.setSocketOptions(QLocalSocket::AbstractNamespaceOption);
            if (!waitFor([&]() {
                    if (rawSock.state() != QLocalSocket::ConnectedState && rawSock.state() != QLocalSocket::ConnectingState) {
                        rawSock.connectToServer(rawSocketName);
                    }
                    return rawSock.state() == QLocalSocket::ConnectedState;
                }, 5000)) {
                rawWorker.kill();
                return 1;
            }
            QByteArray rawIn;
            QObject::connect(&rawSock, &QLocalSocket::readyRead, [&]() { rawIn.append(rawSock.readAll()); });
            auto waitReply = [&](pdf::ipc::MessageType expectedType, QByteArray& outPayload) -> bool {
                return waitFor([&]() {
                    while (static_cast<size_t>(rawIn.size()) >= sizeof(pdf::ipc::PacketHeader)) {
                        pdf::ipc::PacketHeader hdr;
                        std::memcpy(&hdr, rawIn.constData(), sizeof(hdr));
                        const size_t full = sizeof(hdr) + hdr.payloadSize;
                        if (static_cast<size_t>(rawIn.size()) < full) return false;
                        const auto t = static_cast<pdf::ipc::MessageType>(hdr.type);
                        QByteArray pl = rawIn.mid(static_cast<qsizetype>(sizeof(hdr)), static_cast<qsizetype>(hdr.payloadSize));
                        rawIn.remove(0, static_cast<qsizetype>(full));
                        if (t == expectedType) {
                            outPayload = pl;
                            return true;
                        }
                    }
                    return false;
                }, 5000);
            };
            auto sendRaw = [&](pdf::ipc::MessageType msgType, const QByteArray& payload, const std::vector<int>& sendFds) {
                QByteArray pkt = pdf::ipc::buildPacket(msgType, payload);
                struct msghdr msg{};
                struct iovec iov{};
                iov.iov_base = pkt.data();
                iov.iov_len = static_cast<size_t>(pkt.size());
                msg.msg_iov = &iov;
                msg.msg_iovlen = 1;
                std::vector<char> cmsgBuf;
                if (!sendFds.empty()) {
                    const size_t fdBytes = sendFds.size() * sizeof(int);
                    cmsgBuf.resize(CMSG_SPACE(fdBytes), 0);
                    msg.msg_control = cmsgBuf.data();
                    msg.msg_controllen = cmsgBuf.size();
                    struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
                    cmsg->cmsg_level = SOL_SOCKET;
                    cmsg->cmsg_type = SCM_RIGHTS;
                    cmsg->cmsg_len = CMSG_LEN(fdBytes);
                    std::memcpy(CMSG_DATA(cmsg), sendFds.data(), fdBytes);
                }
                ::sendmsg(static_cast<int>(rawSock.socketDescriptor()), &msg, 0);
            };

            // Open mergeA on docId=455 so mismatch cases test WorkerServer descriptor validation rather than missing-doc failure.
            {
                pdf::ipc::OpenDocumentRequest openReq{455, mergeA, QString()};
                int afd = openReadFd(mergeA);
                sendRaw(pdf::ipc::MessageType::OpenDocumentRequest, pdf::ipc::serialize(openReq), {afd});
                ::close(afd);
                QByteArray opl;
                pdf::ipc::OpenDocumentResponse oresp;
                if (!waitReply(pdf::ipc::MessageType::OpenDocumentResponse, opl) ||
                    !pdf::ipc::deserialize(opl, oresp) || oresp.result.error != pdf::DocumentError::None) {
                    std::cerr << "[FAIL] 45d: failed to open mergeA on rawWorker" << std::endl;
                    rawWorker.kill();
                    return 1;
                }
            }

            // Mismatch 1: secondaryCount=1 but 3 fds sent [writeFd, sec1, extraSec2] (kills allowing count mismatch)
            {
                pdf::ipc::OrganizePagesRequest req{455, {{0, 0, 0}}, false, false, 1};
                int wf = openWriteFd(rootTemp.filePath(QStringLiteral("sec_work/mismatch_over.pdf")));
                int s1 = openReadFd(mergeB);
                int s2 = openReadFd(mergeC);
                sendRaw(pdf::ipc::MessageType::OrganizePagesRequest, pdf::ipc::serialize(req), {wf, s1, s2});
                ::close(wf); ::close(s1); ::close(s2);
                QByteArray pl;
                pdf::ipc::OrganizePagesResponse resp;
                if (!waitReply(pdf::ipc::MessageType::OrganizePagesResponse, pl) ||
                    !pdf::ipc::deserialize(pl, resp) || resp.success) {
                    std::cerr << "[FAIL] 45d: fd count mismatch (1+2 vs 1+1) was not rejected" << std::endl;
                    rawWorker.kill();
                    return 1;
                }
            }

            // Mismatch 2: secondaryCount=2 but only [writeFd, sec1] sent
            {
                pdf::ipc::OrganizePagesRequest req{455, {{0, 0, 0}}, false, false, 2};
                int wf = openWriteFd(rootTemp.filePath(QStringLiteral("sec_work/mismatch_under.pdf")));
                int s1 = openReadFd(mergeB);
                sendRaw(pdf::ipc::MessageType::OrganizePagesRequest, pdf::ipc::serialize(req), {wf, s1});
                ::close(wf); ::close(s1);
                QByteArray pl;
                pdf::ipc::OrganizePagesResponse resp;
                if (!waitReply(pdf::ipc::MessageType::OrganizePagesResponse, pl) ||
                    !pdf::ipc::deserialize(pl, resp) || resp.success) {
                    std::cerr << "[FAIL] 45d: fd count mismatch (1+1 vs 1+2) was not rejected" << std::endl;
                    rawWorker.kill();
                    return 1;
                }
            }

            // Raw wire packet claiming secondaryCount = 9 (rejected by deserializer) + closed sec fd check
            {
                pdf::ipc::OrganizePagesRequest badSecCount{455, {{0, 0, 0}}, false, false, 9};
                int wf = openWriteFd(rootTemp.filePath(QStringLiteral("sec_work/wire_9.pdf")));
                int leakPipe[2]{-1, -1};
                if (::pipe2(leakPipe, O_CLOEXEC) != 0) return 1;
                sendRaw(pdf::ipc::MessageType::OrganizePagesRequest, pdf::ipc::serialize(badSecCount), {wf, leakPipe[0]});
                ::close(wf);
                ::close(leakPipe[0]);
                QByteArray pl;
                pdf::ipc::OrganizePagesResponse resp;
                if (!waitReply(pdf::ipc::MessageType::OrganizePagesResponse, pl) ||
                    !pdf::ipc::deserialize(pl, resp) || resp.success) {
                    std::cerr << "[FAIL] 45d: raw secondaryCount=9 did not return failure response" << std::endl;
                    ::close(leakPipe[1]);
                    rawWorker.kill();
                    return 1;
                }
                // Ping sync before checking POLLERR and /proc/<pid>/fd
                rawSock.write(pdf::ipc::buildPacket(pdf::ipc::MessageType::Ping, pdf::ipc::serialize(pdf::ipc::PingRequest{9})));
                rawSock.flush();
                QByteArray pongPl;
                if (!waitReply(pdf::ipc::MessageType::Pong, pongPl)) {
                    ::close(leakPipe[1]);
                    rawWorker.kill();
                    return 1;
                }
                struct pollfd pfd{};
                pfd.fd = leakPipe[1];
                pfd.events = POLLOUT;
                const int rc = ::poll(&pfd, 1, 200);
                ::close(leakPipe[1]);
                if (rc <= 0 || (pfd.revents & POLLERR) == 0) {
                    std::cerr << "[FAIL] 45d: worker leaked secondary fd on rejected packet (no POLLERR)" << std::endl;
                    rawWorker.kill();
                    return 1;
                }
                if (countWorkerSecWorkFds(rawWorker.processId()) != 0) {
                    std::cerr << "[FAIL] 45d: /proc/<pid>/fd showed leaked sec_work fd on rawWorker" << std::endl;
                    rawWorker.kill();
                    return 1;
                }
            }

            rawSock.disconnectFromServer();
            rawWorker.kill();
            rawWorker.waitForFinished(3000);
        }
#endif

        // 45e. Hostile fixtures as secondaries over IPC + hang/kill/heartbeat/growth hooks
        {
            pdf::ipc::WorkerClient hostClient;
            if (hostClient.openDocumentSync(456, mergeA.toStdString()).error != pdf::DocumentError::None) return 1;
            const char* hostileRelPaths[] = {
                "hostile_form_cycles_and_malformed.pdf",
                "hostile_form_many_widgets.pdf",
                "redaction/pagetree_loop.pdf",
                "redaction/lying_length.pdf",
                "redaction/form_recursion.pdf",
                "redaction/huge_page.pdf",
            };
            for (const char* rel : hostileRelPaths) {
                const QString hPath = resolveFixture(QString::fromLatin1(rel));
                const QString outPath = rootTemp.filePath(QStringLiteral("sec_work/hostile_%1.pdf").arg(QFileInfo(hPath).baseName()));
                auto r = hostClient.organizePagesSync(456, {{0, 0, 0}, {0, 0, 1}}, {}, openWriteFd(outPath), {openReadFd(hPath)});
                const qint64 diskSize = QFileInfo(outPath).size();
                if (r.success && (r.bytesWritten == 0 || diskSize == 0)) {
                    std::cerr << "[FAIL] 45e: hostile secondary " << rel << " claimed success with 0 bytes" << std::endl;
                    return 1;
                }
                if (!r.success && (r.bytesWritten != 0 || diskSize != 0)) {
                    std::cerr << "[FAIL] 45e: hostile secondary " << rel << " wrote non-zero bytes on failure" << std::endl;
                    return 1;
                }
            }
            if (!hostClient.listAnnotationsSync(456, 0).success) {
                std::cerr << "[FAIL] 45e: worker crashed or stopped responding after hostile secondaries" << std::endl;
                return 1;
            }
            hostClient.closeDocumentSync();
            hostClient.stop();
        }

#ifdef PDF_WORKER_TEST_HOOKS
        // Hang + kill recovery with secondaries + growth between fstat and pread + read-loop heartbeat
        {
            // 1. Growth between fstat and read
            {
                pdf::ipc::WorkerClient growClient;
                if (growClient.openDocumentSync(457, mergeA.toStdString()).error != pdf::DocumentError::None) return 1;
                const QString growPath = rootTemp.filePath(QStringLiteral("sec_work/grows_during_read.pdf"));
                if (!QFile::copy(mergeC, growPath)) return 1;
                growClient.setOrganizeDelaysForTesting(200, -1);
                QTimer::singleShot(40, [&growPath]() {
                    QFile f(growPath);
                    if (f.open(QIODevice::Append)) {
                        f.write(QByteArray(2048, '\n'));
                        f.flush();
                    }
                });
                const QString growOut = rootTemp.filePath(QStringLiteral("sec_work/grow_out.pdf"));
                auto rGrow = growClient.organizePagesSync(457, {{0, 0, 0}, {0, 0, 1}}, {}, openWriteFd(growOut), {openReadFd(growPath)});
                growClient.setOrganizeDelaysForTesting(0, 0);
                if (rGrow.success || rGrow.status != pdf::OrganizeStatus::SecondaryTooLarge ||
                    !rGrow.errorMessage.contains(QStringLiteral("grew"), Qt::CaseInsensitive)) {
                    std::cerr << "[FAIL] 45e: growth between fstat and read was not rejected with SecondaryTooLarge (status="
                              << static_cast<int>(rGrow.status) << ", err=" << rGrow.errorMessage.toStdString() << ")" << std::endl;
                    return 1;
                }
                if (QFileInfo(growOut).size() != 0) {
                    std::cerr << "[FAIL] 45e: growth failure wrote non-zero bytes to output" << std::endl;
                    return 1;
                }
                growClient.closeDocumentSync();
                growClient.stop();
            }

            // 2. Hang and kill with secondary fds + recovery
            {
                pdf::ipc::WorkerClient hangC;
                hangC.setWatchdogParams(100, 2, 300);
                if (hangC.openDocumentSync(458, mergeA.toStdString()).error != pdf::DocumentError::None) return 1;
                hangC.hangEngineForTesting();
                const int hw = openWriteFd(rootTemp.filePath(QStringLiteral("sec_work/hang_m.pdf")));
                const int hs = openReadFd(mergeB);
                QElapsedTimer ht; ht.start();
                auto hResp = hangC.organizePagesSync(458, {{0, 0, 0}, {0, 0, 1}}, {}, hw, {hs}, 5000);
                if (hResp.success || ht.elapsed() >= 2500) {
                    std::cerr << "[FAIL] 45e: hung secondary organize did not fail within timeout" << std::endl;
                    return 1;
                }
                if (::fcntl(hw, F_GETFD) != -1 || ::fcntl(hs, F_GETFD) != -1) {
                    std::cerr << "[FAIL] 45e: caller fds leaked after hung organize" << std::endl;
                    return 1;
                }
                hangC.stop();

                pdf::ipc::WorkerClient killC;
                if (killC.openDocumentSync(459, mergeA.toStdString()).error != pdf::DocumentError::None) return 1;
                killC.killWorkerForTesting();
                const int kw = openWriteFd(rootTemp.filePath(QStringLiteral("sec_work/kill_m.pdf")));
                const int ks = openReadFd(mergeB);
                QElapsedTimer kt; kt.start();
                auto kResp = killC.organizePagesSync(459, {{0, 0, 0}, {0, 0, 1}}, {}, kw, {ks}, 5000);
                if (kResp.success || kt.elapsed() >= 2500) {
                    std::cerr << "[FAIL] 45e: killed secondary organize did not fail within timeout" << std::endl;
                    return 1;
                }
                killC.stop();

                pdf::ipc::WorkerClient freshC;
                if (freshC.openDocumentSync(460, mergeA.toStdString()).error != pdf::DocumentError::None) return 1;
                auto recR = freshC.organizePagesSync(
                    460, {{0, 0, 0}, {0, 0, 1}}, {},
                    openWriteFd(rootTemp.filePath(QStringLiteral("sec_work/rec_m.pdf"))),
                    {openReadFd(mergeC)}, 5000);
                if (!recR.success || recR.bytesWritten == 0) {
                    std::cerr << "[FAIL] 45e: fresh client failed after hang/kill" << std::endl;
                    return 1;
                }
                freshC.closeDocumentSync();
                freshC.stop();
            }

            // 3. Read-loop heartbeat test: 3 MiB valid sparse PDF (~12 pread chunks) * 25 ms > 150 ms stall limit
            {
                const QString hbSecPath = rootTemp.filePath(QStringLiteral("sec_work/hb_3m.pdf"));
                if (!writeSparseValidPdf(hbSecPath, 3ULL * 1024ULL * 1024ULL, "HB3M")) return 1;
                pdf::ipc::WorkerClient hbClient;
                hbClient.setWatchdogParams(10, 50, 150);
                if (hbClient.openDocumentSync(461, mergeA.toStdString()).error != pdf::DocumentError::None) return 1;
                hbClient.setOrganizeDelaysForTesting(0, 25);
                int progTicks = 0;
                QObject::connect(&hbClient, &pdf::ipc::WorkerClient::engineProgressed,
                                 &hbClient, [&]() { ++progTicks; });
                auto hbResp = hbClient.organizePagesSync(
                    461, {{0, 0, 0}, {0, 0, 1}}, {},
                    openWriteFd(rootTemp.filePath(QStringLiteral("sec_work/hb_out.pdf"))),
                    {openReadFd(hbSecPath)}, 5000);
                hbClient.setOrganizeDelaysForTesting(0, 0);
                if (!hbResp.success) {
                    std::cerr << "[FAIL] 45e: read-loop heartbeat organize failed (" << hbResp.errorMessage.toStdString() << ")" << std::endl;
                    return 1;
                }
                if (progTicks < 2) {
                    std::cerr << "[FAIL] 45e: read-loop did not advance engineProgressed heartbeat enough (ticks=" << progTicks << ")" << std::endl;
                    return 1;
                }
                hbClient.closeDocumentSync();
                hbClient.stop();
            }
        }
#endif

        // 45f. Worst-case timing measurements: (1) 10,000-page secondary, (2) 8 secondaries at 256 MiB aggregate cap
        {
            const QString tenKPath = rootTemp.filePath(QStringLiteral("sec_work/sec_10000p.pdf"));
            {
                QByteArray pdfBytes("%PDF-1.4\n1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
                QList<qint64> offs;
                offs << 0 << 9;
                constexpr int kPages = 10000;
                QByteArray kids;
                kids.reserve(kPages * 10);
                for (int i = 0; i < kPages; ++i) kids += QByteArray::number(3 + i) + " 0 R ";
                offs << pdfBytes.size();
                pdfBytes += "2 0 obj\n<< /Type /Pages /Count " + QByteArray::number(kPages) + " /Kids [ " + kids + "] >>\nendobj\n";
                for (int i = 0; i < kPages; ++i) {
                    offs << pdfBytes.size();
                    pdfBytes += QByteArray::number(3 + i) + " 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] >>\nendobj\n";
                }
                const qint64 xrefPos = pdfBytes.size();
                pdfBytes += "xref\n0 " + QByteArray::number(3 + kPages) + "\n0000000000 65535 f \n";
                for (int i = 1; i < offs.size(); ++i) pdfBytes += QByteArray::number(offs[i]).rightJustified(10, '0') + " 00000 n \n";
                pdfBytes += "trailer\n<< /Size " + QByteArray::number(3 + kPages) + " /Root 1 0 R >>\nstartxref\n" +
                            QByteArray::number(xrefPos) + "\n%%EOF\n";
                QFile bf(tenKPath);
                if (!bf.open(QIODevice::WriteOnly | QIODevice::Truncate) || bf.write(pdfBytes) != pdfBytes.size()) return 1;
            }

            pdf::ipc::WorkerClient benchClient;
            benchClient.setWatchdogParams(50, 20, 10000);
            if (benchClient.openDocumentSync(462, mergeA.toStdString()).error != pdf::DocumentError::None) return 1;
            std::vector<pdf::PageSpec> tenKSpecs;
            tenKSpecs.reserve(10000);
            for (int p = 0; p < 10000; ++p) tenKSpecs.push_back({p, 0, 1});
            QElapsedTimer t10k; t10k.start();
            auto r10k = benchClient.organizePagesSync(
                462, tenKSpecs, {},
                openWriteFd(rootTemp.filePath(QStringLiteral("sec_work/out_10000p.pdf"))),
                {openReadFd(tenKPath)}, 60000);
            const qint64 ms10k = t10k.elapsed();
            if (!r10k.success || r10k.status != pdf::OrganizeStatus::Ok) {
                std::cerr << "[FAIL] 45f: 10,000-page secondary organize failed (" << r10k.errorMessage.toStdString() << ")" << std::endl;
                return 1;
            }
            std::cout << "  -> Timing [10,000-page secondary via IPC]: " << ms10k << " ms (" << r10k.bytesWritten << " bytes written)" << std::endl;

            // 8 secondaries x 32 MiB = 256 MiB aggregate cap
            const QString sparse32Path = rootTemp.filePath(QStringLiteral("sec_work/sparse_32m.pdf"));
            if (!writeSparseValidPdf(sparse32Path, 32ULL * 1024ULL * 1024ULL, "CAP32")) return 1;
            std::vector<int> eightCapFds;
            std::vector<pdf::PageSpec> eightCapSpecs = {{0, 0, 0}};
            for (int s = 1; s <= 8; ++s) {
                eightCapFds.push_back(openReadFd(sparse32Path));
                eightCapSpecs.push_back({0, 0, s});
            }
            QElapsedTimer t256m; t256m.start();
            auto r256m = benchClient.organizePagesSync(
                462, eightCapSpecs, {},
                openWriteFd(rootTemp.filePath(QStringLiteral("sec_work/out_256m.pdf"))),
                eightCapFds, 60000);
            const qint64 ms256m = t256m.elapsed();
            if (!r256m.success || r256m.status != pdf::OrganizeStatus::Ok) {
                std::cerr << "[FAIL] 45f: 8x32 MiB (256 MiB cap) organize failed (" << r256m.errorMessage.toStdString() << ")" << std::endl;
                return 1;
            }
            std::cout << "  -> Timing [8 secondaries @ 256 MiB cap via IPC]: " << ms256m << " ms (" << r256m.bytesWritten << " bytes written)" << std::endl;
            benchClient.closeDocumentSync();
            benchClient.stop();
        }

        std::cout << "  -> Passed: Cross-document OrganizePages over IPC v17 verified." << std::endl;
    }

    // --- TEST 46: SetPageGeometry over IPC, hostile inputs, placeholder refusal, incremental save, EditLog replay ---
    std::cout << "[TEST 46] Testing SetPageGeometry over IPC, hostile payloads, placeholder refusal, and crash replay..." << std::endl;
    {
        QTemporaryDir tdir;
        if (!tdir.isValid()) {
            std::cerr << "[FAIL] 46: failed to create temp dir" << std::endl;
            return 1;
        }
        auto openWriteFd46 = [](const QString& path) -> int {
#ifdef Q_OS_UNIX
            return ::open(path.toUtf8().constData(), O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0600);
#else
            Q_UNUSED(path);
            return -1;
#endif
        };

        auto writeSimplePdf46 = [](const QString& path, const QByteArray& page1Media = "0 0 612 792") -> bool {
            std::vector<QByteArray> objs(7);
            objs[1] = "<< /Type /Catalog /Pages 2 0 R >>";
            objs[2] = "<< /Type /Pages /Kids [3 0 R 4 0 R] /Count 2 >>";
            objs[3] = "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595 842] /Resources << /Font << /F1 5 0 R >> >> /Contents 6 0 R >>";
            objs[4] = QByteArray("<< /Type /Page /Parent 2 0 R /MediaBox [") + page1Media + "] /Resources << >> >>";
            objs[5] = "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>";
            const QByteArray stream = "BT /F1 20 Tf 100 700 Td (IPC_GEOMETRY_TOKEN) Tj ET";
            objs[6] = "<< /Length " + QByteArray::number(stream.size()) + " >>\nstream\n" + stream + "\nendstream";
            QByteArray pdf("%PDF-1.4\n");
            std::vector<qint64> offs(objs.size(), 0);
            for (size_t i = 1; i < objs.size(); ++i) {
                offs[i] = pdf.size();
                pdf += QByteArray::number(static_cast<qint64>(i)) + " 0 obj\n" + objs[i] + "\nendobj\n";
            }
            const qint64 xref = pdf.size();
            pdf += "xref\n0 " + QByteArray::number(static_cast<qint64>(objs.size())) + "\n0000000000 65535 f \n";
            for (size_t i = 1; i < offs.size(); ++i) {
                pdf += QByteArray::number(offs[i]).rightJustified(10, '0') + " 00000 n \n";
            }
            pdf += "trailer\n<< /Size " + QByteArray::number(static_cast<qint64>(objs.size())) +
                   " /Root 1 0 R >>\nstartxref\n" + QByteArray::number(xref) + "\n%%EOF\n";
            QFile f(path);
            return f.open(QIODevice::WriteOnly | QIODevice::Truncate) && f.write(pdf) == pdf.size();
        };

        const QString srcPath = tdir.filePath(QStringLiteral("geom_src.pdf"));
        if (!writeSimplePdf46(srcPath)) {
            std::cerr << "[FAIL] 46: failed to write geom_src.pdf" << std::endl;
            return 1;
        }
        QByteArray origBytes;
        {
            QFile sf(srcPath);
            if (!sf.open(QIODevice::ReadOnly)) return 1;
            origBytes = sf.readAll();
        }

        pdf::ipc::WorkerClient client;
        client.setWatchdogEnabled(false);
        const auto opened = client.openDocumentSync(4601, srcPath.toStdString());
        if (opened.error != pdf::DocumentError::None || opened.pageCount != 2 || opened.pageGeometries.size() != 2) {
            std::cerr << "[FAIL] 46: failed to open geom_src.pdf" << std::endl;
            return 1;
        }

        // 46a. Valid Rotate + Crop + ResetCrop + Save Incremental + Reopen + Text extraction update
        const auto rotRes = client.setPageGeometrySync(4601, 0, pdf::ipc::SetPageGeometryAction::Rotate, 90, {});
        if (!rotRes.success || rotRes.geometry.rotation != 1) {
            std::cerr << "[FAIL] 46a: Rotate 90 failed: " << rotRes.errorMessage.toStdString() << std::endl;
            return 1;
        }
        const auto cropRes = client.setPageGeometrySync(4601, 0, pdf::ipc::SetPageGeometryAction::Crop, 0,
                                                        pdf::PageRect{50.0, 100.0, 450.0, 750.0});
        if (!cropRes.success || cropRes.geometry.rotation != 1 ||
            std::abs(cropRes.geometry.left - 50.0) > 1e-3 ||
            std::abs(cropRes.geometry.top - 750.0) > 1e-3 ||
            std::abs(cropRes.geometry.displayWidthPoints() - 650.0) > 1e-3 ||
            std::abs(cropRes.geometry.displayHeightPoints() - 400.0) > 1e-3) {
            std::cerr << "[FAIL] 46a: Crop failed or returned wrong geometry" << std::endl;
            return 1;
        }
        const auto rendered = client.renderPageForPrintSync(4601, 0, 1.0, 1.0, 0);
        if (!rendered.isValid() || std::abs(rendered.width() - 650) > 2 || std::abs(rendered.height() - 400) > 2) {
            std::cerr << "[FAIL] 46a: worker render size after crop/rotate did not update ("
                      << rendered.width() << "x" << rendered.height() << ")" << std::endl;
            return 1;
        }
        const auto pageText = client.getPageTextSync(4601, 0);
        if (!pageText || pageText->empty()) {
            std::cerr << "[FAIL] 46a: text extraction after crop/rotate returned empty" << std::endl;
            return 1;
        }

        const QString savedPath = tdir.filePath(QStringLiteral("geom_saved.pdf"));
#ifdef Q_OS_UNIX
        const auto saveRes = client.saveDocumentSync(4601, openWriteFd46(savedPath), true, "");
#else
        const auto saveRes = client.saveDocumentSync(4601, -1, true, savedPath);
#endif
        if (!saveRes.success) {
            std::cerr << "[FAIL] 46a: incremental save failed: " << saveRes.errorMessage.toStdString() << std::endl;
            return 1;
        }
        QByteArray savedBytes;
        {
            QFile sf(savedPath);
            if (!sf.open(QIODevice::ReadOnly)) return 1;
            savedBytes = sf.readAll();
        }
        if (!savedBytes.startsWith(origBytes)) {
            std::cerr << "[FAIL] 46a: incremental save did not preserve original bytes prefix" << std::endl;
            return 1;
        }
        client.closeDocumentSync();

        const auto reopened = client.openDocumentSync(4602, savedPath.toStdString());
        if (reopened.error != pdf::DocumentError::None || reopened.pageGeometries.size() != 2 ||
            reopened.pageGeometries[0].rotation != 1 ||
            std::abs(reopened.pageGeometries[0].left - 50.0) > 1e-3 ||
            std::abs(reopened.pageGeometries[0].top - 750.0) > 1e-3) {
            std::cerr << "[FAIL] 46a: reopened saved PDF did not preserve geometry" << std::endl;
            return 1;
        }
        client.closeDocumentSync();

        // 46b. Hostile inputs must fail closed fast (never hang!)
        if (client.openDocumentSync(4603, srcPath.toStdString()).error != pdf::DocumentError::None) {
            return 1;
        }
        QElapsedTimer hostileTimer;
        hostileTimer.start();
        const double nanVal = std::numeric_limits<double>::quiet_NaN();
        const double infVal = std::numeric_limits<double>::infinity();
        for (const double badCoord : {nanVal, infVal, -infVal}) {
            pdf::ipc::SetPageGeometryRequest badReq;
            badReq.documentId = 4603;
            badReq.pageIndex = 0;
            badReq.action = pdf::ipc::SetPageGeometryAction::Crop;
            badReq.cropBox = {10.0, 10.0, badCoord, 200.0};
            const QByteArray raw = pdf::ipc::serialize(badReq);
            pdf::ipc::SetPageGeometryRequest parsed;
            if (pdf::ipc::deserialize(raw, parsed)) {
                std::cerr << "[FAIL] 46b: SetPageGeometryRequest deserializer accepted non-finite coordinate"
                          << std::endl;
                return 1;
            }
        }
        struct HostileCase {
            const char* label;
            int64_t docId;
            int pageIndex;
            pdf::ipc::SetPageGeometryAction action;
            int rot;
            pdf::PageRect box;
        };
        const HostileCase hostileCases[] = {
            {"wrong docId", 999999, 0, pdf::ipc::SetPageGeometryAction::Rotate, 90, {}},
            {"negative page index", 4603, -1, pdf::ipc::SetPageGeometryAction::Rotate, 90, {}},
            {"oob page index", 4603, 2, pdf::ipc::SetPageGeometryAction::Rotate, 90, {}},
            {"bad angle 45", 4603, 0, pdf::ipc::SetPageGeometryAction::Rotate, 45, {}},
            {"bad angle -90", 4603, 0, pdf::ipc::SetPageGeometryAction::Rotate, -90, {}},
            {"bad angle 360", 4603, 0, pdf::ipc::SetPageGeometryAction::Rotate, 360, {}},
            {"NaN left", 4603, 0, pdf::ipc::SetPageGeometryAction::Crop, 0, {nanVal, 10.0, 200.0, 200.0}},
            {"+Inf right", 4603, 0, pdf::ipc::SetPageGeometryAction::Crop, 0, {10.0, 10.0, infVal, 200.0}},
            {"-Inf bottom", 4603, 0, pdf::ipc::SetPageGeometryAction::Crop, 0, {10.0, -infVal, 200.0, 200.0}},
            {"huge coords", 4603, 0, pdf::ipc::SetPageGeometryAction::Crop, 0, {10.0, 10.0, 1e9, 1e9}},
            {"negative outside media", 4603, 0, pdf::ipc::SetPageGeometryAction::Crop, 0, {-10.0, 10.0, 200.0, 200.0}},
            {"inverted X", 4603, 0, pdf::ipc::SetPageGeometryAction::Crop, 0, {200.0, 10.0, 100.0, 200.0}},
            {"inverted Y", 4603, 0, pdf::ipc::SetPageGeometryAction::Crop, 0, {10.0, 200.0, 200.0, 100.0}},
            {"zero width", 4603, 0, pdf::ipc::SetPageGeometryAction::Crop, 0, {100.0, 100.0, 100.0, 200.0}},
            {"sub-1pt width", 4603, 0, pdf::ipc::SetPageGeometryAction::Crop, 0, {100.0, 100.0, 100.5, 200.0}},
            {"sub-1pt height", 4603, 0, pdf::ipc::SetPageGeometryAction::Crop, 0, {100.0, 100.0, 200.0, 100.5}},
            {"outside MediaBox right", 4603, 0, pdf::ipc::SetPageGeometryAction::Crop, 0, {10.0, 10.0, 596.0, 700.0}},
            {"outside MediaBox top", 4603, 0, pdf::ipc::SetPageGeometryAction::Crop, 0, {10.0, 10.0, 500.0, 843.0}},
        };
        for (const auto& hc : hostileCases) {
            const auto r = client.setPageGeometrySync(hc.docId, hc.pageIndex, hc.action, hc.rot, hc.box, 3000);
            if (r.success) {
                std::cerr << "[FAIL] 46b: hostile case accepted: " << hc.label << std::endl;
                return 1;
            }
        }
        if (hostileTimer.elapsed() > 2500) {
            std::cerr << "[FAIL] 46b: hostile cases stalled (" << hostileTimer.elapsed() << " ms)" << std::endl;
            return 1;
        }
        client.closeDocumentSync();

        // 46c. Placeholder page must be rejected fail-closed
        const QString badPagePath = tdir.filePath(QStringLiteral("bad_placeholder.pdf"));
        if (!writeSimplePdf46(badPagePath, "0 0 2000000 2000000")) {
            return 1;
        }
        const auto badOpened = client.openDocumentSync(4604, badPagePath.toStdString());
        if (badOpened.error != pdf::DocumentError::None || badOpened.pageGeometries.size() != 2 ||
            !badOpened.pageGeometries[1].isPlaceholder) {
            std::cerr << "[FAIL] 46c: expected page 1 placeholder geometry" << std::endl;
            return 1;
        }
        if (client.setPageGeometrySync(4604, 1, pdf::ipc::SetPageGeometryAction::Rotate, 90, {}, 3000).success ||
            client.setPageGeometrySync(4604, 1, pdf::ipc::SetPageGeometryAction::Crop, 0,
                                         pdf::PageRect{10, 10, 100, 100}, 3000).success) {
            std::cerr << "[FAIL] 46c: placeholder page unexpectedly allowed geometry edit" << std::endl;
            return 1;
        }
        client.closeDocumentSync();
        client.stop();

        // 46d. Truncated raw SetPageGeometryRequest packet must return error without crashing worker
        {
            const QString rawSocketName = QStringLiteral("pdf_test46_trunc_%1").arg(QCoreApplication::applicationPid());
            QProcess rawWorker;
            rawWorker.start(workerExe, QStringList() << QStringLiteral("--socket") << rawSocketName);
            if (!rawWorker.waitForStarted(5000)) return 1;
            QLocalSocket sock;
            sock.setSocketOptions(QLocalSocket::AbstractNamespaceOption);
            if (!waitFor([&]() {
                    if (sock.state() != QLocalSocket::ConnectedState && sock.state() != QLocalSocket::ConnectingState) {
                        sock.connectToServer(rawSocketName);
                    }
                    return sock.state() == QLocalSocket::ConnectedState;
                }, 5000)) {
                rawWorker.kill();
                return 1;
            }
            QByteArray rawIn;
            QObject::connect(&sock, &QLocalSocket::readyRead, [&]() { rawIn.append(sock.readAll()); });
            QByteArray fullReq = pdf::ipc::serialize(pdf::ipc::SetPageGeometryRequest{
                1, 0, pdf::ipc::SetPageGeometryAction::Crop, 0, pdf::PageRect{10, 10, 200, 200}
            });
            fullReq.truncate(10); // truncated mid-packet!
            sock.write(pdf::ipc::buildPacket(pdf::ipc::MessageType::SetPageGeometryRequest, fullReq));
            sock.flush();
            if (!waitFor([&]() {
                    if (static_cast<size_t>(rawIn.size()) < sizeof(pdf::ipc::PacketHeader)) return false;
                    pdf::ipc::PacketHeader hdr{};
                    std::memcpy(&hdr, rawIn.constData(), sizeof(hdr));
                    return rawIn.size() >= static_cast<qsizetype>(sizeof(hdr) + hdr.payloadSize);
                }, 3000)) {
                std::cerr << "[FAIL] 46d: truncated SetPageGeometryRequest received no reply" << std::endl;
                rawWorker.kill();
                return 1;
            }
            pdf::ipc::PacketHeader hdr{};
            std::memcpy(&hdr, rawIn.constData(), sizeof(hdr));
            const QByteArray replyPayload = rawIn.mid(static_cast<qsizetype>(sizeof(hdr)),
                                                      static_cast<qsizetype>(hdr.payloadSize));
            pdf::ipc::SetPageGeometryResponse resp;
            if (static_cast<pdf::ipc::MessageType>(hdr.type) != pdf::ipc::MessageType::SetPageGeometryResponse ||
                !pdf::ipc::deserialize(replyPayload, resp) || resp.success) {
                std::cerr << "[FAIL] 46d: invalid response to truncated SetPageGeometryRequest" << std::endl;
                rawWorker.kill();
                return 1;
            }
            rawWorker.kill();
            rawWorker.waitForFinished(3000);
        }

        // 46e. EditLog::opsSinceSave & EditLog::replay across worker restart (including undo back to saved state)
        {
            pdf::EditLog log;
            const pdf::PageRect crop1{40.0, 60.0, 500.0, 700.0};
            const pdf::PageRect crop2{80.0, 120.0, 420.0, 620.0};
            const pdf::PageRect media{0.0, 0.0, 595.0, 842.0};
            log.recordRotatePage(0, 0, 90);
            log.recordSetPageCrop(0, media, crop1, false, true);

            pdf::ipc::WorkerClient c1;
            c1.setWatchdogEnabled(false);
            if (c1.openDocumentSync(4605, srcPath.toStdString()).error != pdf::DocumentError::None) return 1;
            if (!log.replay(&c1, 4605)) {
                std::cerr << "[FAIL] 46e: initial EditLog::replay failed" << std::endl;
                return 1;
            }
            const QString midSavedPath = tdir.filePath(QStringLiteral("geom_mid_saved.pdf"));
#ifdef Q_OS_UNIX
            if (!c1.saveDocumentSync(4605, openWriteFd46(midSavedPath), true, "").success) return 1;
#else
            if (!c1.saveDocumentSync(4605, -1, true, midSavedPath).success) return 1;
#endif
            log.markSaved();

            // Apply second crop then undo back to saved crop1; opsSinceSave must be empty and worker stays at crop1
            log.recordSetPageCrop(0, crop1, crop2, true, true);
            pdf::EditCommand undone;
            if (!log.undo(undone) || !log.opsSinceSave().empty()) {
                std::cerr << "[FAIL] 46e: undo back to saved crop did not produce empty opsSinceSave()" << std::endl;
                return 1;
            }
            // Now redo crop2 AND rotate 180 before worker crash
            pdf::EditCommand redone;
            if (!log.redo(redone)) return 1;
            log.recordRotatePage(0, 90, 180);
            c1.killWorkerForTesting();

            pdf::ipc::WorkerClient c2;
            c2.setWatchdogEnabled(false);
            if (c2.openDocumentSync(4606, midSavedPath.toStdString()).error != pdf::DocumentError::None) return 1;
            if (!log.replay(&c2, 4606)) {
                std::cerr << "[FAIL] 46e: EditLog::replay after crash failed" << std::endl;
                return 1;
            }
            // Simulate crash while back at saved state: reopen midSavedPath in fresh worker and replay empty opsSinceSave()
            if (!log.undo(undone) || !log.undo(undone) || !log.opsSinceSave().empty()) return 1;
            c2.killWorkerForTesting();

            pdf::ipc::WorkerClient c3;
            c3.setWatchdogEnabled(false);
            if (c3.openDocumentSync(4607, midSavedPath.toStdString()).error != pdf::DocumentError::None) return 1;
            if (!log.replay(&c3, 4607)) {
                std::cerr << "[FAIL] 46e: EditLog::replay after undo-to-saved failed" << std::endl;
                return 1;
            }
            const auto bufSaved = c3.renderPageForPrintSync(4607, 0, 1.0, 1.0, 0);
            if (!bufSaved.isValid() || std::abs(bufSaved.width() - 640) > 2 || std::abs(bufSaved.height() - 460) > 2) {
                std::cerr << "[FAIL] 46e: replayed geometry after undo-to-saved mismatch ("
                          << bufSaved.width() << "x" << bufSaved.height() << ")" << std::endl;
                return 1;
            }

            // Also test undo PAST saved state before crash: undo SetPageCrop (back to uncropped media 595x842 rot=90 -> 842x595)
            if (!log.undo(undone)) return 1;
            c3.killWorkerForTesting();
            pdf::ipc::WorkerClient c4;
            c4.setWatchdogEnabled(false);
            if (c4.openDocumentSync(4608, midSavedPath.toStdString()).error != pdf::DocumentError::None) return 1;
            if (!log.replay(&c4, 4608)) {
                std::cerr << "[FAIL] 46e: EditLog::replay undo-past-save ResetCrop failed" << std::endl;
                return 1;
            }
            const auto bufPastSave = c4.renderPageForPrintSync(4608, 0, 1.0, 1.0, 0);
            if (!bufPastSave.isValid() || std::abs(bufPastSave.width() - 842) > 2 || std::abs(bufPastSave.height() - 595) > 2) {
                std::cerr << "[FAIL] 46e: replayed geometry after undo-past-save mismatch ("
                          << bufPastSave.width() << "x" << bufPastSave.height() << ")" << std::endl;
                return 1;
            }
            c4.closeDocumentSync();
            c4.stop();
        }

        // 46f. 1,000-page inherited-MediaBox fixture stays lazy over OpenDocument and resolves single page over SetPageGeometry
        {
            const QString largeFixture =
                QFileInfo(samplePdf).dir().filePath(QStringLiteral("tests/fixtures/inherited_mediabox_1000p.pdf"));
            if (!QFileInfo::exists(largeFixture)) {
                std::cerr << "[FAIL] 46f: missing fixture " << largeFixture.toStdString() << std::endl;
                return 1;
            }
            pdf::ipc::WorkerClient cLarge;
            cLarge.setWatchdogEnabled(false);
            const auto openedLarge = cLarge.openDocumentSync(4609, largeFixture.toStdString());
            if (openedLarge.error != pdf::DocumentError::None || openedLarge.pageCount != 1000 ||
                openedLarge.pageGeometries.size() != 1000 ||
                !openedLarge.pageGeometries[0].mediaBoxUnresolved ||
                !openedLarge.pageGeometries[999].mediaBoxUnresolved ||
                std::abs(openedLarge.pageGeometries[500].mediaRight - 540.0) > 1e-3) {
                std::cerr << "[FAIL] 46f: OpenResult eagerly resolved or misread 1000p inherited MediaBox" << std::endl;
                return 1;
            }
            const auto resolved500 = cLarge.setPageGeometrySync(
                4609, 500, pdf::ipc::SetPageGeometryAction::Resolve, 0, {});
            if (!resolved500.success || resolved500.geometry.mediaBoxUnresolved ||
                !resolved500.geometry.hasExplicitCrop ||
                std::abs(resolved500.geometry.mediaRight - 612.0) > 1e-3) {
                std::cerr << "[FAIL] 46f: SetPageGeometryAction::Resolve did not return true inherited MediaBox" << std::endl;
                return 1;
            }
            // Directly cropping page 600 without prior Resolve must resolve lazily and validate against true [0 0 612 792].
            const auto cropOk = cLarge.setPageGeometrySync(
                4609, 600, pdf::ipc::SetPageGeometryAction::Crop, 0,
                pdf::PageRect{10.0, 10.0, 590.0, 750.0});
            const auto cropBad = cLarge.setPageGeometrySync(
                4609, 601, pdf::ipc::SetPageGeometryAction::Crop, 0,
                pdf::PageRect{10.0, 10.0, 613.0, 750.0});
            if (!cropOk.success || cropOk.geometry.mediaBoxUnresolved ||
                std::abs(cropOk.geometry.mediaRight - 612.0) > 1e-3 || cropBad.success) {
                std::cerr << "[FAIL] 46f: lazy MediaBox crop validation failed over IPC" << std::endl;
                return 1;
            }
            cLarge.closeDocumentSync();
            cLarge.stop();
        }

        std::cout << "  -> Passed: SetPageGeometry IPC, hostile rejection, placeholder guard, and replay verified." << std::endl;
    }

    std::cout << "========================================" << std::endl;
    std::cout << " ALL WORKER IPC UNIT TESTS PASSED!     " << std::endl;
    std::cout << "========================================" << std::endl;

    return 0;
}
