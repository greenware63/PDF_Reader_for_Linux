#pragma once

#include <cstdint>
#include <string>

namespace ui {

/// Mutating operation kinds whose impact on embedded digital signatures must be explained to the user.
enum class SignatureOperationKind : uint8_t {
    SaveInPlace = 0,       ///< Incremental save overwriting the open file.
    SaveAs = 1,            ///< Incremental save to a new destination path.
    Organize = 2,          ///< Rewrite to a new PDF (Organize Pages).
    Split = 3,             ///< Rewrite to new PDFs (Split PDF).
    ExportFlattened = 4,   ///< Rewrite to a new flattened PDF.
    Redaction = 5,         ///< Burn-in rasterization + rewrite to a new PDF.
    FirstEdit = 6,         ///< Non-blocking info bar on the first edit to a signed document.
};

/// Number of SignatureOperationKind enumerators (used for exhaustive table checks).
inline constexpr uint8_t kSignatureOperationKindCount = 7;

/// Verification lifecycle state feeding the impact advisor.
enum class SignatureVerificationState : uint8_t {
    Complete = 0,
    Running = 1,
    Disabled = 2,
    Unavailable = 3,
    DocumentChangedOnDisk = 4,
};

inline constexpr uint8_t kSignatureVerificationStateCount = 5;

/// Severity level for UI presentation (dialog icon / button emphasis).
enum class SignatureImpactSeverity : uint8_t {
    Info = 0,
    Warning = 1,
    Destructive = 2,
};

/// Pure numeric and enum summary of a document's signatures.
/// Deliberately carries ZERO PDF-derived strings (no signer names, no /Reason, no file metadata).
struct SignatureImpactSummary {
    int signatureCount{0};                  ///< Total signatures reported by worker metadata.
    int intactCount{0};                     ///< Count of VerifiedOffline signatures.
    int warningCount{0};                    ///< Count of ValidWithWarnings (cryptographically intact) signatures.
    int cannotVerifyCount{0};               ///< Count of CannotVerify signatures.
    int invalidCount{0};                    ///< Count of provably Invalid signatures.
    bool hasCertificationNoChanges{false};  ///< True if any signature declares DocMDP /P 1 (no changes allowed).
    SignatureVerificationState verificationState{SignatureVerificationState::Disabled};

    [[nodiscard]] bool operator==(const SignatureImpactSummary& other) const noexcept = default;
};

/// Advisory dialog / info-bar output produced by adviseSignatureImpact().
/// All strings are strictly plain text built solely from fixed localized templates and integer counts.
struct SignatureImpactAdvice {
    bool confirmationRequired{false};
    bool offerSaveCopy{false};
    SignatureImpactSeverity severity{SignatureImpactSeverity::Info};
    std::string title;
    std::string body;
    std::string confirmButtonText;
    std::string cancelButtonText;
    std::string saveCopyButtonText;
};

/// Optional translation hook (Qt UI passes QCoreApplication::translate; Qt-free callers pass nullptr).
using SignatureImpactTranslator = std::string (*)(const char* sourceText);

[[nodiscard]] bool isRewriteOperation(SignatureOperationKind operation) noexcept;
[[nodiscard]] bool isIncrementalSaveOperation(SignatureOperationKind operation) noexcept;

/// Pure, Qt-free, table-driven signature-impact advisor (T63).
/// Never accepts or emits any PDF-derived text; only counts and fixed templates.
[[nodiscard]] SignatureImpactAdvice adviseSignatureImpact(
    SignatureOperationKind operation,
    const SignatureImpactSummary& summary,
    SignatureImpactTranslator translator = nullptr);

}  // namespace ui
