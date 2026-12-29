#include "ui/SignaturesPanelWidget.h"

#include "ui/SignatureDisplaySanitizer.h"

#include <QApplication>
#include <QClipboard>
#include <QCoreApplication>
#include <QFontMetrics>
#include <QHBoxLayout>
#include <QLabel>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <QPolygonF>
#include <QPushButton>
#include <QScrollArea>
#include <QSizePolicy>
#include <QVBoxLayout>

#include <algorithm>
#include <numeric>
#include <vector>

namespace ui {
namespace {

struct BadgePalette {
    QColor bg;
    QColor fg;
    QColor border;
    QColor iconFill;
    QColor iconGlyph;
    int borderPx;
};

BadgePalette paletteFor(SignatureBadgeVisualState state, ColorMode colorMode) {
    const bool highContrast = (colorMode == ColorMode::HighContrast);
    const bool dark = (colorMode == ColorMode::Inverted);

    if (highContrast) {
        switch (state) {
            case SignatureBadgeVisualState::VerifiedOffline:
                return {QColor(0, 0, 0), QColor(124, 252, 0), QColor(124, 252, 0),
                        QColor(124, 252, 0), QColor(0, 0, 0), 2};
            case SignatureBadgeVisualState::ValidWithWarnings:
                return {QColor(0, 0, 0), QColor(255, 215, 0), QColor(255, 215, 0),
                        QColor(255, 215, 0), QColor(0, 0, 0), 2};
            case SignatureBadgeVisualState::CannotVerify:
            case SignatureBadgeVisualState::InProgress:
                return {QColor(0, 0, 0), QColor(255, 255, 255), QColor(255, 255, 255),
                        QColor(255, 255, 255), QColor(0, 0, 0), 2};
            case SignatureBadgeVisualState::Invalid:
                return {QColor(0, 0, 0), QColor(255, 107, 107), QColor(255, 107, 107),
                        QColor(255, 107, 107), QColor(0, 0, 0), 2};
        }
    }

    if (dark) {
        switch (state) {
            case SignatureBadgeVisualState::VerifiedOffline:
                return {QColor(13, 59, 30), QColor(167, 243, 208), QColor(52, 211, 153),
                        QColor(52, 211, 153), QColor(13, 59, 30), 1};
            case SignatureBadgeVisualState::ValidWithWarnings:
                return {QColor(69, 35, 0), QColor(253, 230, 138), QColor(251, 191, 36),
                        QColor(251, 191, 36), QColor(69, 35, 0), 1};
            case SignatureBadgeVisualState::CannotVerify:
            case SignatureBadgeVisualState::InProgress:
                return {QColor(30, 41, 59), QColor(226, 232, 240), QColor(148, 163, 184),
                        QColor(148, 163, 184), QColor(15, 23, 42), 1};
            case SignatureBadgeVisualState::Invalid:
                return {QColor(76, 11, 11), QColor(254, 202, 202), QColor(248, 113, 113),
                        QColor(248, 113, 113), QColor(76, 11, 11), 1};
        }
    }

    switch (state) {
        case SignatureBadgeVisualState::VerifiedOffline:
            return {QColor(230, 244, 234), QColor(19, 115, 51), QColor(30, 142, 62),
                    QColor(30, 142, 62), QColor(255, 255, 255), 1};
        case SignatureBadgeVisualState::ValidWithWarnings:
            return {QColor(254, 247, 224), QColor(138, 75, 0), QColor(217, 119, 6),
                    QColor(217, 119, 6), QColor(255, 255, 255), 1};
        case SignatureBadgeVisualState::CannotVerify:
        case SignatureBadgeVisualState::InProgress:
            return {QColor(238, 242, 246), QColor(51, 65, 85), QColor(100, 116, 139),
                    QColor(100, 116, 139), QColor(255, 255, 255), 1};
        case SignatureBadgeVisualState::Invalid:
            return {QColor(252, 232, 230), QColor(165, 14, 14), QColor(217, 48, 37),
                    QColor(217, 48, 37), QColor(255, 255, 255), 1};
    }

    return {QColor(238, 242, 246), QColor(51, 65, 85), QColor(100, 116, 139),
            QColor(100, 116, 139), QColor(255, 255, 255), 1};
}

QLabel* makePlainLabel(const QString& text, QWidget* parent, const QString& objectName = QString()) {
    auto* label = new QLabel(parent);
    label->setTextFormat(Qt::PlainText);
    label->setText(text);
    label->setWordWrap(true);
    if (!objectName.isEmpty()) {
        label->setObjectName(objectName);
    }
    return label;
}

void clipLabelHeight(QLabel* label, int maxLines) {
    if (!label || maxLines <= 0) {
        return;
    }
    const QFontMetrics fm(label->font());
    const int lineH = std::max(14, fm.lineSpacing());
    label->setMaximumHeight(lineH * maxLines + 8);
}

QString trustStoreSourceDisplay(pdf::sig::CaBundleSource source) {
    switch (source) {
        case pdf::sig::CaBundleSource::EnvSslCertFile:
            return SignaturesPanelWidget::tr("SSL_CERT_FILE environment override");
        case pdf::sig::CaBundleSource::HelperDefaultPath:
            return SignaturesPanelWidget::tr("OpenSSL default trust store");
        case pdf::sig::CaBundleSource::FallbackDebianUbuntu:
            return SignaturesPanelWidget::tr("/etc/ssl/certs/ca-certificates.crt");
        case pdf::sig::CaBundleSource::FallbackRedHatFedora:
            return SignaturesPanelWidget::tr("/etc/pki/tls/certs/ca-bundle.crt");
        case pdf::sig::CaBundleSource::FallbackSslCertPem:
            return SignaturesPanelWidget::tr("/etc/ssl/cert.pem");
        case pdf::sig::CaBundleSource::FallbackPkiCertPem:
            return SignaturesPanelWidget::tr("/etc/pki/tls/cert.pem");
        case pdf::sig::CaBundleSource::None:
            return QString();
    }
    return QString();
}

QString translateBadgeSentence(const std::string& rawEnglish) {
    if (rawEnglish.empty()) {
        return QString();
    }
    const QString q = QString::fromUtf8(rawEnglish.data(), static_cast<qsizetype>(rawEnglish.size()));
    return QCoreApplication::translate("ui::SignaturesPanelWidget", q.toUtf8().constData());
}

QString formatCoverageMessage(const SignatureEntryResult& entry,
                              const ExtractedCommonName& laterCn) {
    using pdf::sig::CoverageStatus;
    const QString laterDisplay = laterCn.displayName.empty()
                                     ? SignaturesPanelWidget::tr("unknown signer")
                                     : QString::fromStdString(laterCn.displayName);
    switch (entry.coverage) {
        case CoverageStatus::WholeDocument:
            return SignaturesPanelWidget::tr("Covers the entire document");
        case CoverageStatus::ExtendedByLaterTrustedSignature:
            return SignaturesPanelWidget::tr(
                       "Signed revision intact; extended by a later signature from %1 (trusted)")
                .arg(laterDisplay);
        case CoverageStatus::ExtendedByLaterUntrustedSignature:
            return SignaturesPanelWidget::tr(
                       "Signed revision intact; extended by a later signature from %1 (untrusted)")
                .arg(laterDisplay);
        case CoverageStatus::ModifiedAfterSigning:
            return SignaturesPanelWidget::tr(
                       "Signed revision intact, but %1 uncovered bytes follow the last intact signature")
                .arg(static_cast<qulonglong>(entry.uncoveredTrailingBytes));
        case CoverageStatus::UnverifiedByteRange:
            return SignaturesPanelWidget::tr("Invalid signature structure (ByteRange mismatch)");
    }
    return SignaturesPanelWidget::tr(
        "Unknown signature coverage status — cannot be verified (this does not mean the signature is invalid)");
}

QString formatTimeBasisMessage(const SignatureEntryResult& entry,
                               const SanitizedDisplayString& sanTimestampIso,
                               const SanitizedDisplayString& sanClaimedTime) {
    using pdf::sig::SigningTimeKind;
    using pdf::sig::TimestampStatus;

    if (entry.signingTimeKind == SigningTimeKind::VerifiedTimestamp &&
        entry.timestampStatus == TimestampStatus::VerifiedTrusted &&
        !sanTimestampIso.text.empty()) {
        return SignaturesPanelWidget::tr("Verified timestamp: %1 (TSA trusted)")
            .arg(QString::fromStdString(sanTimestampIso.text));
    }
    if (entry.signingTimeKind == SigningTimeKind::UntrustedTimestamp && !sanTimestampIso.text.empty()) {
        return SignaturesPanelWidget::tr("Untrusted timestamp: %1 (not verified; evaluated at current system time)")
            .arg(QString::fromStdString(sanTimestampIso.text));
    }
    if (entry.signingTimeKind == SigningTimeKind::ClaimedTimeOnly || !sanClaimedTime.text.empty()) {
        const QString claimed = sanClaimedTime.text.empty()
                                    ? SignaturesPanelWidget::tr("unknown")
                                    : QString::fromStdString(sanClaimedTime.text);
        return SignaturesPanelWidget::tr("Claimed time (not verified): %1").arg(claimed);
    }
    return SignaturesPanelWidget::tr("No signing time (evaluated at current system time)");
}

QString formatDocMdpMessage(uint32_t perm) {
    switch (perm) {
        case 0:
            return SignaturesPanelWidget::tr("None (approval signature)");
        case 1:
            return SignaturesPanelWidget::tr("Declared: no changes allowed; changes after signing are not evaluated");
        case 2:
            return SignaturesPanelWidget::tr(
                "Declared: form filling and signing allowed; changes after signing are not evaluated");
        case 3:
            return SignaturesPanelWidget::tr(
                "Declared: annotations, form filling, and signing allowed; changes after signing are not evaluated");
        default:
            return SignaturesPanelWidget::tr(
                       "Declared: permission %1; changes after signing are not evaluated")
                .arg(perm);
    }
}

// Always derive the card summary line from entry.badgeResult (not by re-mapping entry.integrity),
// so verifier timeout and execution-failure overrides in badgeResult.integrityText are honored verbatim.
QString formatEntrySummaryLine(const SignatureEntryResult& entry,
                               const QString& coverageMessage) {
    using pdf::sig::CoverageStatus;
    using pdf::sig::IntegrityStatus;
    using pdf::sig::SignerTrustStatus;
    using pdf::sig::TopLevelBadge;

    const QString integrityMsg = translateBadgeSentence(entry.badgeResult.integrityText);
    const QString trustMsg = translateBadgeSentence(entry.badgeResult.trustText);
    const QString truncMsg = translateBadgeSentence(entry.badgeResult.truncationWarning);

    switch (entry.badgeResult.badge) {
        case TopLevelBadge::CannotVerify:
            if (!integrityMsg.isEmpty()) {
                return integrityMsg;
            }
            return SignaturesPanelWidget::tr(
                "Signature cannot be verified — this does not mean the signature is invalid");

        case TopLevelBadge::Invalid:
            if (entry.integrity == IntegrityStatus::Intact &&
                entry.trust == SignerTrustStatus::CertSignatureInvalid &&
                !trustMsg.isEmpty()) {
                return trustMsg;
            }
            if (!integrityMsg.isEmpty()) {
                return integrityMsg;
            }
            return SignaturesPanelWidget::tr("Signature is invalid");

        case TopLevelBadge::ValidWithWarnings: {
            QStringList reasons;
            if (entry.integrity != IntegrityStatus::Intact && !integrityMsg.isEmpty()) {
                reasons.push_back(integrityMsg);
            }
            if (entry.trust != SignerTrustStatus::TrustedSystemRoot &&
                entry.trust != SignerTrustStatus::NotEvaluated &&
                !trustMsg.isEmpty()) {
                reasons.push_back(trustMsg);
            }
            if (entry.coverage == CoverageStatus::ModifiedAfterSigning ||
                entry.coverage == CoverageStatus::ExtendedByLaterUntrustedSignature) {
                reasons.push_back(coverageMessage);
            }
            if (!truncMsg.isEmpty()) {
                reasons.push_back(truncMsg);
            }
            if (!reasons.isEmpty()) {
                return reasons.join(QStringLiteral("; "));
            }
            return !integrityMsg.isEmpty() ? integrityMsg
                                           : SignaturesPanelWidget::tr("Signature intact, with warnings");
        }

        case TopLevelBadge::VerifiedOffline:
            if (entry.coverage == CoverageStatus::ExtendedByLaterTrustedSignature) {
                return coverageMessage;
            }
            if (!integrityMsg.isEmpty() && !trustMsg.isEmpty()) {
                return SignaturesPanelWidget::tr("%1; %2").arg(integrityMsg, trustMsg);
            }
            return !integrityMsg.isEmpty() ? integrityMsg
                                           : SignaturesPanelWidget::tr("Signed bytes intact");
    }
    return SignaturesPanelWidget::tr("Signature cannot be verified");
}

QString formatFingerprintColonHex(const std::string& cleanHex) {
    if (cleanHex.empty()) {
        return QString();
    }
    QString out;
    out.reserve(static_cast<qsizetype>(cleanHex.size() + cleanHex.size() / 2));
    for (size_t i = 0; i < cleanHex.size(); ++i) {
        if (i > 0 && (i % 2) == 0 && cleanHex[i] != ':' && cleanHex[i - 1] != ':') {
            out.append(QLatin1Char(':'));
        }
        out.append(QLatin1Char(cleanHex[i]));
    }
    return out;
}

}  // namespace

QString signatureBadgeTextFor(pdf::sig::TopLevelBadge badge) {
    switch (badge) {
        case pdf::sig::TopLevelBadge::VerifiedOffline:
            return SignaturesPanelWidget::tr("Signature intact (offline check)");
        case pdf::sig::TopLevelBadge::ValidWithWarnings:
            return SignaturesPanelWidget::tr("Signature intact, with warnings");
        case pdf::sig::TopLevelBadge::CannotVerify:
            return SignaturesPanelWidget::tr("Signature cannot be verified");
        case pdf::sig::TopLevelBadge::Invalid:
            return SignaturesPanelWidget::tr("Signature invalid");
    }
    return SignaturesPanelWidget::tr("Signature cannot be verified");
}

SignatureBadgeVisualState signatureBadgeVisualFor(pdf::sig::TopLevelBadge badge) noexcept {
    switch (badge) {
        case pdf::sig::TopLevelBadge::VerifiedOffline:
            return SignatureBadgeVisualState::VerifiedOffline;
        case pdf::sig::TopLevelBadge::ValidWithWarnings:
            return SignatureBadgeVisualState::ValidWithWarnings;
        case pdf::sig::TopLevelBadge::CannotVerify:
            return SignatureBadgeVisualState::CannotVerify;
        case pdf::sig::TopLevelBadge::Invalid:
            return SignatureBadgeVisualState::Invalid;
    }
    return SignatureBadgeVisualState::CannotVerify;
}

QIcon createSignatureBadgeIcon(SignatureBadgeVisualState state, ColorMode colorMode, int logicalSize) {
    const int size = std::max(12, logicalSize);
    constexpr int dpr = 2;
    QPixmap pm(size * dpr, size * dpr);
    pm.setDevicePixelRatio(static_cast<qreal>(dpr));
    pm.fill(Qt::transparent);

    const BadgePalette pal = paletteFor(state, colorMode);

    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing, true);
    const qreal s = static_cast<qreal>(size);

