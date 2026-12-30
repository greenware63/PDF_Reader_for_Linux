#include "SplitPagesDialog.h"

#include <QComboBox>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPushButton>
#include <QSpinBox>
#include <QVBoxLayout>
#include <algorithm>

namespace ui {

SplitPagesDialog::SplitPagesDialog(int pageCount, const QString& sourcePath, QWidget* parent)
    : QDialog(parent), m_pageCount(pageCount) {
    setObjectName(QStringLiteral("SplitPagesDialog"));
    setWindowTitle(tr("Split PDF"));
    resize(560, 520);

    const QFileInfo sourceInfo(sourcePath);
    const QString initialDirectory = sourcePath.isEmpty() ? QDir::homePath() : sourceInfo.absolutePath();
    const QString initialBaseName = sourceInfo.completeBaseName().isEmpty()
        ? QStringLiteral("document")
        : sourceInfo.completeBaseName();

    auto* root = new QVBoxLayout(this);
    auto* form = new QFormLayout();

    m_mode = new QComboBox(this);
    m_mode->setObjectName(QStringLiteral("splitMode"));
    m_mode->setAccessibleName(tr("Split mode"));
    m_mode->addItem(tr("Page ranges"));
    m_mode->addItem(tr("Every N pages"));
    form->addRow(tr("Split mode:"), m_mode);

    m_ranges = new QLineEdit(QStringLiteral("1-2, 3, 4-5"), this);
    m_ranges->setObjectName(QStringLiteral("splitRanges"));
    m_ranges->setAccessibleName(tr("Page ranges"));
    m_ranges->setPlaceholderText(tr("For example: 1-2, 3, 4-5"));
    form->addRow(tr("Ranges (one part per token):"), m_ranges);

    m_everyN = new QSpinBox(this);
    m_everyN->setObjectName(QStringLiteral("splitEveryN"));
    m_everyN->setAccessibleName(tr("Pages per split part"));
    m_everyN->setRange(1, std::max(1, pageCount));
    m_everyN->setValue(std::min(10, std::max(1, pageCount)));
    form->addRow(tr("Pages per part:"), m_everyN);

    auto* folderRow = new QWidget(this);
    auto* folderLayout = new QHBoxLayout(folderRow);
    folderLayout->setContentsMargins(0, 0, 0, 0);
    m_outputDirectory = new QLineEdit(initialDirectory, folderRow);
    m_outputDirectory->setObjectName(QStringLiteral("splitOutputDirectory"));
    m_outputDirectory->setAccessibleName(tr("Output folder"));
    auto* browse = new QPushButton(tr("Browse…"), folderRow);
    browse->setObjectName(QStringLiteral("splitBrowseFolder"));
    browse->setAccessibleName(tr("Browse for output folder"));
    folderLayout->addWidget(m_outputDirectory, 1);
    folderLayout->addWidget(browse);
    form->addRow(tr("Output folder:"), folderRow);

    m_baseName = new QLineEdit(initialBaseName, this);
    m_baseName->setObjectName(QStringLiteral("splitBaseName"));
    m_baseName->setAccessibleName(tr("Output file base name"));
    form->addRow(tr("Base name:"), m_baseName);

    root->addLayout(form);
    m_errorLabel = new QLabel(this);
    m_errorLabel->setObjectName(QStringLiteral("splitValidationMessage"));
    m_errorLabel->setTextFormat(Qt::PlainText);
    m_errorLabel->setWordWrap(true);
    root->addWidget(m_errorLabel);

    root->addWidget(new QLabel(tr("Output files:"), this));
    m_preview = new QListWidget(this);
    m_preview->setObjectName(QStringLiteral("splitPreview"));
    m_preview->setAccessibleName(tr("Split output file preview"));
    root->addWidget(m_preview, 1);

    m_signatureNoticeLabel = new QLabel(this);
    m_signatureNoticeLabel->setObjectName(QStringLiteral("splitSignatureNotice"));
    m_signatureNoticeLabel->setTextFormat(Qt::PlainText);
    m_signatureNoticeLabel->setWordWrap(true);
    m_signatureNoticeLabel->setAccessibleName(tr("Signed document notice"));
    m_signatureNoticeLabel->setStyleSheet(QStringLiteral(
        "QLabel#splitSignatureNotice {"
        "  background-color: #fff4e5;"
        "  color: #5c3c00;"
        "  border: 1px solid #d9822b;"
        "  border-radius: 4px;"
        "  padding: 6px 8px;"
        "}"));
    m_signatureNoticeLabel->hide();
    root->addWidget(m_signatureNoticeLabel);

    m_buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    m_buttons->setObjectName(QStringLiteral("splitDialogButtons"));
    if (auto* okBtn = m_buttons->button(QDialogButtonBox::Ok)) {
        okBtn->setAccessibleName(tr("Split PDF"));
    }
    if (auto* cancelBtn = m_buttons->button(QDialogButtonBox::Cancel)) {
        cancelBtn->setAccessibleName(tr("Cancel splitting PDF"));
    }
    root->addWidget(m_buttons);

    QWidget::setTabOrder(m_mode, m_ranges);
    QWidget::setTabOrder(m_ranges, m_everyN);
    QWidget::setTabOrder(m_everyN, m_outputDirectory);
    QWidget::setTabOrder(m_outputDirectory, browse);
    QWidget::setTabOrder(browse, m_baseName);
    QWidget::setTabOrder(m_baseName, m_preview);
    QWidget::setTabOrder(m_preview, m_buttons);

    connect(m_mode, qOverload<int>(&QComboBox::currentIndexChanged), this, &SplitPagesDialog::updatePreview);
    connect(m_ranges, &QLineEdit::textChanged, this, &SplitPagesDialog::updatePreview);
    connect(m_everyN, qOverload<int>(&QSpinBox::valueChanged), this, &SplitPagesDialog::updatePreview);
    connect(m_outputDirectory, &QLineEdit::textChanged, this, &SplitPagesDialog::updatePreview);
    connect(m_baseName, &QLineEdit::textChanged, this, &SplitPagesDialog::updatePreview);
    connect(browse, &QPushButton::clicked, this, &SplitPagesDialog::browseForFolder);
    connect(m_buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(m_buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    updatePreview();
}

QString SplitPagesDialog::outputDirectory() const {
    return QDir::cleanPath(m_outputDirectory->text().trimmed());
}

QString SplitPagesDialog::baseName() const {
    return m_baseName->text().trimmed();
}

QStringList SplitPagesDialog::previewNames() const {
    QStringList names;
    names.reserve(m_preview->count());
    for (int i = 0; i < m_preview->count(); ++i) {
        names.push_back(m_preview->item(i)->text());
    }
    return names;
}

void SplitPagesDialog::setSignatureImpactNotice(const QString& notice) {
    if (!m_signatureNoticeLabel) {
        return;
    }
    const QString clean = notice.trimmed();
    m_signatureNoticeLabel->setText(clean);
    m_signatureNoticeLabel->setVisible(!clean.isEmpty());
}

QString SplitPagesDialog::signatureImpactNotice() const {
    return m_signatureNoticeLabel ? m_signatureNoticeLabel->text() : QString();
}

void SplitPagesDialog::updatePreview() {
    std::string error;
    const bool planValid = m_mode->currentIndex() == 0
        ? PageSplitPlan::parseRanges(m_ranges->text().toStdString(), m_pageCount, m_plan, &error)
        : PageSplitPlan::everyNPages(m_pageCount, m_everyN->value(), m_plan, &error);

    m_ranges->setEnabled(m_mode->currentIndex() == 0);
    m_everyN->setEnabled(m_mode->currentIndex() == 1);
    m_preview->clear();
    if (planValid) {
        const std::string base = m_baseName->text().trimmed().toUtf8().toStdString();
        const auto& parts = m_plan.parts();
        for (size_t i = 0; i < parts.size(); ++i) {
            const std::string name = PageSplitPlan::fileName(base, parts.size(), i + 1, parts[i]);
            m_preview->addItem(QString::fromUtf8(name.data(), static_cast<qsizetype>(name.size())));
        }
    }

    const QFileInfo folderInfo(outputDirectory());
    const bool folderValid = folderInfo.exists() && folderInfo.isDir() && folderInfo.isWritable();
    const bool nameValid = !m_baseName->text().trimmed().isEmpty();
    QString message = QString::fromStdString(error);
    if (planValid && !folderValid) {
        message = tr("Choose an existing writable output folder.");
    } else if (planValid && folderValid && !nameValid) {
        message = tr("Enter a base name for the output files.");
    }
    m_errorLabel->setText(message);
    if (auto* ok = m_buttons->button(QDialogButtonBox::Ok)) {
        ok->setEnabled(planValid && folderValid && nameValid);
    }
}

void SplitPagesDialog::browseForFolder() {
    const QString folder = QFileDialog::getExistingDirectory(this, tr("Choose Split Output Folder"), outputDirectory());
    if (!folder.isEmpty()) {
        m_outputDirectory->setText(folder);
    }
}

} // namespace ui
