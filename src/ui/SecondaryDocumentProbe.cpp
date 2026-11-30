#include "SecondaryDocumentProbe.h"

#include "engine/PageOrganizationTypes.h"
#include "ipc/WorkerClient.h"

#include <QFileInfo>
#include <QTemporaryFile>

#include <cerrno>
#include <vector>

#if defined(Q_OS_LINUX)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#elif defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#endif

namespace {

class ScopedFd {
public:
    explicit ScopedFd(int fd = -1) noexcept : m_fd(fd) {}
    ~ScopedFd() { reset(); }
    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;

    int get() const noexcept { return m_fd; }
    int release() noexcept {
        const int fd = m_fd;
        m_fd = -1;
        return fd;
    }
    void reset(int fd = -1) noexcept {
        if (m_fd >= 0) {
#if defined(_WIN32)
            ::_close(m_fd);
#elif defined(Q_OS_LINUX)
            ::close(m_fd);
#endif
        }
        m_fd = fd;
    }

private:
    int m_fd{-1};
};

QString workerPathForFd(int fd, const QString& originalPath) {
#if defined(Q_OS_LINUX)
    return QStringLiteral("/proc/self/fd/%1").arg(fd);
#else
    Q_UNUSED(fd);
    return originalPath;
#endif
}

QByteArray makeSinglePagePdf() {
    QByteArray bytes("%PDF-1.4\n");
    std::vector<qint64> offsets(5, 0);
    const auto appendObject = [&bytes, &offsets](int number, const QByteArray& body) {
        offsets[static_cast<size_t>(number)] = bytes.size();
        bytes += QByteArray::number(number) + " 0 obj\n" + body + "\nendobj\n";
    };

    appendObject(1, "<< /Type /Catalog /Pages 2 0 R >>");
    appendObject(2, "<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    appendObject(3, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Resources << >> /Contents 4 0 R >>");
    appendObject(4, "<< /Length 0 >>\nstream\n\nendstream");

    const qint64 xrefOffset = bytes.size();
    bytes += "xref\n0 5\n0000000000 65535 f \n";
    for (size_t i = 1; i < offsets.size(); ++i) {
        bytes += QByteArray::number(offsets[i]).rightJustified(10, '0') + " 00000 n \n";
    }
    bytes += "trailer\n<< /Size 5 /Root 1 0 R >>\nstartxref\n";
    bytes += QByteArray::number(xrefOffset) + "\n%%EOF\n";
    return bytes;
}

} // namespace