    switch (state) {
        case SignatureBadgeVisualState::VerifiedOffline: {
            // Distinct shape 1: filled circle with checkmark.
            p.setPen(Qt::NoPen);
            p.setBrush(pal.iconFill);
            p.drawEllipse(QRectF(1.0, 1.0, s - 2.0, s - 2.0));
            QPen checkPen(pal.iconGlyph, std::max(1.8, s * 0.14), Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
            p.setPen(checkPen);
            QPainterPath path;
            path.moveTo(s * 0.27, s * 0.52);
            path.lineTo(s * 0.44, s * 0.69);
            path.lineTo(s * 0.74, s * 0.34);
            p.drawPath(path);
            break;
        }
        case SignatureBadgeVisualState::ValidWithWarnings: {
            // Distinct shape 2: filled triangle with exclamation mark.
            QPolygonF tri;
            tri << QPointF(s * 0.50, 1.2)
                << QPointF(s - 1.2, s - 1.5)
                << QPointF(1.2, s - 1.5);
            p.setPen(Qt::NoPen);
            p.setBrush(pal.iconFill);
            p.drawPolygon(tri);
            QPen bangPen(pal.iconGlyph, std::max(1.7, s * 0.13), Qt::SolidLine, Qt::RoundCap);
            p.setPen(bangPen);
            p.drawLine(QPointF(s * 0.50, s * 0.36), QPointF(s * 0.50, s * 0.61));
            p.setPen(Qt::NoPen);
            p.setBrush(pal.iconGlyph);
            p.drawEllipse(QPointF(s * 0.50, s * 0.76), s * 0.08, s * 0.08);
            break;
        }
        case SignatureBadgeVisualState::CannotVerify: {
            // Distinct shape 3: filled diamond with question mark.
            QPolygonF diamond;
            diamond << QPointF(s * 0.50, 1.0)
                    << QPointF(s - 1.0, s * 0.50)
                    << QPointF(s * 0.50, s - 1.0)
                    << QPointF(1.0, s * 0.50);
            p.setPen(Qt::NoPen);
            p.setBrush(pal.iconFill);
            p.drawPolygon(diamond);
            QPen qPen(pal.iconGlyph, std::max(1.5, s * 0.11), Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
            p.setPen(qPen);
            p.setBrush(Qt::NoBrush);
            QPainterPath qPath;
            qPath.moveTo(s * 0.39, s * 0.40);
            qPath.cubicTo(s * 0.39, s * 0.27, s * 0.62, s * 0.27, s * 0.61, s * 0.41);
            qPath.cubicTo(s * 0.61, s * 0.50, s * 0.50, s * 0.51, s * 0.50, s * 0.60);
            p.drawPath(qPath);
            p.setPen(Qt::NoPen);
            p.setBrush(pal.iconGlyph);
            p.drawEllipse(QPointF(s * 0.50, s * 0.74), s * 0.075, s * 0.075);
            break;
        }
        case SignatureBadgeVisualState::Invalid: {
            // Distinct shape 4: filled octagon with X cross.
            const qreal c = s * 0.28;
            QPolygonF oct;
            oct << QPointF(c, 1.0) << QPointF(s - c, 1.0)
                << QPointF(s - 1.0, c) << QPointF(s - 1.0, s - c)
                << QPointF(s - c, s - 1.0) << QPointF(c, s - 1.0)
                << QPointF(1.0, s - c) << QPointF(1.0, c);
            p.setPen(Qt::NoPen);
            p.setBrush(pal.iconFill);
            p.drawPolygon(oct);
            QPen xPen(pal.iconGlyph, std::max(1.8, s * 0.14), Qt::SolidLine, Qt::RoundCap);
            p.setPen(xPen);
            p.drawLine(QPointF(s * 0.32, s * 0.32), QPointF(s * 0.68, s * 0.68));
            p.drawLine(QPointF(s * 0.68, s * 0.32), QPointF(s * 0.32, s * 0.68));
            break;
        }
        case SignatureBadgeVisualState::InProgress: {
            // Distinct shape 5: outline circle with clock hands.
            QPen ringPen(pal.iconFill, std::max(1.6, s * 0.12), Qt::SolidLine, Qt::RoundCap);
            p.setPen(ringPen);
            p.setBrush(Qt::NoBrush);
            p.drawEllipse(QRectF(2.0, 2.0, s - 4.0, s - 4.0));
            p.drawLine(QPointF(s * 0.50, s * 0.50), QPointF(s * 0.50, s * 0.28));
            p.drawLine(QPointF(s * 0.50, s * 0.50), QPointF(s * 0.68, s * 0.58));
            break;
        }
    }
    p.end();
    return QIcon(pm);
}

QString signatureStatusButtonStyleSheet(SignatureBadgeVisualState state, ColorMode colorMode) {
    const BadgePalette pal = paletteFor(state, colorMode);
    return QStringLiteral(
               "QPushButton {"
               "  background-color: %1;"
               "  color: %2;"
               "  border: %3px solid %4;"
               "  border-radius: 4px;"
               "  padding: 2px 8px;"
               "  font-weight: bold;"
               "}"
               "QPushButton:hover {"
               "  border-width: 2px;"
               "}"
               "QPushButton:focus {"
               "  outline: 2px solid %4;"
               "}")
        .arg(pal.bg.name(), pal.fg.name())
        .arg(pal.borderPx)
        .arg(pal.border.name());
}

// ============================================================================
// SignatureBadgeWidget
// ============================================================================

SignatureBadgeWidget::SignatureBadgeWidget(QWidget* parent)
    : QFrame(parent) {
    setProperty("signatureBadge", true);
    setFrameShape(QFrame::StyledPanel);
    setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Minimum);

    auto* layout = new QHBoxLayout(this);
    layout->setContentsMargins(8, 5, 10, 5);
    layout->setSpacing(6);

    m_iconLabel = new QLabel(this);
    m_iconLabel->setObjectName(QStringLiteral("BadgeIconLabel"));
    m_iconLabel->setTextFormat(Qt::PlainText);
    m_iconLabel->setFixedSize(16, 16);
    m_iconLabel->setAlignment(Qt::AlignCenter);

    m_textLabel = new QLabel(this);
    m_textLabel->setObjectName(QStringLiteral("BadgeTextLabel"));
    m_textLabel->setTextFormat(Qt::PlainText);
    m_textLabel->setWordWrap(true);
    m_textLabel->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Minimum);

