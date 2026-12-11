#include "cfw/core/Utf8.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <vector>

// x86-64 with GCC or Clang: AVX2 for leading ASCII when the CPU has it,
// chosen at run time (CFW's own code through the compiler's intrinsics).
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#define CFW_UTF_AVX2 1
#endif

namespace cfw {

namespace {

bool isContinuation(unsigned char byte) noexcept { return (byte & 0xC0u) == 0x80u; }

// UTF-16 to UTF-8 conversions up to this many units use a scratch buffer
// kept per thread (at most 3 MiB).
constexpr std::size_t kScratchUnits = std::size_t{1} << 20;

bool isSurrogate(char32_t cp) noexcept { return cp >= 0xD800u && cp <= 0xDFFFu; }

// The number of bytes that make up the maximal ill-formed subpart starting at
// `offset` (Unicode's "U+FFFD substitution of maximal subparts"): the lead byte
// plus any continuation bytes that could still have been part of a valid
// sequence.
std::uint8_t invalidLength(StringView text, std::size_t offset, std::size_t validPrefix) noexcept {
    const std::size_t n = validPrefix == 0 ? 1 : validPrefix;
    return static_cast<std::uint8_t>(offset + n <= text.size() ? n : text.size() - offset);
}

// The ASCII at the start of a text is converted 32 at a time (AVX2) before
// the main loop, which then starts at the first other character. Only there:
// in the main loop the check costs mixed text more than it saves.
#ifdef CFW_UTF_AVX2
bool hasAvx2() noexcept {
    static const bool yes = [] {
        __builtin_cpu_init();
        return __builtin_cpu_supports("avx2") != 0;
    }();
    return yes;
}

__attribute__((target("avx2"))) std::size_t leadingAsciiAvx2(const unsigned char *p, std::size_t n, char16_t *o) {
    std::size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        const __m256i bytes = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(p + i));
        if (_mm256_movemask_epi8(bytes) != 0) {
            break;
        }
        _mm256_storeu_si256(reinterpret_cast<__m256i *>(o + i), _mm256_cvtepu8_epi16(_mm256_castsi256_si128(bytes)));
        _mm256_storeu_si256(reinterpret_cast<__m256i *>(o + i + 16), _mm256_cvtepu8_epi16(_mm256_extracti128_si256(bytes, 1)));
    }
    return i;
}

// Narrows leading ASCII units to `o`, 32 at a time, stopping at the first
// block of 32 with any other unit.
__attribute__((target("avx2"))) std::size_t narrowLeadingAsciiAvx2(const char16_t *t, std::size_t n, char *o) {
    const __m256i mask = _mm256_set1_epi16(static_cast<short>(0xFF80));
    std::size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        const __m256i a = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(t + i));
        const __m256i b = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(t + i + 16));
        if (_mm256_testz_si256(_mm256_or_si256(a, b), mask) == 0) {
            break;
        }
        _mm256_storeu_si256(reinterpret_cast<__m256i *>(o + i), _mm256_permute4x64_epi64(_mm256_packus_epi16(a, b), 0xD8));
    }
    return i;
}
#endif

std::size_t leadingAscii(const unsigned char *p, std::size_t n, char16_t *o) noexcept {
#ifdef CFW_UTF_AVX2
    if (hasAvx2()) {
        return leadingAsciiAvx2(p, n, o);
    }
#endif
    (void)p;
    (void)n;
    (void)o;
    return 0;
}

// Narrows the leading ASCII units of `t` to `o` and returns how many: 32 at
// a time with AVX2, then eight at a time, then one.
std::size_t narrowLeadingAscii(const char16_t *t, std::size_t n, char *o) noexcept {
    std::size_t i = 0;
#ifdef CFW_UTF_AVX2
    if (hasAvx2()) {
        i = narrowLeadingAsciiAvx2(t, n, o);
    }
#endif
    for (; i + 8 <= n; i += 8) {
        std::uint64_t a;
        std::uint64_t b;
        std::memcpy(&a, t + i, 8);
        std::memcpy(&b, t + i + 4, 8);
        if (((a | b) & 0xFF80FF80FF80FF80u) != 0) {
            break;
        }
        for (std::size_t k = 0; k < 8; ++k) {
            o[i + k] = static_cast<char>(t[i + k]);
        }
    }
    for (; i < n && t[i] < 0x80u; ++i) {
        o[i] = static_cast<char>(t[i]);
    }
    return i;
}

} // namespace

