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
| `src/mapped_file.*` | `MappedFile`: read-only mmap / `MapViewOfFile` view of a file, with a read-into-memory fallback. |
| `src/fpm_db.*` | `Database`: parse and write the file format, tree queries, wildcard search (multi-threaded), appending records, index patterns. |
| `src/scan.*` | `ScanJob`: adds a directory tree to a `Database` as a new medium using two threads (file walker + database writer); `scanDirectory` is the blocking wrapper. |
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
    hdr+4               "FPM-DB\0"  u8 version       version 3, 4 or 5
                        u32 firstMatchOffset, u32 aktID, u32 aktPEntry   transient search state
                        u8 EOF, u8 filtered
                        64 NUL-terminated pattern strings
    hdr+offsetToIndex   index table

String record (its offset in the stream is the record's ID):

    u32 size            low 32 bits of the file size in bytes, 0 for directories
    u32 len             length of the name without NUL
    char upper[len+1]   upper-cased name, NUL terminated   (what the old program matched against)
    char name[len+1]    name as scanned, NUL terminated
    [u32 sizeHigh]      version 5: only for files of 4 GiB or more (see below)

Index table: a 20-byte header (`firstRecord`=20, entries per record=5, `firstFree`, total memory,
`lastFree`, all as byte offsets from the table start) followed by 20-byte index records:

    u32 id, u32 parentId (0 = top-level medium), u32 ~pattern1, u32 ~pattern2, u32 marker

* Records are in depth-first order and a parent's ID is always smaller than its children's, so a
  record's subtree is a contiguous range. The reader derives `subtreeEnd` from depth; browsing,
  scoped search and "include children" all rely on this.
* **64-bit sizes.** The original reads a record by its index offset (`size, len, upper, name`) and
  never looks past the name, so extra bytes after the name's NUL are invisible to it. FPM2 puts
  the high 32 bits of a size of 4 GiB or more there; the low half stays in the normal field, so
  the original shows the size modulo 4 GiB instead of failing. The reader recognises a trailer by
  the gap to the next record (or to the header block): the original writes records back to back,
  so a gap of 4 or more bytes can only be a trailer. When the original re-saves a file it copies
  the string stream unchanged, so trailers survive (it writes version 4 into the header again).
* There is no directory flag: an entry is a directory iff it has children.
* `pattern1/2` are index acceleration bits: bit *i* is set if the upper-cased name matches
  pattern *i* of the 64 header patterns. Versions 4 and 5 store them complemented; version 3 stores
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

**Memory-mapped input.** `load` maps the file (`MappedFile`) instead of reading it. The logical
string stream is the mapped bytes `[0, hdr)` followed by `tail_`, a vector of records appended
in this session; `streamPtr(off)` hides the split. `save` streams both parts to a temp file and
renames it over the target (on Windows the mapped part is first copied out, because a mapped
file cannot be replaced). Because names are decoded eagerly, the mapping mainly avoids a
transient copy of the stream (peak RSS on the 22 MB test file dropped from 91 to 77 MB); the
decoded names dominate memory. The file must not be truncated by another process while mapped.

**Strict loading.** The loader checks every offset (all reads are bounds-checked), requires
record ids to ascend, every non-zero parent id to name an earlier record, and the parent to be
on the chain of still-open ancestors, i.e. depth-first storage. Anything else is rejected with
the record number, and a failed `load` leaves the previous database untouched. Depth and
`subtreeEnd` come out of the same pass.

**Character sets are per medium.** The file does not say which code page its names use and one
file can mix media scanned on different machines, so `Medium {first, cs, determined}` is kept per
top-level entry and detected separately (a medium whose names are all ASCII is "undetermined"
and follows the dominant code page, so it does not make a file look mixed). Inside a Cyrillic
medium, a name whose 8-bit bytes are all isolated (never two in a row) is decoded as
Windows-1252, because Cyrillic words come in runs; this fixes Western names such as
"Einführung" in a mostly Russian medium. This is a heuristic; `--charset` overrides it.

**Index patterns.** `setPattern` stores a pattern upper-cased in the database code page and
calls `reindex`, which (spread over all cores; 4.4M records in about 1 s) recomputes the bits of every live record from the stored upper-case names
(deleted records keep cleared bits). Pattern 63 must stay `*`: it guarantees every live record
has a bit set, since "no bits" means deleted. Search itself does not use the bits; they are
maintained for the original program.

**Search is an index prefilter plus a name compare, in two phases.** Like the original program,
every record has 64 index bits (one per header pattern), kept in a flat `bits_` array that the
search streams through without touching the nodes. The patterns that the filter text itself matches
must also match any record that matches the filter, so a record missing one of those bits is
skipped without comparing names ("prehits" are the survivors). The implication only holds for
patterns without `?`, so only those are used; only pure-ASCII ones, so records whose accented
letters the original did not upper-case are never wrongly pruned. Phase 1 runs the prefilter and
then the name compare (`find` for a plain `*text*`, the wildcard matcher otherwise) in parallel.
The range is cut into 16k-entry blocks that the threads take in catalog order and that write one
flag per entry; between blocks they check a cancel flag and an optional time budget, and since blocks
are taken in order the finished ones always form a prefix, which is what an interrupted search
reports (`complete`, `scanned`). Phase 2 walks only the set
flags in catalog order and applies "include children". Results are identical for any thread
count and with or without the prefilter. Like the original, a pattern must match the whole name: a bare word is an exact
(case-insensitive) comparison and `*word*` is needed for "contains"; `contains`
(`--contains`, `w` in the UI) adds a `*` at the front and at the back where one is missing.
On a 4.4 million record catalog, `find fpm.cpp` takes about 6 ms on 12 threads (17 ms on one),
with 183k prehits; a plain scan of all names took 54 ms (12 threads) / 200 ms (one).

**Writing is append-only.** `addEntry` appends to the string stream and the node vector; only the
most recently added top-level subtree can grow (enforced), which keeps subtrees contiguous and
IDs ascending, the invariants above. `save` rebuilds the whole file as version 5, `Database::kEngineVersion` (also upgrading v3/v4
files) and replaces the target atomically via a temp file and rename. Pattern bits for new
entries are computed with the database's own 64 patterns (kept from the loaded file) over the
upper-cased raw bytes, matching what the old program would have written; a test compares them
with a file produced by the original program.

**Search while typing.** `LiveSearch` is one worker thread running `Database::search` for the
newest request: `submit` cancels the running search (cooperatively, between blocks) and replaces any
queued one, and results of outdated generations are dropped, so a late result can never appear. The
model sends a request for the prompt text after a debounce (30 ms on databases over 200k records,
immediately otherwise), with the cap `liveCap` (10,000 hits) and a 100 ms budget; if the budget runs
out the list shows the hits of the searched prefix and says so, and Enter runs the complete,
synchronous search. While the prompt is open the list behind it shows the live results (the cursor
stays on the same record, Up/Down browse), and Esc or an empty prompt restores the saved view. The
search only reads the database; every operation that changes it (charset switch, pattern edit, adding
a source) calls `cancelAndWait()` first.

**Adding sources is a two-thread pipeline.** `ScanJob` runs a walker thread that reads directories
and file sizes (sorted by name, symlinks recorded as plain files) and emits depth-first events
`Enter(dir) / File(name, size) / Leave` in batches of 512 into a bounded queue; the job's own thread
consumes them and calls `Database::addEntry` (code page encoding, pattern bits, name decoding), keeping
the stack of open directories itself, so the walker never needs database indices. The bounded queue
limits memory when the writer is slower. Disk/syscall time and index-building time overlap
(`/usr`, 700k entries: 4.5 s sequential, 2.4 s pipelined). While a job runs, the writer thread owns the
`Database`: nobody else may read it. Cancelling closes the queue to wake the walker; a failure on
either side is rethrown from `wait()`. The UI thread only reads `ScanProgress` snapshots (atomic
counters plus the current directory). The job also saves the database when it is done
(`ScanOptions::saveTo`), so the UI never blocks on a large file.

**Writing charsets.** Detection per medium: runs of high letters mean cp1251, isolated accents
cp1252, overwhelmingly valid multibyte text UTF-8. A new database stores UTF-8. Adding to an
existing one first tries the database's dominant legacy code page (so the Windows program can
still read it); if any character would be lost, `scanDirectory` calls `removeFrom` and redoes
that medium as UTF-8. An explicit `--charset` skips the fallback and reports misfits.

