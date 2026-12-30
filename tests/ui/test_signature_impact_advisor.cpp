#include "ui/SignatureImpactAdvisor.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace ui;

#define REQUIRE(cond)                                                                         \
    do {                                                                                      \
        if (!(cond)) {                                                                        \
            std::cerr << "ASSERTION FAILED at " << __FILE__ << ":" << __LINE__ << " ("        \
                      << __func__ << "): " << #cond << "\n";                                  \
            std::exit(1);                                                                     \
        }                                                                                     \
    } while (0)

#define REQUIRE_EQ(a, b)                                                                      \
    do {                                                                                      \
        if (!((a) == (b))) {                                                                  \
            std::cerr << "ASSERTION FAILED at " << __FILE__ << ":" << __LINE__ << " ("        \
                      << __func__ << "): " << #a << " != " << #b << "\n";                     \
            std::exit(1);                                                                     \
        }                                                                                     \
    } while (0)

#define REQUIRE_CASE(cond, label)                                                             \
    do {                                                                                      \
        if (!(cond)) {                                                                        \
            std::cerr << "ASSERTION FAILED [" << (label) << "] at " << __FILE__ << ":"        \
                      << __LINE__ << " (" << __func__ << "): " << #cond << "\n";              \
            std::exit(1);                                                                     \
        }                                                                                     \
    } while (0)

bool contains(std::string_view haystack, std::string_view needle) {
    return haystack.find(needle) != std::string_view::npos;
}

bool containsCaseInsensitiveWord(std::string_view haystack, std::string_view word) {
    std::string lowerHay;
    lowerHay.reserve(haystack.size());
    for (unsigned char c : haystack) {
        lowerHay.push_back(static_cast<char>(std::tolower(c)));
    }
    std::string lowerWord;
    lowerWord.reserve(word.size());
    for (unsigned char c : word) {
        lowerWord.push_back(static_cast<char>(std::tolower(c)));
    }
    size_t pos = 0;
    while ((pos = lowerHay.find(lowerWord, pos)) != std::string::npos) {
        const bool leftOk = (pos == 0) || !std::isalnum(static_cast<unsigned char>(lowerHay[pos - 1]));
        const size_t end = pos + lowerWord.size();
        const bool rightOk = (end == lowerHay.size()) || !std::isalnum(static_cast<unsigned char>(lowerHay[end]));
        if (leftOk && rightOk) {
            return true;
        }
        pos += 1;
    }
    return false;
}

const char* opName(SignatureOperationKind op) {
    switch (op) {
        case SignatureOperationKind::SaveInPlace: return "SaveInPlace";
        case SignatureOperationKind::SaveAs: return "SaveAs";
        case SignatureOperationKind::Organize: return "Organize";
        case SignatureOperationKind::Split: return "Split";
        case SignatureOperationKind::ExportFlattened: return "ExportFlattened";
        case SignatureOperationKind::Redaction: return "Redaction";
        case SignatureOperationKind::FirstEdit: return "FirstEdit";
    }
    return "Unknown";
}

constexpr std::array<SignatureOperationKind, kSignatureOperationKindCount> kAllOperations = {
    SignatureOperationKind::SaveInPlace,
    SignatureOperationKind::SaveAs,
    SignatureOperationKind::Organize,
    SignatureOperationKind::Split,
    SignatureOperationKind::ExportFlattened,
    SignatureOperationKind::Redaction,
    SignatureOperationKind::FirstEdit,
};

constexpr std::array<SignatureVerificationState, kSignatureVerificationStateCount> kAllStates = {
    SignatureVerificationState::Complete,
    SignatureVerificationState::Running,
    SignatureVerificationState::Disabled,
    SignatureVerificationState::Unavailable,
    SignatureVerificationState::DocumentChangedOnDisk,
};

