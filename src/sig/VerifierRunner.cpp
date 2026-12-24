#include "sig/VerifierRunner.h"

#ifdef __unix__

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace pdf::sig {
namespace {

constexpr int kChildSocketFd = 3;

class UniqueFd {
public:
    UniqueFd() = default;
    explicit UniqueFd(int fd) : m_fd(fd) {}
    ~UniqueFd() { reset(); }

    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;

    UniqueFd(UniqueFd&& other) noexcept : m_fd(other.m_fd) { other.m_fd = -1; }
    UniqueFd& operator=(UniqueFd&& other) noexcept {
        if (this != &other) {
            reset();
            m_fd = other.m_fd;
            other.m_fd = -1;
        }
        return *this;
    }

    int get() const { return m_fd; }
    bool valid() const { return m_fd >= 0; }

    void reset(int newFd = -1) {
        if (m_fd >= 0) {
            close(m_fd);
        }
        m_fd = newFd;
    }

private:
    int m_fd = -1;
};

int remainingMs(std::chrono::steady_clock::time_point deadline) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) return 0;
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
    return (ms > 0) ? static_cast<int>(ms) : 1;
}

bool waitForEvent(int fd,
                  short events,
                  std::chrono::steady_clock::time_point deadline,
                  const std::atomic<bool>* cancelFlag,
                  bool& timedOut,
                  bool& cancelled,
                  std::string& err) {
    timedOut = false;
    cancelled = false;
    for (;;) {
        if (cancelFlag != nullptr && cancelFlag->load(std::memory_order_acquire)) {
            cancelled = true;
            return false;
        }
        const int rem = remainingMs(deadline);
        if (rem <= 0) {
            timedOut = true;
            return false;
        }
        const int sliceMs = (cancelFlag != nullptr) ? std::min(rem, 25) : rem;
        struct pollfd pfd{};
        pfd.fd = fd;
        pfd.events = events;
        const int rc = poll(&pfd, 1, sliceMs);
        if (rc < 0) {
            if (errno == EINTR) continue;
            err = std::string("poll failed: ") + std::strerror(errno);
            return false;
        }
        if (rc == 0) {
            if (cancelFlag != nullptr && cancelFlag->load(std::memory_order_acquire)) {
                cancelled = true;
                return false;
            }
            if (remainingMs(deadline) <= 0) {
                timedOut = true;
                return false;
            }
            continue;
        }
        if ((pfd.revents & POLLNVAL) != 0) {
            err = "Socket descriptor invalid (POLLNVAL)";
            return false;
        }
        return true;
    }
}

bool sendAllWithFds(int sockFd,
                    const uint8_t* data,
                    size_t len,
                    const std::vector<int>& fds,
                    std::chrono::steady_clock::time_point deadline,
                    const std::atomic<bool>* cancelFlag,
                    bool& timedOut,
                    bool& cancelled,
                    std::string& err) {
    timedOut = false;
    cancelled = false;
    size_t sent = 0;
    bool fdsPending = !fds.empty();

    if (len == 0 && !fdsPending) {
        return true;
    }

    while (sent < len || fdsPending) {
        if (!waitForEvent(sockFd, POLLOUT, deadline, cancelFlag, timedOut, cancelled, err)) {
            return false;
        }

        uint8_t dummyByte = 0;
        struct iovec iov{};
        if (sent < len) {
            iov.iov_base = const_cast<uint8_t*>(data + sent);
            iov.iov_len = len - sent;
        } else {
            iov.iov_base = &dummyByte;
            iov.iov_len = 1;
        }

        struct msghdr msg{};
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;

        std::vector<uint8_t> ctrlBuf;
        if (fdsPending) {
            const size_t fdBytes = fds.size() * sizeof(int);
            ctrlBuf.assign(CMSG_SPACE(fdBytes), 0);
            msg.msg_control = ctrlBuf.data();
            msg.msg_controllen = ctrlBuf.size();

            struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
            cmsg->cmsg_level = SOL_SOCKET;
            cmsg->cmsg_type = SCM_RIGHTS;
            cmsg->cmsg_len = CMSG_LEN(fdBytes);
            std::memcpy(CMSG_DATA(cmsg), fds.data(), fdBytes);
        }

        const ssize_t n = sendmsg(sockFd, &msg, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
            err = std::string("sendmsg failed: ") + std::strerror(errno);
            return false;
        }
        if (n == 0) {
            err = "sendmsg returned 0";
            return false;
        }
        if (sent < len) {
            sent += static_cast<size_t>(n);
        }
        fdsPending = false;
    }
    return true;
}

