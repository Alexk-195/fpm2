// @file_purpose Implements the key decoder plus the POSIX termios and Windows console terminal backends.
#include "term.h"

#include <cstdlib>
#include <cstring>
#include <stdexcept>

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#else
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>
#endif

namespace fpm {

bool KeyDecoder::decodeEscape(Key& out) {
    // buf_ starts with ESC. Returns true when buf_ held a complete sequence.
    if (buf_.size() < 2) return false;
    char c1 = buf_[1];
    if (c1 != '[' && c1 != 'O') {  // Alt+key: report as the plain key, dropping the ESC
        buf_.erase(0, 1);
        return false;
    }
    if (buf_.size() < 3) return false;
    char fin = buf_.back();
    if (fin < 0x40 || fin > 0x7E) return false;  // still reading parameter bytes
    KeyType t = KeyType::None;
    switch (fin) {
        case 'A': t = KeyType::Up; break;
        case 'B': t = KeyType::Down; break;
        case 'C': t = KeyType::Right; break;
        case 'D': t = KeyType::Left; break;
        case 'H': t = KeyType::Home; break;
        case 'F': t = KeyType::End; break;
        case '~': {
            int n = std::atoi(buf_.c_str() + 2);
            t = n == 1 || n == 7 ? KeyType::Home : n == 4 || n == 8 ? KeyType::End : n == 3 ? KeyType::Delete
              : n == 5 ? KeyType::PageUp : n == 6 ? KeyType::PageDown : KeyType::None;
            break;
        }
        default: break;
    }
    buf_.clear();
    out = Key{t, 0};
    return true;  // unknown sequences are swallowed (type None)
}

bool KeyDecoder::feed(unsigned char b, Key& out) {
    if (!buf_.empty()) {
        // Collecting an escape sequence. A fresh ESC aborts the previous one.
        if (b == 0x1B) {
            buf_.assign(1, '\x1b');
            return false;
        }
        buf_.push_back(static_cast<char>(b));
        if (decodeEscape(out)) return out.type != KeyType::None;
        if (buf_.empty()) return false;
        if (buf_[0] != 0x1B) {  // ESC dropped (Alt+key): treat the key itself normally
            std::string rest = buf_;
            buf_.clear();
            bool got = false;
            for (unsigned char r : rest) got = feed(r, out) || got;
            return got;
        }
        return false;
    }
    if (utf8Left_ > 0) {
        if ((b & 0xC0) == 0x80) {
            cp_ = (cp_ << 6) | (b & 0x3F);
            if (--utf8Left_ == 0) { out = Key{KeyType::Char, cp_}; return true; }
            return false;
        }
        utf8Left_ = 0;  // broken sequence: fall through and treat b afresh
    }
    if (b == 0x1B) { buf_.assign(1, '\x1b'); return false; }
    if (b == '\r' || b == '\n') { out = Key{KeyType::Enter, 0}; return true; }
    if (b == 0x7F || b == 0x08) { out = Key{KeyType::Backspace, 0}; return true; }
    if (b == '\t') { out = Key{KeyType::Tab, 0}; return true; }
    if (b < 0x80) { out = Key{KeyType::Char, b}; return true; }
    if ((b >> 5) == 6) { utf8Left_ = 1; cp_ = b & 0x1F; }
    else if ((b >> 4) == 14) { utf8Left_ = 2; cp_ = b & 0x0F; }
    else if ((b >> 3) == 30) { utf8Left_ = 3; cp_ = b & 0x07; }
    return false;
}

bool KeyDecoder::flush(Key& out) {
    if (buf_.size() == 1) {
        buf_.clear();
        out = Key{KeyType::Escape, 0};
        return true;
    }
    buf_.clear();
    return false;
}

#ifdef _WIN32

struct Terminal::State {
    HANDLE in, out;
    DWORD inMode, outMode;
};

bool Terminal::isInteractive() { return _isatty(0) && _isatty(1); }

Terminal::Terminal() : st_(new State) {
    st_->in = GetStdHandle(STD_INPUT_HANDLE);
    st_->out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!GetConsoleMode(st_->in, &st_->inMode) || !GetConsoleMode(st_->out, &st_->outMode)) {
        delete st_;
        throw std::runtime_error("not a console");
    }
    SetConsoleMode(st_->in, ENABLE_VIRTUAL_TERMINAL_INPUT);
    SetConsoleMode(st_->out, st_->outMode | ENABLE_VIRTUAL_TERMINAL_PROCESSING | DISABLE_NEWLINE_AUTO_RETURN);
    SetConsoleOutputCP(CP_UTF8);
    write("\x1b[?1049h\x1b[?25l");
}

