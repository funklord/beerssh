#ifndef BSSH_SERVER_WORDS_H
#define BSSH_SERVER_WORDS_H

#include <QString>

/*
 * A server's words made fit to show: no control or direction-changing
 * characters, line breaks kept, and no longer than `limit`. They arrive
 * before anybody has logged in, from whatever answered the connection.
 */
QString bssh_server_words(const QString &text, int limit);

#endif /* BSSH_SERVER_WORDS_H */