    layout->addWidget(m_iconLabel, 0, Qt::AlignVCenter);
    layout->addWidget(m_textLabel, 1, Qt::AlignVCenter);

    setBadge(SignatureBadgeVisualState::CannotVerify,
             signatureBadgeTextFor(pdf::sig::TopLevelBadge::CannotVerify),
             ColorMode::Normal);
}

void SignatureBadgeWidget::setBadge(SignatureBadgeVisualState state,
                                    const QString& text,
                                    ColorMode colorMode) {
    m_state = state;
    m_colorMode = colorMode;
    const QString effectiveText = text.trimmed().isEmpty()
                                      ? signatureBadgeTextFor(pdf::sig::TopLevelBadge::CannotVerify)
                                      : text;
    m_textLabel->setText(effectiveText);
    setAccessibleName(effectiveText);
    m_textLabel->setAccessibleName(effectiveText);
    applyVisuals();
}

void SignatureBadgeWidget::setColorMode(ColorMode colorMode) {
    if (m_colorMode == colorMode) {
        return;
    }
    m_colorMode = colorMode;
    applyVisuals();
}

QString SignatureBadgeWidget::badgeText() const {
    return m_textLabel ? m_textLabel->text() : QString();
}

void SignatureBadgeWidget::applyVisuals() {
    const BadgePalette pal = paletteFor(m_state, m_colorMode);
    const QIcon icon = createSignatureBadgeIcon(m_state, m_colorMode, 16);
    m_iconLabel->setPixmap(icon.pixmap(16, 16));
    setStyleSheet(QStringLiteral(
                      "QFrame[signatureBadge=\"true\"] {"
                      "  background-color: %1;"
                      "  border: %2px solid %3;"
                      "  border-radius: 5px;"
                      "}"
                      "QFrame[signatureBadge=\"true\"] QLabel {"
                      "  background: transparent;"
                      "  border: none;"
                      "  color: %4;"
                      "  font-weight: bold;"
                      "}")
                      .arg(pal.bg.name())
                      .arg(pal.borderPx)
                      .arg(pal.border.name(), pal.fg.name()));
}

