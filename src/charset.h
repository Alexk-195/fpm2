// @file_purpose Declares conversion between legacy 8-bit code pages and UTF-8, case folding, and charset detection.
#pragma once
#include <cstdint>
#include <string>
#include <string_view>

namespace fpm {

enum class Charset { Auto, Cp1251, Cp1252, Latin1, Utf8 };

const char* charsetName(Charset c);

// Decodes raw record bytes to UTF-8. Charset::Auto is not valid here; resolve it first.
std::string toUtf8(std::string_view raw, Charset cs);

// Encodes UTF-8 into the legacy code page. Characters the code page cannot represent become
// '?' and are counted in *lossy (may be null). Charset::Utf8 stores the bytes unchanged.
std::string fromUtf8(std::string_view utf8, Charset cs, size_t* lossy = nullptr);

// Upper-cases raw legacy-encoded bytes the way the original program's index expects.
std::string upperRaw(std::string_view raw, Charset cs);

// Guesses cp1251 (Cyrillic) vs cp1252 (Western) from a sample of record strings.
Charset detectCharset(const std::string* samples, size_t count);

// Lower-cases a UTF-8 string (ASCII, Latin-1, Latin Extended-A, Greek, Cyrillic).
std::string foldCase(std::string_view utf8);

// Decodes one code point at s[i], advancing i. Invalid bytes decode to themselves.
uint32_t nextCodepoint(std::string_view s, size_t& i);
void appendUtf8(std::string& out, uint32_t cp);

}  // namespace fpm
