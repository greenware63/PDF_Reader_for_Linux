#pragma once

#include "sig/VerifierProtocol.h"

#include <cstdint>
#include <vector>

namespace pdf::sig {

// Initializes OpenSSL without loading any config file and warms up providers,
// digests, ASN.1/CMS/TS objects, and CSPRNG BEFORE the sandbox is applied.
bool warmupOpenSslForSandbox();

// Verifies a single signature request purely from the CMS DER bytes, caller-computed
// digests, evaluation time, and in-memory PEM CA bundle bytes (never reads files or
// document bytes). Runs scanDerBounds() before OpenSSL touches any untrusted input.
VerifierResponse verifyCmsRequest(const VerifierRequest& request,
                                  const std::vector<uint8_t>& caBundlePemBytes);

}  // namespace pdf::sig
