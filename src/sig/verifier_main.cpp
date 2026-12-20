#include "CmsVerifier.h"
#include "VerifierSandbox.h"
#include "sig/VerifierProtocol.h"

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#ifdef __linux__
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace {

using namespace pdf::sig;

#ifdef __linux__

// Uses SYS_fstat directly (takes an already-open FD, never a path) so the strict
// seccomp allowlist never has to allow path-taking newfstatat/statx syscalls.
bool fstatFdOnly(int fd, struct stat& st) {
#ifdef SYS_fstat
    return syscall(SYS_fstat, fd, &st) == 0;
#else
    return fstat(fd, &st) == 0;
#endif
}

void closeAllFds(std::vector<int>& fds) {
    for (int fd : fds) {
        if (fd >= 0) close(fd);
    }
    fds.clear();
}

enum class RecvExactStatus {
    Ok,
    CleanEofAtStart,
    TruncatedEof,
    IoError,
    ControlTruncated,
};

RecvExactStatus recvExactWithOptionalFds(int sockFd,
                                         uint8_t* dst,
                                         size_t len,
                                         std::vector<int>& outFds) {
    size_t got = 0;
    while (got < len) {
        struct iovec iov{};
        iov.iov_base = dst + got;
        iov.iov_len = len - got;

        alignas(struct cmsghdr) char ctrlBuf[CMSG_SPACE(sizeof(int) * 8)]{};
        struct msghdr msg{};
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = ctrlBuf;
        msg.msg_controllen = sizeof(ctrlBuf);

        const ssize_t n = recvmsg(sockFd, &msg, MSG_CMSG_CLOEXEC);
        if (n < 0) {
            if (errno == EINTR) continue;
            return RecvExactStatus::IoError;
        }

        // Always harvest any received FDs first so none can leak on error paths.
        for (struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg); cmsg != nullptr; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
            if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
                const size_t dataBytes = (cmsg->cmsg_len >= CMSG_LEN(0))
                                             ? static_cast<size_t>(cmsg->cmsg_len - CMSG_LEN(0))
                                             : 0U;
                const size_t fdCount = dataBytes / sizeof(int);
                for (size_t i = 0; i < fdCount; ++i) {
                    int fd = -1;
                    std::memcpy(&fd, CMSG_DATA(cmsg) + i * sizeof(int), sizeof(int));
                    if (fd >= 0) {
                        outFds.push_back(fd);
                    }
                }
            }
        }

        if ((msg.msg_flags & MSG_CTRUNC) != 0) {
            return RecvExactStatus::ControlTruncated;
        }

        if (n == 0) {
            return (got == 0) ? RecvExactStatus::CleanEofAtStart : RecvExactStatus::TruncatedEof;
        }
        got += static_cast<size_t>(n);
    }
    return RecvExactStatus::Ok;
}

