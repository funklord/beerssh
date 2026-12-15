#ifndef BSSH_BIDI_H
#define BSSH_BIDI_H

#include <QList>

#include "term/screen.h"

/*
 * Right-to-left text in a line, for display (the BiDi in Terminal
 * Emulators recommendation's implicit mode, which BDSM, CSI 8 h, asks
 * for; kitty 1.0 and WezTerm read it). The grid stays in the order the
 * program wrote it; only what is drawn is reordered.
 *
 * A compact form of UAX 9 for one left-to-right paragraph: strong
 * letters set the direction, numbers in right-to-left text keep their
 * own order inside it, neutrals take the direction of the strong
 * characters on both sides or else the paragraph's, trailing blanks stay
 * at the end, and runs are reversed level by level. No explicit
 * embeddings or isolates. A wide glyph moves with its second half.
 *
 * Returns, for each visual column, the logical column drawn there; empty
 * where the line holds nothing right-to-left, which is to say "as it is".
 * mirrored says, per visual column, whether the glyph is to be drawn
 * mirrored (a bracket in right-to-left text).
 */
/*
 * The paragraph's direction (step 3): left to right or right to left as
 * SCP set it, or from the line's first strong letter (DEC 2501, the
 * recommendation's auto mode), falling back to SCP's where it has none.
 * A right-to-left paragraph is drawn from the right edge.
 */
enum bssh_bidi_paragraph_t { BSSH_BIDI_LTR, BSSH_BIDI_RTL, BSSH_BIDI_AUTO_LTR, BSSH_BIDI_AUTO_RTL };

QList<int> bssh_bidi_visual_order(const QList<bssh_cell_t> &line, QList<bool> *mirrored = nullptr,
                                  bssh_bidi_paragraph_t paragraph = BSSH_BIDI_LTR);

#endif /* BSSH_BIDI_H */