Utf8Char decodeUtf8At(StringView text, std::size_t offset) noexcept {
    const auto byte = [&](std::size_t i) { return static_cast<unsigned char>(text[offset + i]); };
    const std::size_t available = text.size() - offset;
    const unsigned char lead = byte(0);

    if (lead < 0x80u) {
        return {lead, 1, true};
    }

    std::size_t length = 0;
    char32_t cp = 0;
    unsigned char lowerBound = 0x80u; // allowed range for the second byte
    unsigned char upperBound = 0xBFu;

    if (lead >= 0xC2u && lead <= 0xDFu) {
        length = 2;
        cp = lead & 0x1Fu;
    } else if (lead >= 0xE0u && lead <= 0xEFu) {
        length = 3;
        cp = lead & 0x0Fu;
        if (lead == 0xE0u) {
            lowerBound = 0xA0u; // no overlongs
        } else if (lead == 0xEDu) {
            upperBound = 0x9Fu; // no surrogates
        }
    } else if (lead >= 0xF0u && lead <= 0xF4u) {
        length = 4;
        cp = lead & 0x07u;
        if (lead == 0xF0u) {
            lowerBound = 0x90u; // no overlongs
        } else if (lead == 0xF4u) {
            upperBound = 0x8Fu; // nothing above U+10FFFF
        }
    } else {
        return {kReplacementCharacter, 1, false}; // C0, C1, F5..FF, or a stray continuation
    }

    for (std::size_t i = 1; i < length; ++i) {
        if (i >= available) {
            return {kReplacementCharacter, invalidLength(text, offset, i), false};
        }
        const unsigned char b = byte(i);
        const bool inRange = i == 1 ? (b >= lowerBound && b <= upperBound) : isContinuation(b);
        if (!inRange) {
            return {kReplacementCharacter, invalidLength(text, offset, i), false};
        }
        cp = (cp << 6) | (b & 0x3Fu);
    }
    return {cp, static_cast<std::uint8_t>(length), true};
}

std::size_t findInvalidUtf8(StringView text) noexcept {
    std::size_t offset = 0;
    while (offset < text.size()) {
        // Fast path for ASCII runs.
        if (static_cast<unsigned char>(text[offset]) < 0x80u) {
            ++offset;
            continue;
        }
        const Utf8Char decoded = decodeUtf8At(text, offset);
        if (!decoded.valid) {
            return offset;
        }
        offset += decoded.length;
    }
    return text.size();
}

bool isValidUtf8(StringView text) noexcept { return findInvalidUtf8(text) == text.size(); }

void appendUtf8(String &out, char32_t cp) {
    if (isSurrogate(cp) || cp > 0x10FFFFu) {
        cp = kReplacementCharacter;
    }
    if (cp < 0x80u) {
        out += static_cast<char>(cp);
    } else if (cp < 0x800u) {
        out += static_cast<char>(0xC0u | (cp >> 6));
        out += static_cast<char>(0x80u | (cp & 0x3Fu));
    } else if (cp < 0x10000u) {
        out += static_cast<char>(0xE0u | (cp >> 12));
        out += static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu));
        out += static_cast<char>(0x80u | (cp & 0x3Fu));
    } else {
        out += static_cast<char>(0xF0u | (cp >> 18));
        out += static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu));
        out += static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu));
        out += static_cast<char>(0x80u | (cp & 0x3Fu));
    }
}

int compareUtf16Order(StringView a, StringView b) noexcept {
    // UTF-8 byte order is code point order. UTF-16 order differs only in one
    // case: a character above U+FFFF (a surrogate pair, D800-DBFF first) sorts
    // before one in U+E000..U+FFFF. In UTF-8 those start with a 4-byte lead
    // (F0-F4) and with EE or EF. Such bytes differ at the start of a character
    // in both strings, so one byte test at the first difference decides it.
    const std::size_t common = std::min(a.size(), b.size());
    std::size_t k = 0;
    while (k < common && a[k] == b[k]) {
        ++k;
    }
    if (k == common) {
        return a.size() == b.size() ? 0 : (a.size() < b.size() ? -1 : 1);
    }
    const auto x = static_cast<unsigned char>(a[k]);
    const auto y = static_cast<unsigned char>(b[k]);
    const auto supplementary = [](unsigned char lead) { return lead >= 0xF0u; };
    const auto highBmp = [](unsigned char lead) { return lead == 0xEEu || lead == 0xEFu; };
    if (supplementary(x) && highBmp(y)) {
        return -1;
    }
    if (highBmp(x) && supplementary(y)) {
        return 1;
    }
    return x < y ? -1 : 1;
}

