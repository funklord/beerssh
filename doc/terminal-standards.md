# Terminal standards: what BeerSSH and qtty support

**One document, kept identical in two trees**: `doc/terminal-standards.md` in
beerssh and in qtty (the holder, 2026-12-14). BeerSSH is a terminal; qtty
renders Qt Widgets applications on one. So each row is a standard or a
de-facto extension, and the two columns answer different questions about it:

- **BeerSSH**, as the terminal: does it do what the sequence asks, answer the
  query, or send that form of key or mouse report?
  `yes` / `partial` (what is missing is said) / `no`.
- **qtty**, as the application: `uses` (sends it), `detects` (asks the
  terminal first, uses it only if supported), `parses` (understands it as
  input or a reply, never sends it), `partial`, `no`, or `n/a` (meaningless
  for an application).

**Keeping it one document.** Each tree edits its own column, and the rows
are shared. A change made in one tree goes into the other in the same piece
of work: commit it, then send the whole file to the other tree's inbox,
`.git/cc-inbox/`. The other tree replaces its copy with it and changes
nothing else. A new row is added to both columns at once, and a column the
other tree has not measured yet says `unknown`.

**How it was measured**, 2026-12-14: from the code, not from either
project.md. For BeerSSH that was libvterm with every `vterm-patch/` applied,
plus `src/`. For qtty it was `src/backend/ansi/` and `src/graphics/`. Check
a cell against the code before relying on it. A cell that has gone stale
is put right in the tree that owns the column.

**Where the two meet.** When qtty runs inside BeerSSH, what it gets is
what both columns allow. Today the only gap is the clipboard: a copy from
qtty (OSC 52) reaches the clipboard only on a host where the person allowed
it, which is BeerSSH's default on purpose. The rest of what qtty uses, BeerSSH supports, and what
qtty asks about first it does without when the answer is no.

### Basics

| Feature | Reference | BeerSSH | qtty |
|---|---|---|---|
| C0 controls: BEL BS HT LF VT FF CR SO SI | ECMA-48 / VT100 | **yes** -- BEL raises bell; SO/SI shift G1/G0 | **partial** -- emits CR LF between rows and BEL for the bell only |
| Cursor movement: CUU CUD CUF CUB CUP HVP CHA VPA VPR HPA HPR CNL CPL | ECMA-48 | **yes** -- all listed handled by libvterm | **partial** -- CUP only (CSI row;col H); no relative moves |
| Erase and edit: ED EL ECH ICH DCH IL DL | ECMA-48 | **yes** | **partial** -- EL for a row's trailing plain blanks; writes only the cells that differ from what it last wrote, each run addressed with CUP; no ED/ECH/ICH/DCH/IL/DL |
| Scroll: SU SD, IND NEL RI | ECMA-48 / VT100 | **yes** -- ESC D/E/M hoisted to C1 IND/NEL/RI | **no** -- no SU/SD/IND/RI; scrolling is a repaint |
| REP (repeat last graphic character) | ECMA-48 | **yes** -- ignored with nothing to repeat (vterm-patch/0019); XTGETTCAP answers rep | **detects** -- XTGETTCAP rep asked alone; a run of one character, colours and attributes goes out as the character and CSI n b where that is shorter; never a cluster |
| DECSTBM top and bottom margins | VT100 | **yes** -- invalid region ignored as xterm (patch 0022) | **no** -- no scroll regions set |
| DECSLRM left and right margins, DECLRMM (mode 69) | VT420 | **yes** -- DECBI/DECFI/SL/SR absent; wraps to col 0 in DECLRMM | **no** -- not emitted |
| Tab stops: HTS TBC CHT CBT | ECMA-48 / VT100 | **yes** | **no** -- no HTS/TBC/CHT; CSI Z parsed only as Shift+Tab key |
| DECSC DECRC, and CSI s / CSI u (SCOSC/SCORC) | VT100 / SCO | **yes** -- CSI s saves only when DECLRMM off (patch 0022) | **no** -- not emitted; cursor placed absolutely |
| RIS full reset, DECSTR soft reset | VT100 / VT220 | **yes** -- reset also clears kitty/modifyOtherKeys/links (patch 0005) | **no** -- no RIS/DECSTR; restores modes explicitly on exit |
| DECALN screen alignment test | VT100 | **yes** -- resets margins, homes cursor | **n/a** -- terminal test pattern, meaningless for an app |