// ============================================================================
// SignaturesPanelWidget
// ============================================================================

SignaturesPanelWidget::SignaturesPanelWidget(QWidget* parent)
    : QWidget(parent) {
    setObjectName(QStringLiteral("SignaturesPanel"));
    setAccessibleName(tr("Digital Signatures"));
    setAccessibleDescription(tr("Offline digital signature verification results for the open PDF"));

    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(8, 8, 8, 8);
    root->setSpacing(8);

    // Header section
    m_headerFrame = new QFrame(this);
    m_headerFrame->setObjectName(QStringLiteral("SignaturesPanelHeader"));
    m_headerFrame->setFrameShape(QFrame::StyledPanel);
    auto* headerLayout = new QVBoxLayout(m_headerFrame);
    headerLayout->setContentsMargins(8, 8, 8, 8);
    headerLayout->setSpacing(6);

    m_headerBadge = new SignatureBadgeWidget(m_headerFrame);
    m_headerBadge->setObjectName(QStringLiteral("DocumentSignatureBadge"));
    headerLayout->addWidget(m_headerBadge);

    m_progressLabel = makePlainLabel(QString(), m_headerFrame, QStringLiteral("SignaturesProgressLabel"));
    m_progressLabel->setAccessibleName(tr("Verification status"));
    m_progressLabel->hide();
    headerLayout->addWidget(m_progressLabel);

    m_countsLabel = makePlainLabel(QString(), m_headerFrame, QStringLiteral("SignaturesCountsLabel"));
    m_countsLabel->setAccessibleName(tr("Signature status counts"));
    headerLayout->addWidget(m_countsLabel);

    m_capWarningLabel = makePlainLabel(QString(), m_headerFrame, QStringLiteral("SignaturesCapWarningLabel"));
    m_capWarningLabel->setAccessibleName(tr("Signature count limit warning"));
    m_capWarningLabel->hide();
    headerLayout->addWidget(m_capWarningLabel);

    m_trustStoreLabel = makePlainLabel(
        tr("No trust store found, signers cannot be identified"),
        m_headerFrame,
        QStringLiteral("SignaturesTrustStoreLabel"));
    m_trustStoreLabel->setAccessibleName(tr("Trust store source"));
    headerLayout->addWidget(m_trustStoreLabel);

    root->addWidget(m_headerFrame, 0);

    // Scrollable list of per-signature cards
    m_scrollArea = new QScrollArea(this);
    m_scrollArea->setObjectName(QStringLiteral("SignaturesScrollArea"));
    m_scrollArea->setAccessibleName(tr("Document signatures list"));
    m_scrollArea->setWidgetResizable(true);
    m_scrollArea->setFrameShape(QFrame::NoFrame);

    m_cardsContainer = new QWidget(m_scrollArea);
    m_cardsContainer->setObjectName(QStringLiteral("SignaturesCardsContainer"));
    m_cardsLayout = new QVBoxLayout(m_cardsContainer);
    m_cardsLayout->setContentsMargins(0, 0, 0, 0);
    m_cardsLayout->setSpacing(8);
    m_cardsLayout->addStretch(1);
    m_scrollArea->setWidget(m_cardsContainer);

    root->addWidget(m_scrollArea, 1);

    // Fixed offline-check footer (always shown)
    m_footerFrame = new QFrame(this);
    m_footerFrame->setObjectName(QStringLiteral("SignaturesPanelFooterFrame"));
    m_footerFrame->setFrameShape(QFrame::StyledPanel);
    auto* footerLayout = new QVBoxLayout(m_footerFrame);
    footerLayout->setContentsMargins(8, 6, 8, 6);
    footerLayout->setSpacing(0);

    m_footerLabel = makePlainLabel(
        tr("Offline check only: revocation is not checked. This is not a legally certified validation."),
        m_footerFrame,
        QStringLiteral("SignaturesPanelFooter"));
    m_footerLabel->setAccessibleName(tr("Offline verification disclaimer"));
    footerLayout->addWidget(m_footerLabel);

    root->addWidget(m_footerFrame, 0);

    applyTheme();
    clearReport();
}

