#pragma once

#include "sig/VerifierProtocol.h"

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#ifdef __unix__
#include <sys/types.h>
#endif

namespace pdf::sig {

inline constexpr int kDefaultVerifierTimeoutMs = 5000;

struct VerifierRunOptions {
    std::string helperPath;
    int timeoutMs = kDefaultVerifierTimeoutMs;
    std::vector<std::string> extraArgs;
    const std::atomic<bool>* cancelFlag = nullptr;
};

enum class RunnerStatus {
    Ok,
    InvalidRequest,
    SocketSetupFailed,
    SpawnFailed,
    SendFailed,
    ReceiveFailed,
    TimedOut,
    Cancelled,
    ProtocolError,
    HelperExitedUnexpectedly,
};

struct VerifierRunResult {
    RunnerStatus status = RunnerStatus::SpawnFailed;
    VerifierResponse response;
    std::string errorMessage;
    double elapsedMs = 0.0;
    long helperPeakRssKb = 0;
#ifdef __unix__
    pid_t helperPid = -1;
#endif
};

// Spawns `pdf_sig_verifier` via `posix_spawn`, sends one framed request (plus optional CA-bundle
// descriptor via SCM_RIGHTS), reads the framed response under a monotonic wall-clock timeout,
// kills the helper on timeout, reaps it, and closes every descriptor on all paths.
// The caller retains ownership of `caBundleFd` (pass -1 if none).
VerifierRunResult runSigVerifierOnce(const VerifierRunOptions& options,
                                     const VerifierRequest& request,
                                     int caBundleFd = -1);

// Low-level helper that spawns `pdf_sig_verifier` and sends raw frame bytes + arbitrary ancillary
// FDs (`fdsToSend`), used by frame-hardening tests to verify fail-closed error responses.
// The caller retains ownership of all FDs in `fdsToSend`.
VerifierRunResult runSigVerifierRawFrame(const VerifierRunOptions& options,
                                         const std::vector<uint8_t>& rawFrame,
                                         const std::vector<int>& fdsToSend = {});

// Spawns `pdf_sig_verifier --default-ca-path` under a bounded wall-clock timeout and returns
// OpenSSL's compiled-in default CA certificate file path (empty string on failure/timeout).
std::string queryVerifierDefaultCaPath(const std::string& helperPath,
                                       int timeoutMs = 2000);

}  // namespace pdf::sig