void testOperationClassification() {
    std::cout << "[1] Testing operation classification helpers...\n";
    REQUIRE(!isRewriteOperation(SignatureOperationKind::SaveInPlace));
    REQUIRE(!isRewriteOperation(SignatureOperationKind::SaveAs));
    REQUIRE(isRewriteOperation(SignatureOperationKind::Organize));
    REQUIRE(isRewriteOperation(SignatureOperationKind::Split));
    REQUIRE(isRewriteOperation(SignatureOperationKind::ExportFlattened));
    REQUIRE(isRewriteOperation(SignatureOperationKind::Redaction));
    REQUIRE(!isRewriteOperation(SignatureOperationKind::FirstEdit));

    REQUIRE(isIncrementalSaveOperation(SignatureOperationKind::SaveInPlace));
    REQUIRE(isIncrementalSaveOperation(SignatureOperationKind::SaveAs));
    REQUIRE(!isIncrementalSaveOperation(SignatureOperationKind::Organize));
    REQUIRE(!isIncrementalSaveOperation(SignatureOperationKind::Split));
    REQUIRE(!isIncrementalSaveOperation(SignatureOperationKind::ExportFlattened));
    REQUIRE(!isIncrementalSaveOperation(SignatureOperationKind::Redaction));
    REQUIRE(!isIncrementalSaveOperation(SignatureOperationKind::FirstEdit));
}

void testUnsignedNoPrompt() {
    std::cout << "[2] Testing unsigned documents produce no signature prompt across all operations/states...\n";
    for (SignatureOperationKind op : kAllOperations) {
        for (SignatureVerificationState st : kAllStates) {
            for (int badCount : {0, -1}) {
                SignatureImpactSummary s{};
                s.signatureCount = badCount;
                s.intactCount = 1;  // Even if caller left stale breakdown fields, count <= 0 must suppress.
                s.hasCertificationNoChanges = true;
                s.verificationState = st;
                const auto advice = adviseSignatureImpact(op, s);
                REQUIRE(!advice.confirmationRequired);
                REQUIRE(!advice.offerSaveCopy);
                REQUIRE_EQ(advice.severity, SignatureImpactSeverity::Info);
                REQUIRE(advice.title.empty());
                REQUIRE(advice.body.empty());
                REQUIRE(advice.confirmButtonText.empty());
                REQUIRE(advice.cancelButtonText.empty());
                REQUIRE(advice.saveCopyButtonText.empty());
            }
        }
    }
}

void assertPlainTextOnly(const SignatureImpactAdvice& advice, const std::string& label) {
    for (const std::string& s : {advice.title, advice.body, advice.confirmButtonText,
                                 advice.cancelButtonText, advice.saveCopyButtonText}) {
        REQUIRE_CASE(!contains(s, "<"), label);
        REQUIRE_CASE(!contains(s, ">"), label);
    }
}

