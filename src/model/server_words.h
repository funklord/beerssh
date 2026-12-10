#ifndef BSSH_SERVER_WORDS_H
#define BSSH_SERVER_WORDS_H

#include <QString>

/*
 * A server's words made fit to show: no control or direction-changing
 * characters, line breaks kept, and no longer than `limit`. They arrive
 * before anybody has logged in, from whatever answered the connection.
 */
QString bssh_server_words(const QString &text, int limit);

/*
 * A remote's words as a tooltip. Qt draws one as HTML when it looks like
 * it, and has no other way of being told not to; this is the same text,
 * spelled so that it comes out as written. For a label or a message box,
 * setTextFormat(Qt::PlainText) says it.
 */
QString bssh_plain_tooltip(const QString &text);

#endif /* BSSH_SERVER_WORDS_H */