bool recvExact(int sockFd,
               uint8_t* dst,
               size_t len,
               std::chrono::steady_clock::time_point deadline,
               const std::atomic<bool>* cancelFlag,
               bool& timedOut,
               bool& cancelled,
               bool& eofReached,
               std::string& err) {
    timedOut = false;
    cancelled = false;
    eofReached = false;
    size_t got = 0;
    while (got < len) {
        if (!waitForEvent(sockFd, POLLIN, deadline, cancelFlag, timedOut, cancelled, err)) {
            return false;
        }
        const ssize_t n = recv(sockFd, dst + got, len - got, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
            err = std::string("recv failed: ") + std::strerror(errno);
            return false;
        }
        if (n == 0) {
            eofReached = true;
            err = "Helper closed socket before completing response frame";
            return false;
        }
        got += static_cast<size_t>(n);
    }
    return true;
}

void killAndReap(pid_t pid, bool forceKill, long& outPeakRssKb) {
    if (pid <= 0) return;
    if (forceKill) {
        kill(pid, SIGKILL);
    }
    int status = 0;
    struct rusage ru{};
    for (;;) {
        const pid_t w = wait4(pid, &status, 0, &ru);
        if (w < 0 && errno == EINTR) continue;
        if (w == pid) {
            outPeakRssKb = ru.ru_maxrss;
        }
        break;
    }
}

bool waitReapWithDeadline(pid_t pid,
                          std::chrono::steady_clock::time_point deadline,
                          long& outPeakRssKb) {
    if (pid <= 0) return true;
    int status = 0;
    struct rusage ru{};
    for (;;) {
        const pid_t w = wait4(pid, &status, WNOHANG, &ru);
        if (w == pid) {
            outPeakRssKb = ru.ru_maxrss;
            return true;
        }
        if (w < 0) {
            if (errno == EINTR) continue;
            return true;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        struct timespec ts{0, 5000000};  // 5 ms
        nanosleep(&ts, nullptr);
    }
}

}  // namespace