void assertOperationFacts(SignatureOperationKind op,
                          const SignatureImpactAdvice& advice,
                          bool expectCertNote,
                          const std::string& label) {
    assertPlainTextOnly(advice, label);
    REQUIRE_CASE(!advice.title.empty(), label);
    REQUIRE_CASE(!advice.body.empty(), label);
    REQUIRE_CASE(!advice.cancelButtonText.empty(), label);

    switch (op) {
        case SignatureOperationKind::SaveInPlace:
            REQUIRE_CASE(advice.confirmationRequired, label);
            REQUIRE_CASE(advice.offerSaveCopy, label);
            REQUIRE_CASE(!advice.saveCopyButtonText.empty(), label);
            REQUIRE_CASE(!advice.confirmButtonText.empty(), label);
            REQUIRE_CASE(contains(advice.body, "appends changes incrementally after the signed content"), label);
            REQUIRE_CASE(contains(advice.body, "stay cryptographically intact"), label);
            REQUIRE_CASE(contains(advice.body, "modified after signing"), label);
            REQUIRE_CASE(contains(advice.body, "Save a Copy"), label);
            REQUIRE_CASE(!contains(advice.body, "not carried into the new"), label);
            break;
        case SignatureOperationKind::SaveAs:
            REQUIRE_CASE(advice.confirmationRequired, label);
            REQUIRE_CASE(!advice.offerSaveCopy, label);
            REQUIRE_CASE(advice.saveCopyButtonText.empty(), label);
            REQUIRE_CASE(!advice.confirmButtonText.empty(), label);
            REQUIRE_CASE(contains(advice.body, "appends changes incrementally after the signed content in the new file"), label);
            REQUIRE_CASE(contains(advice.body, "stay cryptographically intact"), label);
            REQUIRE_CASE(contains(advice.body, "saved copy as modified after signing"), label);
            REQUIRE_CASE(contains(advice.body, "original file is unchanged"), label);
            REQUIRE_CASE(!contains(advice.body, "not carried into the new"), label);
            break;
        case SignatureOperationKind::Organize:
            REQUIRE_CASE(advice.confirmationRequired, label);
            REQUIRE_CASE(!advice.offerSaveCopy, label);
            REQUIRE_CASE(contains(advice.body, "Organizing pages rewrites the document to a new file"), label);
            REQUIRE_CASE(contains(advice.body, "Signatures are not carried into the new file"), label);
            REQUIRE_CASE(contains(advice.body, "original file is unchanged"), label);
            REQUIRE_CASE(!contains(advice.body, "appends"), label);
            REQUIRE_CASE(!contains(advice.body, "incremental"), label);
            break;
        case SignatureOperationKind::Split:
            REQUIRE_CASE(advice.confirmationRequired, label);
            REQUIRE_CASE(!advice.offerSaveCopy, label);
            REQUIRE_CASE(contains(advice.body, "Splitting rewrites pages to new files"), label);
            REQUIRE_CASE(contains(advice.body, "Signatures are not carried into the new files"), label);
            REQUIRE_CASE(contains(advice.body, "original file is unchanged"), label);
            REQUIRE_CASE(!contains(advice.body, "appends"), label);
            REQUIRE_CASE(!contains(advice.body, "incremental"), label);
            break;
        case SignatureOperationKind::ExportFlattened:
            REQUIRE_CASE(advice.confirmationRequired, label);
            REQUIRE_CASE(!advice.offerSaveCopy, label);
            REQUIRE_CASE(contains(advice.body, "Exporting a flattened PDF rewrites the document to a new file"), label);
            REQUIRE_CASE(contains(advice.body, "forms and annotations burned into static pages"), label);
            REQUIRE_CASE(contains(advice.body, "Signatures are not carried into the new file"), label);
            REQUIRE_CASE(contains(advice.body, "original file is unchanged"), label);
            REQUIRE_CASE(!contains(advice.body, "appends"), label);
            REQUIRE_CASE(!contains(advice.body, "incremental"), label);
            break;
        case SignatureOperationKind::Redaction:
            REQUIRE_CASE(advice.confirmationRequired, label);
            REQUIRE_CASE(!advice.offerSaveCopy, label);
            REQUIRE_CASE(contains(advice.body, "permanently rasterized into image-only pages"), label);
            REQUIRE_CASE(contains(advice.body, "attachments will be removed"), label);
            REQUIRE_CASE(contains(advice.body, "Signatures are removed and are not carried into the new file"), label);
            REQUIRE_CASE(contains(advice.body, "original file is unchanged"), label);
            REQUIRE_CASE(!contains(advice.body, "appends"), label);
            REQUIRE_CASE(!contains(advice.body, "incremental"), label);
            break;
        case SignatureOperationKind::FirstEdit:
            REQUIRE_CASE(!advice.confirmationRequired, label);
            REQUIRE_CASE(!advice.offerSaveCopy, label);
            REQUIRE_CASE(advice.confirmButtonText.empty(), label);
            REQUIRE_CASE(contains(advice.body, "Saving will append changes after the signatures"), label);
            REQUIRE_CASE(contains(advice.body, "modified after signing"), label);
            REQUIRE_CASE(!contains(advice.body, "\n"), label);
            break;
    }

    const bool hasCertWording = contains(advice.body, "certification signature") &&
                                contains(advice.body, "forbids changes") &&
                                contains(advice.body, "some viewers may reject the saved file");
    if (expectCertNote) {
        REQUIRE_CASE(hasCertWording, label);
    } else {
        REQUIRE_CASE(!contains(advice.body, "certification signature"), label);
    }
}