### Charsets

| Feature | Reference | BeerSSH | qtty |
|---|---|---|---|
| UTF-8 input and output | ISO 10646 | **yes** -- split sequences held back between reads | **uses** -- writes glyphs as UTF-8, decodes UTF-8 key input |
| DEC special graphics (line drawing), G0-G3 designation, SO/SI | VT100 | **yes** -- G0-G3 via ESC ( ) * + | **no** -- no G0-G3 designation; Unicode box drawing instead |
| SS2 / SS3 single shifts, LS2 LS3 | VT220 | **yes** -- ESC N/O hoisted to C1; LS2/LS3 and LS1R-LS3R too | **no** -- ESC O parsed only as SS3 key input, never shifted |
| National replacement character sets | VT220 | **partial** -- only UK (ESC ( A); no other national sets | **no** -- not used |

### SGR

| Feature | Reference | BeerSSH | qtty |
|---|---|---|---|
| Bold, faint, italic, underline, blink, inverse, conceal, strike | ECMA-48 | **yes** -- blink half a second lit, half dark; conceal drawn blank, copied as text | **partial** -- 1 2 3 4 5 7 9; no conceal (8) |
| Double underline (SGR 21 / 4:2) | ECMA-48 / kitty | **yes** -- two lines | **no** -- not emitted |
| Curly, dotted, dashed underline (SGR 4:3 4:4 4:5) | kitty / vte | **yes** -- curly, dotted, dashed, each drawn as itself | **no** -- plain SGR 4 only |
| Underline colour (SGR 58 / 59) | kitty / vte | **yes** -- 58 in 38's forms; 59 back to the text's | **no** -- no SGR 58/59 |
| Overline (SGR 53 / 55) | ECMA-48 | **yes** -- drawn along the cell's top; in DECRQSS (vterm-patch/0031) | **no** -- no SGR 53 |
| 16 colours, bright 90-97 / 100-107 | aixterm | **yes** | **uses** -- 30-37/40-47 and aixterm 90-97/100-107; no bold-as-bright |
| 256 colours (38;5 / 48;5) | xterm | **yes** | **uses** -- 38;5 / 48;5 when depth is 256 |
| 24-bit colour, semicolon and colon forms (38;2 / 38:2::) | ITU T.416 / xterm | **yes** -- 38;2, 38:2:r:g:b and ITU 38:2:id:r:g:b | **detects** -- XTGETTCAP RGB/Tc, then env; semicolon form only |
| COLORTERM=truecolor advertised | convention | **yes** -- truecolor sent as SSH env; sshd AcceptEnv must allow | **uses** -- reads COLORTERM truecolor/24bit as an upward hint |

### Modes

| Feature | Reference | BeerSSH | qtty |
|---|---|---|---|
| DECCKM cursor keys mode (?1) | VT100 | **yes** | **parses** -- SS3 arrows decoded; ?1 never set |
| DECKPAM / DECKPNM application keypad | VT100 | **yes** | **parses** -- SS3 keypad keys decoded; DECKPAM never sent |
| DECAWM autowrap (?7) | VT100 | **yes** | **no** -- never set or reset |
| DECOM origin mode (?6) | VT100 | **yes** | **no** -- not used |
| IRM insert mode (4) | ECMA-48 | **yes** | **no** -- not used; CSI 8 l/h is BDSM, not IRM |
| LNM new line mode (20) | ECMA-48 | **yes** | **no** -- not used |
| DECTCEM cursor visible (?25) | VT220 | **yes** | **uses** -- ?25 hide/show around frames and on exit |
| Cursor blink (?12) | xterm | **yes** | **no** -- no ?12; DECSCUSR steady shapes only |
| DECSCNM reverse video screen (?5) | VT100 | **yes** -- view swaps colours on signal | **no** -- not used |
| DECCOLM 80/132 columns (?3) | VT100 | **no** -- ?3 not recognised | **no** -- not used |
| Alternate screen ?47 ?1047 ?1048 ?1049 | xterm | **yes** -- 47/1047/1048/1049; DECRQM 1049 answered from src | **uses** -- ?1049 only, on entry and exit |
| Bracketed paste (?2004) | xterm | **yes** -- switchable feature, on by default | **uses** -- DECRQM asked but ?2004h sent regardless; 200~/201~ parsed |
| Focus in/out reports (?1004) | xterm | **yes** -- switchable feature, on by default | **uses** -- ?1004 set unconditionally; CSI I/O parsed |
| Synchronized output (?2026) | contour / iTerm2 spec | **yes** -- implemented in src, DECRQM answered (patch 0004) | **detects** -- ?2026 brackets frames only if DECRQM says usable |
| Grapheme cluster mode (?2027) | contour spec | **yes** -- vterm-patch/0027; switchable | **no** -- ?2027 never queried or set |
| In-band resize notifications (?2048) | contour spec | **yes** -- reported when set and at each change; window-size switch | **no** -- ?2048 not used; SIGWINCH plus CSI 8;r;c t parsed |

### Mouse

| Feature | Reference | BeerSSH | qtty |
|---|---|---|---|
| X10 mouse (?9) | xterm | **yes** -- presses only, no modifiers (vterm-patch/0033) | **no** -- legacy CSI M reports not decoded |
| Normal tracking (?1000) | xterm | **yes** -- gated by sgr-mouse feature | **no** -- uses 1002 instead |
| Button-event tracking (?1002) | xterm | **yes** -- drag motion forwarded by view | **uses** -- set unconditionally on entry |
| Any-event tracking (?1003) | xterm | **yes** | **uses** -- on top of ?1002, for highlights and tool tips; given up while the link is behind (project.md 8.857) |
| UTF-8 coordinates (?1005) | xterm | **yes** | **no** -- not used |
| SGR encoding (?1006) | xterm | **yes** | **uses** -- SGR decoding; DECRQM asked, but ?1006h sent regardless |
| urxvt encoding (?1015) | urxvt | **yes** -- urxvt +32 fixed (vterm-patch/0025) | **no** -- not used |
| SGR pixel coordinates (?1016) | xterm | **yes** -- pixels from the grid's top left; a move within a cell reported (vterm-patch/0033) | **no** -- cell coordinates only |
| Alternate scroll: wheel as arrow keys on the alternate screen (?1007) | xterm | **yes** -- set by default (3 arrows a notch), DECRQM answered, reset by a program or RIS sets it back | **no** -- ?1007 not used; wheel comes via SGR mouse |

### Keyboard

| Feature | Reference | BeerSSH | qtty |
|---|---|---|---|
| kitty keyboard protocol (CSI > u, CSI ? u, progressive flags) | kitty | **yes** -- all 5 flags; flag 4's base key on Linux and Windows only | **detects** -- CSI ? u asked; pushes flag 1 if answered, and sets 31 (all five) while a widget asks for key releases |
| kitty flag 1: disambiguate escape codes | kitty | **yes** -- Esc, Ctrl and Alt chords and the keypad as CSI u; text stays text | **uses** -- Esc, Ctrl+I against Tab, Ctrl+Shift+letter |
| kitty flag 2: report event types (press, repeat, release) | kitty | **yes** -- releases for keys pressed that way; X11 autorepeat releases dropped | **uses** -- while a widget asks; real KeyRelease, autorepeat as isAutoRepeat() |
| kitty flag 4: report alternate keys (shifted, base layout) | kitty | **partial** -- shifted with Shift held; base layout from the scan code on Linux and Windows, not macOS or Android | **uses** -- base-layout key becomes nativeScanCode() as an X key code; the key's own code where no base is sent |
| kitty flag 8: report all keys as escape codes | kitty | **yes** -- keypad, modifiers alone (as the left keys), Enter, Tab, Backspace | **uses** -- while a widget asks; keypad, modifier, media and F13+ keys delivered as Qt keys |
| kitty flag 16: report associated text | kitty | **yes** -- the text as codepoints, never a control code | **uses** -- while a widget asks; Shift+A arrives as "A" |
| win32-input-mode (CSI ? 9001 h; reports CSI Vk;Sc;Uc;Kd;Cs;Rc _) | Microsoft ConPTY spec #4999 | **no** -- ?9001 not recognised | **no** -- ConPTY only, and Windows Terminal now speaks kitty's |
| xterm modifyOtherKeys (CSI > 4 ; n m) | xterm | **yes** -- level 3 clamped to 2; XTQMODKEYS answered | **detects** -- XTQMODKEYS asked; level 2 set where it is answered and kitty's is not, reset on exit; CSI 27;m;k ~ decoded |
| Modified cursor and function keys (CSI 1;5A etc.) | xterm | **yes** -- xterm-style CSI 1;mod X | **parses** -- xterm modifier parameter decoded on CSI A-D, ~, P-S |

### Cursor

| Feature | Reference | BeerSSH | qtty |
|---|---|---|---|
| DECSCUSR cursor shape (block, underline, bar, blinking) | VT520 / xterm | **yes** -- block/underline/bar, blink or steady | **uses** -- block/underline/bar steady; 0 q on exit |
| OSC 12 cursor colour, OSC 112 reset | xterm | **partial** -- query answered; setting refused, as for 10 and 11 | **no** -- no OSC 12/112 |

### Queries

| Feature | Reference | BeerSSH | qtty |
|---|---|---|---|
| DA1 primary device attributes (CSI c) | VT100 | **yes** -- ?1;2c, with 4 for sixel and 52 where the host may set the clipboard (OSC 52) | **uses** -- sent as reply fence; attribute 4 taken as sixel |
| DA2 secondary device attributes (CSI > c) | VT220 | **yes** -- answers >0;100;0c | **no** -- not sent |
| DA3 tertiary device attributes (CSI = c) | VT420 | **yes** -- unit ID answered as zeros, as xterm | **no** -- not sent |
| DSR status (CSI 5 n) and CPR cursor position (CSI 6 n), DECXCPR (CSI ? 6 n) | VT100 | **yes** -- DECXCPR omits page parameter | **uses** -- CSI 5 n after a frame, ten a second at most, to tell how far behind the terminal is; no 6n |
| DECRQM mode query, ANSI and DEC (CSI ? Ps $ p) | VT300 | **yes** -- ANSI form added by vterm-patch/0024; off features say 0 | **uses** -- asks ?1006 ?1004 ?2004 ?2026; DECRPM parsed |
| DECRQSS setting query (DCS $ q) | VT300 | **yes** -- SGR, DECSTBM, DECSLRM, DECSCUSR, DECSCA only | **no** -- not sent |
| XTVERSION terminal name and version (CSI > q) | xterm | **yes** -- answers BeerSSH(version) (patch 0006) | **partial** -- sent only when $TMUX set, to confirm tmux |
| XTGETTCAP terminfo query (DCS + q) | xterm | **partial** -- TN, Co/colors, RGB, Tc, rep, Ss, Se, Smulx, Setulc, smxx, rmxx, Smol, Rmol, and Ms where the host may set the clipboard; others 0+r | **uses** -- asks RGB and Tc to decide truecolour, and rep in a request of its own |
| XTWINOPS size reports (CSI 14 t, 16 t, 18 t) | xterm / dtterm | **yes** -- 14 t, 16 t and 18 t answered | **uses** -- CSI 14t/16t at start and on resize; 4t/6t replies parsed |
| XTWINOPS resize and move requests (CSI 8 t, 3 t, ...) | xterm / dtterm | **no** -- deliberately silent | **no** -- never requests a resize or move |
| Title push and pop (CSI 22 t / 23 t) | xterm | **yes** -- window title; ten deep, as xterm | **uses** -- 22;2t on entry, 23;2t on exit |
| OSC 10 / 11 foreground and background, set and query | xterm | **partial** -- query answered; set ignored on purpose | **uses** -- OSC 10/11 queried for ground; never set |
| OSC 4 palette set and query, OSC 104 reset | xterm | **partial** -- OSC 4 query only; set and OSC 104 ignored | **partial** -- OSC 4 queried for 0-15; never set or reset |
| DECRQCRA rectangle checksum | VT420 | **no** -- deliberately not answered (screen read-back) | **no** -- not sent |
| ENQ answerback | VT100 | **no** -- ENQ ignored, no answerback | **no** -- not sent |

### OSC

| Feature | Reference | BeerSSH | qtty |
|---|---|---|---|
| OSC 0 / 1 / 2 window and icon title | xterm | **yes** -- OSC 0/2 to tab and window; OSC 1 icon name ignored | **uses** -- OSC 2 window title only; no OSC 0/1 |
| OSC 7 current directory | convention (vte, iTerm2) | **yes** -- also iTerm2 OSC 1337 CurrentDir= | **no** -- not emitted |
| OSC 8 hyperlinks | egmontkob spec | **yes** -- switchable feature | **no** -- no OSC 8 |
| OSC 52 clipboard write | xterm | **yes** -- off by default, per-host preset; 64 KB cap | **uses** -- OSC 52 c or p, size-capped |
| OSC 52 clipboard read | xterm | **yes** -- off by default, per-host preset; each query shows what would be sent and goes only on a yes; silence otherwise | **no** -- deliberately not queried |
| OSC 133 prompt and command marks | FinalTerm | **yes** -- A/B mark prompts, jumped to; D's exit status kept per command, a failed one marked beside its prompt; the last command's output selected (View); kitty's click_events=1 and 2 move the cursor by arrow keys; k=s/k=c continuation prompts; aid, cl and redraw ignored | **no** -- no OSC 133 |
| Desktop notifications: OSC 9, OSC 777, OSC 99 | iTerm2 / urxvt / kitty | **partial** -- all three notify; 9 and 777 when not looked at. 99 as kitty and foot do it on a Linux desktop: i=, title, body and buttons in pieces and base64, a=focus/report, c=1 close reports, p=close, p=alive, p=? (answered with what the platform does), u=, w=, o=, through the desktop's notification service. Not icons or sounds; on Android its own notifications too; where no service runs, shown plain and nothing reported back. A setting turns them plain or off | **detects** -- 99 where p=? is answered: i=, title and body in base64, a=focus,report where offered, f=, w=, a later one replacing by its id, the activation report read. 777 or 9 only to a terminal that names itself in TERM_PROGRAM or TERM (iTerm2, WezTerm, Ghostty, an older foot) |
| OSC 9;4 progress bar | ConEmu / Windows Terminal | **yes** -- in front of the tab's and the window's title: 45%, failed, busy, paused | **no** -- no OSC 9;4 |
| OSC 22 mouse pointer shape | xterm / kitty | **yes** -- CSS and X11 names, kitty's push, pop and ? query; unknown names refused | **no** -- no OSC 22 |
| OSC 66 text sizing | kitty | **yes** -- s=, w=, n/d, v, h drawn (vterm-patch/0037); kept through the history, a resize and a kept shell's repaint. Not the rule that text written into a block's lower rows steps past it: there the block becomes ordinary text | **no** -- no OSC 66 |

### Graphics

| Feature | Reference | BeerSSH | qtty |
|---|---|---|---|
| Sixel images (DCS q) | VT340 | **yes** -- libsixel; not in Android build (BSSH_NO_SIXEL) | **detects** -- DA1 attribute 4, else TERM guess when silent |
| kitty graphics protocol (APC G) | kitty | **partial** -- direct base64, zlib (o=z), store and place (a=t, a=p, p=, C=1, x y w h), every d= but image numbers, answers as q= asks (naming the frame, r=, for a=f and a=a, as kitty's), animation frames (a=f, a=a, a=c, d=f) played and bounded; file, temporary file and shared memory (t=f, t=t, t=s, S=, O=) for a program on this machine only, with kitty's and Ghostty's checks, refused over SSH | **detects** -- APC G query i=31 (and zlib i=32) before use; frame edits (a=f, r=1, X=1) where an edit of a stored pixel, i=34, answers OK: a picture replacing the one before it at the same place and size goes out as the rectangle that changed; paced by the OK answers, at most two unanswered, new pictures held rather than queued; c= and r= where a picture's pixels are not whole cells of the terminal or are fewer than it is shown in (it is never enlarged before it is sent), cropped by x y w h at its painter's clip; t=s for pictures of 32 KB and more where a pixel in shared memory, i=35, answers OK, so a local terminal |
| kitty graphics query (a=q) | kitty | **yes** -- loads the pixel; OK where a transmit would draw, else EINVAL | **uses** -- i=31 raw and i=32 compressed, answered OK or not |
| kitty graphics zlib payloads (o=z) | kitty | **yes** -- inflated under the largest image's size | **detects** -- sent compressed only where the i=32 query answered OK and i=33, a payload that will not inflate, did not |
| kitty Unicode placeholders (U+10EEEE) | kitty | **yes** -- virtual placements (U=1), id in the foreground colour, placement id in the underline colour, row, column and top byte from kitty's diacritics, bare cells following the one before; ids below 2^31 | **detects** -- only inside tmux, with kitty and truecolour proven |
| iTerm2 inline images (OSC 1337 File=) | iTerm2 | **yes** -- File= inline, width/height in cells | **partial** -- only via TERM_PROGRAM/QTTY_GRAPHICS when nothing answers |

### Width

| Feature | Reference | BeerSSH | qtty |
|---|---|---|---|
| Character width from a current Unicode version | Unicode / wcwidth | **yes** -- combining and wide tables from Unicode 15.1 (vterm-patch/0032) | **uses** -- East Asian Width W and F from Unicode 15.1, generated from EastAsianWidth.txt; zero width by category |
| East Asian ambiguous-width handling | UAX 11 | **no** -- always narrow; CJK variant compiled out, no option | **no** -- ambiguous characters taken as narrow |
| Emoji presentation (VS16) as two cells | UTS 51 | **partial** -- VS16 widens only with mode 2027 set | **uses** -- VS16 and flag pairs counted as two cells |

### Lines

| Feature | Reference | BeerSSH | qtty |
|---|---|---|---|
| DECDHL / DECDWL double height and width lines | VT100 | **partial** -- drawn double, the cursor with them; a kept shell's repaint and a reflow draw them at normal size | **no** -- not emitted |

### Rectangles

| Feature | Reference | BeerSSH | qtty |
|---|---|---|---|
| DECSCA, DECSED, DECSEL selective erase | VT220 | **yes** | **no** -- not emitted |
| DECFRA DECERA DECCRA DECCARA rectangle edits | VT420 | **partial** -- DECFRA, DECERA, DECSERA and DECCRA (vterm-patch/0034); not DECCARA or DECRARA | **no** -- not emitted |

### Text

| Feature | Reference | BeerSSH | qtty |
|---|---|---|---|
| Bidirectional text | UAX 9 | **partial** -- BDSM (CSI 8 h/l, DECRQM) reorders right-to-left text for display, line by line: strong letters, digits inside Hebrew or Arabic kept in order, neutrals by their neighbours, ASCII bracket pairs, mirrored glyphs; off unless a program sets it. selection, copying and the mouse go by where a cell is drawn; a paragraph's direction from SCP (CSI 2 SP k) or its first strong letter (DEC 2501), a right-to-left one drawn from the right edge. Not kitty's per-line settings (the direction is the one in force when drawn), nor explicit embeddings and isolates | **uses** -- Qt orders text; sets BDSM explicit (CSI 8 l) |

### Identity

| Feature | Reference | BeerSSH | qtty |
|---|---|---|---|
| Own terminfo entry / TERM value | ncurses | **no** -- TERM=xterm-256color, settable per host; ships that entry for local shells | **n/a** -- terminal identity; qtty reads TERM only as fallback |


## Proposed: video and audio between qtty and BeerSSH

Status: proposed by BeerSSH 2026-12-14, on the holder's direction ("extend
kitty; audio on its own SSH channel, multiplexed in-band where only one
stream exists"). Nothing here is settled until both trees have said so in
this section. Each part says which tree builds it.

**Video is kitty's graphics protocol, the standard parts first.** No new
picture format:

- **Store once, place often.** `a=t` stores an image under `i`; `a=p`
  shows it; the same `i` and `p` replaces the earlier placement in one
  step. `a=d,d=a` (lower case) removes placements and keeps the data, so
  an unchanged frame is a re-place, never a re-send.
- **Send only what changed.** `a=f,r=1,x=X,y=Y,s=W,v=H,X=1` writes a
  rectangle into frame 1, the one shown, in place; inside a `?2026`
  bracket nothing shows until the bracket closes, so one image is a
  double buffer without a second frame to keep. A moving sprite on a
  still background is a few hundred bytes, not a screen. (`a=f` without
  `r` adds a frame each time, and `a=a,c=N` shows frame N: right for an
  animation played by the terminal, unbounded for a video.)
- **Pace by the answers.** Without `q`, the terminal answers each
  transmission `OK` once it has decoded it. The sender keeps at most two
  frames unanswered and drops, rather than queues, the frames it cannot
  send. The link and the terminal's decoder then set the frame rate, and
  latency stays one or two frames however slow either is.
- **One frame, one bracket.** Each frame inside `?2026h` ... `?2026l`, so
  a terminal never paints half of one.

**The extension: a clock.** Kitty frames carry no time. A new APC,
`ESC _ media ; <key=value,...> [; payload] ESC \`, answered only by a
terminal that implements it (qtty asks, fenced by DA1, as for kitty):

| Command | Meaning |
|---|---|
| `a=q` | Query. Reply `ESC _ media;a=q;v=1,pcm=s16le,rates=8000-192000,ch=1:2[,socket=...] ESC \`; `v=1` alone where the terminal plays no sound (its pictures then never wait). |
| `a=open,s=S,rate=R,ch=C,fmt=s16le` | Open audio stream S, 1 to 255. Its sample count is the media clock. |
| `a=pcm,s=S;<base64>` | In-band audio for S, at most 4096 bytes of base64 a piece. The terminal holds at most 2 s of a stream ahead of the ear and drops what comes past that: the sender paces itself. |
| `a=close,s=S` | End stream S; what is buffered still plays. |
| `a=at,s=S,t=T` | Inside a `?2026` bracket, before its `?2026l`: the frame is shown when stream S has been heard up to sample T, and nothing after the `?2026l` is processed until then. Already heard, unknown, or more than 2 s off: shown at once; held, never longer than 2 s. |

BeerSSH has the table above since 2026-12-15 (its `media` terminal
feature, on by default): the sound is mixed and played through snurra's
output, and a terminal replaying a kept shell's history plays none of
it again. The socket below too, since the same day. Heard end to end
with qtty's sender (bef6ab6) the same day, in-band in a local terminal and on
the socket over SSH: two seconds of 440 Hz arrived as 2.000 s at the level
sent, with no gap.

**Audio goes outside the terminal stream where it can.** Its own SSH
channel can be shaped and buffered apart from the screen, and a large
frame cannot hold up the sound behind it. BeerSSH, as the SSH client,
asks the server with the shell for a remote forward of a loopback port
(port 0, the server picks; libssh has no Unix-socket forward) and names
it in the `a=q` reply with a one-time token:
`socket=tcp:127.0.0.1:PORT,token=HEX`. No `AcceptEnv` is needed, and
another user on the server who finds the port cannot play into the
terminal without the token, which only the terminal's own program sees. On the socket, the
same commands as above, binary: a 12-byte header (`u8 type`, `u8 stream`,
`u16 reserved`, `u32 length`, `u32 sample position`) and the payload,
with the token as the first message. Where no forward exists (the server
refuses it, or the stream passes through tmux, mosh or a serial line),
audio is sent in-band in small pieces between the video's pieces, and the
sender keeps about 100 ms of audio ahead of the picture.

**Sending efficiently, which is qtty's half.** Pictures as above. Text as
any good TUI library does: write only cells that changed, move with
relative and short forms (CUF, CHA, CR), clear with EL and ECH, repeat
with REP, scroll with a region and SU/SD rather than a repaint, and
bracket each update in `?2026`.

**qtty's answer** (2026-12-15): agreed, all of it, and built in this order.

- **Store once, place often**: already so -- one `a=T` per picture, `a=p`
  after it, `a=d,d=a` (lower case) at the head of a frame that has
  pictures. One frame, one bracket: already so where `?2026` is answered.
- **Send only what changed**: built. Text is written only where it differs
  from what qtty last wrote (its 90dda61). A picture that replaces the one
  before it at the same cells and stored size takes over its id and goes
  out as `a=f,r=1,X=1` with the rectangle that changed -- nothing at all
  when no pixel did -- where an edit of a stored pixel (`i=34`) answers
  `i=34,r=1;OK` and the broken-zlib control is refused. Measured in kitty:
  the raster example's 12 s went from 1.54 MB to 248 KB, every frame after
  the first an edit of about 45x17 pixels.
- **Pace by the answers**: built. Transmissions and edits lose `q=2` where
  the terminal answered the query; once it has answered a picture, a frame
  that finds two unanswered holds its new pictures -- the last one at those
  cells placed again -- and the next frame carries the newest. Text frames
  carry on meanwhile. Unanswered for 2 s is lost; a terminal that answers
  no picture in 2 s is not asked again.
- **EL, ECH, REP, scroll regions**: EL built, for a row's trailing blanks. REP built where XTGETTCAP answers `rep` (BeerSSH's d4e8fa1): asked alone, since xterm answers 0 to a request as soon as one name in it is missing. Scroll regions wait on knowing a scroll from a repaint.
- **The clock**: built. qtty asks `a=q` in its batched query, fenced by
  DA1, and gives an application `qtty/audio.h` -- open a stream, write
  PCM, close it, and stamp the next frame with a stream's sample (`a=at`,
  inside the frame's bracket) -- which does nothing where the answer did
  not come. Over the named socket where it connects (the token first,
  then open, PCM with its sample position, close), in-band pieces of at
  most 4096 base64 bytes otherwise, and back to in-band if the socket
  fails. Paced to a second ahead of the stream's own clock. A socket that
  is not `tcp:127.0.0.1:` is not taken.

Who builds what: BeerSSH the kitty parts above (store, place, frames,
replies), the `media` APC with playback, and the forward; qtty the
sending side and the query.
