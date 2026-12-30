#include "ui/SignatureImpactAdvisor.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <string>
#include <string_view>

#ifndef QT_TRANSLATE_NOOP
#define QT_TRANSLATE_NOOP(context, sourceText) sourceText
#endif

namespace ui {
namespace {

struct OperationSpec {
    SignatureOperationKind kind;
    bool isRewrite;
    bool isIncrementalSave;
    bool confirmationRequired;
    bool offerSaveCopy;
    const char* titleElevated;    ///< Title when severity is Warning or Destructive.
    const char* titleInfo;        ///< Title when severity is Info.
    const char* factText;         ///< Operation-specific factual consequence text.
    const char* certNoChangesNote;///< Extra sentence when DocMDP /P 1 forbids changes (nullptr for rewrites).
    const char* confirmElevated;  ///< Confirm button label when severity is Warning or Destructive.
    const char* confirmInfo;      ///< Confirm button label when severity is Info.
    const char* cancelLabel;      ///< Cancel / Dismiss button label.
    const char* saveCopyLabel;    ///< Optional "Save a Copy…" button label (empty if not offered).
};

constexpr std::array<OperationSpec, kSignatureOperationKindCount> kOperationSpecs = {{
    {
        SignatureOperationKind::SaveInPlace,
        /*isRewrite=*/false,
        /*isIncrementalSave=*/true,
        /*confirmationRequired=*/true,
        /*offerSaveCopy=*/true,
        QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor", "Save Signed Document?"),
        QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor", "Save Document with Signatures?"),
        QT_TRANSLATE_NOOP(
            "ui::SignatureImpactAdvisor",
            "Saving appends changes incrementally after the signed content. The signatures stay cryptographically intact, "
            "but viewers will report the document as modified after signing. Saving in place modifies the existing file; "
            "choose Save a Copy to keep the original unchanged."),
        QT_TRANSLATE_NOOP(
            "ui::SignatureImpactAdvisor",
            "This document has a certification signature that forbids changes; some viewers may reject the saved file."),
        QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor", "Save Changes"),
        QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor", "Save Changes"),
        QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor", "Cancel"),
        QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor", "Save a Copy\xE2\x80\xA6"),
    },
    {
        SignatureOperationKind::SaveAs,
        /*isRewrite=*/false,
        /*isIncrementalSave=*/true,
        /*confirmationRequired=*/true,
        /*offerSaveCopy=*/false,
        QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor", "Save Copy of Signed Document?"),
        QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor", "Save Copy of Document with Signatures?"),
        QT_TRANSLATE_NOOP(
            "ui::SignatureImpactAdvisor",
            "Saving appends changes incrementally after the signed content in the new file. The signatures stay "
            "cryptographically intact, but viewers will report the saved copy as modified after signing; the original file is unchanged."),
        QT_TRANSLATE_NOOP(
            "ui::SignatureImpactAdvisor",
            "This document has a certification signature that forbids changes; some viewers may reject the saved file."),
        QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor", "Save Copy"),
        QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor", "Save Copy"),
        QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor", "Cancel"),
        "",
    },
    {
        SignatureOperationKind::Organize,
        /*isRewrite=*/true,
        /*isIncrementalSave=*/false,
        /*confirmationRequired=*/true,
        /*offerSaveCopy=*/false,
        QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor", "Organize Signed Document?"),
        QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor", "Organize Document with Signatures?"),
        QT_TRANSLATE_NOOP(
            "ui::SignatureImpactAdvisor",
            "Organizing pages rewrites the document to a new file. Signatures are not carried into the new file; "
            "the original file is unchanged."),
        nullptr,
        QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor", "Continue Without Signatures"),
        QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor", "Continue"),
        QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor", "Cancel"),
        "",
    },
    {
        SignatureOperationKind::Split,
        /*isRewrite=*/true,
        /*isIncrementalSave=*/false,
        /*confirmationRequired=*/true,
        /*offerSaveCopy=*/false,
        QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor", "Split Signed Document?"),
        QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor", "Split Document with Signatures?"),
        QT_TRANSLATE_NOOP(
            "ui::SignatureImpactAdvisor",
            "Splitting rewrites pages to new files. Signatures are not carried into the new files; "
            "the original file is unchanged."),
        nullptr,
        QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor", "Split Without Signatures"),
        QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor", "Continue"),
        QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor", "Cancel"),
        "",
    },
    {
        SignatureOperationKind::ExportFlattened,
        /*isRewrite=*/true,
        /*isIncrementalSave=*/false,
        /*confirmationRequired=*/true,
        /*offerSaveCopy=*/false,
        QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor", "Export Flattened Copy of Signed Document?"),
        QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor", "Export Flattened PDF"),
        QT_TRANSLATE_NOOP(
            "ui::SignatureImpactAdvisor",
            "Exporting a flattened PDF rewrites the document to a new file with forms and annotations burned into "
            "static pages. Signatures are not carried into the new file; the original file is unchanged."),
        nullptr,
        QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor", "Export Without Signatures"),
        QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor", "Export"),
        QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor", "Cancel"),
        "",
    },
    {
        SignatureOperationKind::Redaction,
        /*isRewrite=*/true,
        /*isIncrementalSave=*/false,
        /*confirmationRequired=*/true,
        /*offerSaveCopy=*/false,
        QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor", "Confirm Burn-in Redaction (Signatures Will Be Lost)"),
        QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor", "Confirm Burn-in Redaction"),
        QT_TRANSLATE_NOOP(
            "ui::SignatureImpactAdvisor",
            "The entire document (all pages) will be permanently rasterized into image-only pages. Underlying "
            "selectable text, vector graphics, form fields, and metadata will be permanently removed across all pages, "
            "and attachments will be removed. Signatures are removed and are not carried into the new file; "
            "the original file is unchanged."),
        nullptr,
        QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor", "Apply Redactions and Remove Signatures"),
        QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor", "Apply Redactions"),
        QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor", "Cancel"),
        "",
    },
    {
        SignatureOperationKind::FirstEdit,
        /*isRewrite=*/false,
        /*isIncrementalSave=*/false,
        /*confirmationRequired=*/false,
        /*offerSaveCopy=*/false,
        QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor", "Editing Signed Document"),
        QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor", "Editing Signed Document"),
        QT_TRANSLATE_NOOP(
            "ui::SignatureImpactAdvisor",
            "Saving will append changes after the signatures. Existing signatures stay cryptographically intact, "
            "but viewers will report the document as modified after signing."),
        QT_TRANSLATE_NOOP(
            "ui::SignatureImpactAdvisor",
            "A certification signature forbids changes; some viewers may reject the saved file."),
        "",
        "",
        QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor", "Dismiss"),
        "",
    },
}};

consteval bool verifyOperationSpecsTable() {
    for (uint8_t i = 0; i < kSignatureOperationKindCount; ++i) {
        if (static_cast<uint8_t>(kOperationSpecs[i].kind) != i) {
            return false;
        }
        if (kOperationSpecs[i].isRewrite && kOperationSpecs[i].isIncrementalSave) {
            return false;
        }
    }
    return true;
}
static_assert(verifyOperationSpecsTable(), "kOperationSpecs must match SignatureOperationKind enum order");

struct NonCompleteStateSpec {
    SignatureVerificationState state;
    const char* singularTemplate;
    const char* pluralTemplate;
};

constexpr std::array<NonCompleteStateSpec, kSignatureVerificationStateCount> kVerificationStateSpecs = {{
    {
        SignatureVerificationState::Complete,
        nullptr,
        nullptr,
    },
    {
        SignatureVerificationState::Running,
        QT_TRANSLATE_NOOP(
            "ui::SignatureImpactAdvisor",
            "This document contains 1 digital signature. Signature verification is still running, so its status is not yet known."),
        QT_TRANSLATE_NOOP(
            "ui::SignatureImpactAdvisor",
            "This document contains %1 digital signatures. Signature verification is still running, so their status is not yet known."),
    },
    {
        SignatureVerificationState::Disabled,
        QT_TRANSLATE_NOOP(
            "ui::SignatureImpactAdvisor",
            "This document contains 1 digital signature. Signature verification is turned off, so its status was not checked."),
        QT_TRANSLATE_NOOP(
            "ui::SignatureImpactAdvisor",
            "This document contains %1 digital signatures. Signature verification is turned off, so their status was not checked."),
    },
    {
        SignatureVerificationState::Unavailable,
        QT_TRANSLATE_NOOP(
            "ui::SignatureImpactAdvisor",
            "This document contains 1 digital signature. Signature verification is unavailable, so its status was not checked."),
        QT_TRANSLATE_NOOP(
            "ui::SignatureImpactAdvisor",
            "This document contains %1 digital signatures. Signature verification is unavailable, so their status was not checked."),
    },
    {
        SignatureVerificationState::DocumentChangedOnDisk,
        QT_TRANSLATE_NOOP(
            "ui::SignatureImpactAdvisor",
            "This document contains 1 digital signature. The file changed on disk after opening, so its status could not be verified."),
        QT_TRANSLATE_NOOP(
            "ui::SignatureImpactAdvisor",
            "This document contains %1 digital signatures. The file changed on disk after opening, so their status could not be verified."),
    },
}};

consteval bool verifyVerificationStateSpecsTable() {
    for (uint8_t i = 0; i < kSignatureVerificationStateCount; ++i) {
        if (static_cast<uint8_t>(kVerificationStateSpecs[i].state) != i) {
            return false;
        }
    }
    return true;
}
static_assert(verifyVerificationStateSpecsTable(),
              "kVerificationStateSpecs must match SignatureVerificationState enum order");

std::string trText(const char* literal, SignatureImpactTranslator translator) {
    if (!literal || literal[0] == '\0') {
        return {};
    }
    return translator ? translator(literal) : std::string(literal);
}

void replacePlaceholder(std::string& text, std::string_view token, int value) {
    const std::string replacement = std::to_string(value);
    size_t pos = 0;
    while ((pos = text.find(token, pos)) != std::string::npos) {
        text.replace(pos, token.size(), replacement);
        pos += replacement.size();
    }
}

std::string format1(const char* literal, int v1, SignatureImpactTranslator translator) {
    std::string out = trText(literal, translator);
    replacePlaceholder(out, "%1", v1);
    return out;
}

std::string format3(const char* literal, int v1, int v2, int v3, SignatureImpactTranslator translator) {
    std::string out = trText(literal, translator);
    replacePlaceholder(out, "%1", v1);
    replacePlaceholder(out, "%2", v2);
    replacePlaceholder(out, "%3", v3);
    return out;
}

void appendSentence(std::string& target, const std::string& sentence) {
    if (sentence.empty()) {
        return;
    }
    if (!target.empty()) {
        target.push_back(' ');
    }
    target += sentence;
}

const OperationSpec* lookupOperationSpec(SignatureOperationKind operation) noexcept {
    const uint8_t idx = static_cast<uint8_t>(operation);
    if (idx >= kOperationSpecs.size()) {
        return nullptr;
    }
    return &kOperationSpecs[idx];
}

std::string buildStatusSentence(const OperationSpec& spec,
                                const SignatureImpactSummary& summary,
                                SignatureImpactTranslator translator) {
    const int totalCount = summary.signatureCount;
    const uint8_t stateIdx = static_cast<uint8_t>(summary.verificationState);
    if (summary.verificationState != SignatureVerificationState::Complete) {
        const NonCompleteStateSpec& stSpec =
            (stateIdx < kVerificationStateSpecs.size() && stateIdx != 0)
                ? kVerificationStateSpecs[stateIdx]
                : kVerificationStateSpecs[static_cast<uint8_t>(SignatureVerificationState::Unavailable)];
        return (totalCount == 1) ? trText(stSpec.singularTemplate, translator)
                                 : format1(stSpec.pluralTemplate, totalCount, translator);
    }

    const int intact = std::max(0, summary.intactCount);
    const int warning = std::max(0, summary.warningCount);
    const int cannotVerify = std::max(0, summary.cannotVerifyCount);
    const int invalid = std::max(0, summary.invalidCount);
    const int validTotal = intact + warning;
    const int verifiedTotal = intact + warning + cannotVerify + invalid;
    const int unchecked = std::max(0, totalCount - verifiedTotal);

    std::string status;

    if (spec.isRewrite) {
        if (validTotal > 0) {
            if (warning == 0) {
                appendSentence(status,
                               validTotal == 1
                                   ? trText(QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor",
                                                              "1 valid signature will be lost."),
                                            translator)
                                   : format1(QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor",
                                                               "%1 valid signatures will be lost."),
                                             validTotal, translator));
            } else if (intact == 0) {
                appendSentence(status,
                               warning == 1
                                   ? trText(QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor",
                                                              "1 valid signature (with warnings) will be lost."),
                                            translator)
                                   : format1(QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor",
                                                               "%1 valid signatures (with warnings) will be lost."),
                                             warning, translator));
            } else {
                appendSentence(
                    status,
                    format3(QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor",
                                              "%1 valid signatures (%2 verified offline, %3 with warnings) will be lost."),
                            validTotal, intact, warning, translator));
            }
        }
        if (cannotVerify > 0) {
            appendSentence(
                status,
                cannotVerify == 1
                    ? trText(QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor",
                                               "1 signature could not be verified and will not be carried into the new file."),
                             translator)
                    : format1(QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor",
                                                "%1 signatures could not be verified and will not be carried into the new file."),
                              cannotVerify, translator));
        }
    } else {
        if (validTotal > 0) {
            if (warning == 0) {
                appendSentence(status,
                               validTotal == 1
                                   ? trText(QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor",
                                                              "This document has 1 valid signature."),
                                            translator)
                                   : format1(QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor",
                                                               "This document has %1 valid signatures."),
                                             validTotal, translator));
            } else if (intact == 0) {
                appendSentence(status,
                               warning == 1
                                   ? trText(QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor",
                                                              "This document has 1 valid signature (with warnings)."),
                                            translator)
                                   : format1(QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor",
                                                               "This document has %1 valid signatures (with warnings)."),
                                             warning, translator));
            } else {
                appendSentence(
                    status,
                    format3(QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor",
                                              "This document has %1 valid signatures (%2 verified offline, %3 with warnings)."),
                            validTotal, intact, warning, translator));
            }
        }
        if (cannotVerify > 0) {
            appendSentence(status,
                           cannotVerify == 1
                               ? trText(QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor",
                                                          "1 signature could not be verified."),
                                        translator)
                               : format1(QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor",
                                                           "%1 signatures could not be verified."),
                                         cannotVerify, translator));
        }
    }

    if (invalid > 0) {
        appendSentence(status,
                       invalid == 1
                           ? trText(QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor",
                                                      "1 signature is already invalid; this does not change that."),
                                    translator)
                           : format1(QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor",
                                                       "%1 signatures are already invalid; this does not change that."),
                                     invalid, translator));
    }

    if (unchecked > 0) {
        appendSentence(
            status,
            unchecked == 1
                ? trText(QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor",
                                           "1 additional signature beyond the verification limit was not checked."),
                         translator)
                : format1(QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor",
                                            "%1 additional signatures beyond the verification limit were not checked."),
                          unchecked, translator));
    }

    if (status.empty()) {
        status = (totalCount == 1)
                     ? trText(QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor",
                                                "This document contains 1 digital signature."),
                              translator)
                     : format1(QT_TRANSLATE_NOOP("ui::SignatureImpactAdvisor",
                                                 "This document contains %1 digital signatures."),
                               totalCount, translator);
    }

    return status;
}

}  // namespace