void SignaturesPanelWidget::clearReport() {
    m_report = SignatureReport{};
    m_displayedCount = 0;
    m_progressCompleted = 0;
    m_progressTotal = 0;

    m_headerBadge->setBadge(SignatureBadgeVisualState::CannotVerify,
                            tr("No signatures"),
                            m_colorMode);
    m_progressLabel->clear();
    m_progressLabel->hide();
    m_countsLabel->setText(
        tr("Intact: %1 · Warnings: %2 · Cannot verify: %3 · Invalid: %4").arg(0).arg(0).arg(0).arg(0));
    m_capWarningLabel->clear();
    m_capWarningLabel->hide();
    m_trustStoreLabel->setText(tr("No trust store found, signers cannot be identified"));
    m_trustStoreLabel->setVisible(true);
    rebuildCards();
}

void SignaturesPanelWidget::setVerifyingProgress(int completedSignatures, int totalSignatures) {
    m_progressCompleted = std::max(0, completedSignatures);
    m_progressTotal = std::max(0, totalSignatures);

    m_report.status = SignatureReportStatus::InProgress;
    if (m_progressTotal > 0) {
        m_report.totalSignatureCount = std::max(m_report.totalSignatureCount, m_progressTotal);
    }

    const QString badgeTxt = (m_progressTotal > 0)
                                 ? tr("Verifying… (%1/%2)").arg(m_progressCompleted).arg(m_progressTotal)
                                 : tr("Verifying…");
    m_headerBadge->setBadge(SignatureBadgeVisualState::InProgress, badgeTxt, m_colorMode);
    m_progressLabel->setText(
        m_progressTotal > 0
            ? tr("Verifying %1 of %2 signatures…").arg(m_progressCompleted).arg(m_progressTotal)
            : tr("Verifying signatures…"));
    m_progressLabel->show();
    m_countsLabel->setText(
        tr("Intact: %1 · Warnings: %2 · Cannot verify: %3 · Invalid: %4").arg(0).arg(0).arg(0).arg(0));
    m_capWarningLabel->hide();
    m_trustStoreLabel->setText(tr("Checking system trust store…"));
    m_trustStoreLabel->setVisible(true);
    rebuildCards();
}

void SignaturesPanelWidget::setReport(const SignatureReport& report) {
    m_report = report;

    if (report.status == SignatureReportStatus::Idle ||
        report.status == SignatureReportStatus::NoSignatures) {
        clearReport();
        return;
    }

    if (report.status == SignatureReportStatus::InProgress) {
        setVerifyingProgress(0, report.totalSignatureCount);
        return;
    }

    // Document-level badge (distinct shape + localized text).
    m_headerBadge->setBadge(signatureBadgeVisualFor(report.documentBadge),
                            signatureBadgeTextFor(report.documentBadge),
                            m_colorMode);

    // Special document-level states.
    if (report.status == SignatureReportStatus::DocumentChanged || report.documentChangedOnDisk) {
        m_progressLabel->setText(
            tr("Document changed on disk — signatures cannot be verified; reopen the document to verify."));
        m_progressLabel->show();
    } else if (report.status == SignatureReportStatus::Unavailable || report.verifierUnavailable) {
        m_progressLabel->setText(
            tr("Signature verifier is unavailable on this platform — this does not mean the signature is invalid."));
        m_progressLabel->show();
    } else if (report.status == SignatureReportStatus::MetadataFailed) {
        m_progressLabel->setText(
            tr("Signature metadata could not be read from the PDF worker."));
        m_progressLabel->show();
    } else {
        m_progressLabel->clear();
        m_progressLabel->hide();
    }

    // Per-category badge counts across verified signatures.
    int intactCount = 0;
    int warningCount = 0;
    int cannotVerifyCount = 0;
    int invalidCount = 0;
    for (const auto& entry : report.signatures) {
        switch (entry.badgeResult.badge) {
            case pdf::sig::TopLevelBadge::VerifiedOffline:
                ++intactCount;
                break;
            case pdf::sig::TopLevelBadge::ValidWithWarnings:
                ++warningCount;
                break;
            case pdf::sig::TopLevelBadge::CannotVerify:
                ++cannotVerifyCount;
                break;
            case pdf::sig::TopLevelBadge::Invalid:
                ++invalidCount;
                break;
        }
    }
    m_countsLabel->setText(
        tr("Intact: %1 · Warnings: %2 · Cannot verify: %3 · Invalid: %4")
            .arg(intactCount)
            .arg(warningCount)
            .arg(cannotVerifyCount)
            .arg(invalidCount));

    if (report.signatureCountExceedsCap ||
        report.totalSignatureCount > static_cast<int>(pdf::sig::kMaxSignaturesPerDocument)) {
        m_capWarningLabel->setText(
            tr("Only the first %1 of %2 signatures were verified; additional signatures were not checked.")
                .arg(static_cast<int>(report.signatures.size()))
                .arg(report.totalSignatureCount));
        m_capWarningLabel->show();
    } else {
        m_capWarningLabel->clear();
        m_capWarningLabel->hide();
    }

    // Trust-store line (always shown in header).
    if (!report.noTrustStoreFound && report.caBundleSource != pdf::sig::CaBundleSource::None) {
        const QString sourceText = trustStoreSourceDisplay(report.caBundleSource);
        m_trustStoreLabel->setText(tr("System roots from %1").arg(sourceText));
    } else {
        m_trustStoreLabel->setText(tr("No trust store found, signers cannot be identified"));
    }
    m_trustStoreLabel->setVisible(true);

    rebuildCards();
    applyTheme();
}

void SignaturesPanelWidget::setColorMode(ColorMode colorMode) {
    if (m_colorMode == colorMode) {
        return;
    }
    m_colorMode = colorMode;
    if (m_headerBadge) {
        m_headerBadge->setColorMode(colorMode);
    }
    for (auto* badge : findChildren<SignatureBadgeWidget*>()) {
        badge->setColorMode(colorMode);
    }
    applyTheme();
}