VerifierRunResult runSigVerifierRawFrame(const VerifierRunOptions& options,
                                         const std::vector<uint8_t>& rawFrame,
                                         const std::vector<int>& fdsToSend) {
    VerifierRunResult result{};
    const auto startTime = std::chrono::steady_clock::now();
    const int timeoutMs = (options.timeoutMs > 0) ? options.timeoutMs : kDefaultVerifierTimeoutMs;
    const auto deadline = startTime + std::chrono::milliseconds(timeoutMs);

    auto finishTiming = [&]() {
        const auto endTime = std::chrono::steady_clock::now();
        result.elapsedMs = std::chrono::duration<double, std::milli>(endTime - startTime).count();
    };

    if (options.cancelFlag != nullptr && options.cancelFlag->load(std::memory_order_acquire)) {
        result.status = RunnerStatus::Cancelled;
        result.errorMessage = "Verification cancelled before spawning helper";
        finishTiming();
        return result;
    }

    if (options.helperPath.empty()) {
        result.status = RunnerStatus::SpawnFailed;
        result.errorMessage = "helperPath is empty";
        finishTiming();
        return result;
    }

    int sv[2] = {-1, -1};
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) {
        result.status = RunnerStatus::SocketSetupFailed;
        result.errorMessage = std::string("socketpair failed: ") + std::strerror(errno);
        finishTiming();
        return result;
    }
    UniqueFd parentSock(sv[0]);
    UniqueFd childSock(sv[1]);

    // Ensure childSock != kChildSocketFd so posix_spawn_file_actions_adddup2 always clears FD_CLOEXEC.
    if (childSock.get() == kChildSocketFd) {
        const int dupFd = fcntl(childSock.get(), F_DUPFD_CLOEXEC, kChildSocketFd + 1);
        if (dupFd < 0) {
            result.status = RunnerStatus::SocketSetupFailed;
            result.errorMessage = std::string("fcntl(F_DUPFD_CLOEXEC) failed: ") + std::strerror(errno);
            finishTiming();
            return result;
        }
        childSock.reset(dupFd);
    }

    // Set parent socket non-blocking so send/recv obey poll deadlines strictly.
    const int pFlags = fcntl(parentSock.get(), F_GETFL, 0);
    if (pFlags < 0 || fcntl(parentSock.get(), F_SETFL, pFlags | O_NONBLOCK) != 0) {
        result.status = RunnerStatus::SocketSetupFailed;
        result.errorMessage = std::string("fcntl(O_NONBLOCK) failed: ") + std::strerror(errno);
        finishTiming();
        return result;
    }

    posix_spawn_file_actions_t actions{};
    if (posix_spawn_file_actions_init(&actions) != 0) {
        result.status = RunnerStatus::SpawnFailed;
        result.errorMessage = "posix_spawn_file_actions_init failed";
        finishTiming();
        return result;
    }

    struct ActionsGuard {
        posix_spawn_file_actions_t* a;
        ~ActionsGuard() { posix_spawn_file_actions_destroy(a); }
    } actionsGuard{&actions};

    if (posix_spawn_file_actions_adddup2(&actions, childSock.get(), kChildSocketFd) != 0) {
        result.status = RunnerStatus::SpawnFailed;
        result.errorMessage = "posix_spawn_file_actions_adddup2 failed";
        finishTiming();
        return result;
    }

    std::vector<std::string> argStrings;
    argStrings.push_back(options.helperPath);
    argStrings.push_back("--socket-fd");
    argStrings.push_back(std::to_string(kChildSocketFd));
    for (const auto& extra : options.extraArgs) {
        argStrings.push_back(extra);
    }
    std::vector<char*> argv;
    argv.reserve(argStrings.size() + 1);
    for (auto& s : argStrings) {
        argv.push_back(s.data());
    }
    argv.push_back(nullptr);

    pid_t childPid = -1;
    const int spawnErr = posix_spawn(&childPid, options.helperPath.c_str(), &actions, nullptr, argv.data(), environ);
    // Close parent's copy of child socket immediately regardless of posix_spawn outcome.
    childSock.reset();

    if (spawnErr != 0) {
        result.status = RunnerStatus::SpawnFailed;
        result.errorMessage = std::string("posix_spawn failed: ") + std::strerror(spawnErr);
        finishTiming();
        return result;
    }
    result.helperPid = childPid;

    bool timedOut = false;
    bool cancelled = false;
    std::string ioErr;
    if (!sendAllWithFds(parentSock.get(), rawFrame.data(), rawFrame.size(), fdsToSend, deadline,
                        options.cancelFlag, timedOut, cancelled, ioErr)) {
        parentSock.reset();
        killAndReap(childPid, true, result.helperPeakRssKb);
        if (cancelled) {
            result.status = RunnerStatus::Cancelled;
            result.errorMessage = "Cancelled while sending request to verifier helper";
        } else {
            result.status = timedOut ? RunnerStatus::TimedOut : RunnerStatus::SendFailed;
            result.errorMessage = timedOut ? "Timed out sending request to verifier helper" : ioErr;
        }
        finishTiming();
        return result;
    }

    // Signal EOF on our write side so a helper reading a truncated frame fails fast instead of blocking.
    shutdown(parentSock.get(), SHUT_WR);

    uint8_t respHeader[kVerifierFrameHeaderBytes]{};
    bool eofReached = false;
    if (!recvExact(parentSock.get(), respHeader, sizeof(respHeader), deadline,
                   options.cancelFlag, timedOut, cancelled, eofReached, ioErr)) {
        parentSock.reset();
        killAndReap(childPid, true, result.helperPeakRssKb);
        if (cancelled) {
            result.status = RunnerStatus::Cancelled;
            result.errorMessage = "Cancelled while waiting for verifier helper response header";
        } else if (timedOut) {
            result.status = RunnerStatus::TimedOut;
            result.errorMessage = "Timed out waiting for verifier helper response header";
        } else {
            result.status = eofReached ? RunnerStatus::HelperExitedUnexpectedly : RunnerStatus::ReceiveFailed;
            result.errorMessage = ioErr;
        }
        finishTiming();
        return result;
    }

    uint32_t respPayloadLen = 0;
    const VerifierErrorCode hdrRc = decodeVerifierResponseHeader(respHeader, sizeof(respHeader), respPayloadLen);
    if (hdrRc != VerifierErrorCode::Ok) {
        parentSock.reset();
        killAndReap(childPid, true, result.helperPeakRssKb);
        result.status = RunnerStatus::ProtocolError;
        result.errorMessage = "Invalid response frame header from verifier helper";
        finishTiming();
        return result;
    }

    std::vector<uint8_t> respPayload(respPayloadLen);
    if (!recvExact(parentSock.get(), respPayload.data(), respPayload.size(), deadline,
                   options.cancelFlag, timedOut, cancelled, eofReached, ioErr)) {
        parentSock.reset();
        killAndReap(childPid, true, result.helperPeakRssKb);
        if (cancelled) {
            result.status = RunnerStatus::Cancelled;
            result.errorMessage = "Cancelled while waiting for verifier helper response payload";
        } else if (timedOut) {
            result.status = RunnerStatus::TimedOut;
            result.errorMessage = "Timed out waiting for verifier helper response payload";
        } else {
            result.status = eofReached ? RunnerStatus::HelperExitedUnexpectedly : RunnerStatus::ReceiveFailed;
            result.errorMessage = ioErr;
        }
        finishTiming();
        return result;
    }

    // Close socket cleanly so the helper sees EOF and exits promptly; reap under short grace window, then SIGKILL.
    parentSock.reset();
    const auto reapDeadline = std::min(deadline, std::chrono::steady_clock::now() + std::chrono::milliseconds(250));
    if (!waitReapWithDeadline(childPid, reapDeadline, result.helperPeakRssKb)) {
        killAndReap(childPid, true, result.helperPeakRssKb);
    }

    const VerifierErrorCode decRc = decodeVerifierResponsePayload(respPayload.data(), respPayload.size(), result.response);
    if (decRc != VerifierErrorCode::Ok) {
        result.status = RunnerStatus::ProtocolError;
        result.errorMessage = "Malformed response payload from verifier helper";
        finishTiming();
        return result;
    }

    result.status = RunnerStatus::Ok;
    finishTiming();
    return result;
}

