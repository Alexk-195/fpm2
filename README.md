# FPM2

Cross-platform text UI and command line tool for the *Fast Pattern Matching* catalog databases
(`*.fpm`) written by the old Borland C++ Builder program. It reads those
files (format versions 3 and 4), searches them, and can add new sources (scan a directory into
the catalog). Files it writes stay loadable by the original program. No third-party dependencies;
C++17, POSIX terminals and the Windows console (VT mode).

## Build

    ./build.sh          # builds build/fpm2
    ./build.sh test     # builds and runs the unit tests
    ./build.sh clean

`build.sh` is a thin wrapper around the plain `Makefile` (`make`, `make test`).

## Use

    fpm2 db.fpm                      # text UI (in a terminal)
    fpm2 db.fpm info                 # summary and list of media
    fpm2 db.fpm ls [N]               # children of record N
    fpm2 db.fpm find '*mp3*'         # names containing mp3 (case-insensitive, whole name must match)
    fpm2 db.fpm find 'readme'        # only names that are exactly "readme", like the original
    fpm2 db.fpm find mp3 --contains  # a bare word matches anywhere (as if written *mp3*)
    fpm2 db.fpm find '*.m?3' --in 12 # * any run, ? one character; only below record 12
    fpm2 db.fpm find 'cd' --children --count
    fpm2 db.fpm add /mnt/cdrom --label "Knoppix 3.2"   # create/extend the database and save
    fpm2 db.fpm dump
    fpm2 db.fpm patterns             # the 64 index patterns and how many records match each
    fpm2 db.fpm pattern 5 '*.flac'   # change pattern 5 (0-62); the index is rebuilt and saved
    fpm2 db.fpm reindex

Text UI keys: `/` search (whole name, `w` = bare words match anywhere), Enter/Right open, Backspace/Left up, `f` search only below the
current folder, `i` matching folders list their contents, `p` full path/name, `g` go to record
number, `a` add a source, `P` show/edit the index patterns, `c` cycle the character set, `?` help, `q` quit.

## Notes

* Names in old files are stored in an 8-bit Windows code page that the file does not name.
  The reader auto-detects Windows-1251 vs Windows-1252 **per medium**, and a Western name
  with isolated accents inside a Cyrillic medium is decoded as 1252 ("Einführung", not
  "Einfьhrung"). Override with `--charset` / `c` in the UI.
* `add` stores new media in UTF-8 for new databases. For an existing database it uses the
  database's own legacy code page so the Windows program can still read it, and falls back to
  UTF-8 for that medium if names would not fit. `--charset 1251|1252` forces a code page
  (misfits become `?` and are reported).
* Files are memory-mapped, not read into RAM. Files that are structurally inconsistent
  (unknown parent ids, records not stored depth-first) are rejected with a message.
* Sizes are 32-bit, like the original. Empty directories look like files (the format has no
  directory flag; a directory is a record with children).
* Search runs on all cores (`--threads N` to override).

## License

MIT - see [LICENSE](LICENSE).
