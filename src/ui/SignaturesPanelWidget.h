#pragma once

#include "ui/ColorMode.h"
#include "ui/SignatureVerificationService.h"

#include <QFrame>
#include <QIcon>
#include <QString>
#include <QWidget>

class QLabel;
class QPushButton;
class QScrollArea;
class QVBoxLayout;

namespace ui {

enum class SignatureBadgeVisualState {
    VerifiedOffline,
    ValidWithWarnings,
    CannotVerify,
    Invalid,
    InProgress,
};

/// Returns the localized user-facing label for a TopLevelBadge. Never returns an empty string.
QString signatureBadgeTextFor(pdf::sig::TopLevelBadge badge);

/// Converts TopLevelBadge to its distinct visual state (icon shape + accessible color pair).
SignatureBadgeVisualState signatureBadgeVisualFor(pdf::sig::TopLevelBadge badge) noexcept;

/// Renders a crisp, DPR-aware vector icon with a distinct geometric shape per status
/// (circle+check, triangle+bang, diamond+question, octagon+cross, clock arc) so status
/// is never conveyed by color alone.
QIcon createSignatureBadgeIcon(SignatureBadgeVisualState state,
                               ColorMode colorMode = ColorMode::Normal,
                               int logicalSize = 16);

/// Returns an accessible stylesheet for a QPushButton status-bar badge chip.
QString signatureStatusButtonStyleSheet(SignatureBadgeVisualState state, ColorMode colorMode);

/// Accessible badge chip widget displaying BOTH a distinct icon shape and localized plain text.
class SignatureBadgeWidget : public QFrame {
    Q_OBJECT

public:
    explicit SignatureBadgeWidget(QWidget* parent = nullptr);

    void setBadge(SignatureBadgeVisualState state, const QString& text, ColorMode colorMode = ColorMode::Normal);
    void setColorMode(ColorMode colorMode);

    [[nodiscard]] SignatureBadgeVisualState visualState() const noexcept { return m_state; }
    [[nodiscard]] QString badgeText() const;

private:
    void applyVisuals();

    SignatureBadgeVisualState m_state{SignatureBadgeVisualState::CannotVerify};
    ColorMode m_colorMode{ColorMode::Normal};
    QLabel* m_iconLabel{nullptr};
    QLabel* m_textLabel{nullptr};
};

/// Read-only Signatures sidebar panel (T62).
/// Displays document-level signature badge, category counts, trust-store source, per-signature
/// cards sorted in PDF order (by entry.index) with expandable details and plain-text rendering
/// of all PDF/certificate strings, plus the fixed offline-check legal disclaimer footer.
class SignaturesPanelWidget : public QWidget {
    Q_OBJECT

public:
    explicit SignaturesPanelWidget(QWidget* parent = nullptr);

    /// Updates the panel to display @p report. Also used directly by tests for synthetic reports.
    void setReport(const SignatureReport& report);

    /// Shows active verification progress for a document known to have signatures.
    void setVerifyingProgress(int completedSignatures, int totalSignatures);

    /// Clears the panel back to the empty/idle state.
    void clearReport();

    /// Updates colors and borders for Normal, Inverted (Dark), Sepia, or HighContrast reading modes.
    void setColorMode(ColorMode colorMode);

    [[nodiscard]] const SignatureReport& currentReport() const noexcept { return m_report; }
    [[nodiscard]] int displayedSignatureCount() const noexcept { return m_displayedCount; }

private:
    void rebuildCards();
    void applyTheme();

    SignatureReport m_report{};
    ColorMode m_colorMode{ColorMode::Normal};
    int m_displayedCount{0};
    int m_progressCompleted{0};
    int m_progressTotal{0};

    QFrame* m_headerFrame{nullptr};
    SignatureBadgeWidget* m_headerBadge{nullptr};
    QLabel* m_progressLabel{nullptr};
    QLabel* m_countsLabel{nullptr};
    QLabel* m_capWarningLabel{nullptr};
    QLabel* m_trustStoreLabel{nullptr};

    QScrollArea* m_scrollArea{nullptr};
    QWidget* m_cardsContainer{nullptr};
    QVBoxLayout* m_cardsLayout{nullptr};

    QFrame* m_footerFrame{nullptr};
    QLabel* m_footerLabel{nullptr};
};

}  // namespace ui
