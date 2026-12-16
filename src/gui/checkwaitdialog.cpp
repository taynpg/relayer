#include "checkwaitdialog.h"

#include <QCloseEvent>
#include <QHBoxLayout>
#include <QLabel>
#include <QProgressBar>
#include <QPushButton>
#include <QVBoxLayout>

namespace relayer::gui {

CheckWaitDialog::CheckWaitDialog(const QUuid& id, QWidget* parent)
    : QDialog(parent)
    , m_id(id)
{
    setWindowTitle(QStringLiteral("正在校验文件"));
    setModal(false);
    setMinimumWidth(320);

    auto* layout = new QVBoxLayout(this);
    m_label = new QLabel(QStringLiteral("正在检查文件…"), this);
    m_label->setWordWrap(true);
    m_bar = new QProgressBar(this);
    m_bar->setRange(0, 100);
    m_bar->setValue(0);
    layout->addWidget(m_label);
    layout->addWidget(m_bar);

    auto* controls = new QHBoxLayout();
    m_abandonButton = new QPushButton(QStringLiteral("放弃本批任务"), this);
    connect(m_abandonButton, &QPushButton::clicked, this, &CheckWaitDialog::onAbandon);
    controls->addStretch(1);
    controls->addWidget(m_abandonButton);
    layout->addLayout(controls);
}

void CheckWaitDialog::setDescription(const QString& text)
{
    m_description = text;
    m_label->setText(m_description);
}

void CheckWaitDialog::setProgress(int done, int total)
{
    if (total > 0) {
        m_bar->setRange(0, total);
        m_bar->setValue(done);
        m_label->setText(QStringLiteral("%1（%2/%3）").arg(m_description).arg(done).arg(total));
    } else {
        m_bar->setRange(0, 0); // indeterminate
        m_label->setText(m_description);
    }
}

void CheckWaitDialog::onAbandon()
{
    m_dismissed = true; // avoid a second abandon() from closeEvent
    emit abandoned(m_id);
    close();
}

void CheckWaitDialog::dismiss()
{
    m_dismissed = true;
    close();
}

void CheckWaitDialog::closeEvent(QCloseEvent* event)
{
    // Closing the wait window means giving up the batch, unless the app itself
    // dismissed it because the check phase finished normally.
    if (!m_dismissed)
        emit abandoned(m_id);
    event->accept();
}

} // namespace relayer::gui