VerifierRunResult runSigVerifierOnce(const VerifierRunOptions& options,
                                     const VerifierRequest& request,
                                     int caBundleFd) {
    VerifierRunResult result{};
    std::vector<uint8_t> frame;
    if (!encodeVerifierRequestFrame(request, frame)) {
        result.status = RunnerStatus::InvalidRequest;
        result.errorMessage = "Request failed local frame encoding validation";
        return result;
    }
    std::vector<int> fds;
    if (caBundleFd >= 0) {
        fds.push_back(caBundleFd);
    }
    return runSigVerifierRawFrame(options, frame, fds);
}

std::string queryVerifierDefaultCaPath(const std::string& helperPath, int timeoutMs) {
    if (helperPath.empty()) {
        return {};
    }
    const int effTimeoutMs = (timeoutMs > 0) ? timeoutMs : 2000;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(effTimeoutMs);

    int pipeFds[2] = {-1, -1};
#ifdef __linux__
    if (pipe2(pipeFds, O_CLOEXEC) != 0) {
        return {};
    }
#else
    if (pipe(pipeFds) != 0) {
        return {};
    }
    fcntl(pipeFds[0], F_SETFD, FD_CLOEXEC);
    fcntl(pipeFds[1], F_SETFD, FD_CLOEXEC);
#endif
    UniqueFd readEnd(pipeFds[0]);
    UniqueFd writeEnd(pipeFds[1]);

    const int rFlags = fcntl(readEnd.get(), F_GETFL, 0);
    if (rFlags < 0 || fcntl(readEnd.get(), F_SETFL, rFlags | O_NONBLOCK) != 0) {
        return {};
    }

    posix_spawn_file_actions_t actions{};
    if (posix_spawn_file_actions_init(&actions) != 0) {
        return {};
    }
    struct ActionsGuard {
        posix_spawn_file_actions_t* a;
        ~ActionsGuard() { posix_spawn_file_actions_destroy(a); }
    } actionsGuard{&actions};

    if (posix_spawn_file_actions_adddup2(&actions, writeEnd.get(), STDOUT_FILENO) != 0) {
        return {};
    }

    std::string arg0 = helperPath;
    std::string arg1 = "--default-ca-path";
    char* argv[] = {arg0.data(), arg1.data(), nullptr};

    pid_t childPid = -1;
    const int spawnErr = posix_spawn(&childPid, helperPath.c_str(), &actions, nullptr, argv, environ);
    writeEnd.reset();
    if (spawnErr != 0) {
        return {};
    }

    constexpr size_t kMaxPathOutputBytes = 4096;
    std::string out;
    char buf[512]{};
    bool timedOut = false;
    bool cancelled = false;
    std::string ioErr;

    while (out.size() < kMaxPathOutputBytes) {
        if (!waitForEvent(readEnd.get(), POLLIN, deadline, nullptr, timedOut, cancelled, ioErr)) {
            break;
        }
        const ssize_t n = read(readEnd.get(), buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            break;
        }
        if (n == 0) {
            break;
        }
        const size_t take = std::min<size_t>(static_cast<size_t>(n), kMaxPathOutputBytes - out.size());
        out.append(buf, take);
    }

    readEnd.reset();
    long dummyRss = 0;
    if (timedOut || !waitReapWithDeadline(childPid, deadline, dummyRss)) {
        killAndReap(childPid, true, dummyRss);
        return {};
    }

    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) {
        out.pop_back();
    }
    return out;
}

}  // namespace pdf::sig

#endif  // __unix__