bool sendAllBytes(int sockFd, const uint8_t* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        struct iovec iov{};
        iov.iov_base = const_cast<uint8_t*>(data + sent);
        iov.iov_len = len - sent;
        struct msghdr msg{};
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        const ssize_t n = sendmsg(sockFd, &msg, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool sendResponse(int sockFd, const VerifierResponse& resp) {
    const std::vector<uint8_t> frame = encodeVerifierResponseFrame(resp);
    return sendAllBytes(sockFd, frame.data(), frame.size());
}

bool readRegularCaBundleFromFd(int fd, std::vector<uint8_t>& outBytes, std::string& outErr) {
    outBytes.clear();
    struct stat st{};
    if (!fstatFdOnly(fd, st)) {
        outErr = "fstat on CA bundle descriptor failed";
        return false;
    }
    if (!S_ISREG(st.st_mode)) {
        outErr = "CA bundle descriptor is not a regular file";
        return false;
    }
    if (st.st_size < 0 || static_cast<uint64_t>(st.st_size) > kMaxCaBundleBytes) {
        outErr = "CA bundle file exceeds 4 MiB cap";
        return false;
    }

    outBytes.reserve(static_cast<size_t>(st.st_size));
    uint8_t chunk[16384]{};
    off_t offset = 0;
    for (;;) {
        const ssize_t n = pread(fd, chunk, sizeof(chunk), offset);
        if (n < 0) {
            if (errno == EINTR) continue;
            outErr = "pread on CA bundle descriptor failed";
            return false;
        }
        if (n == 0) break;
        if (outBytes.size() + static_cast<size_t>(n) > kMaxCaBundleBytes) {
            outBytes.clear();
            outErr = "CA bundle grew beyond 4 MiB cap during read";
            return false;
        }
        outBytes.insert(outBytes.end(), chunk, chunk + n);
        offset += n;
    }
    return true;
}

int runSocketLoop(int sockFd) {
    for (;;) {
        std::vector<int> receivedFds;
        uint8_t hdr[kVerifierFrameHeaderBytes]{};
        const RecvExactStatus hdrIo = recvExactWithOptionalFds(sockFd, hdr, sizeof(hdr), receivedFds);
        if (hdrIo == RecvExactStatus::CleanEofAtStart) {
            closeAllFds(receivedFds);
            return 0;
        }
        if (hdrIo == RecvExactStatus::ControlTruncated) {
            closeAllFds(receivedFds);
            sendResponse(sockFd, makeVerifierErrorResponse(
                                     VerifierErrorCode::UnexpectedDescriptor,
                                     "Ancillary descriptor buffer truncated"));
            return 0;
        }
        if (hdrIo != RecvExactStatus::Ok) {
            closeAllFds(receivedFds);
            sendResponse(sockFd, makeVerifierErrorResponse(
                                     VerifierErrorCode::MalformedFrame,
                                     "Truncated or unreadable request frame header"));
            return 0;
        }

        uint32_t payloadLen = 0;
        const VerifierErrorCode hdrRc = decodeVerifierRequestHeader(hdr, sizeof(hdr), payloadLen);
        if (hdrRc != VerifierErrorCode::Ok) {
            closeAllFds(receivedFds);
            sendResponse(sockFd, makeVerifierErrorResponse(hdrRc, "Invalid request frame header"));
            return 0;
        }

        std::vector<uint8_t> payload(payloadLen);
        const RecvExactStatus payIo = recvExactWithOptionalFds(sockFd, payload.data(), payload.size(), receivedFds);
        if (payIo == RecvExactStatus::ControlTruncated) {
            closeAllFds(receivedFds);
            sendResponse(sockFd, makeVerifierErrorResponse(
                                     VerifierErrorCode::UnexpectedDescriptor,
                                     "Ancillary descriptor buffer truncated"));
            return 0;
        }
        if (payIo != RecvExactStatus::Ok) {
            closeAllFds(receivedFds);
            sendResponse(sockFd, makeVerifierErrorResponse(
                                     VerifierErrorCode::MalformedFrame,
                                     "Truncated or unreadable request frame payload"));
            return 0;
        }

        VerifierRequest req{};
        const VerifierErrorCode payRc = decodeVerifierRequestPayload(payload.data(), payload.size(), req);
        if (payRc != VerifierErrorCode::Ok) {
            closeAllFds(receivedFds);
            sendResponse(sockFd, makeVerifierErrorResponse(payRc, "Malformed request payload"));
            continue;
        }

        // Enforce strict SCM_RIGHTS descriptor count (0 or 1 matching req.expectCaFd).
        if (req.expectCaFd) {
            if (receivedFds.empty()) {
                sendResponse(sockFd, makeVerifierErrorResponse(
                                         VerifierErrorCode::MissingCaDescriptor,
                                         "Request expected CA bundle descriptor, received none"));
                continue;
            }
            if (receivedFds.size() > 1) {
                closeAllFds(receivedFds);
                sendResponse(sockFd, makeVerifierErrorResponse(
                                         VerifierErrorCode::UnexpectedDescriptor,
                                         "Received more than one descriptor"));
                continue;
            }
        } else {
            if (!receivedFds.empty()) {
                closeAllFds(receivedFds);
                sendResponse(sockFd, makeVerifierErrorResponse(
                                         VerifierErrorCode::UnexpectedDescriptor,
                                         "Received unexpected descriptor when expectCaFd is false"));
                continue;
            }
        }

        std::vector<uint8_t> caPemBytes;
        if (req.expectCaFd) {
            std::string caErr;
            const bool caOk = readRegularCaBundleFromFd(receivedFds[0], caPemBytes, caErr);
            closeAllFds(receivedFds);
            if (!caOk) {
                sendResponse(sockFd, makeVerifierErrorResponse(VerifierErrorCode::InvalidCaDescriptor, caErr));
                continue;
            }
        }

        const VerifierResponse resp = verifyCmsRequest(req, caPemBytes);
        if (!sendResponse(sockFd, resp)) {
            return 0;
        }
    }
}

#endif  // __linux__

}  // namespace

int main(int argc, char* argv[]) {
    if (!warmupOpenSslForSandbox()) {
        std::cerr << "[pdf_sig_verifier] OpenSSL warmup failed before sandbox setup.\n";
        return 2;
    }

    if (argc >= 2 && std::strcmp(argv[1], "--version") == 0) {
        std::cout << "pdf_sig_verifier (" << verifierOpenSslVersionString() << ")\n";
        return 0;
    }

    if (argc >= 2 && std::strcmp(argv[1], "--default-ca-path") == 0) {
        std::cout << verifierDefaultCaFilePath() << "\n";
        return 0;
    }

    if (argc >= 2 && std::strcmp(argv[1], "--isolation-selftest") == 0) {
        return runVerifierIsolationSelftest();
    }

#ifndef __linux__
    (void)argc;
    (void)argv;
    std::cerr << "[pdf_sig_verifier] Unsupported platform (Linux required).\n";
    return 2;
#else
    int sockFd = -1;
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::strcmp(argv[i], "--socket-fd") == 0) {
            char* endPtr = nullptr;
            const long v = std::strtol(argv[i + 1], &endPtr, 10);
            if (endPtr != argv[i + 1] && *endPtr == '\0' && v >= 0 && v < 1024) {
                sockFd = static_cast<int>(v);
            }
        }
    }

    if (sockFd < 0) {
        std::cerr << "Usage: pdf_sig_verifier --socket-fd <fd> | --isolation-selftest\n";
        return 2;
    }

    std::string sandboxErr;
    if (!applyVerifierSandbox(sockFd, false, SandboxStage::Full, sandboxErr)) {
        std::cerr << "[pdf_sig_verifier] Sandbox setup failed: " << sandboxErr << "\n";
        close(sockFd);
        return 1;
    }

    const int rc = runSocketLoop(sockFd);
    close(sockFd);
    return rc;
#endif
}
