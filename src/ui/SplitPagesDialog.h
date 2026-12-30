#pragma once

#include "PageSplitPlan.h"
#include <QDialog>
#include <QStringList>

class QComboBox;
class QLineEdit;
class QLabel;
class QListWidget;
class QSpinBox;
class QDialogButtonBox;

namespace ui {

class SplitPagesDialog : public QDialog {
    Q_OBJECT

public:
    explicit SplitPagesDialog(int pageCount, const QString& sourcePath, QWidget* parent = nullptr);

    const PageSplitPlan& plan() const noexcept { return m_plan; }
    QString outputDirectory() const;
    QString baseName() const;
    QStringList previewNames() const;
    QListWidget* previewList() const noexcept { return m_preview; }
    void setSignatureImpactNotice(const QString& notice);
    QString signatureImpactNotice() const;

private Q_SLOTS:
    void updatePreview();
    void browseForFolder();

private:
    int m_pageCount{0};
    PageSplitPlan m_plan;
    QComboBox* m_mode{nullptr};
    QLineEdit* m_ranges{nullptr};
    QSpinBox* m_everyN{nullptr};
    QLineEdit* m_outputDirectory{nullptr};
    QLineEdit* m_baseName{nullptr};
    QLabel* m_errorLabel{nullptr};
    QLabel* m_signatureNoticeLabel{nullptr};
    QListWidget* m_preview{nullptr};
    QDialogButtonBox* m_buttons{nullptr};
};

} // namespace ui