std::size_t countCodepoints(StringView text) noexcept {
    std::size_t count = 0;
    for (std::size_t offset = 0; offset < text.size(); ++count) {
        offset += decodeUtf8At(text, offset).length;
    }
    return count;
}

Result<std::u16string> utf8ToUtf16(StringView text) {
    const auto *p = reinterpret_cast<const unsigned char *>(text.data());
    const std::size_t n = text.size();
    // At most a unit a byte: sized for that and cut down at the end, which
    // costs less than counting first.
    std::u16string out(n, u'\0');
    std::size_t i = leadingAscii(p, n, out.data());
    char16_t *o = out.data() + i;
    while (i < n) {
        // ASCII runs: eight bytes at a time while all eight are, then a
        // tight loop of their own.
        while (i + 8 <= n) {
            std::uint64_t eight;
            std::memcpy(&eight, p + i, 8);
            if ((eight & 0x8080808080808080u) != 0) {
                break;
            }
            for (std::size_t k = 0; k < 8; ++k) {
                o[k] = p[i + k];
            }
            o += 8;
            i += 8;
        }
        while (i < n && p[i] < 0x80u) {
            *o++ = p[i++];
        }
        if (i >= n) {
            break;
        }
        const unsigned char lead = p[i];
        if (lead >= 0xC2u && lead <= 0xDFu && i + 1 < n && isContinuation(p[i + 1])) {
            *o++ = static_cast<char16_t>(((lead & 0x1Fu) << 6) | (p[i + 1] & 0x3Fu));
            i += 2;
            continue;
        }
        if (lead >= 0xE1u && lead <= 0xECu && i + 2 < n && isContinuation(p[i + 1]) && isContinuation(p[i + 2])) {
            // Three bytes, with no overlong (E0) or surrogate (ED) lead to check.
            *o++ = static_cast<char16_t>(((lead & 0x0Fu) << 12) | ((p[i + 1] & 0x3Fu) << 6) | (p[i + 2] & 0x3Fu));
            i += 3;
            continue;
        }
        if (lead >= 0xF0u && lead <= 0xF4u && i + 3 < n && isContinuation(p[i + 1]) && isContinuation(p[i + 2]) &&
            isContinuation(p[i + 3]) && (lead != 0xF0u || p[i + 1] >= 0x90u) && (lead != 0xF4u || p[i + 1] <= 0x8Fu)) {
            // Four bytes (not overlong, not past U+10FFFF): a surrogate pair.
            const char32_t v = (((lead & 0x07u) << 18) | ((p[i + 1] & 0x3Fu) << 12) | ((p[i + 2] & 0x3Fu) << 6) |
                                (p[i + 3] & 0x3Fu)) -
                               0x10000u;
            *o++ = static_cast<char16_t>(0xD800u + (v >> 10));
            *o++ = static_cast<char16_t>(0xDC00u + (v & 0x3FFu));
            i += 4;
            continue;
        }
        const Utf8Char decoded = decodeUtf8At(text, i);
        if (!decoded.valid) {
            return Error(ErrorCode::ParseError, "invalid UTF-8").with("offset", std::to_string(i));
        }
        if (decoded.codepoint >= 0x10000u) {
            const char32_t v = decoded.codepoint - 0x10000u;
            *o++ = static_cast<char16_t>(0xD800u + (v >> 10));
            *o++ = static_cast<char16_t>(0xDC00u + (v & 0x3FFu));
        } else {
            *o++ = static_cast<char16_t>(decoded.codepoint);
        }
        i += decoded.length;
    }
    out.resize(static_cast<std::size_t>(o - out.data()));
    return out;
}

