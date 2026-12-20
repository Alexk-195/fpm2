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
    fpm2 db.fpm find 'mp3'           # substring, case-insensitive
    fpm2 db.fpm find '*.m?3' --in 12 # wildcards: * any run, ? one character; only below record 12
    fpm2 db.fpm find 'cd' --children --count
    fpm2 db.fpm add /mnt/cdrom --label "Knoppix 3.2"   # create/extend the database and save
    fpm2 db.fpm dump

Text UI keys: `/` search, Enter/Right open, Backspace/Left up, `f` search only below the
current folder, `i` matching folders list their contents, `p` full path/name, `g` go to record
number, `a` add a source, `c` cycle the character set, `?` help, `q` quit.

## Notes

* Names in old files are stored in an 8-bit Windows code page. The reader auto-detects
  Windows-1251 vs Windows-1252 (override with `--charset` / `c` in the UI). New databases
  store UTF-8 by default; pass `--charset 1251|1252` to `add` for a file the Windows program
  can display (characters outside the code page become `?` and are reported).
* Sizes are 32-bit, like the original. Empty directories look like files (the format has no
  directory flag; a directory is a record with children).
* Search runs on all cores (`--threads N` to override).

## License

MIT - see [LICENSE](LICENSE).