void testCompleteMatrix() {
    std::cout << "[3] Testing full operation x state matrix (exact severities, counts, and wording)...\n";

    struct Scenario {
        const char* name;
        SignatureImpactSummary summary;
        bool hasIntact;
        const char* expectedRewriteStatusSubstr;
        const char* expectedIncrementalStatusSubstr;
        const char* expectedExtraSubstr;
        bool forbidValidWord;
    };

    const std::vector<Scenario> scenarios = {
        {
            "all_intact_1",
            {1, 1, 0, 0, 0, false, SignatureVerificationState::Complete},
            true,
            "1 valid signature will be lost.",
            "This document has 1 valid signature.",
            nullptr,
            false,
        },
        {
            "all_intact_2",
            {2, 2, 0, 0, 0, false, SignatureVerificationState::Complete},
            true,
            "2 valid signatures will be lost.",
            "This document has 2 valid signatures.",
            nullptr,
            false,
        },
        {
            "warnings_only_1",
            {1, 0, 1, 0, 0, false, SignatureVerificationState::Complete},
            true,
            "1 valid signature (with warnings) will be lost.",
            "This document has 1 valid signature (with warnings).",
            nullptr,
            false,
        },
        {
            "mixed_2_valid_1_invalid",
            {3, 2, 0, 0, 1, false, SignatureVerificationState::Complete},
            true,
            "2 valid signatures will be lost.",
            "This document has 2 valid signatures.",
            "1 signature is already invalid; this does not change that.",
            false,
        },
        {
            "mixed_all_four_buckets",
            {4, 1, 1, 1, 1, false, SignatureVerificationState::Complete},
            true,
            "2 valid signatures (1 verified offline, 1 with warnings) will be lost.",
            "This document has 2 valid signatures (1 verified offline, 1 with warnings).",
            "1 signature is already invalid; this does not change that.",
            false,
        },
        {
            "all_invalid_1",
            {1, 0, 0, 0, 1, false, SignatureVerificationState::Complete},
            false,
            "1 signature is already invalid; this does not change that.",
            "1 signature is already invalid; this does not change that.",
            nullptr,
            true,
        },
        {
            "all_invalid_2",
            {2, 0, 0, 0, 2, false, SignatureVerificationState::Complete},
            false,
            "2 signatures are already invalid; this does not change that.",
            "2 signatures are already invalid; this does not change that.",
            nullptr,
            true,
        },
        {
            "all_cannot_verify_1",
            {1, 0, 0, 1, 0, false, SignatureVerificationState::Complete},
            false,
            "1 signature could not be verified and will not be carried into the new file.",
            "1 signature could not be verified.",
            nullptr,
            true,
        },
        {
            "exceeds_64_cap",
            {66, 64, 0, 0, 0, false, SignatureVerificationState::Complete},
            true,
            "64 valid signatures will be lost.",
            "This document has 64 valid signatures.",
            "2 additional signatures beyond the verification limit were not checked.",
            false,
        },
        {
            "running_2",
            {2, 0, 0, 0, 0, false, SignatureVerificationState::Running},
            false,
            "This document contains 2 digital signatures. Signature verification is still running, so their status is not yet known.",
            "This document contains 2 digital signatures. Signature verification is still running, so their status is not yet known.",
            nullptr,
            true,
        },
        {
            "disabled_1",
            {1, 0, 0, 0, 0, false, SignatureVerificationState::Disabled},
            false,
            "This document contains 1 digital signature. Signature verification is turned off, so its status was not checked.",
            "This document contains 1 digital signature. Signature verification is turned off, so its status was not checked.",
            nullptr,
            true,
        },
        {
            "disabled_3",
            {3, 0, 0, 0, 0, false, SignatureVerificationState::Disabled},
            false,
            "This document contains 3 digital signatures. Signature verification is turned off, so their status was not checked.",
            "This document contains 3 digital signatures. Signature verification is turned off, so their status was not checked.",
            nullptr,
            true,
        },
        {
            "unavailable_1",
            {1, 0, 0, 0, 0, false, SignatureVerificationState::Unavailable},
            false,
            "This document contains 1 digital signature. Signature verification is unavailable, so its status was not checked.",
            "This document contains 1 digital signature. Signature verification is unavailable, so its status was not checked.",
            nullptr,
            true,
        },
        {
            "changed_on_disk_2",
            {2, 0, 0, 0, 0, false, SignatureVerificationState::DocumentChangedOnDisk},
            false,
            "This document contains 2 digital signatures. The file changed on disk after opening, so their status could not be verified.",
            "This document contains 2 digital signatures. The file changed on disk after opening, so their status could not be verified.",
            nullptr,
            true,
        },
        {
            "cert_no_changes_complete",
            {1, 1, 0, 0, 0, true, SignatureVerificationState::Complete},
            true,
            "1 valid signature will be lost.",
            "This document has 1 valid signature.",
            nullptr,
            false,
        },
        {
            "cert_no_changes_disabled",
            {1, 0, 0, 0, 0, true, SignatureVerificationState::Disabled},
            false,
            "This document contains 1 digital signature. Signature verification is turned off, so its status was not checked.",
            "This document contains 1 digital signature. Signature verification is turned off, so its status was not checked.",
            nullptr,
            true,
        },
    };

    for (const auto& sc : scenarios) {
        for (SignatureOperationKind op : kAllOperations) {
            const std::string label = std::string(sc.name) + "/" + opName(op);
            const auto advice = adviseSignatureImpact(op, sc.summary);

            // Exact severity rule:
            // - rewrite destroying >= 1 intact signature => Destructive
            // - incremental save with >= 1 intact signature => Warning
            // - everything else => Info
            SignatureImpactSeverity expectedSeverity = SignatureImpactSeverity::Info;
            if (isRewriteOperation(op) && sc.hasIntact) {
                expectedSeverity = SignatureImpactSeverity::Destructive;
            } else if (isIncrementalSaveOperation(op) && sc.hasIntact) {
                expectedSeverity = SignatureImpactSeverity::Warning;
            }
            REQUIRE_CASE(advice.severity == expectedSeverity, label);

            const bool expectCertNote = sc.summary.hasCertificationNoChanges && !isRewriteOperation(op);
            assertOperationFacts(op, advice, expectCertNote, label);

            const char* expectedStatus = isRewriteOperation(op)
                                             ? sc.expectedRewriteStatusSubstr
                                             : sc.expectedIncrementalStatusSubstr;
            REQUIRE_CASE(contains(advice.body, expectedStatus), label);

            if (sc.expectedExtraSubstr != nullptr) {
                REQUIRE_CASE(contains(advice.body, sc.expectedExtraSubstr), label);
            }

            if (sc.forbidValidWord) {
                REQUIRE_CASE(!containsCaseInsensitiveWord(advice.body, "valid"), label);
                REQUIRE_CASE(!containsCaseInsensitiveWord(advice.title, "valid"), label);
            }

            // Confirm elevated vs info button/title differentiation for destructive rewrites.
            if (op == SignatureOperationKind::Redaction) {
                if (expectedSeverity == SignatureImpactSeverity::Destructive) {
                    REQUIRE_CASE(contains(advice.title, "Signatures Will Be Lost"), label);
                    REQUIRE_CASE(contains(advice.confirmButtonText, "Remove Signatures"), label);
                } else {
                    REQUIRE_CASE(advice.title == "Confirm Burn-in Redaction", label);
                    REQUIRE_CASE(advice.confirmButtonText == "Apply Redactions", label);
                }
            }
        }
    }
}