namespace {

// Decodes UTF-16 into UTF-8 at `o`, which has room for 3 bytes a unit (a
// pair's 4 fit its 6). Returns the unit offset of the first unpaired
// surrogate if `strict` (bytes before it written), otherwise substitutes
// U+FFFD and returns text.size(); `written` gets the byte count.
std::size_t convertUtf16(std::u16string_view text, char *const start, std::size_t &written, bool strict) {
    const std::size_t n = text.size();
    const char16_t *t = text.data();
    char *o = start;
    std::size_t i = 0;
    while (i < n) {
        // ASCII runs: four units at a time while all four are, then a tight
        // loop of their own.
        while (i + 4 <= n) {
            std::uint64_t four;
            std::memcpy(&four, t + i, 8);
            if ((four & 0xFF80FF80FF80FF80u) != 0) {
                break;
            }
            for (std::size_t k = 0; k < 4; ++k) {
                o[k] = static_cast<char>(t[i + k]);
            }
            o += 4;
            i += 4;
        }
        while (i < n && t[i] < 0x80u) {
            *o++ = static_cast<char>(t[i++]);
        }
        if (i >= n) {
            break;
        }
        char32_t cp = t[i];
        if (cp >= 0xD800u && cp <= 0xDBFFu && i + 1 < n && t[i + 1] >= 0xDC00u && t[i + 1] <= 0xDFFFu) {
            cp = 0x10000u + ((cp - 0xD800u) << 10) + (static_cast<char32_t>(t[i + 1]) - 0xDC00u);
            ++i;
        } else if (isSurrogate(cp)) {
            if (strict) {
                written = static_cast<std::size_t>(o - start);
                return i;
            }
            cp = kReplacementCharacter;
        }
        ++i;
        if (cp < 0x800u) {
            *o++ = static_cast<char>(0xC0u | (cp >> 6));
            *o++ = static_cast<char>(0x80u | (cp & 0x3Fu));
        } else if (cp < 0x10000u) {
            *o++ = static_cast<char>(0xE0u | (cp >> 12));
            *o++ = static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu));
            *o++ = static_cast<char>(0x80u | (cp & 0x3Fu));
        } else {
            *o++ = static_cast<char>(0xF0u | (cp >> 18));
            *o++ = static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu));
            *o++ = static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu));
            *o++ = static_cast<char>(0x80u | (cp & 0x3Fu));
        }
    }
    written = static_cast<std::size_t>(o - start);
    return n;
}

// Converts into a scratch buffer kept per thread, then copies the exact
// result out: a fresh string of the worst size would be zero-filled first
// and cut down after, which costs more than the copy. Text too long for
// the scratch converts in place in its own string.
std::size_t utf16ToUtf8Into(std::u16string_view text, String &out, bool strict) {
    const std::size_t n = text.size();
    // Text that starts with ASCII may well be all ASCII: then the result is
    // exactly as long, and is narrowed straight into it in one pass.
    std::size_t ascii = 0;
    if (n >= 32 && std::all_of(text.begin(), text.begin() + 32, [](char16_t u) { return u < 0x80u; })) {
        out.resize(n);
        ascii = narrowLeadingAscii(text.data(), n, out.data());
        if (ascii == n) {
            return n;
        }
        out.resize(ascii);
    }
    const std::u16string_view rest = text.substr(ascii);
    std::size_t written = 0;
    std::size_t done = 0;
    if (rest.size() <= kScratchUnits) {
        thread_local std::vector<char> scratch;
        if (scratch.size() < rest.size() * 3) {
            scratch.resize(std::max(rest.size() * 3, std::size_t{4096}));
        }
        done = convertUtf16(rest, scratch.data(), written, strict);
        out.append(scratch.data(), written);
    } else {
        out.resize(ascii + rest.size() * 3);
        done = convertUtf16(rest, out.data() + ascii, written, strict);
        out.resize(ascii + written);
    }
    return ascii + done;
}

} // namespace

Result<String> utf16ToUtf8(std::u16string_view text) {
    String out;
    const std::size_t bad = utf16ToUtf8Into(text, out, true);
    if (bad != text.size()) {
        return Error(ErrorCode::ParseError, "unpaired UTF-16 surrogate").with("offset", std::to_string(bad));
    }
    return out;
}

String utf16ToUtf8Lossy(std::u16string_view text) {
    String out;
    (void)utf16ToUtf8Into(text, out, false);
    return out;
}

String sanitizeUtf8(StringView text) {
    String out;
    out.reserve(text.size());
    for (std::size_t offset = 0; offset < text.size();) {
        const Utf8Char decoded = decodeUtf8At(text, offset);
        if (decoded.valid) {
            out.append(text.substr(offset, decoded.length));
        } else {
            appendUtf8(out, kReplacementCharacter);
        }
        offset += decoded.length;
    }
    return out;
}

} // namespace cfw
