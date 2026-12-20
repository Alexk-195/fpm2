# Architecture

FPM2 is a single C++17 binary (`fpm2`) with no third-party dependencies. It reads, searches and
extends catalog databases (`*.fpm`) written by the old Borland C++ Builder program, and does so
through two front ends: a full-screen text UI and a command line.

## Layers

    main.cpp ──┬─ tui.cpp  ── term.cpp           (interactive front end)
               ├─ scan.cpp ──┐
               └─────────────┴─ fpm_db.cpp ── charset.cpp   (core, no I/O besides files)

| File | Responsibility |
|---|---|
| `src/charset.*` | Legacy code pages (Windows-1251/1252, Latin-1) to/from UTF-8, case folding, charset auto-detection, upper-casing of raw bytes the way the old index expects. |
| `src/fpm_db.*` | `Database`: parse and write the file format, tree queries, wildcard search (multi-threaded), appending records. |
| `src/scan.*` | `scanDirectory`: walks a directory with `std::filesystem` and appends it to a `Database` as a new medium. |
| `src/term.*` | `KeyDecoder` (pure byte-stream → key decoder) and `Terminal` (raw mode, size, alternate screen; POSIX termios or Windows console in VT mode). |
| `src/tui.*` | `Model` (all UI state and key handling, no I/O) and `renderFrame` (model → lines of text). `runTui` is the only part that touches the terminal. |
| `src/main.cpp` | Argument parsing, command dispatch (`tui`, `info`, `ls`, `find`, `dump`, `add`), offer to create a missing database. |

The core (`charset`, `fpm_db`, `scan`) knows nothing about the UI. The TUI knows nothing about the
file format except through `Database`. `Model` and `renderFrame` are free of terminal I/O so the
whole UI can be unit-tested without a TTY.

## File format

All integers are little-endian `uint32` (the original was an x86 Windows program).

    offset 0            u32 hdr                      offset of the header block (= end of string stream)
    4 .. hdr            string records, back to back
    hdr                 u32 offsetToIndex            relative to hdr
    hdr+4               "FPM-DB\0"  u8 version       version 3 or 4
                        u32 firstMatchOffset, u32 aktID, u32 aktPEntry   transient search state
                        u8 EOF, u8 filtered
                        64 NUL-terminated pattern strings
    hdr+offsetToIndex   index table

String record (its offset in the stream is the record's ID):

    u32 size            file size in bytes, 0 for directories (32-bit, like the original)
    u32 len             length of the name without NUL
    char upper[len+1]   upper-cased name, NUL terminated   (what the old program matched against)
    char name[len+1]    name as scanned, NUL terminated

Index table: a 20-byte header (`firstRecord`=20, entries per record=5, `firstFree`, total memory,
`lastFree`, all as byte offsets from the table start) followed by 20-byte index records:

    u32 id, u32 parentId (0 = top-level medium), u32 ~pattern1, u32 ~pattern2, u32 marker

* Records are in depth-first order and a parent's ID is always smaller than its children's, so a
  record's subtree is a contiguous range. The reader derives `subtreeEnd` from depth; browsing,
  scoped search and "include children" all rely on this.
* There is no directory flag: an entry is a directory iff it has children.
* `pattern1/2` are index acceleration bits: bit *i* is set if the upper-cased name matches
  pattern *i* of the 64 header patterns. Version 4 stores them complemented; version 3 stores
  them as is. Both zero means the record is deleted (the old program clears them on delete, and
  a deleted record takes its subtree with it).
* The index needs at least one spare record after the last used one (the old program writes a
  sentinel there), so `save` writes `n+2` records of room.
* Names are raw bytes in the code page of the machine that scanned them. The file does not say
  which one.

## Core design decisions

**Decode once, search on UTF-8.** On load every name is decoded to UTF-8 and a case-folded copy is
kept for matching (`Node::name`, `Node::folded`). Search never touches the raw bytes. Changing
the charset (`setCharset`) just re-decodes. `?` matches one code point, not one byte.

**Search is two phases.** Phase 1 tests every entry in the scope against the folded pattern and
writes one flag per entry; it is embarrassingly parallel, so the range is cut into contiguous
chunks, one `std::thread` each (below ~16k entries per thread it stays single-threaded). Phase 2 is
a cheap sequential pass that walks the flags in catalog order, skips deleted subtrees and
applies "include children". Results are therefore identical for any thread count.
A pattern without wildcards is treated as `*pattern*`.

**Writing is append-only.** `addEntry` appends to the string stream and the node vector; only the
most recently added top-level subtree can grow (enforced), which keeps subtrees contiguous and
IDs ascending, the invariants above. `save` rebuilds the whole file as v4 (also upgrading v3
files) and replaces the target atomically via a temp file and rename. Pattern bits for new
entries are computed with the database's own 64 patterns (kept from the loaded file) over the
upper-cased raw bytes, matching what the old program would have written; a test compares them
with a file produced by the original program.

**Charsets.** Existing files: auto-detected (runs of high letters mean Cyrillic cp1251;
isolated accents mean cp1252; overwhelmingly valid multibyte text means UTF-8). New files default
to UTF-8 so nothing is lost; `--charset 1251|1252` stores legacy bytes for compatibility with
the Windows program, and characters that do not fit are counted and reported.

## Text UI

`Model` holds the state: current folder, the list of rows (children of the folder in Browse mode,
search hits in Results mode), cursor/scroll, toggles, and an input prompt state machine
(`Search`, `Goto`, `AddDir`, `AddLabel`). `handleKey` is the only mutator. `renderFrame` turns the
model into exactly `height` lines of exactly `width` columns (one column per code point,
ANSI styling only for header, cursor row and folders). `runTui` writes the frame with absolute
cursor positioning, polls the key with a 200 ms timeout and redraws on key or resize.

Adding a source from the UI runs the scan on the UI thread; `Model::refresh` lets the progress
callback redraw so the screen shows a live record count. The database is saved right after.

`KeyDecoder` is a small state machine fed byte by byte: UTF-8 sequences, `ESC [ …` / `ESC O …`
sequences, Alt+key (`ESC x`), and a lone `ESC` that only becomes the Escape key after an idle
timeout. `Terminal` restores the screen and termios in its destructor and from a signal handler
(SIGINT/SIGTERM/SIGHUP).

## Tests

`tests/` builds into `build/fpm_tests` (`./build.sh test`). `check.h` is a small registry
harness (`TEST(name)`, `CHECK(cond)`); `test_util.h` can synthesize v3/v4 databases byte for
byte like the original. Fixtures live in `tests/data/` (`small_db.fpm` was written by the
original program). Coverage:

* `test_core.cpp`: wildcards, code page round trips, detection, v3/v4 reading, search semantics,
  parallel = single-thread equivalence, write/read round trip, on-disk layout invariants, index
  bits vs. the original program, appending, directory scanning, truncated/corrupt input.
* `test_tui.cpp`: key decoding, navigation, scrolling, search flow and scope, prompt editing,
  add-source flow (including saving), rendering geometry/content, truncation.

The interactive terminal glue (`Terminal`, `runTui`) is exercised manually; the Windows console
backend in `term.cpp` is written to the Win32 API but has not been compiled or run yet.

## Limits and known gaps

* 32-bit sizes (a 5 GB file is stored as 4 GB - 1).
* Empty directories are indistinguishable from files.
* Records cannot be deleted or edited from FPM2; deleted records from old files are honoured.
* Format versions below 3 are rejected.
* Wide (CJK) characters are counted as one column in the TUI.
