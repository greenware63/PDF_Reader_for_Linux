#include "VerifierSandbox.h"

#include "CmsVerifier.h"

#include <openssl/evp.h>
#include <openssl/rand.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#ifdef __linux__
#include <dirent.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#if __has_include(<linux/audit.h>)
#include <linux/audit.h>
#endif
#if __has_include(<linux/seccomp.h>) && __has_include(<linux/filter.h>)
#include <linux/filter.h>
#include <linux/seccomp.h>
#define PDF_SIG_VERIFIER_HAS_SECCOMP 1
#endif
#if __has_include(<linux/landlock.h>)
#include <linux/landlock.h>
#define PDF_SIG_VERIFIER_HAS_LANDLOCK 1
#endif

#if defined(__SANITIZE_ADDRESS__)
#define PDF_SIG_VERIFIER_ASAN_BUILD 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define PDF_SIG_VERIFIER_ASAN_BUILD 1
#endif
#endif

#ifdef PDF_SIG_VERIFIER_ASAN_BUILD
// LSan's exit scan spawns a tracer that calls ptrace(), which our seccomp allowlist
// kills with SIGSYS. Opt out of LSan inside the sandboxed helper; single-process fuzz
// and unit suites still run with full LSan leak detection.
extern "C" __attribute__((used, visibility("default"))) int __lsan_is_turned_off() { return 1; }
#endif

#ifndef AUDIT_ARCH_X86_64
#define AUDIT_ARCH_X86_64 0xc000003e
#endif
#ifndef AUDIT_ARCH_AARCH64
#define AUDIT_ARCH_AARCH64 0xc00000b7
#endif
#ifndef AUDIT_ARCH_ARM
#define AUDIT_ARCH_ARM 0x40000028
#endif
#ifndef AUDIT_ARCH_I386
#define AUDIT_ARCH_I386 0x40000003
#endif

#if defined(__x86_64__)
#define VERIFIER_SECCOMP_ARCH AUDIT_ARCH_X86_64
#elif defined(__aarch64__)
#define VERIFIER_SECCOMP_ARCH AUDIT_ARCH_AARCH64
#elif defined(__arm__)
#define VERIFIER_SECCOMP_ARCH AUDIT_ARCH_ARM
#elif defined(__i386__)
#define VERIFIER_SECCOMP_ARCH AUDIT_ARCH_I386
#endif

#ifndef SECCOMP_RET_KILL_PROCESS
#define SECCOMP_RET_KILL_PROCESS 0x80000000U
#endif
#ifndef SECCOMP_RET_ALLOW
#define SECCOMP_RET_ALLOW 0x7fff0000U
#endif
#endif  // __linux__