bool isRewriteOperation(SignatureOperationKind operation) noexcept {
    const OperationSpec* spec = lookupOperationSpec(operation);
    return spec != nullptr && spec->isRewrite;
}

bool isIncrementalSaveOperation(SignatureOperationKind operation) noexcept {
    const OperationSpec* spec = lookupOperationSpec(operation);
    return spec != nullptr && spec->isIncrementalSave;
}

SignatureImpactAdvice adviseSignatureImpact(SignatureOperationKind operation,
                                            const SignatureImpactSummary& summary,
                                            SignatureImpactTranslator translator) {
    SignatureImpactAdvice advice{};
    if (summary.signatureCount <= 0) {
        return advice;
    }

    const OperationSpec* spec = lookupOperationSpec(operation);
    if (!spec) {
        return advice;
    }

    const int validTotal = (summary.verificationState == SignatureVerificationState::Complete)
                               ? (std::max(0, summary.intactCount) + std::max(0, summary.warningCount))
                               : 0;
    const bool hasIntactSignature =
        (summary.verificationState == SignatureVerificationState::Complete) && (validTotal > 0);

    if (spec->isRewrite && hasIntactSignature) {
        advice.severity = SignatureImpactSeverity::Destructive;
    } else if (spec->isIncrementalSave && hasIntactSignature) {
        advice.severity = SignatureImpactSeverity::Warning;
    } else {
        advice.severity = SignatureImpactSeverity::Info;
    }

    advice.confirmationRequired = spec->confirmationRequired;
    advice.offerSaveCopy = spec->offerSaveCopy;

    const bool elevated = (advice.severity != SignatureImpactSeverity::Info);
    advice.title = trText(elevated ? spec->titleElevated : spec->titleInfo, translator);
    advice.confirmButtonText = trText(elevated ? spec->confirmElevated : spec->confirmInfo, translator);
    advice.cancelButtonText = trText(spec->cancelLabel, translator);
    advice.saveCopyButtonText = trText(spec->saveCopyLabel, translator);

    const std::string statusSentence = buildStatusSentence(*spec, summary, translator);
    std::string factParagraph = trText(spec->factText, translator);
    if (summary.hasCertificationNoChanges && spec->certNoChangesNote != nullptr) {
        appendSentence(factParagraph, trText(spec->certNoChangesNote, translator));
    }

    if (operation == SignatureOperationKind::FirstEdit) {
        advice.body = statusSentence;
        appendSentence(advice.body, factParagraph);
    } else {
        advice.body = statusSentence + "\n\n" + factParagraph;
    }

    return advice;
}

}  // namespace ui
