#ifndef BSSH_KITTY_DIACRITICS_H
#define BSSH_KITTY_DIACRITICS_H

/*
 * kitty's Unicode placeholders (U+10EEEE) carry a picture's row, column
 * and the top byte of its id as combining marks; this is kitty's table of
 * which mark means which number.
 */
const int BSSH_KITTY_DIACRITIC_COUNT = 297;
extern const char32_t bssh_kitty_diacritics[BSSH_KITTY_DIACRITIC_COUNT];

/* The number a mark stands for, or -1 for a mark that is not one. */
int bssh_kitty_diacritic_value(char32_t mark);

#endif /* BSSH_KITTY_DIACRITICS_H */
