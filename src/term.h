// @file_purpose Declares the cross-platform terminal layer: raw mode, screen size and key decoding.
#pragma once
#include <cstdint>
#include <string>

namespace fpm {

enum class KeyType { None, Char, Up, Down, Left, Right, PageUp, PageDown, Home, End, Enter, Escape, Backspace, Delete, Tab };

struct Key {
    KeyType type = KeyType::None;
    uint32_t cp = 0;  // code point for KeyType::Char (control keys arrive as 1..26)
};

// Decodes raw terminal input. Fed byte by byte; usable (and tested) without a terminal.
class KeyDecoder {
public:
    // Returns true when a complete key was decoded into `out`.
    bool feed(unsigned char byte, Key& out);
    // Call when input went idle: a pending lone ESC becomes the Escape key.
    bool flush(Key& out);

private:
    std::string buf_;
    size_t utf8Left_ = 0;
    uint32_t cp_ = 0;
    bool decodeEscape(Key& out);
};

class Terminal {
public:
    Terminal();   // enters raw mode + alternate screen; throws std::runtime_error if not a tty
    ~Terminal();  // always restores the terminal
    Terminal(const Terminal&) = delete;
    Terminal& operator=(const Terminal&) = delete;

    void size(int& rows, int& cols) const;
    void write(const std::string& s) const;
    // Waits up to timeoutMs for a key; returns KeyType::None on timeout.
    Key readKey(int timeoutMs);

    static bool isInteractive();  // stdin and stdout are terminals

private:
    struct State;
    State* st_;
    KeyDecoder decoder_;
};

}  // namespace fpm
