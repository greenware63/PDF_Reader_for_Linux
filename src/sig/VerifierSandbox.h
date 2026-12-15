#pragma once

#include <string>

namespace pdf::sig {

enum class SandboxStage {
    Full,
    RlimitsAndNoNewPrivsOnly,
    LandlockOnly,
};

// Closes all inherited file descriptors except `keepSocketFd` (and stdio 0/1/2 when `keepStdio` is true).
void closeInheritedFdsExcept(int keepSocketFd, bool keepStdio);

// Applies PR_SET_PDEATHSIG, PR_SET_DUMPABLE(0), RLIMIT_CORE/AS/CPU/NOFILE, PR_SET_NO_NEW_PRIVS,
// an empty Landlock ruleset (no filesystem access at all), and a strict seccomp allowlist
// (default SECCOMP_RET_KILL_PROCESS).
bool applyVerifierSandbox(int keepSocketFd,
                          bool keepStdio,
                          SandboxStage stage,
                          std::string& outError);

// Runs the deterministic `--isolation-selftest` proving NO_NEW_PRIVS, rlimits,
// empty Landlock filesystem denial, seccomp kill on open/socket/connect/execve/ptrace,
// and a positive control proving OpenSSL crypto + FD I/O succeeds inside the sandbox.
int runVerifierIsolationSelftest();

}  // namespace pdf::sig