namespace ui {

SecondaryDocumentProbe::Result SecondaryDocumentProbe::probe(const QString& path) {
    pdf::ipc::WorkerClient worker;
    const auto finish = [&worker](Result result) {
        if (worker.workerPid() > 0) {
            worker.closeDocumentSync();
        }
        worker.stop();
        result.workerStopped = worker.workerPid() == 0;
        return result;
    };

    const QFileInfo pathInfo(path);
    if (path.isEmpty() || !pathInfo.exists()) {
        return finish({Status::NotFound, 0, QStringLiteral("The selected file does not exist."), false});
    }
    if (!pathInfo.isFile()) {
        return finish({Status::NotRegularFile, 0,
                       QStringLiteral("The selected path is not a regular file."), false});
    }

#if defined(Q_OS_LINUX)
    const QByteArray encodedPath = QFileInfo(path).absoluteFilePath().toLocal8Bit();
    ScopedFd sourceFd(::open(encodedPath.constData(), O_RDONLY | O_CLOEXEC | O_NOCTTY | O_NONBLOCK));
#elif defined(_WIN32)
    const QByteArray encodedPath = QFileInfo(path).absoluteFilePath().toLocal8Bit();
    ScopedFd sourceFd(::_open(encodedPath.constData(), _O_RDONLY | _O_BINARY));
#else
    return finish({Status::WorkerError, 0, QStringLiteral("Secondary-file probing is unavailable on this platform."), false});
#endif

    if (sourceFd.get() < 0) {
        const Status status = errno == ENOENT ? Status::NotFound : Status::WorkerError;
        return finish({status, 0, status == Status::NotFound
                                      ? QStringLiteral("The selected file does not exist.")
                                      : QStringLiteral("The selected file could not be opened safely."), false});
    }

#if defined(_WIN32)
    struct _stat64i32 fileStat {};
    const int statResult = ::_fstat(sourceFd.get(), &fileStat);
#else
    struct stat fileStat {};
    const int statResult = ::fstat(sourceFd.get(), &fileStat);
#endif
#if defined(_WIN32)
    const bool regularFile = statResult == 0 && (fileStat.st_mode & _S_IFMT) == _S_IFREG;
#else
    const bool regularFile = statResult == 0 && S_ISREG(fileStat.st_mode);
#endif
    if (!regularFile) {
        return finish({Status::NotRegularFile, 0,
                       QStringLiteral("The selected path is not a regular file."), false});
    }
    if (fileStat.st_size < 0 || static_cast<uint64_t>(fileStat.st_size) > pdf::kMaxSecondaryFileBytes) {
        return finish({Status::TooLarge, 0,
                       QStringLiteral("Secondary PDFs must be 128 MiB or smaller."), false});
    }

#if defined(Q_OS_LINUX)
    const int flags = ::fcntl(sourceFd.get(), F_GETFL);
    if (flags < 0 || ::fcntl(sourceFd.get(), F_SETFL, flags & ~O_NONBLOCK) < 0) {
        return finish({Status::WorkerError, 0,
                       QStringLiteral("The selected file could not be prepared for safe reading."), false});
    }
#endif

    const QString workerPath = workerPathForFd(sourceFd.get(), QFileInfo(path).absoluteFilePath());
    const auto openedSecondary = worker.openDocumentSync(2, workerPath.toStdString());
    if (openedSecondary.error != pdf::DocumentError::None || openedSecondary.pageCount <= 0) {
        const bool encrypted = openedSecondary.error == pdf::DocumentError::PasswordRequired ||
                               openedSecondary.error == pdf::DocumentError::BadPassword;
        const bool missing = openedSecondary.error == pdf::DocumentError::FileNotFound;
        const Status status = encrypted ? Status::Encrypted : (missing ? Status::NotFound : Status::Invalid);
        const QString message = encrypted
            ? QStringLiteral("Encrypted secondary PDFs are not supported; remove the password first.")
            : (missing ? QStringLiteral("The selected file does not exist.")
                       : QStringLiteral("The selected file is corrupt or is not a readable PDF."));
        return finish({status, 0, message, false});
    }

    worker.closeDocumentSync();

    QTemporaryFile primaryFile;
    if (!primaryFile.open()) {
        return finish({Status::WorkerError, 0,
                       QStringLiteral("Could not create a temporary probe document."), false});
    }
    const QByteArray primaryBytes = makeSinglePagePdf();
    if (primaryFile.write(primaryBytes) != primaryBytes.size() || !primaryFile.flush()) {
        return finish({Status::WorkerError, 0,
                       QStringLiteral("Could not prepare the temporary probe document."), false});
    }

    const auto openedPrimary = worker.openDocumentSync(1, primaryFile.fileName().toStdString());
    if (openedPrimary.error != pdf::DocumentError::None || openedPrimary.pageCount != 1) {
        return finish({Status::WorkerError, 0,
                       QStringLiteral("The isolated PDF probe could not be initialized."), false});
    }

    QTemporaryFile outputFile;
    if (!outputFile.open()) {
        return finish({Status::WorkerError, 0,
                       QStringLiteral("Could not create the temporary probe output."), false});
    }
#if defined(_WIN32)
    const int outputFd = ::_dup(static_cast<int>(outputFile.handle()));
#else
    const int outputFd = ::fcntl(static_cast<int>(outputFile.handle()), F_DUPFD_CLOEXEC, 0);
#endif
    if (outputFd < 0) {
        return finish({Status::WorkerError, 0,
                       QStringLiteral("Could not create the temporary probe output descriptor."), false});
    }

    const int secondaryFd = sourceFd.release();
    const auto response = worker.organizePagesSync(1, {{0, 0, 1}}, {}, outputFd, {secondaryFd}, 15000);
    if (response.status == pdf::OrganizeStatus::SecondaryEncrypted) {
        return finish({Status::Encrypted, 0,
                       QStringLiteral("Encrypted secondary PDFs are not supported; remove the password first."), false});
    }
    if (response.status == pdf::OrganizeStatus::SecondaryTooLarge) {
        return finish({Status::TooLarge, 0,
                       QStringLiteral("Secondary PDFs must be 128 MiB or smaller."), false});
    }
    if (response.status == pdf::OrganizeStatus::SecondaryInvalid) {
        return finish({Status::Invalid, 0,
                       QStringLiteral("The selected file is corrupt or is not a readable PDF."), false});
    }
    if (!response.success) {
        return finish({Status::WorkerError, 0,
                       response.errorMessage.isEmpty()
                           ? QStringLiteral("The isolated PDF probe failed.")
                           : response.errorMessage,
                       false});
    }

    return finish({Status::Ok, openedSecondary.pageCount, {}, false});
}

} // namespace ui