namespace pdf::sig {
namespace {

constexpr rlim_t kVerifierRlimitAsBytes = 256ULL * 1024ULL * 1024ULL;  // 256 MiB
constexpr rlim_t kVerifierRlimitCpuSec = 10;                           // 10 s
constexpr rlim_t kVerifierRlimitNofile = 32;                           // small descriptor cap

#ifdef __linux__

bool setLimitChecked(int resource, rlim_t soft, rlim_t hard, const char* name, std::string& err) {
    struct rlimit rl{};
    rl.rlim_cur = soft;
    rl.rlim_max = hard;
    if (setrlimit(resource, &rl) != 0) {
        err = std::string("setrlimit(") + name + ") failed: " + std::strerror(errno);
        return false;
    }
    return true;
}

bool applyPdeathsigRlimitsAndNoNewPrivs(std::string& err) {
    const pid_t parentPid = getppid();
    if (prctl(PR_SET_PDEATHSIG, SIGKILL) != 0) {
        err = std::string("PR_SET_PDEATHSIG failed: ") + std::strerror(errno);
        return false;
    }
    if (getppid() != parentPid) {
        err = "Parent exited before PR_SET_PDEATHSIG took effect";
        return false;
    }

    if (prctl(PR_SET_DUMPABLE, 0) != 0) {
        err = std::string("PR_SET_DUMPABLE failed: ") + std::strerror(errno);
        return false;
    }
    if (!setLimitChecked(RLIMIT_CORE, 0, 0, "RLIMIT_CORE", err)) {
        return false;
    }

#ifndef PDF_SIG_VERIFIER_ASAN_BUILD
    if (!setLimitChecked(RLIMIT_AS, kVerifierRlimitAsBytes, kVerifierRlimitAsBytes, "RLIMIT_AS", err)) {
        return false;
    }
#endif

    if (signal(SIGXCPU, [](int) { _exit(70); }) == SIG_ERR) {
        err = "Installing SIGXCPU handler failed";
        return false;
    }
    if (!setLimitChecked(RLIMIT_CPU, kVerifierRlimitCpuSec, kVerifierRlimitCpuSec, "RLIMIT_CPU", err)) {
        return false;
    }

    if (!setLimitChecked(RLIMIT_NOFILE, kVerifierRlimitNofile, kVerifierRlimitNofile, "RLIMIT_NOFILE", err)) {
        return false;
    }

    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
        err = std::string("PR_SET_NO_NEW_PRIVS failed: ") + std::strerror(errno);
        return false;
    }
    return true;
}

bool applyEmptyLandlockRuleset(std::string& err) {
#if defined(PDF_SIG_VERIFIER_HAS_LANDLOCK) && \
    defined(LANDLOCK_CREATE_RULESET_VERSION) && defined(SYS_landlock_create_ruleset) && \
    defined(SYS_landlock_restrict_self)
    const long abi = syscall(SYS_landlock_create_ruleset, nullptr, 0, LANDLOCK_CREATE_RULESET_VERSION);
    if (abi < 1) {
        err = std::string("Landlock unavailable: ") + std::strerror(errno);
        return false;
    }

    landlock_ruleset_attr attr{};
    attr.handled_access_fs =
        LANDLOCK_ACCESS_FS_EXECUTE |
        LANDLOCK_ACCESS_FS_WRITE_FILE |
        LANDLOCK_ACCESS_FS_READ_FILE |
        LANDLOCK_ACCESS_FS_READ_DIR |
        LANDLOCK_ACCESS_FS_REMOVE_DIR |
        LANDLOCK_ACCESS_FS_REMOVE_FILE |
        LANDLOCK_ACCESS_FS_MAKE_CHAR |
        LANDLOCK_ACCESS_FS_MAKE_DIR |
        LANDLOCK_ACCESS_FS_MAKE_REG |
        LANDLOCK_ACCESS_FS_MAKE_SOCK |
        LANDLOCK_ACCESS_FS_MAKE_FIFO |
        LANDLOCK_ACCESS_FS_MAKE_BLOCK |
        LANDLOCK_ACCESS_FS_MAKE_SYM;
#ifdef LANDLOCK_ACCESS_FS_REFER
    if (abi >= 2) attr.handled_access_fs |= LANDLOCK_ACCESS_FS_REFER;
#endif
#ifdef LANDLOCK_ACCESS_FS_TRUNCATE
    if (abi >= 3) attr.handled_access_fs |= LANDLOCK_ACCESS_FS_TRUNCATE;
#endif
#ifdef LANDLOCK_ACCESS_FS_IOCTL_DEV
    if (abi >= 5) attr.handled_access_fs |= LANDLOCK_ACCESS_FS_IOCTL_DEV;
#endif

    // Empty ruleset: zero path rules added -> ALL filesystem access is denied.
    const int rulesetFd = static_cast<int>(syscall(SYS_landlock_create_ruleset, &attr, sizeof(attr), 0));
    if (rulesetFd < 0) {
        err = std::string("landlock_create_ruleset failed: ") + std::strerror(errno);
        return false;
    }
    if (syscall(SYS_landlock_restrict_self, rulesetFd, 0) != 0) {
        const int saved = errno;
        close(rulesetFd);
        err = std::string("landlock_restrict_self failed: ") + std::strerror(saved);
        return false;
    }
    close(rulesetFd);
    return true;
#else
    err = "Build lacks Landlock headers or syscall numbers";
    return false;
#endif
}

bool applyStrictSeccompAllowlist(std::string& err) {
#if defined(PDF_SIG_VERIFIER_HAS_SECCOMP) && defined(PR_SET_SECCOMP) && defined(SECCOMP_MODE_FILTER)
    std::vector<sock_filter> bpf;
    std::vector<size_t> jumpsToAllow;
    std::vector<size_t> jumpsToKill;

    auto setOffset8 = [&](size_t fromIdx, size_t toIdx, bool isTrue) -> bool {
        if (toIdx <= fromIdx) {
            err = "Invalid backward seccomp BPF jump";
            return false;
        }
        const size_t dist = toIdx - (fromIdx + 1);
        if (dist > 255) {
            err = "Seccomp BPF jump offset > 255";
            return false;
        }
        if (isTrue) {
            bpf[fromIdx].jt = static_cast<__u8>(dist);
        } else {
            bpf[fromIdx].jf = static_cast<__u8>(dist);
        }
        return true;
    };

    auto allowSyscall = [&](uint32_t nr) {
        jumpsToAllow.push_back(bpf.size());
        bpf.push_back(sock_filter{BPF_JMP | BPF_JEQ | BPF_K, 0, 0, nr});
    };

#if defined(VERIFIER_SECCOMP_ARCH)
    bpf.push_back(sock_filter{BPF_LD | BPF_W | BPF_ABS, 0, 0,
                              static_cast<__u32>(offsetof(struct seccomp_data, arch))});
    const size_t archCheck = bpf.size();
    bpf.push_back(sock_filter{BPF_JMP | BPF_JEQ | BPF_K, 0, 0, VERIFIER_SECCOMP_ARCH});
#endif

    // Load syscall number.
    bpf.push_back(sock_filter{BPF_LD | BPF_W | BPF_ABS, 0, 0,
                              static_cast<__u32>(offsetof(struct seccomp_data, nr))});

#if defined(__x86_64__)
    // Kill x32 ABI syscalls (bit 30 set).
    jumpsToKill.push_back(bpf.size());
    bpf.push_back(sock_filter{BPF_JMP | BPF_JGE | BPF_K, 0, 0, 0x40000000U});
#endif

    // Strict allowlist: I/O on inherited FDs, memory management, futex, clock, getrandom, exit.
    // Explicitly absent: open, openat, openat2, creat, socket, connect, bind, listen, accept,
    // execve, execveat, ptrace, fork, clone, clone3, bpf, unshare, setns, io_uring_*.
#ifdef __NR_read
    allowSyscall(__NR_read);
#endif
#ifdef __NR_pread64
    allowSyscall(__NR_pread64);
#endif
#ifdef __NR_write
    allowSyscall(__NR_write);
#endif
#ifdef __NR_writev
    allowSyscall(__NR_writev);
#endif
#ifdef __NR_close
    allowSyscall(__NR_close);
#endif
#ifdef __NR_fstat
    allowSyscall(__NR_fstat);
#endif
#ifdef __NR_lseek
    allowSyscall(__NR_lseek);
#endif
#ifdef __NR_recvmsg
    allowSyscall(__NR_recvmsg);
#endif
#ifdef __NR_sendmsg
    allowSyscall(__NR_sendmsg);
#endif
#ifdef __NR_recvfrom
    allowSyscall(__NR_recvfrom);
#endif
#ifdef __NR_sendto
    allowSyscall(__NR_sendto);
#endif
#ifdef __NR_poll
    allowSyscall(__NR_poll);
#endif
#ifdef __NR_ppoll
    allowSyscall(__NR_ppoll);
#endif
#ifdef __NR_brk
    allowSyscall(__NR_brk);
#endif
#ifdef __NR_mmap
    allowSyscall(__NR_mmap);
#endif
#ifdef __NR_munmap
    allowSyscall(__NR_munmap);
#endif
#ifdef __NR_mprotect
    allowSyscall(__NR_mprotect);
#endif
#ifdef __NR_mremap
    allowSyscall(__NR_mremap);
#endif
#ifdef __NR_madvise
    allowSyscall(__NR_madvise);
#endif
#ifdef __NR_futex
    allowSyscall(__NR_futex);
#endif
#ifdef __NR_clock_gettime
    allowSyscall(__NR_clock_gettime);
#endif
#ifdef __NR_gettimeofday
    allowSyscall(__NR_gettimeofday);
#endif
#ifdef __NR_time
    allowSyscall(__NR_time);
#endif
#ifdef __NR_getrandom
    allowSyscall(__NR_getrandom);
#endif
#ifdef __NR_rt_sigreturn
    allowSyscall(__NR_rt_sigreturn);
#endif
#ifdef __NR_rt_sigprocmask
    allowSyscall(__NR_rt_sigprocmask);
#endif
#ifdef __NR_rt_sigaction
    allowSyscall(__NR_rt_sigaction);
#endif
#ifdef __NR_sigaltstack
    allowSyscall(__NR_sigaltstack);
#endif
#ifdef __NR_getpid
    allowSyscall(__NR_getpid);
#endif
#ifdef __NR_gettid
    allowSyscall(__NR_gettid);
#endif
#ifdef __NR_sched_yield
    allowSyscall(__NR_sched_yield);
#endif
#ifdef __NR_rseq
    allowSyscall(__NR_rseq);
#endif
#ifdef __NR_exit
    allowSyscall(__NR_exit);
#endif
#ifdef __NR_exit_group
    allowSyscall(__NR_exit_group);
#endif
#ifdef PDF_SIG_VERIFIER_ASAN_BUILD
#ifdef __NR_sched_getaffinity
    allowSyscall(__NR_sched_getaffinity);
#endif
#ifdef __NR_prlimit64
    allowSyscall(__NR_prlimit64);
#endif
#ifdef __NR_getrlimit
    allowSyscall(__NR_getrlimit);
#endif
#ifdef __NR_tgkill
    allowSyscall(__NR_tgkill);
#endif
#endif

    // Default terminal action: KILL_PROCESS for anything not explicitly allowlisted!
    const size_t killIndex = bpf.size();
    bpf.push_back(sock_filter{BPF_RET | BPF_K, 0, 0, SECCOMP_RET_KILL_PROCESS});

    const size_t allowIndex = bpf.size();
    bpf.push_back(sock_filter{BPF_RET | BPF_K, 0, 0, SECCOMP_RET_ALLOW});

#if defined(VERIFIER_SECCOMP_ARCH)
    if (!setOffset8(archCheck, killIndex, false)) return false;
#endif
    for (size_t idx : jumpsToKill) {
        if (!setOffset8(idx, killIndex, true)) return false;
    }
    for (size_t idx : jumpsToAllow) {
        if (!setOffset8(idx, allowIndex, true)) return false;
    }

    struct sock_fprog prog{};
    prog.len = static_cast<unsigned short>(bpf.size());
    prog.filter = bpf.data();
    if (prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog) != 0) {
        err = std::string("prctl(PR_SET_SECCOMP) failed: ") + std::strerror(errno);
        return false;
    }
    return true;
#else
    err = "Build lacks seccomp headers";
    return false;
#endif
}

