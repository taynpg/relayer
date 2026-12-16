#pragma once

#include <QDialog>
#include <QInputDialog>
#include <QLineEdit>
#include <QString>
#include <QWidget>

namespace relayer::gui {

// QInputDialog::getText() derives its width from a short label, which clips
// long Chinese prompts and paths. Every text prompt in the GUI goes through
// this helper so new-folder/rename/profile/fill dialogs share a comfortable
// minimum width without changing their static getText-style call sites.
inline QString getWideText(QWidget* parent, const QString& title,
                           const QString& label, QLineEdit::EchoMode echo,
                           const QString& value, bool* ok)
{
    QInputDialog dialog(parent);
    dialog.setWindowTitle(title);
    dialog.setLabelText(label);
    dialog.setTextEchoMode(echo);
    dialog.setTextValue(value);
    dialog.setMinimumWidth(520);

    const int result = dialog.exec();
    if (ok)
        *ok = result == QDialog::Accepted;
    return result == QDialog::Accepted ? dialog.textValue() : QString();
}

} // namespace relayer::gui