void SignaturesPanelWidget::rebuildCards() {
    while (m_cardsLayout->count() > 0) {
        QLayoutItem* item = m_cardsLayout->takeAt(0);
        if (QWidget* w = item->widget()) {
            w->hide();
            w->setParent(nullptr);
            delete w;
        }
        delete item;
    }

    m_displayedCount = 0;

    if (m_report.signatures.empty()) {
        m_cardsLayout->addStretch(1);
        return;
    }

    // Sort signatures strictly in PDF order (by entry.index ascending), never by signed range end.
    std::vector<size_t> displayOrder(m_report.signatures.size());
    std::iota(displayOrder.begin(), displayOrder.end(), 0U);
    std::stable_sort(displayOrder.begin(), displayOrder.end(), [&](size_t a, size_t b) {
        return m_report.signatures[a].index < m_report.signatures[b].index;
    });

    std::vector<QWidget*> focusChain;
    focusChain.reserve(displayOrder.size() * 2);

    for (size_t pos = 0; pos < displayOrder.size(); ++pos) {
        const auto& entry = m_report.signatures[displayOrder[pos]];

        // Sanitize every PDF-derived and certificate-derived string before constructing any widget.
        const ExtractedCommonName cnInfo = extractCommonNameFromSubject(entry.signerSubject, 128);
        const SanitizedDisplayString sanSubject = sanitizeDisplayString(entry.signerSubject, 256);
        const SanitizedDisplayString sanIssuer = sanitizeDisplayString(entry.signerIssuer, 256);
        const SanitizedDisplayString sanSerial = sanitizeDisplayString(entry.signerSerialHex, 128);
        const SanitizedDisplayString sanNotBefore = sanitizeDisplayString(entry.signerNotBeforeIso, 64);
        const SanitizedDisplayString sanNotAfter = sanitizeDisplayString(entry.signerNotAfterIso, 64);
        const SanitizedDisplayString sanFingerprint = sanitizeDisplayString(entry.signerFingerprintSha256Hex, 128);
        const SanitizedDisplayString sanKeyAlg = sanitizeDisplayString(entry.signerKeyAlgorithm, 64);
        const SanitizedDisplayString sanDigestAlg = sanitizeDisplayString(entry.digestAlgorithm, 64);
        const SanitizedDisplayString sanSigAlg = sanitizeDisplayString(entry.signatureAlgorithm, 64);
        const SanitizedDisplayString sanSubFilter = sanitizeDisplayString(entry.subFilter, 128);
        const SanitizedDisplayString sanReason = sanitizeDisplayString(entry.reason, 256);
        const SanitizedDisplayString sanTimestampIso = sanitizeDisplayString(entry.timestampTimeIso, 64);
        const std::string& rawClaimed = !entry.claimedSigningTimeIso.empty()
                                            ? entry.claimedSigningTimeIso
                                            : entry.claimedTime;
        const SanitizedDisplayString sanClaimedTime = sanitizeDisplayString(rawClaimed, 64);
        const ExtractedCommonName laterCn = extractCommonNameFromSubject(entry.laterSignerName, 128);
        const SanitizedDisplayString sanDiag = sanitizeDisplayString(entry.diagnosticDetail, 256);

        const auto anyFlag = [&](auto pred) {
            return pred(cnInfo.sanitized) || pred(sanSubject) || pred(sanIssuer) ||
                   pred(sanSubFilter) || pred(sanReason) || pred(sanClaimedTime) ||
                   pred(laterCn.sanitized);
        };
        const bool anyModified = anyFlag([](const SanitizedDisplayString& s) {
            return s.wasModified || s.hadControls || s.hadBidi || s.hadInvisible ||
                   s.hadExcessCombiningMarks || s.hadInvalidUtf8 || s.truncated;
        });
        const bool anyExcessCombining = anyFlag([](const SanitizedDisplayString& s) {
            return s.hadExcessCombiningMarks;
        });
        const bool anyMixedScripts = anyFlag([](const SanitizedDisplayString& s) {
            return s.mixedScripts;
        });

        auto* card = new QFrame(m_cardsContainer);
        card->setObjectName(QStringLiteral("SignatureCard_%1").arg(pos));
        card->setProperty("signatureCard", true);
        card->setProperty("signatureIndex", entry.index);
        card->setFrameShape(QFrame::StyledPanel);
        card->setAccessibleName(tr("Signature %1").arg(entry.index + 1));

        auto* cardLayout = new QVBoxLayout(card);
        cardLayout->setContentsMargins(8, 8, 8, 8);
        cardLayout->setSpacing(5);

        // Per-signature badge (distinct shape + localized text).
        auto* entryBadge = new SignatureBadgeWidget(card);
        entryBadge->setObjectName(QStringLiteral("SignatureEntryBadge_%1").arg(pos));
        entryBadge->setBadge(signatureBadgeVisualFor(entry.badgeResult.badge),
                             signatureBadgeTextFor(entry.badgeResult.badge),
                             m_colorMode);
        cardLayout->addWidget(entryBadge);

        // Signer display name (plain text; show "(no name)" when a raw subject sanitized to empty).
        QString signerDisplay;
        if (!cnInfo.displayName.empty()) {
            signerDisplay = QString::fromStdString(cnInfo.displayName);
        } else if (!entry.signerSubject.empty()) {
            signerDisplay = tr("(no name)");
        } else {
            signerDisplay = tr("Signature #%1 (unknown signer)").arg(entry.index + 1);
        }
        auto* signerLabel = makePlainLabel(signerDisplay, card, QStringLiteral("SignatureSignerName_%1").arg(pos));
        signerLabel->setProperty("signatureRole", QStringLiteral("signerName"));
        signerLabel->setProperty("pdfDerivedLabel", true);
        signerLabel->setAccessibleName(tr("Signer name for signature %1").arg(entry.index + 1));
        QFont signerFont = signerLabel->font();
        signerFont.setBold(true);
        signerLabel->setFont(signerFont);
        clipLabelHeight(signerLabel, 4);
        cardLayout->addWidget(signerLabel);

        // Coverage message (with sanitized later signer name).
        const QString coverageMessage = formatCoverageMessage(entry, laterCn);

        // Summary line strictly from badgeResult (honors timeout & helper-error overrides).
        const QString summaryLine = formatEntrySummaryLine(entry, coverageMessage);
        auto* summaryLabel = makePlainLabel(summaryLine, card, QStringLiteral("SignatureSummary_%1").arg(pos));
        summaryLabel->setProperty("signatureRole", QStringLiteral("summary"));
        summaryLabel->setProperty("pdfDerivedLabel", true);
        summaryLabel->setAccessibleName(tr("Verification summary for signature %1").arg(entry.index + 1));
        clipLabelHeight(summaryLabel, 6);
        cardLayout->addWidget(summaryLabel);

        // Unusual-characters / mixed-script notice whenever any PDF/certificate text was modified or flagged.
        if (anyModified || anyMixedScripts) {
            QString noticeText;
            if (anyModified && anyMixedScripts) {
                noticeText = tr("Unusual characters removed; mixed scripts detected");
            } else if (anyMixedScripts) {
                noticeText = tr("Unusual characters detected (mixed scripts)");
            } else {
                noticeText = tr("Unusual characters removed");
            }
            auto* noticeLabel = makePlainLabel(noticeText, card, QStringLiteral("SignatureSanitizerNotice_%1").arg(pos));
            noticeLabel->setProperty("signatureRole", QStringLiteral("sanitizerNotice"));
            noticeLabel->setAccessibleName(tr("Sanitizer warning for signature %1").arg(entry.index + 1));
            noticeLabel->setToolTip(tr("Some characters in this signature's certificate or metadata were stripped or flagged for safety."));
            cardLayout->addWidget(noticeLabel);
        }

        // Expand/collapse details toggle button.
        auto* toggleBtn = new QPushButton(tr("Show details"), card);
        toggleBtn->setObjectName(QStringLiteral("SignatureDetailsToggle_%1").arg(pos));
        toggleBtn->setCheckable(true);
        toggleBtn->setChecked(false);
        toggleBtn->setAccessibleName(tr("Toggle details for signature %1").arg(entry.index + 1));
        toggleBtn->setToolTip(tr("Expand or collapse certificate and signature details"));
        cardLayout->addWidget(toggleBtn, 0, Qt::AlignLeft);
        focusChain.push_back(toggleBtn);

        // Expandable details container (collapsed by default).
        // Uses stacked full-width rows instead of QFormLayout so wrapped multi-line labels inside
        // QScrollArea never clip vertically.
        auto* detailsWidget = new QWidget(card);
        detailsWidget->setObjectName(QStringLiteral("SignatureDetails_%1").arg(pos));
        detailsWidget->setVisible(false);

        auto* detailsLayout = new QVBoxLayout(detailsWidget);
        detailsLayout->setContentsMargins(2, 6, 2, 2);
        detailsLayout->setSpacing(6);

        auto addDetailRow = [&](const QString& labelText, const QString& valueText,
                                const QString& objName, const QString& accName,
                                int maxLines = 8) {
            auto* rowBox = new QWidget(detailsWidget);
            auto* rowLayout = new QVBoxLayout(rowBox);
            rowLayout->setContentsMargins(0, 0, 0, 0);
            rowLayout->setSpacing(1);

            auto* keyLbl = makePlainLabel(labelText, rowBox);
            QFont kf = keyLbl->font();
            kf.setBold(true);
            kf.setPointSizeF(std::max(8.0, kf.pointSizeF() - 0.5));
            keyLbl->setFont(kf);
            keyLbl->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);

            auto* valLbl = makePlainLabel(valueText, rowBox, objName);
            valLbl->setProperty("pdfDerivedLabel", true);
            valLbl->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
            valLbl->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Minimum);
            valLbl->setAccessibleName(accName);
            clipLabelHeight(valLbl, maxLines);

            rowLayout->addWidget(keyLbl);
            rowLayout->addWidget(valLbl);
            detailsLayout->addWidget(rowBox);
        };

        const QString notAvail = tr("Not available");
        const QString subjectDisplay = !sanSubject.text.empty()
                                           ? QString::fromStdString(sanSubject.text)
                                           : (!entry.signerSubject.empty() ? tr("(no name)") : notAvail);
        addDetailRow(tr("Subject"),
                     subjectDisplay,
                     QStringLiteral("SignatureDetailSubject_%1").arg(pos),
                     tr("Signer certificate subject"));
        addDetailRow(tr("Issuer"),
                     sanIssuer.text.empty() ? notAvail : QString::fromStdString(sanIssuer.text),
                     QStringLiteral("SignatureDetailIssuer_%1").arg(pos),
                     tr("Signer certificate issuer"));
        addDetailRow(tr("Serial"),
                     sanSerial.text.empty() ? notAvail : QString::fromStdString(sanSerial.text),
                     QStringLiteral("SignatureDetailSerial_%1").arg(pos),
                     tr("Certificate serial number"));

        const QString validityText = (!sanNotBefore.text.empty() || !sanNotAfter.text.empty())
                                         ? tr("%1 to %2").arg(
                                               sanNotBefore.text.empty() ? notAvail : QString::fromStdString(sanNotBefore.text),
                                               sanNotAfter.text.empty() ? notAvail : QString::fromStdString(sanNotAfter.text))
                                         : notAvail;
        addDetailRow(tr("Validity"),
                     validityText,
                     QStringLiteral("SignatureDetailValidity_%1").arg(pos),
                     tr("Certificate validity dates"));

        // SHA-256 fingerprint + Copy button.
        {
            auto* fpBox = new QWidget(detailsWidget);
            auto* fpBoxLayout = new QVBoxLayout(fpBox);
            fpBoxLayout->setContentsMargins(0, 0, 0, 0);
            fpBoxLayout->setSpacing(2);

            auto* keyLbl = makePlainLabel(tr("SHA-256 Fingerprint"), fpBox);
            QFont kf = keyLbl->font();
            kf.setBold(true);
            kf.setPointSizeF(std::max(8.0, kf.pointSizeF() - 0.5));
            keyLbl->setFont(kf);
            fpBoxLayout->addWidget(keyLbl);

            auto* fpRow = new QWidget(fpBox);
            auto* fpLayout = new QHBoxLayout(fpRow);
            fpLayout->setContentsMargins(0, 0, 0, 0);
            fpLayout->setSpacing(6);

            const QString fpFormatted = formatFingerprintColonHex(sanFingerprint.text);
            auto* fpLabel = makePlainLabel(
                fpFormatted.isEmpty() ? notAvail : fpFormatted,
                fpRow,
                QStringLiteral("SignatureDetailFingerprint_%1").arg(pos));
            fpLabel->setProperty("pdfDerivedLabel", true);
            fpLabel->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
            fpLabel->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Minimum);
            fpLabel->setAccessibleName(tr("Certificate SHA-256 fingerprint"));
            clipLabelHeight(fpLabel, 5);
            fpLayout->addWidget(fpLabel, 1);

            auto* copyBtn = new QPushButton(tr("Copy"), fpRow);
            copyBtn->setObjectName(QStringLiteral("SignatureCopyFingerprint_%1").arg(pos));
            copyBtn->setAccessibleName(tr("Copy SHA-256 fingerprint for signature %1").arg(entry.index + 1));
            copyBtn->setToolTip(tr("Copy SHA-256 fingerprint to clipboard"));
            copyBtn->setEnabled(!fpFormatted.isEmpty());
            connect(copyBtn, &QPushButton::clicked, copyBtn, [fpFormatted]() {
                if (QClipboard* cb = QApplication::clipboard()) {
                    cb->setText(fpFormatted);
                }
            });
            fpLayout->addWidget(copyBtn, 0, Qt::AlignTop);
            focusChain.push_back(copyBtn);

            fpBoxLayout->addWidget(fpRow);
            detailsLayout->addWidget(fpBox);
        }

        // Key, digest, and signature algorithms.
        QString keyAlgText = sanKeyAlg.text.empty() ? notAvail : QString::fromStdString(sanKeyAlg.text);
        if (entry.signerKeyBits > 0 && !sanKeyAlg.text.empty()) {
            keyAlgText = tr("%1 (%2-bit)").arg(keyAlgText).arg(entry.signerKeyBits);
        }
        const QString digestText = sanDigestAlg.text.empty() ? notAvail : QString::fromStdString(sanDigestAlg.text);
        const QString sigAlgText = sanSigAlg.text.empty() ? notAvail : QString::fromStdString(sanSigAlg.text);
        addDetailRow(tr("Algorithms"),
                     tr("Key: %1 · Digest: %2 · Signature: %3").arg(keyAlgText, digestText, sigAlgText),
                     QStringLiteral("SignatureDetailAlgorithms_%1").arg(pos),
                     tr("Key, digest, and signature algorithms"));

        // Time basis (never shows claimed time as verified).
        const QString timeBasisText = formatTimeBasisMessage(entry, sanTimestampIso, sanClaimedTime);
        addDetailRow(tr("Time basis"),
                     timeBasisText,
                     QStringLiteral("SignatureDetailTimeBasis_%1").arg(pos),
                     tr("Signing time and evaluation time basis"));

        // SubFilter.
        addDetailRow(tr("SubFilter"),
                     sanSubFilter.text.empty() ? tr("Not specified") : QString::fromStdString(sanSubFilter.text),
                     QStringLiteral("SignatureDetailSubFilter_%1").arg(pos),
                     tr("PDF signature SubFilter"));

        // Sanitized /Reason.
        addDetailRow(tr("Reason"),
                     sanReason.text.empty() ? tr("None") : QString::fromStdString(sanReason.text),
                     QStringLiteral("SignatureDetailReason_%1").arg(pos),
                     tr("Declared signing reason"));

        // Coverage.
        addDetailRow(tr("Coverage"),
                     coverageMessage,
                     QStringLiteral("SignatureDetailCoverage_%1").arg(pos),
                     tr("Signed byte-range coverage"));

        // DocMDP.
        addDetailRow(tr("DocMDP"),
                     formatDocMdpMessage(entry.docMdpPermission),
                     QStringLiteral("SignatureDetailDocMdp_%1").arg(pos),
                     tr("Declared DocMDP certification permission"));

        // Warnings list.
        QStringList warnings;
        if ((entry.warningFlags & pdf::sig::kVerifierWarnWeakSha1) != 0U) {
            warnings.push_back(tr("Uses deprecated SHA-1 digest"));
        }
        if ((entry.warningFlags & pdf::sig::kVerifierWarnWeakKey) != 0U) {
            warnings.push_back(tr("Signing key is below minimum recommended strength"));
        }
        if ((entry.warningFlags & pdf::sig::kVerifierWarnWeakAlgorithm) != 0U) {
            warnings.push_back(tr("Uses weak or unsupported cryptographic algorithm"));
        }
        if ((entry.warningFlags & pdf::sig::kVerifierWarnTimestampUntrusted) != 0U) {
            warnings.push_back(tr("Timestamp authority is not trusted"));
        }
        if ((entry.warningFlags & pdf::sig::kVerifierWarnTimestampInvalid) != 0U) {
            warnings.push_back(tr("Embedded timestamp token is invalid"));
        }
        if ((entry.warningFlags & pdf::sig::kVerifierWarnClaimedTimeIgnored) != 0U) {
            warnings.push_back(tr("Claimed signing time is unverified and was not used to excuse expiry"));
        }
        if ((entry.warningFlags & pdf::sig::kVerifierWarnOfflineNoRevocation) != 0U ||
            entry.revocation == pdf::sig::RevocationStatus::NotCheckedOffline) {
            warnings.push_back(tr("Revocation status not checked (offline verification only)"));
        }
        if ((entry.warningFlags & pdf::sig::kVerifierWarnUnsupportedLegacyNoSignedAttrs) != 0U) {
            warnings.push_back(tr("Legacy CMS signature without signed attributes is unsupported"));
        }
        if (!entry.badgeResult.truncationWarning.empty()) {
            warnings.push_back(translateBadgeSentence(entry.badgeResult.truncationWarning));
        }
        if (entry.timedOut ||
            (entry.verifierError == pdf::sig::VerifierErrorCode::InternalError && !sanDiag.text.empty())) {
            warnings.push_back(sanDiag.text.empty()
                                   ? tr("Verifier helper could not complete verification")
                                   : QString::fromStdString(sanDiag.text));
        }
        if (anyExcessCombining) {
            warnings.push_back(tr("Excess stacked combining marks were removed from certificate or signature text"));
        }
        if (anyModified) {
            warnings.push_back(tr("Unusual characters were removed from certificate or signature text"));
        }
        if (anyMixedScripts) {
            warnings.push_back(tr("Mixed scripts detected in certificate or signature text (possible lookalike name)"));
        }
        warnings.removeDuplicates();

        addDetailRow(tr("Warnings"),
                     warnings.isEmpty() ? tr("None") : warnings.join(QStringLiteral("\n")),
                     QStringLiteral("SignatureDetailWarnings_%1").arg(pos),
                     tr("Signature verification warnings"),
                     10);

        cardLayout->addWidget(detailsWidget);

        connect(toggleBtn, &QPushButton::toggled, detailsWidget, [toggleBtn, detailsWidget](bool checked) {
            detailsWidget->setVisible(checked);
            toggleBtn->setText(checked ? SignaturesPanelWidget::tr("Hide details")
                                       : SignaturesPanelWidget::tr("Show details"));
        });

        m_cardsLayout->addWidget(card);
        ++m_displayedCount;
    }

    // Wire explicit deterministic tab order across interactive controls.
    for (size_t i = 0; i + 1 < focusChain.size(); ++i) {
        QWidget::setTabOrder(focusChain[i], focusChain[i + 1]);
    }

    m_cardsLayout->addStretch(1);
}

