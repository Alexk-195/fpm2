// @file_purpose Implements the code page tables, UTF-8 encoding/decoding, case folding and charset detection.
#include "charset.h"

#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

namespace fpm {

namespace {

// 0x80..0x9F of Windows-1252 (0 = undefined, mapped to the C1 control itself).
const uint16_t kCp1252High[32] = {
    0x20AC, 0, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, 0x02C6, 0x2030, 0x0160,
    0x2039, 0x0152, 0, 0x017D, 0, 0, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013,
    0x2014, 0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0, 0x017E, 0x0178};

// 0x80..0xBF of Windows-1251 (0xC0..0xFF map linearly to U+0410..U+044F).
const uint16_t kCp1251Low[64] = {
    0x0402, 0x0403, 0x201A, 0x0453, 0x201E, 0x2026, 0x2020, 0x2021, 0x20AC, 0x2030, 0x0409,
    0x2039, 0x040A, 0x040C, 0x040B, 0x040F, 0x0452, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022,
    0x2013, 0x2014, 0,      0x2122, 0x0459, 0x203A, 0x045A, 0x045C, 0x045B, 0x045F,
    0x00A0, 0x040E, 0x045E, 0x0408, 0x00A4, 0x0490, 0x00A6, 0x00A7, 0x0401, 0x00A9, 0x0404,
    0x00AB, 0x00AC, 0x00AD, 0x00AE, 0x0407, 0x00B0, 0x00B1, 0x0406, 0x0456, 0x0491, 0x00B5,
    0x00B6, 0x00B7, 0x0451, 0x2116, 0x0454, 0x00BB, 0x0458, 0x0405, 0x0455, 0x0457};

uint32_t decodeByte(uint8_t b, Charset cs) {
    if (b < 0x80) return b;
    switch (cs) {
        case Charset::Cp1251:
            if (b >= 0xC0) return 0x0410 + (b - 0xC0);
            return kCp1251Low[b - 0x80] ? kCp1251Low[b - 0x80] : b;
        case Charset::Cp1252:
            if (b < 0xA0) return kCp1252High[b - 0x80] ? kCp1252High[b - 0x80] : b;
            return b;
        default:
            return b;
    }
}

size_t utf8Extra(uint8_t c) {
    if (c < 0x80) return 0;
    if ((c >> 5) == 6) return 1;
    if ((c >> 4) == 14) return 2;
    if ((c >> 3) == 30) return 3;
    return SIZE_MAX;  // continuation or invalid lead byte
}

bool validUtf8(std::string_view s) {
    size_t i = 0;
    while (i < s.size()) {
        size_t n = utf8Extra(static_cast<uint8_t>(s[i]));
        if (n == SIZE_MAX || i + n >= s.size() + (n == 0 ? 1 : 0)) return false;
        for (size_t k = 1; k <= n; ++k)
            if ((static_cast<uint8_t>(s[i + k]) & 0xC0) != 0x80) return false;
        i += n + 1;
    }
    return true;
}

uint32_t foldCodepoint(uint32_t c) {
    if (c < 0x80) return (c >= 'A' && c <= 'Z') ? c + 32 : c;
    if (c >= 0xC0 && c <= 0xDE && c != 0xD7) return c + 32;
    if (c >= 0x100 && c <= 0x17F) {
        // Latin Extended-A: mostly even=upper/odd=lower pairs, with shifted blocks.
        if ((c >= 0x139 && c <= 0x148) || (c >= 0x179 && c <= 0x17E)) return (c & 1) ? c + 1 : c;
        if (c == 0x130 || c == 0x138 || c == 0x149 || c == 0x178 || c == 0x17F) return c == 0x178 ? 0xFF : c;
        return (c & 1) ? c : c + 1;
    }
    if (c >= 0x391 && c <= 0x3A9 && c != 0x3A2) return c + 32;
    if (c >= 0x410 && c <= 0x42F) return c + 32;
    if (c >= 0x400 && c <= 0x40F) return c + 80;
    if (c == 0x490 || c == 0x492) return c + 1;
    return c;
}

}  // namespace

const char* charsetName(Charset c) {
    switch (c) {
        case Charset::Auto: return "Auto-detect";
        case Charset::Cp1251: return "Windows-1251 (Cyrillic)";
        case Charset::Cp1252: return "Windows-1252 (Western)";
        case Charset::Latin1: return "ISO-8859-1";
        case Charset::Utf8: return "UTF-8";
    }
    return "?";
}

void appendUtf8(std::string& out, uint32_t cp) {
    if (cp < 0x80) {
        out += static_cast<char>(cp);
    } else if (cp < 0x800) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

uint32_t nextCodepoint(std::string_view s, size_t& i) {
    uint8_t c = static_cast<uint8_t>(s[i]);
    size_t n = utf8Extra(c);
    if (n == 0 || n == SIZE_MAX || i + n >= s.size()) {
        ++i;
        return c;
    }
    uint32_t cp = c & (0x3F >> n);
    for (size_t k = 1; k <= n; ++k) cp = (cp << 6) | (static_cast<uint8_t>(s[i + k]) & 0x3F);
    i += n + 1;
    return cp;
}

std::string toUtf8(std::string_view raw, Charset cs) {
    if (cs == Charset::Utf8 && validUtf8(raw)) return std::string(raw);
    if (cs == Charset::Utf8) cs = Charset::Cp1252;
    std::string out;
    out.reserve(raw.size() + raw.size() / 4);
    for (char ch : raw) appendUtf8(out, decodeByte(static_cast<uint8_t>(ch), cs));
    return out;
}

std::string fromUtf8(std::string_view utf8, Charset cs, size_t* lossy) {
    if (cs == Charset::Utf8 || cs == Charset::Auto) return std::string(utf8);
    static const struct Tables {
        // one reverse map per single-byte charset: code point -> byte (built once)
        std::vector<std::pair<uint32_t, uint8_t>> m[3];
        Tables() {
            const Charset all[3] = {Charset::Cp1251, Charset::Cp1252, Charset::Latin1};
            for (int k = 0; k < 3; ++k) {
                for (int b = 0; b < 256; ++b) m[k].emplace_back(decodeByte(static_cast<uint8_t>(b), all[k]), b);
                std::sort(m[k].begin(), m[k].end());
            }
        }
    } tables;
    const auto& map = tables.m[cs == Charset::Cp1251 ? 0 : cs == Charset::Cp1252 ? 1 : 2];
    std::string out;
    out.reserve(utf8.size());
    for (size_t i = 0; i < utf8.size();) {
        uint32_t cp = nextCodepoint(utf8, i);
        auto it = std::lower_bound(map.begin(), map.end(), std::make_pair(cp, uint8_t(0)));
        if (it != map.end() && it->first == cp) {
            out += static_cast<char>(it->second);
        } else {
            out += '?';
            if (lossy) ++*lossy;
        }
    }
    return out;
}

std::string upperRaw(std::string_view raw, Charset cs) {
    std::string out(raw);
    for (char& ch : out) {
        uint8_t c = static_cast<uint8_t>(ch);
        if (c >= 'a' && c <= 'z') {
            c -= 32;
        } else if (cs == Charset::Cp1251) {
            if (c >= 0xE0) c -= 32;
            else if (c == 0xB8) c = 0xA8;  // yo
        } else if (cs == Charset::Cp1252 || cs == Charset::Latin1) {
            if (c >= 0xE0 && c <= 0xFE && c != 0xF7) c -= 32;
        }
        ch = static_cast<char>(c);
    }
    return out;
}

Charset detectCharset(const std::string* samples, size_t count) {
    // Cyrillic text in cp1251 shows up as runs of letters >= 0xC0; Western text only
    // has isolated umlauts/accents between ASCII letters. Text that is overwhelmingly
    // well-formed UTF-8 is taken as UTF-8.
    size_t runs = 0, isolated = 0, high = 0, utf8High = 0;
    for (size_t k = 0; k < count; ++k) {
        const std::string& s = samples[k];
        size_t strHigh = 0;
        for (size_t i = 0; i < s.size(); ++i) {
            uint8_t c = static_cast<uint8_t>(s[i]);
            if (c < 0x80) continue;
            ++strHigh;
            bool next = i + 1 < s.size() && static_cast<uint8_t>(s[i + 1]) >= 0xC0;
            if (c >= 0xC0 && next) ++runs;
            else ++isolated;
        }
        high += strHigh;
        if (strHigh && validUtf8(s)) utf8High += strHigh;
    }
    if (high > 0 && utf8High * 10 >= high * 9) return Charset::Utf8;
    return runs * 2 > isolated ? Charset::Cp1251 : Charset::Cp1252;
}

std::string foldCase(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) appendUtf8(out, foldCodepoint(nextCodepoint(s, i)));
    return out;
}

}  // namespace fpm
