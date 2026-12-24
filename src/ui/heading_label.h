#ifndef BSSH_HEADING_LABEL_H
#define BSSH_HEADING_LABEL_H

#include <QLabel>
#include <QString>

/*
 * A heading over a part of a page: `text` in bold, as written. Its format
 * is set rather than guessed, since qtkit's words-as-written shows the
 * markup of a label that does not say it is rich (qtkit_plain.h), and the
 * text is escaped, since a heading may quote a name.
 */
inline QLabel *bssh_heading_label(const QString &text, QWidget *parent) {
	QLabel *label = new QLabel(QStringLiteral("<b>%1</b>").arg(text.toHtmlEscaped()), parent);
	label->setTextFormat(Qt::RichText);
	return label;
}

#endif /* BSSH_HEADING_LABEL_H */