#endif  // __linux__

}  // namespace

void closeInheritedFdsExcept(int keepSocketFd, bool keepStdio) {
#ifdef __linux__
    std::vector<int> toClose;
    DIR* dir = opendir("/proc/self/fd");
    if (dir != nullptr) {
        const int dirFd = dirfd(dir);
        while (struct dirent* ent = readdir(dir)) {
            if (ent->d_name[0] == '.') continue;
            char* endPtr = nullptr;
            const long fdLong = std::strtol(ent->d_name, &endPtr, 10);
            if (endPtr == ent->d_name || *endPtr != '\0' || fdLong < 0) continue;
            const int fd = static_cast<int>(fdLong);
            if (fd == dirFd || fd == keepSocketFd) continue;
            if (keepStdio && fd <= 2) continue;
#ifdef PDF_SIG_VERIFIER_ASAN_BUILD
            if (fd == 2) continue;
#endif
            toClose.push_back(fd);
        }
        closedir(dir);
    } else {
        struct rlimit rl{};
        long maxFd = 1024;
        if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY && rl.rlim_cur < 4096) {
            maxFd = static_cast<long>(rl.rlim_cur);
        }
        for (int fd = 0; fd < static_cast<int>(maxFd); ++fd) {
            if (fd == keepSocketFd) continue;
            if (keepStdio && fd <= 2) continue;
#ifdef PDF_SIG_VERIFIER_ASAN_BUILD
            if (fd == 2) continue;
#endif
            toClose.push_back(fd);
        }
    }

    for (int fd : toClose) {
        close(fd);
    }
