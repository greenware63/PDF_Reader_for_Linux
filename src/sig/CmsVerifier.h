#pragma once

#include "sig/VerifierProtocol.h"

#include <cstdint>
#include <string>
#include <vector>

namespace pdf::sig {

// Returns the runtime OpenSSL library version string (e.g. "OpenSSL 3.0.13 30 Jan 2024").
std::string verifierOpenSslVersionString();

// Returns OpenSSL's compiled-in default certificate file path (`X509_get_default_cert_file()`).
std::string verifierDefaultCaFilePath();

// Initializes OpenSSL without loading any config file and warms up providers,
// digests, ASN.1/CMS/TS objects, and CSPRNG BEFORE the sandbox is applied.
bool warmupOpenSslForSandbox();

// Verifies a single signature request purely from the CMS DER bytes, caller-computed
// digests, evaluation time, and in-memory PEM CA bundle bytes (never reads files or
// document bytes). Runs scanDerBounds() before OpenSSL touches any untrusted input.
VerifierResponse verifyCmsRequest(const VerifierRequest& request,
                                  const std::vector<uint8_t>& caBundlePemBytes);

}  // namespace pdf::sig