Terminal::~Terminal() {
    write("\x1b[0m\x1b[?25h\x1b[?1049l");
    SetConsoleMode(st_->in, st_->inMode);
    SetConsoleMode(st_->out, st_->outMode);
    delete st_;
}

void Terminal::size(int& rows, int& cols) const {
    CONSOLE_SCREEN_BUFFER_INFO info;
    rows = 24; cols = 80;
    if (GetConsoleScreenBufferInfo(st_->out, &info)) {
        rows = info.srWindow.Bottom - info.srWindow.Top + 1;
        cols = info.srWindow.Right - info.srWindow.Left + 1;
    }
}

void Terminal::write(const std::string& s) const {
    DWORD n;
    WriteFile(st_->out, s.data(), static_cast<DWORD>(s.size()), &n, nullptr);
}

Key Terminal::readKey(int timeoutMs) {
    Key k;
    for (;;) {
        if (WaitForSingleObject(st_->in, timeoutMs) != WAIT_OBJECT_0) {
            return decoder_.flush(k) ? k : Key{};
        }
        char c;
        DWORD n = 0;
        if (!ReadFile(st_->in, &c, 1, &n, nullptr) || n == 0) return Key{};
        if (decoder_.feed(static_cast<unsigned char>(c), k)) return k;
        timeoutMs = 30;  // mid-sequence: only wait briefly for the rest
    }
}

#else

struct Terminal::State {
    termios saved;
};

namespace {
const termios* g_saved = nullptr;
void restoreOnSignal(int sig) {
    if (g_saved) {
        tcsetattr(STDIN_FILENO, TCSAFLUSH, g_saved);
        const char* s = "\x1b[0m\x1b[?25h\x1b[?1049l";
        ssize_t r = ::write(STDOUT_FILENO, s, std::strlen(s));
        (void)r;
    }
    signal(sig, SIG_DFL);
    raise(sig);
}
}  // namespace

bool Terminal::isInteractive() { return isatty(STDIN_FILENO) && isatty(STDOUT_FILENO); }

Terminal::Terminal() : st_(new State) {
    if (!isInteractive() || tcgetattr(STDIN_FILENO, &st_->saved) != 0) {
        delete st_;
        throw std::runtime_error("not a terminal");
    }
    termios raw = st_->saved;
    cfmakeraw(&raw);
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);
    g_saved = &st_->saved;
    signal(SIGINT, restoreOnSignal);
    signal(SIGTERM, restoreOnSignal);
    signal(SIGHUP, restoreOnSignal);
    write("\x1b[?1049h\x1b[?25l");
}

Terminal::~Terminal() {
    write("\x1b[0m\x1b[?25h\x1b[?1049l");
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &st_->saved);
    g_saved = nullptr;
    delete st_;
}

void Terminal::size(int& rows, int& cols) const {
    winsize ws{};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 0 && ws.ws_col > 0) {
        rows = ws.ws_row;
        cols = ws.ws_col;
    } else {
        rows = 24;
        cols = 80;
    }
}

void Terminal::write(const std::string& s) const {
    size_t off = 0;
    while (off < s.size()) {
        ssize_t n = ::write(STDOUT_FILENO, s.data() + off, s.size() - off);
        if (n <= 0) return;
        off += static_cast<size_t>(n);
    }
}

Key Terminal::readKey(int timeoutMs) {
    Key k;
    for (;;) {
        pollfd pfd{STDIN_FILENO, POLLIN, 0};
        int r = poll(&pfd, 1, timeoutMs);
        if (r <= 0) return decoder_.flush(k) ? k : Key{};
        unsigned char c;
        if (::read(STDIN_FILENO, &c, 1) != 1) return Key{};
        if (decoder_.feed(c, k)) return k;
        timeoutMs = 30;  // mid-sequence: only wait briefly for the rest
    }
}

#endif

}  // namespace fpm