std::string mockTranslator(const char* src) {
    return std::string("[TR]") + src;
}

void testTranslatorHook() {
    std::cout << "[4] Testing translator callback preserves placeholders and routes every fixed string...\n";
    SignatureImpactSummary s{};
    s.signatureCount = 3;
    s.intactCount = 1;
    s.warningCount = 1;
    s.invalidCount = 1;
    s.hasCertificationNoChanges = true;
    s.verificationState = SignatureVerificationState::Complete;

    const auto advice = adviseSignatureImpact(SignatureOperationKind::SaveInPlace, s, &mockTranslator);
    REQUIRE(contains(advice.title, "[TR]Save Signed Document?"));
    REQUIRE(contains(advice.confirmButtonText, "[TR]Save Changes"));
    REQUIRE(contains(advice.cancelButtonText, "[TR]Cancel"));
    REQUIRE(contains(advice.saveCopyButtonText, "[TR]Save a Copy"));
    REQUIRE(contains(advice.body, "[TR]This document has 2 valid signatures (1 verified offline, 1 with warnings)."));
    REQUIRE(contains(advice.body, "[TR]1 signature is already invalid; this does not change that."));
    REQUIRE(contains(advice.body, "[TR]This document has a certification signature that forbids changes"));
}

}  // namespace

int main() {
    testOperationClassification();
    testUnsignedNoPrompt();
    testCompleteMatrix();
    testTranslatorHook();
    std::cout << "ALL SIGNATURE IMPACT ADVISOR TESTS PASSED!\n";
    return 0;
}
