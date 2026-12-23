#pragma once

#include "sig/VerifierProtocol.h"

#include <cstdint>
#include <functional>
#include <string>

namespace pdf::sig {

enum class CaBundleSource {
    None,
    EnvSslCertFile,
    HelperDefaultPath,
    FallbackDebianUbuntu,  // /etc/ssl/certs/ca-certificates.crt
    FallbackRedHatFedora,  // /etc/pki/tls/certs/ca-bundle.crt
    FallbackSslCertPem,    // /etc/ssl/cert.pem
    FallbackPkiCertPem,    // /etc/pki/tls/cert.pem
};

struct CaBundleProbeResult {
    bool exists = false;
    bool isRegularFile = false;
    uint64_t sizeBytes = 0;
};

struct CaBundleEnv {
    std::string sslCertFile;
};

struct CaBundleDiscoveryResult {
    bool found = false;
    std::string path;
    CaBundleSource source = CaBundleSource::None;
    uint64_t sizeBytes = 0;
};

using CaBundleProbeFn = std::function<CaBundleProbeResult(const std::string&)>;

// Pure, Qt-free CA bundle discovery (T60; docs/SIGNATURE_VERIFICATION_RFC.md Decision 6).
// Returns the first usable path in strict precedence order:
//   1. env.sslCertFile (`SSL_CERT_FILE`)
//   2. helperDefaultPath (from `pdf_sig_verifier --default-ca-path`)
//   3. /etc/ssl/certs/ca-certificates.crt
//   4. /etc/pki/tls/certs/ca-bundle.crt
//   5. /etc/ssl/cert.pem
//   6. /etc/pki/tls/cert.pem
// A path is usable only if exists && isRegularFile && sizeBytes > 0 && sizeBytes <= kMaxCaBundleBytes (4 MiB).
CaBundleDiscoveryResult discoverCaBundle(const CaBundleEnv& env,
                                         const std::string& helperDefaultPath,
                                         const CaBundleProbeFn& existsFn);

// Default filesystem probe (follows symlinks via stat(), verifying a regular file).
CaBundleProbeResult probeCaBundleFileOnDisk(const std::string& path);

// Returns a concise human-readable label identifying which source won.
const char* caBundleSourceLabel(CaBundleSource source) noexcept;

}  // namespace pdf::sig
