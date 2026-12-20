#include "sig/CaBundleDiscovery.h"

#include <array>
#include <sys/stat.h>

namespace pdf::sig {
namespace {

struct FallbackCandidate {
    const char* path;
    CaBundleSource source;
};

constexpr std::array<FallbackCandidate, 4> kFallbackCaPaths = {{
    {"/etc/ssl/certs/ca-certificates.crt", CaBundleSource::FallbackDebianUbuntu},
    {"/etc/pki/tls/certs/ca-bundle.crt", CaBundleSource::FallbackRedHatFedora},
    {"/etc/ssl/cert.pem", CaBundleSource::FallbackSslCertPem},
    {"/etc/pki/tls/cert.pem", CaBundleSource::FallbackPkiCertPem},
}};

bool isUsableProbe(const CaBundleProbeResult& probe) noexcept {
    return probe.exists &&
           probe.isRegularFile &&
           probe.sizeBytes > 0 &&
           probe.sizeBytes <= kMaxCaBundleBytes;
}

}  // namespace

CaBundleDiscoveryResult discoverCaBundle(const CaBundleEnv& env,
                                         const std::string& helperDefaultPath,
                                         const CaBundleProbeFn& existsFn) {
    CaBundleDiscoveryResult result{};
    if (!existsFn) {
        return result;
    }

    auto tryCandidate = [&](const std::string& candidatePath, CaBundleSource source) -> bool {
        if (candidatePath.empty()) {
            return false;
        }
        const CaBundleProbeResult probe = existsFn(candidatePath);
        if (!isUsableProbe(probe)) {
            return false;
        }
        result.found = true;
        result.path = candidatePath;
        result.source = source;
        result.sizeBytes = probe.sizeBytes;
        return true;
    };

    if (tryCandidate(env.sslCertFile, CaBundleSource::EnvSslCertFile)) {
        return result;
    }
    if (tryCandidate(helperDefaultPath, CaBundleSource::HelperDefaultPath)) {
        return result;
    }
    for (const auto& fb : kFallbackCaPaths) {
        if (tryCandidate(fb.path, fb.source)) {
            return result;
        }
    }

    return result;
}

CaBundleProbeResult probeCaBundleFileOnDisk(const std::string& path) {
    CaBundleProbeResult out{};
    if (path.empty()) {
        return out;
    }
#ifdef _WIN32
    std::string probePath = path;
    while (probePath.size() > 3 &&
           (probePath.back() == '\\' || probePath.back() == '/')) {
        probePath.pop_back();
    }
    struct _stat64 st{};
    if (_stat64(probePath.c_str(), &st) != 0) {
        return out;
    }
    out.exists = true;
    out.isRegularFile = ((st.st_mode & _S_IFMT) == _S_IFREG);
    out.sizeBytes = (st.st_size >= 0) ? static_cast<uint64_t>(st.st_size) : 0ULL;
#else
    struct stat st{};
    if (stat(path.c_str(), &st) != 0) {
        return out;
    }
    out.exists = true;
    out.isRegularFile = S_ISREG(st.st_mode);
    out.sizeBytes = (st.st_size >= 0) ? static_cast<uint64_t>(st.st_size) : 0ULL;
#endif
    return out;
}

const char* caBundleSourceLabel(CaBundleSource source) noexcept {
    switch (source) {
        case CaBundleSource::None:
            return "None";
        case CaBundleSource::EnvSslCertFile:
            return "SSL_CERT_FILE";
        case CaBundleSource::HelperDefaultPath:
            return "OpenSSL default path";
        case CaBundleSource::FallbackDebianUbuntu:
            return "System fallback (/etc/ssl/certs/ca-certificates.crt)";
        case CaBundleSource::FallbackRedHatFedora:
            return "System fallback (/etc/pki/tls/certs/ca-bundle.crt)";
        case CaBundleSource::FallbackSslCertPem:
            return "System fallback (/etc/ssl/cert.pem)";
        case CaBundleSource::FallbackPkiCertPem:
            return "System fallback (/etc/pki/tls/cert.pem)";
    }
    return "None";
}

}  // namespace pdf::sig
