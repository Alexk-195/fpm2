# FPM2

Cross-platform text UI and command line tool for the *Fast Pattern Matching* catalog databases
(`*.fpm`) written by the old Borland C++ Builder program. It reads those
files (format versions 3 to 5), searches them, and can add new sources (scan a directory into
the catalog). Files it writes stay loadable by the original program. No third-party dependencies;
C++17, POSIX terminals and the Windows console (VT mode).

Search speed on a catalog of 4.4 million entries (see [Performance](#performance)): typical
selective searches take 2-4 ms, searches that match hundreds of thousands of names 10-30 ms, and
a pattern that matches every entry about 55 ms.

## Build

    ./build.sh          # builds build/fpm2
    ./build.sh test     # builds and runs the unit tests
    ./build.sh clean

`build.sh` is a thin wrapper around the plain `Makefile` (`make`, `make test`).

## Building for Windows

Needs a MinGW-w64 GCC with POSIX threads (C++17, `std::thread`, `std::filesystem`).

* **On Windows:** install [MSYS2](https://www.msys2.org), open the "MSYS2 MINGW64" shell and run
  `pacman -S mingw-w64-x86_64-gcc make`, then `./build.sh` (produces `build/fpm2.exe`).
* **Cross-compile from Linux:** `sudo apt install g++-mingw-w64-x86-64-posix make`, then
  `make CXX=x86_64-w64-mingw32-g++-posix` (the `-posix` flavour is required for `std::thread`).

The result is a single static `.exe` with no DLLs. Run it in Windows Terminal or a recent
`cmd.exe`/PowerShell console (virtual-terminal sequences are needed for the text UI). The
Windows code paths (console, memory mapping) have not been built or run yet.

## Use

    fpm2 db.fpm                      # text UI (in a terminal)
    fpm2 db.fpm info                 # summary and list of media
    fpm2 db.fpm ls [N]               # children of record N
    fpm2 db.fpm find '*mp3*'         # names containing mp3 (case-insensitive, whole name must match)
    fpm2 db.fpm find 'readme'        # only names that are exactly "readme", like the original
    fpm2 db.fpm find mp3 --contains  # adds * in front and back where missing (same as *mp3*)
    fpm2 db.fpm find '*Readme*' --case   # case-sensitive (default: upper/lower case are the same)
    fpm2 db.fpm find '*.m?3' --in 12 # * any run, ? one character; only below record 12
    fpm2 db.fpm find 'cd' --children --count
    fpm2 db.fpm find '*.mp3' --names   # names without the path
    fpm2 db.fpm add /mnt/cdrom --label "Knoppix 3.2"   # create/extend the database and save
    fpm2 db.fpm dump
    fpm2 db.fpm patterns             # the 64 index patterns and how many records match each
    fpm2 db.fpm pattern 5 '*.flac'   # change pattern 5 (0-62); the index is rebuilt and saved
    fpm2 db.fpm reindex

Text UI keys: `/` search as you type (whole name; `w` = contains: `*` is added at the front and back where missing), Enter/Right open, Backspace/Left up, `f` search only below the
current folder, `n` search only below record N, `i` matching folders list their contents, `s` case-sensitive,
`p` full path/name, `g` go to record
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
* Sizes are 64-bit: files of 4 GiB and more carry the high half in a 4-byte trailer that the
  original program ignores (it shows the size modulo 4 GiB). Empty directories look like files (the format has no
  directory flag; a directory is a record with children).
* Search runs on all cores (`--threads N` to override).

## License

MIT - see [LICENSE](LICENSE).

## Performance

Measured on a 4,431,213-entry database (296 MB file, mostly UTF-8 names), 12 hardware threads, file
in the page cache. Times are the search itself, median of 15 runs in one process (single-thread
column: median of 7). They do not include loading the file (about 1.0 s, peak memory about 950 MB)
or printing the results.

| Pattern | Hits | Records compared by name (prehits) | 12 threads | 1 thread |
|---|---:|---:|---:|---:|
| `xyzzy` (with contains) | 0 | 8,165 | 1.3 ms | 2.9 ms |
| `*.mp3` | 12,279 | 13,114 | 1.6 ms | 3.1 ms |
| `readme` | 2,573 | 75,388 | 1.7 ms | 4.9 ms |
| `fpm.cpp` | 4 | 183,377 | 2.0 ms | 6.6 ms |
| `*passwd*` | 592 | 109,480 | 2.5 ms | 10.7 ms |
| `*fpm.cpp*` | 4 | 183,377 | 3.5 ms | 17 ms |
| `fpm` (with contains) | 1,629 | 285,337 | 4.2 ms | 22 ms |
| `a?c` | 131 | 1,492,197 | 10.8 ms | 43 ms |
| `*.cpp` | 55,463 | 1,097,091 | 13.5 ms | 105 ms |
| `*a?c*` | 137,248 | 1,492,197 | 22 ms | 163 ms |
| `*e*e*e*` | 779,646 | 2,939,582 | 28 ms | 191 ms |
| `*e*` | 2,939,582 | 2,939,582 | 31 ms | 53 ms |
| `*` (every entry) | 4,431,213 | 4,431,213 | 54 ms | 216 ms |

So "under 10 ms" is true for selective searches (the index filter rules out most entries before
any name is compared) but not for broad ones: how long a search takes depends mostly on how many
entries the index cannot exclude. Search while typing in the text UI stops after 100 ms and shows
the hits found so far.

### Adding sources (scanning)

Measured with `fpm2 db.fpm add DIR` on the same machine (NVMe SSD). The scan uses two threads: one
walks the directories and reads sizes, one builds the database; the time includes writing the
file. Elapsed wall-clock time:

| Scanned | Entries | Time | Database file | Peak memory |
|---|---:|---:|---:|---:|
| `/usr` (3 runs, warm cache) | 702,092 | 2.5 s | 45 MB | 210 MB |
| `/` first run (partly cold cache) | 4,601,494 | 36 s | 308 MB | 1.3 GB |
| `/` second run (warm cache) | 4,603,216 | 26 s | 308 MB | 1.3 GB |

That is roughly 130,000 to 280,000 entries per second. `/` includes the virtual `/proc`, `/sys` and
`/dev` trees; five directories could not be read (permissions). Before the two-thread pipeline the
same `/usr` scan took 4.5 s. Scanning a slow disk or a network share is limited by that device,
not by FPM2.