## Text UI

`Model` holds the state: current folder, the list of rows (children of the folder in Browse mode,
search hits in Results mode), cursor/scroll, toggles, and an input prompt state machine
(`Search`, `Goto`, `AddDir`, `AddLabel`). `handleKey` is the only mutator. `renderFrame` turns the
model into exactly `height` lines of exactly `width` columns (one column per code point,
ANSI styling only for header, cursor row and folders). `runTui` writes the frame with absolute
cursor positioning, polls the key with a 200 ms timeout and redraws on key or resize.

`Model::Mode::Patterns` lists the 64 index patterns with their hit counts (`P`); Enter opens an
edit prompt, and a change is applied, the index rebuilt and the file saved at once.

Adding a source from the UI starts a `ScanJob` in the background. While it runs, `renderFrame` draws
a progress screen from the last snapshot (it does not read the database), the key loop's 200 ms timeout
doubles as the refresh timer, and Esc cancels (the partial medium is discarded and nothing is saved).
`Model::poll` collects the finished job and reopens the new medium.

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
* Also in `test_core.cpp`: memory mapping, strict-loader rejections, per-medium charset detection,
  UTF-8 fallback when adding, `removeFrom`, pattern editing and reindexing.
* `test_tui.cpp`: key decoding, navigation, scrolling, search flow and scope, prompt editing,
  add-source flow (including saving), the patterns view, rendering geometry/content, truncation.

The interactive terminal glue (`Terminal`, `runTui`) is exercised manually; the Windows console
backend in `term.cpp` is written to the Win32 API but has not been compiled or run yet.

## Limits and known gaps

* Offsets in the file are 32-bit, so the string stream is limited to 4 GiB.
* Empty directories are indistinguishable from files.
* Records cannot be deleted or edited from FPM2 (patterns can); deleted records from old files are honoured.
* Format versions below 3 and above 5 are rejected. Version 5 has the layout of version 4; the
  original program (engine 4) opens it, because it only complains about files older than itself,
  and writes version 4 back when it re-saves.
* Wide (CJK) characters are counted as one column in the TUI.
