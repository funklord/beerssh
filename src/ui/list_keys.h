#ifndef BSSH_LIST_KEYS_H
#define BSSH_LIST_KEYS_H

#include <QObject>
#include <QPointer>

#include <functional>

class QListWidget;
class QPoint;

/*
 * A list a tap opens, for a keyboard too (project.md sec 6.1): the arrows find
 * a row, Enter, Space or a remote's Select opens the current one, and Menu or
 * Shift+F10 is the hold, where there is something for it.
 *
 * QListWidget's own itemActivated is not it: where the platform opens on one
 * click it comes with every tap as well, and the row opened twice.
 *
 * And no row looks chosen until something chooses it. Qt makes the first one
 * current as the list takes the keyboard, whenever that is -- on Android once
 * the window has the focus, well after it is shown. The first arrow goes to
 * that row all the same.
 */
class bssh_list_keys : public QObject {
	Q_OBJECT

public:
	bssh_list_keys(QListWidget *list, std::function<void()> open,
	               std::function<void(const QPoint &)> menu = {});

protected:
	bool eventFilter(QObject *watched, QEvent *event) override;

private:
	QListWidget *m_list;
	std::function<void()> m_open;
	std::function<void(const QPoint &)> m_menu;
	bool m_passing = false;   /* the focus being handed on to the list */
};

#endif /* BSSH_LIST_KEYS_H */