void SignaturesPanelWidget::applyTheme() {
    if (m_colorMode == ColorMode::HighContrast) {
        setStyleSheet(QStringLiteral(
            "QWidget#SignaturesPanel { background-color: #000000; color: #ffffff; }"
            "QFrame#SignaturesPanelHeader, QFrame#SignaturesPanelFooterFrame, QFrame[signatureCard=\"true\"] {"
            "  background-color: #000000; color: #ffffff; border: 2px solid #ffffff; border-radius: 4px;"
            "}"
            "QLabel { color: #ffffff; }"
            "QLabel[signatureRole=\"sanitizerNotice\"] { color: #ffd700; font-weight: bold; }"
            "QPushButton { background-color: #000000; color: #ffffff; border: 2px solid #ffffff; padding: 3px 8px; }"
            "QPushButton:focus { border-color: #ffd700; }"));
    } else if (m_colorMode == ColorMode::Inverted) {
        setStyleSheet(QStringLiteral(
            "QWidget#SignaturesPanel { background-color: #1f2327; color: #e6e8eb; }"
            "QFrame#SignaturesPanelHeader, QFrame#SignaturesPanelFooterFrame, QFrame[signatureCard=\"true\"] {"
            "  background-color: #282c31; color: #e6e8eb; border: 1px solid #454b52; border-radius: 4px;"
            "}"
            "QLabel { color: #e6e8eb; }"
            "QLabel[signatureRole=\"sanitizerNotice\"] { color: #fbbf24; font-weight: bold; }"
            "QPushButton { background-color: #343a40; color: #f1f3f5; border: 1px solid #6c757d; border-radius: 3px; padding: 3px 8px; }"));
    } else {
        setStyleSheet(QStringLiteral(
            "QFrame#SignaturesPanelHeader, QFrame#SignaturesPanelFooterFrame, QFrame[signatureCard=\"true\"] {"
            "  border: 1px solid #c5ccd3; border-radius: 4px;"
            "}"
            "QLabel[signatureRole=\"sanitizerNotice\"] { color: #8a4b00; font-weight: bold; }"
            "QLabel#SignaturesPanelFooter { font-size: 11px; }"));
    }
}

}  // namespace ui