#else
    (void)keepSocketFd;
    (void)keepStdio;
#endif
}

bool applyVerifierSandbox(int keepSocketFd,
                          bool keepStdio,
                          SandboxStage stage,
                          std::string& outError) {
#ifdef __linux__
    closeInheritedFdsExcept(keepSocketFd, keepStdio);

    if (!applyPdeathsigRlimitsAndNoNewPrivs(outError)) {
        return false;
    }
    if (stage == SandboxStage::RlimitsAndNoNewPrivsOnly) {
        return true;
    }

    if (!applyEmptyLandlockRuleset(outError)) {
        return false;
    }
    if (stage == SandboxStage::LandlockOnly) {
        return true;
    }

    if (!applyStrictSeccompAllowlist(outError)) {
        return false;
    }
    return true;
#else
    (void)keepSocketFd;
    (void)keepStdio;
    (void)stage;
    outError = "Verifier sandbox requires Linux";
    return false;
#endif
}

int runVerifierIsolationSelftest() {
    std::cout << "=== PDF SIG VERIFIER ISOLATION SELFTEST ===" << std::endl;
#ifndef __linux__
    std::cout << "[ISOLATION_SELFTEST] platform: SKIPPED (non-Linux)" << std::endl;
    return 0;
#else
    bool allPassed = true;
    auto report = [&](const char* name, bool ok, const char* passLabel, const char* failLabel) {
        if (!ok) allPassed = false;
        std::cout << "[ISOLATION_SELFTEST] " << name << ": " << (ok ? passLabel : failLabel) << std::endl;
    };

    // Probe 1: Verify PR_SET_NO_NEW_PRIVS, PR_SET_DUMPABLE(0), and rlimits.
    {
        std::cout << std::flush;
        const pid_t child = fork();
        if (child == 0) {
            std::string err;
            if (!applyVerifierSandbox(-1, true, SandboxStage::RlimitsAndNoNewPrivsOnly, err)) {
                _exit(10);
            }
            const int nnp = prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0);
            const int dumpable = prctl(PR_GET_DUMPABLE, 0, 0, 0, 0);
            struct rlimit rlCore{}, rlCpu{}, rlNofile{};
            if (getrlimit(RLIMIT_CORE, &rlCore) != 0 ||
                getrlimit(RLIMIT_CPU, &rlCpu) != 0 ||
                getrlimit(RLIMIT_NOFILE, &rlNofile) != 0) {
                _exit(11);
            }
            if (nnp != 1) _exit(12);
            if (dumpable != 0) _exit(13);
            if (rlCore.rlim_cur != 0 || rlCpu.rlim_cur != kVerifierRlimitCpuSec ||
                rlNofile.rlim_cur != kVerifierRlimitNofile) {
                _exit(14);
            }
#ifndef PDF_SIG_VERIFIER_ASAN_BUILD
            struct rlimit rlAs{};
            if (getrlimit(RLIMIT_AS, &rlAs) != 0 || rlAs.rlim_cur != kVerifierRlimitAsBytes) {
                _exit(15);
            }
#endif
            _exit(0);
        }
        int st = 0;
        const bool ok = (child > 0 && waitpid(child, &st, 0) == child &&
                         WIFEXITED(st) && WEXITSTATUS(st) == 0);
        const bool nnpOk = ok || (WIFEXITED(st) && WEXITSTATUS(st) != 12);
        const bool rlOk = ok;
        report("no_new_privs", ok && nnpOk, "ENFORCED", "FAILED");
        report("rlimits", rlOk, "ENFORCED", "FAILED");
    }

    // Probe 2: Empty Landlock ruleset independently blocks filesystem read & write (EACCES).
    {
        auto runLandlockProbe = [](bool testWrite) -> bool {
            std::cout << std::flush;
            const pid_t child = fork();
            if (child == 0) {
                std::string err;
                if (!applyVerifierSandbox(-1, true, SandboxStage::LandlockOnly, err)) {
                    _exit(20);
                }
                int fd = -1;
                if (!testWrite) {
                    fd = open("/etc/passwd", O_RDONLY);
                } else {
                    const std::string p = "/tmp/pdf_sig_verifier_selftest_" + std::to_string(getpid()) + ".tmp";
                    fd = open(p.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
                    if (fd >= 0) {
                        close(fd);
                        unlink(p.c_str());
                        _exit(21);
                    }
                }
                if (fd >= 0) {
                    close(fd);
                    _exit(21);
                }
                _exit((errno == EACCES || errno == EPERM) ? 0 : 22);
            }
            int st = 0;
            return (child > 0 && waitpid(child, &st, 0) == child &&
                    WIFEXITED(st) && WEXITSTATUS(st) == 0);
        };

        report("landlock_read_etc_passwd", runLandlockProbe(false), "BLOCKED", "PERMITTED");
        report("landlock_write_tmp", runLandlockProbe(true), "BLOCKED", "PERMITTED");
    }

    // Probe 3: Full sandbox (Landlock + strict seccomp allowlist) kills disallowed syscalls with SIGSYS.
    {
        auto killedBySigsys = [](void (*probeBody)()) -> bool {
            std::cout << std::flush;
            const pid_t child = fork();
            if (child == 0) {
                std::string err;
                if (!applyVerifierSandbox(-1, true, SandboxStage::Full, err)) {
                    _exit(30);
                }
                probeBody();
                _exit(0);
            }
            int st = 0;
            if (child <= 0 || waitpid(child, &st, 0) != child) return false;
            return WIFSIGNALED(st) && WTERMSIG(st) == SIGSYS;
        };

        report("seccomp_open", killedBySigsys([] {
            (void)open("/etc/passwd", O_RDONLY);
        }), "BLOCKED", "PERMITTED");

        report("seccomp_socket", killedBySigsys([] {
            (void)socket(AF_INET, SOCK_STREAM, 0);
        }), "BLOCKED", "PERMITTED");

        report("seccomp_connect", killedBySigsys([] {
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            (void)connect(3, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
        }), "BLOCKED", "PERMITTED");

        report("seccomp_execve", killedBySigsys([] {
            char* const args[] = {const_cast<char*>("/bin/true"), nullptr};
            char* const envp[] = {nullptr};
            execve("/bin/true", args, envp);
        }), "BLOCKED", "PERMITTED");

        report("seccomp_ptrace", killedBySigsys([] {
            (void)ptrace(PTRACE_TRACEME, 0, nullptr, nullptr);
        }), "BLOCKED", "PERMITTED");
    }

    // Probe 4: Positive control — inside the full sandbox, OpenSSL crypto + getrandom + clock + FD I/O work.
    {
        std::cout << std::flush;
        int pipeFds[2] = {-1, -1};
        bool ok = false;
        if (pipe(pipeFds) == 0) {
            const pid_t child = fork();
            if (child == 0) {
                close(pipeFds[0]);
                std::string err;
                if (!applyVerifierSandbox(pipeFds[1], false, SandboxStage::Full, err)) {
                    _exit(40);
                }
                unsigned char rnd[16]{};
                unsigned char md[EVP_MAX_MD_SIZE]{};
                unsigned int mdLen = 0;
                struct timespec ts{};
                if (RAND_bytes(rnd, sizeof(rnd)) != 1 ||
                    clock_gettime(CLOCK_REALTIME, &ts) != 0 ||
                    EVP_Digest(rnd, sizeof(rnd), md, &mdLen, EVP_sha256(), nullptr) != 1 ||
                    mdLen != 32) {
                    _exit(41);
                }
                const char marker[] = "OK";
                const ssize_t nw = write(pipeFds[1], marker, 2);
                close(pipeFds[1]);
                _exit(nw == 2 ? 0 : 42);
            }
            close(pipeFds[1]);
            char buf[8]{};
            const ssize_t nr = read(pipeFds[0], buf, sizeof(buf));
            close(pipeFds[0]);
            int st = 0;
            if (child > 0 && waitpid(child, &st, 0) == child &&
                WIFEXITED(st) && WEXITSTATUS(st) == 0 && nr == 2 && buf[0] == 'O' && buf[1] == 'K') {
                ok = true;
            }
        }
        report("sandbox_crypto_io", ok, "OK", "FAILED");
    }

    return allPassed ? 0 : 1;
#endif
}

}  // namespace pdf::sig
