//
// url + host: parsing, string reconstruction, and Public-Suffix-List
// matching - everything liburlparser's core does, in one file. (Previously
// split across url.h + url.cpp + urlparser_url.cpp + psl.h + psl.cpp +
// urlparser_host.cpp, with a confusing detail::url class wrapped by another
// url::Impl, and a PIMPL host::Impl wrapping a separately-loaded PSL.) url,
// hostname, and psl are now flat value types declared directly in
// include/urlparser.h - no PIMPL, no detail namespace, for any of that
// old structure. The one exception is psl::levels_ itself: it's a
// std::unique_ptr<detail::suffix_table> (defined below) specifically so
// urlparser.h doesn't have to include the vendored
// src/ankerl/unordered_dense.h just to declare a private member -
// see that class's definition below, and src/ankerl/README.md.
//
#include "urlparser.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <set>
#include <sstream>
#include <stdexcept>

// ---------------------------------------------------------------------
// SIMD scanning for find_first_of_3() below. Three tiers, each guarded
// by what it actually needs to be safe to use:
//
//   AVX2   x86-64, NOT guaranteed present on every CPU (unlike the two
//          below) - real chips still ship without it - so it needs an
//          actual runtime check, done once and cached, before it's
//          safe to call. That check itself, and how one function gets
//          AVX2 code generation without forcing -mavx2 (and therefore
//          an AVX2 requirement) on the rest of the binary, is done
//          differently per compiler - see cpu_has_avx2() below.
//   SSE2   x86-64's baseline ABI - literally every x86-64 CPU has it,
//          no detection needed, just an architecture #if.
//   NEON   aarch64's baseline ABI - same story as SSE2, just on ARM.
//
// Anything else (32-bit ARM without NEON, RISC-V, ...) falls back to
// the plain scalar loop at the bottom of find_first_of_3().
// ---------------------------------------------------------------------
#if defined(__x86_64__) || defined(_M_X64)
#define URLPARSER_HAS_SSE2 1
#include <emmintrin.h>
#if defined(__GNUC__) || defined(__clang__) || defined(_MSC_VER)
// GCC/Clang: __attribute__((target("avx2"))) below opts just that one
// function into AVX2 code generation - MSVC has no equivalent
// attribute, but MSVC also doesn't need one: it always compiles
// <immintrin.h> AVX2 intrinsics available regardless of /arch:, it's
// only GCC/Clang that refuse to without either -mavx2 or the target
// attribute. So MSVC gets the exact same function, just compiled
// straightforwardly.
#define URLPARSER_HAS_AVX2_DISPATCH 1
#include <immintrin.h>
#endif
#if defined(_MSC_VER)
#include <intrin.h>  // __cpuid/__cpuidex/_xgetbv - MSVC's equivalent of
                      // __builtin_cpu_supports(), see cpu_has_avx2().
#endif
#elif defined(__aarch64__) || defined(_M_ARM64) || defined(__ARM_NEON) || \
    defined(__ARM_NEON__)
#define URLPARSER_HAS_NEON 1
#include <arm_neon.h>
#endif

#include "ankerl/unordered_dense.h"
#include "public_suffix_list_dat.h"

namespace {

// ::tolower goes through the current C locale on every call; URLs are
// ASCII-only per RFC 3986 (IDNs arrive already punycode-encoded), so a
// branchless ASCII-only version is both correct and several times faster.
inline char ascii_tolower(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c;
}

#if defined(URLPARSER_HAS_SSE2) || defined(URLPARSER_HAS_AVX2_DISPATCH)
// __builtin_ctz (count trailing zero bits, used to turn a SIMD
// compare-mask into "which lane matched first") is a GCC/Clang builtin -
// MSVC's equivalent is the _BitScanForward intrinsic. One place to
// branch on compiler instead of repeating the #if at every call site.
inline unsigned count_trailing_zeros(unsigned mask) noexcept {
#if defined(__GNUC__) || defined(__clang__)
    return static_cast<unsigned>(__builtin_ctz(mask));
#elif defined(_MSC_VER)
    unsigned long index;
    _BitScanForward(&index, mask);
    return index;
#else
    unsigned index = 0;
    while ((mask & 1u) == 0) {
        mask >>= 1;
        ++index;
    }
    return index;
#endif
}
#endif

#if defined(URLPARSER_HAS_AVX2_DISPATCH)
// Runtime AVX2 check, done once (function-local static, thread-safe
// initialization per C++11) and cached - every call after the first is
// just a bool read.
//
// GCC/Clang's __builtin_cpu_supports("avx2") already does this
// correctly on its own: it doesn't just check that the CPU silicon has
// AVX2, it also confirms (internally, via the same XGETBV mechanism
// spelled out by hand below) that the operating system has enabled
// AVX/YMM register state saving - a CPU can support AVX2 while an old
// OS still leaves it disabled, and using AVX2 registers in that case
// takes down the process. MSVC has no equivalent builtin, so the OSXSAVE
// + XGETBV + CPUID-leaf-7 check is spelled out here by hand to get the
// exact same guarantee.
inline bool cpu_has_avx2() noexcept {
    static const bool has = [] {
#if defined(__GNUC__) || defined(__clang__)
        return static_cast<bool>(__builtin_cpu_supports("avx2"));
#elif defined(_MSC_VER)
        int regs1[4] = {0, 0, 0, 0};
        __cpuid(regs1, 1);
        const bool osxsave = (regs1[2] & (1 << 27)) != 0;  // ECX bit 27
        if (!osxsave) return false;
        const unsigned long long xcr0 = _xgetbv(0);
        const bool os_saves_ymm = (xcr0 & 0x6) == 0x6;  // XMM (bit1) + YMM (bit2)
        if (!os_saves_ymm) return false;
        int regs7[4] = {0, 0, 0, 0};
        __cpuidex(regs7, 7, 0);
        return (regs7[1] & (1 << 5)) != 0;  // EBX bit 5 = AVX2
#else
        return false;
#endif
    }();
    return has;
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((target("avx2")))
#endif
inline bool
find_first_of_3_avx2(const char* data, size_t& i, size_t len, char c0, char c1,
                      char c2) noexcept {
    const __m256i v0 = _mm256_set1_epi8(c0);
    const __m256i v1 = _mm256_set1_epi8(c1);
    const __m256i v2 = _mm256_set1_epi8(c2);
    for (; i + 32 <= len; i += 32) {
        const __m256i chunk =
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i));
        __m256i eq = _mm256_cmpeq_epi8(chunk, v0);
        eq = _mm256_or_si256(eq, _mm256_cmpeq_epi8(chunk, v1));
        eq = _mm256_or_si256(eq, _mm256_cmpeq_epi8(chunk, v2));
        const unsigned mask = static_cast<unsigned>(_mm256_movemask_epi8(eq));
        if (mask != 0) {
            i += count_trailing_zeros(mask);
            return true;
        }
    }
    return false;
}
#endif  // URLPARSER_HAS_AVX2_DISPATCH

// Finds the first occurrence of any of up to 3 target chars in
// [start, len). Pass the same char twice (or three times) to search for
// fewer than 3 - duplicates cost nothing extra since they fold into the
// same compare-and-OR chain. Returns `len` if none of them appear.
//
// Tries AVX2 (32 bytes/iteration) first when the running CPU actually
// has it, then SSE2/NEON (16 bytes/iteration, always available on their
// respective architectures) for whatever's left, then a plain
// byte-at-a-time loop for the final under-one-vector tail.
//
// This is the same "vectorized scan for a small set of delimiter bytes"
// idea ada-url uses for path/query/fragment scanning (see ada's
// scan_path_run() and friends in src/parser.cpp) - just the simple
// compare-and-mask version rather than their pshufb/tbl nibble-table
// one. That fancier technique earns its keep when classifying dozens of
// characters against multiple classes at once; here it's always exactly
// 3 (or fewer) fixed bytes, so a plain SIMD compare is simpler to get
// right and just as fast for this.
inline size_t find_first_of_3(const char* data, size_t start, size_t len, char c0, char c1,
                               char c2) noexcept {
    size_t i = start;
#if defined(URLPARSER_HAS_AVX2_DISPATCH)
    if (cpu_has_avx2() && find_first_of_3_avx2(data, i, len, c0, c1, c2)) {
        return i;
    }
#endif
#if defined(URLPARSER_HAS_SSE2)
    const __m128i v0 = _mm_set1_epi8(c0);
    const __m128i v1 = _mm_set1_epi8(c1);
    const __m128i v2 = _mm_set1_epi8(c2);
    for (; i + 16 <= len; i += 16) {
        const __m128i chunk =
            _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i));
        __m128i eq = _mm_cmpeq_epi8(chunk, v0);
        eq = _mm_or_si128(eq, _mm_cmpeq_epi8(chunk, v1));
        eq = _mm_or_si128(eq, _mm_cmpeq_epi8(chunk, v2));
        const unsigned mask = static_cast<unsigned>(_mm_movemask_epi8(eq));
        if (mask != 0) {
            return i + count_trailing_zeros(mask);
        }
    }
#elif defined(URLPARSER_HAS_NEON)
    const uint8x16_t v0 = vdupq_n_u8(static_cast<uint8_t>(c0));
    const uint8x16_t v1 = vdupq_n_u8(static_cast<uint8_t>(c1));
    const uint8x16_t v2 = vdupq_n_u8(static_cast<uint8_t>(c2));
    for (; i + 16 <= len; i += 16) {
        const uint8x16_t chunk =
            vld1q_u8(reinterpret_cast<const uint8_t*>(data + i));
        uint8x16_t eq = vceqq_u8(chunk, v0);
        eq = vorrq_u8(eq, vceqq_u8(chunk, v1));
        eq = vorrq_u8(eq, vceqq_u8(chunk, v2));
        // Narrow each lane's 0xFF/0x00 to one bit via a "pair max"
        // reduction so we can test "was anything set" in one go, then
        // fall back to a byte-by-byte scan of just this 16-byte chunk
        // to find exactly which lane - NEON has no direct movemask
        // equivalent, but this window is small (16 bytes) either way.
        if (vmaxvq_u8(eq) != 0) {
            for (size_t j = 0; j < 16; ++j) {
                char c = data[i + j];
                if (c == c0 || c == c1 || c == c2) return i + j;
            }
        }
    }
#endif
    for (; i < len; ++i) {
        char c = data[i];
        if (c == c0 || c == c1 || c == c2) return i;
    }
    return len;
}

#if defined(URLPARSER_HAS_AVX2_DISPATCH)
#if defined(__GNUC__) || defined(__clang__)
__attribute__((target("avx2")))
#endif
inline bool find_first_of_authority_avx2(const char* data, size_t& i, size_t len) noexcept {
    const __m256i vSlash = _mm256_set1_epi8('/');
    const __m256i vQuest = _mm256_set1_epi8('?');
    const __m256i vHash = _mm256_set1_epi8('#');
    const __m256i vLBrk = _mm256_set1_epi8('[');
    const __m256i vRBrk = _mm256_set1_epi8(']');
    const __m256i vAt = _mm256_set1_epi8('@');
    const __m256i vColon = _mm256_set1_epi8(':');
    for (; i + 32 <= len; i += 32) {
        const __m256i chunk =
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i));
        __m256i eq = _mm256_cmpeq_epi8(chunk, vSlash);
        eq = _mm256_or_si256(eq, _mm256_cmpeq_epi8(chunk, vQuest));
        eq = _mm256_or_si256(eq, _mm256_cmpeq_epi8(chunk, vHash));
        eq = _mm256_or_si256(eq, _mm256_cmpeq_epi8(chunk, vLBrk));
        eq = _mm256_or_si256(eq, _mm256_cmpeq_epi8(chunk, vRBrk));
        eq = _mm256_or_si256(eq, _mm256_cmpeq_epi8(chunk, vAt));
        eq = _mm256_or_si256(eq, _mm256_cmpeq_epi8(chunk, vColon));
        const unsigned mask = static_cast<unsigned>(_mm256_movemask_epi8(eq));
        if (mask != 0) {
            i += count_trailing_zeros(mask);
            return true;
        }
    }
    return false;
}
#endif  // URLPARSER_HAS_AVX2_DISPATCH

// Finds the first occurrence, from `start`, of any of the 7 bytes
// scan_authority() below cares about: '/' '?' '#' '[' ']' '@' ':'.
// Returns `len` if none appear.
//
// Same three-tier SIMD strategy as find_first_of_3() above, just widened
// to 7 fixed bytes instead of a caller-supplied 3 - the authority section
// (userinfo@host:port) can be long (it's the whole hostname), and on a
// typical URL none of these 7 bytes appear until the very end of it, so
// vectorizing the "nothing interesting here" case - by far the common
// one - lets scan_authority() skip 16-32 plain hostname bytes per
// instruction instead of branching on every single one.
inline size_t find_first_of_authority(const char* data, size_t start, size_t len) noexcept {
    size_t i = start;
#if defined(URLPARSER_HAS_AVX2_DISPATCH)
    if (cpu_has_avx2() && find_first_of_authority_avx2(data, i, len)) {
        return i;
    }
#endif
#if defined(URLPARSER_HAS_SSE2)
    const __m128i vSlash = _mm_set1_epi8('/');
    const __m128i vQuest = _mm_set1_epi8('?');
    const __m128i vHash = _mm_set1_epi8('#');
    const __m128i vLBrk = _mm_set1_epi8('[');
    const __m128i vRBrk = _mm_set1_epi8(']');
    const __m128i vAt = _mm_set1_epi8('@');
    const __m128i vColon = _mm_set1_epi8(':');
    for (; i + 16 <= len; i += 16) {
        const __m128i chunk =
            _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i));
        __m128i eq = _mm_cmpeq_epi8(chunk, vSlash);
        eq = _mm_or_si128(eq, _mm_cmpeq_epi8(chunk, vQuest));
        eq = _mm_or_si128(eq, _mm_cmpeq_epi8(chunk, vHash));
        eq = _mm_or_si128(eq, _mm_cmpeq_epi8(chunk, vLBrk));
        eq = _mm_or_si128(eq, _mm_cmpeq_epi8(chunk, vRBrk));
        eq = _mm_or_si128(eq, _mm_cmpeq_epi8(chunk, vAt));
        eq = _mm_or_si128(eq, _mm_cmpeq_epi8(chunk, vColon));
        const unsigned mask = static_cast<unsigned>(_mm_movemask_epi8(eq));
        if (mask != 0) {
            return i + count_trailing_zeros(mask);
        }
    }
#elif defined(URLPARSER_HAS_NEON)
    const uint8x16_t vSlash = vdupq_n_u8('/');
    const uint8x16_t vQuest = vdupq_n_u8('?');
    const uint8x16_t vHash = vdupq_n_u8('#');
    const uint8x16_t vLBrk = vdupq_n_u8('[');
    const uint8x16_t vRBrk = vdupq_n_u8(']');
    const uint8x16_t vAt = vdupq_n_u8('@');
    const uint8x16_t vColon = vdupq_n_u8(':');
    for (; i + 16 <= len; i += 16) {
        const uint8x16_t chunk =
            vld1q_u8(reinterpret_cast<const uint8_t*>(data + i));
        uint8x16_t eq = vceqq_u8(chunk, vSlash);
        eq = vorrq_u8(eq, vceqq_u8(chunk, vQuest));
        eq = vorrq_u8(eq, vceqq_u8(chunk, vHash));
        eq = vorrq_u8(eq, vceqq_u8(chunk, vLBrk));
        eq = vorrq_u8(eq, vceqq_u8(chunk, vRBrk));
        eq = vorrq_u8(eq, vceqq_u8(chunk, vAt));
        eq = vorrq_u8(eq, vceqq_u8(chunk, vColon));
        if (vmaxvq_u8(eq) != 0) {
            for (size_t j = 0; j < 16; ++j) {
                char c = data[i + j];
                if (c == '/' || c == '?' || c == '#' || c == '[' || c == ']' ||
                    c == '@' || c == ':') {
                    return i + j;
                }
            }
        }
    }
#endif
    for (; i < len; ++i) {
        char c = data[i];
        if (c == '/' || c == '?' || c == '#' || c == '[' || c == ']' ||
            c == '@' || c == ':') {
            return i;
        }
    }
    return len;
}

// scheme := ALPHA *( ALPHA / DIGIT / "+" / "-" / "." )  (RFC 3986 §3.1)
constexpr bool is_scheme_char(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.';
}
constexpr bool is_digit_char(char c) noexcept { return c >= '0' && c <= '9'; }

struct AuthorityBounds {
    size_t host_start;
    size_t host_end;
    size_t at_pos;        // std::string::npos if there's no userinfo
    size_t colon_pos;     // std::string::npos if there's no port
    size_t authority_end;
};

// Single forward pass over the authority section starting at `position`
// (right after "scheme://"): finds where it ends (first '/', '?' or '#')
// and, within that range, the userinfo '@' separator and the port ':'
// separator. This is the ONE place that decides where a host starts and
// ends within a URL - both url::url() (the full parser) and
// url::extract_host() (the cheap host-only shortcut) call this, so they can
// never disagree with each other about port/userinfo handling the way two
// independently-written scans eventually would.
//
// An IPv6 host is written in brackets ("[::1]:8080") specifically so the
// address's own colons don't get confused with the port separator - so
// colons between '[' and ']' are skipped when looking for colon_pos.
AuthorityBounds scan_authority(std::string_view url, size_t position) noexcept {
    size_t authority_end = url.length();
    size_t at_pos = std::string::npos;
    size_t colon_pos = std::string::npos;
    bool in_ip_literal = false;
    // Jump straight to each candidate byte via find_first_of_authority()
    // instead of branching on every single character - on a typical URL
    // the authority section (the whole hostname, plus optional
    // userinfo/port) is mostly plain characters none of the 7 bytes below,
    // so this turns "check every byte" into "check every match", with the
    // gaps between matches skipped 16-32 bytes at a time via SIMD.
    size_t i = position;
    while (i < url.length()) {
        i = find_first_of_authority(url.data(), i, url.length());
        if (i == url.length()) break;
        char c = url[i];
        if (c == '/' || c == '?' || c == '#') {
            authority_end = i;
            break;
        }
        if (c == '[') {
            in_ip_literal = true;
        } else if (c == ']') {
            in_ip_literal = false;
        } else if (c == '@') {
            at_pos = i;
            colon_pos = std::string::npos;  // a ':' before '@' is userinfo, not a port
        } else if (c == ':' && !in_ip_literal && colon_pos == std::string::npos) {
            colon_pos = i;
        }
        ++i;
    }
    const size_t host_start = (at_pos != std::string::npos) ? at_pos + 1 : position;
    const size_t host_end = (colon_pos != std::string::npos) ? colon_pos : authority_end;
    return {host_start, host_end, at_pos, colon_pos, authority_end};
}

// Membership tests below (is-known-protocol, uses-netloc, uses-params) run
// on every url::url() parse. Measured before settling on this: a custom
// flat-array set (avoiding unordered_set<string>'s per-lookup temporary
// std::string) was tried here first, on the theory that a node-based
// container would be cache-unfriendly for this. That theory didn't survive
// contact with a real measurement - std::set<string, std::less<>> came out
// at least as fast in a 2M-lookup micro-benchmark against the flat-array
// version, so the extra machinery bought nothing. std::less<> (a
// *transparent* comparator) is what actually matters: it lets find() take
// the parsed scheme by std::string_view directly, so no temporary
// std::string is constructed just to get a comparable key.
const std::set<std::string, std::less<>> USES_NETLOC = {
    "",     "file",  "ftp",   "git",   "git+ssh", "gopher", "http",
    "https", "imap", "mms",   "nfs",   "nntp",    "prospero", "rsync",
    "rtsp", "rtspu", "sftp",  "shttp", "snews",   "ssh",    "svn",    "svn+ssh",
    "telnet", "wais", "ws",   "wss"};

const std::set<std::string, std::less<>> USES_PARAMS = {
    "",   "ftp",  "hdl",   "http", "https", "imap", "mms",
    "prospero", "rtsp", "rtspu", "sftp", "shttp", "sip", "sips", "tel"};

// What follows the scheme when a url is written back: "://" for a scheme in USES_NETLOC, and also for any other scheme whose
// text had an authority (a host, a user or a port); ":" alone for the rest ("mailto:a@b", "tel:+123"). Without the second
// rule "direct://x" came back as "direct:x/", which parses again as a path, so the url did not survive its own str().
// (An empty authority, "direct://", is not recorded by the parser and is still written as "direct:/".)
const char* scheme_separator(std::string_view scheme, bool has_authority) {
    return has_authority || USES_NETLOC.find(scheme) != USES_NETLOC.end() ? "://" : ":";
}

const std::set<std::string, std::less<>> KNOWN_PROTOCOLS = {
    "",    "file",  "ftp",     "git",  "git+ssh", "gopher", "hdl",
    "http", "https", "imap",   "mms",  "nfs",     "nntp",   "prospero",
    "rsync", "rtsp", "rtspu",  "sftp", "shttp",   "sip",    "sips",
    "sms", "snews", "ssh",    "svn",    "svn+ssh", "tel",   "telnet", "wais",
    "ws",  "wss"};

std::vector<std::string> split(const std::string& str, const char delim) noexcept {
    std::vector<std::string> strings;
    size_t start;
    size_t end = 0;
    while ((start = str.find_first_not_of(delim, end)) != std::string::npos) {
        end = str.find(delim, start);
        strings.push_back(str.substr(start, end - start));
    }
    return strings;
}

}  // namespace

bool urlparser::url::is_psl_loaded() noexcept { return urlparser::psl::instance().is_loaded(); }

urlparser::url::url(std::string_view url, const bool ignore_www)
    : ignore_www_(ignore_www) {
    // WHATWG URL parsing step 1: strip leading/trailing C0 control-or-space
    // (0x00-0x20) before anything else. Every downstream field is a
    // substring of `url` by offset, so narrowing it here - rather than
    // trimming after the fact - is free: no copy, no re-parse, and every
    // field computed below is correct from the start.
    while (!url.empty() && static_cast<unsigned char>(url.front()) <= 0x20)
        url.remove_prefix(1);
    while (!url.empty() && static_cast<unsigned char>(url.back()) <= 0x20)
        url.remove_suffix(1);

    // Every field is a non-expanding substring of url (case-folding only
    // changes case, never length), so their combined length can never
    // exceed url.size() - reserving exactly that means storage_ never
    // reallocates during parsing, so the Spans we hand out below stay valid
    // forever.
    storage_.reserve(url.size());

    auto appendAsIs = [this](std::string_view src) -> Span {
        const auto pos = static_cast<uint32_t>(storage_.size());
        storage_.append(src);
        return Span{pos, static_cast<uint32_t>(src.size())};
    };
    auto appendLower = [&appendAsIs, this](std::string_view src) -> Span {
        const Span s = appendAsIs(src);
        std::transform(storage_.begin() + s.pos, storage_.begin() + s.pos + s.len,
                        storage_.begin() + s.pos, ascii_tolower);
        return s;
    };

    size_t position = 0;
    size_t index = url.find(':');
    if (index != std::string::npos) {
        // All the characters in our would-be scheme must be scheme chars.
        if (std::all_of(url.begin(), url.begin() + index, is_scheme_char)) {
            // If there's nothing after the ':', or any non-digit follows,
            // this is a scheme (not e.g. "host:1234").
            if ((index + 1) >= url.length() ||
                std::any_of(url.begin() + index + 1, url.end(),
                            [](char c) { return !is_digit_char(c); })) {
                scheme_ = appendLower(url.substr(0, index));
                position = index + 1;
            } else {
                scheme_ = appendLower(url.substr(0, index));
                if (KNOWN_PROTOCOLS.find(field(scheme_)) != KNOWN_PROTOCOLS.end()) {
                    position = index + 1;
                } else {
                    scheme_ = Span{};
                }
            }
        }
    }

    // Search for the netloc.
    if ((url.length() - position) >= 1 && url[position] == '/' &&
        url[position + 1] == '/') {
        // Skip the '//'.
        position += 2;

        // Single forward pass over the authority section - see scan_authority().
        const auto authority = scan_authority(url, position);
        const size_t host_start = authority.host_start;
        const size_t host_end = authority.host_end;
        const size_t at_pos = authority.at_pos;
        const size_t colon_pos = authority.colon_pos;
        const size_t authority_end = authority.authority_end;

        if (at_pos != std::string::npos) {
            userinfo_ = appendAsIs(url.substr(position, at_pos - position));
        }

        host_ = appendLower(url.substr(host_start, host_end - host_start));
        if (ignore_www_) {
            // Cheap (a prefix check, not a PSL lookup) - do it once, here,
            // rather than lazily: host_ is then a plain, immutable-after-
            // construction field like everything else, and str()/
            // full_domain()/host() all agree with each other from the start.
            // With Span-based storage this is just an offset bump - no
            // copy, no allocation at all.
            if (field(host_).compare(0, 4, "www.") == 0) {
                host_.pos += 4;
                host_.len -= 4;
            }
        }

        position = authority_end;

        // Extract the port, if any. std::from_chars avoids both an
        // allocation (no intermediate substring) and stoi's locale-aware,
        // exception-on-success-path machinery.
        if (colon_pos != std::string::npos) {
            const char* first = url.data() + colon_pos + 1;
            const char* last = url.data() + authority_end;
            if (first != last) {
                int parsed_port = 0;
                auto [ptr, ec] = std::from_chars(first, last, parsed_port);
                if (ec != std::errc() || ptr != last) {
                    throw std::invalid_argument("Port not a number: " + std::string(first, last));
                }
                if (parsed_port > 65535 || parsed_port < 0) {
                    throw std::invalid_argument("Port out of range: " + std::string(first, last));
                }
                port_ = parsed_port;
            }
        }
    }

    // Locate the first '#' (fragment), the first '?' before it (query),
    // and - only for schemes that use params - the first ';' before the
    // query. Same semantics as a single byte-by-byte forward pass would
    // give: whichever of '#'/'?'/';' the scan reaches first determines
    // what happens next, and each match narrows what we search for from
    // there (a '?' means only '#' can still matter; ';' only counts
    // before either '#' or '?' has been seen). We still do that in
    // forward-only passes over shrinking suffixes of the string, just
    // with each pass vectorized via find_first_of_3() instead of one
    // std::string::npos-comparison per byte.
    const bool track_params = USES_PARAMS.find(field(scheme_)) != USES_PARAMS.end();
    size_t hash_pos = std::string::npos;
    size_t query_pos = std::string::npos;
    size_t params_pos = std::string::npos;

    {
        size_t i = position;
        bool seen_query = false;
        bool seen_params = false;
        while (i < url.length()) {
            const bool want_semicolon = track_params && !seen_query && !seen_params;
            const size_t found = find_first_of_3(
                url.data(), i, url.length(), '#', seen_query ? '#' : '?',
                want_semicolon ? ';' : '#');
            if (found == url.length()) break;

            const char c = url[found];
            if (c == '#') {
                hash_pos = found;
                break;
            }
            if (c == '?' && !seen_query) {
                query_pos = found;
                seen_query = true;
            } else if (c == ';' && want_semicolon) {
                params_pos = found;
                seen_params = true;
            }
            i = found + 1;
        }
    }


    const size_t path_end = (query_pos != std::string::npos)  ? query_pos
                            : (hash_pos != std::string::npos) ? hash_pos
                                                                : url.length();
    const size_t path_content_end = (params_pos != std::string::npos) ? params_pos : path_end;

    path_ = appendAsIs(url.substr(position, path_content_end - position));

    if (params_pos != std::string::npos) {
        params_ = appendAsIs(url.substr(params_pos + 1, path_end - params_pos - 1));
        has_params_ = true;
    }

    if (query_pos != std::string::npos) {
        const size_t query_end = (hash_pos != std::string::npos) ? hash_pos : url.length();
        query_ = appendAsIs(url.substr(query_pos + 1, query_end - query_pos - 1));
        has_query_ = true;
    }

    if (hash_pos != std::string::npos) {
        fragment_ = appendAsIs(url.substr(hash_pos + 1, url.length() - hash_pos - 1));
    }
}

std::string urlparser::url::str() const noexcept {
    std::string result;
    result.reserve(storage_.size() + 16);

    const std::string_view scheme = field(scheme_);
    const std::string_view userinfo = field(userinfo_);
    const std::string_view host = field(host_);
    const std::string_view path = field(path_);
    const std::string_view params = field(params_);
    const std::string_view query = field(query_);
    const std::string_view fragment = field(fragment_);

    const bool has_authority = !host.empty() || !userinfo.empty() || port_ != 0;
    if (!scheme.empty()) {
        result.append(scheme);
        result.append(scheme_separator(scheme, has_authority));
    } else if (!host.empty()) {
        result.append("//");
    }

    if (!userinfo.empty()) {
        result.append(userinfo);
        result.append("@");
    }

    if (!host.empty()) {
        result.append(host);
    }

    if (port_) {
        result.append(":");
        result.append(std::to_string(port_));
    }

    if (path.empty()) {
        if (!result.empty()) {
            result.append("/");
        }
    } else {
        if (!host.empty() && path[0] != '/') {
            result.append(1, '/');
        }
        result.append(path);
    }

    if (has_params_) {
        result.append(";");
        result.append(params);
    }

    if (has_query_) {
        result.append("?");
        result.append(query);
    }

    if (!fragment.empty()) {
        result.append("#");
        result.append(fragment);
    }

    return result;
}

namespace {
// True if `path` needs no dot-segment resolution or double-slash collapsing
// at all - i.e. running it through the full segment-by-segment resolver
// below would reproduce it byte-for-byte. Checking this cheaply up front
// lets the overwhelmingly common case (an already-clean path, which is
// most real-world paths) skip that resolver entirely: no std::vector, no
// per-segment loop, just a straight copy. Mirrors the "trivial path" fast
// check ada's parse_prepared_path() does before its own path parser.
bool path_is_already_normalized(std::string_view path) noexcept {
    if (path.find("//") != std::string_view::npos) return false;  // collapses to '/'
    const size_t dot = path.find('.');
    if (dot == std::string_view::npos) return true;  // no dots at all - nothing to resolve
    if (!path.empty() && path[0] == '.') return false;  // leading "." or ".." segment
    // A dot only matters if it starts a real '.'/'..' segment - i.e. it
    // directly follows a '/' AND is itself followed by end-of-string,
    // another '.', or '/'. Anything else ("v1.2/api", "file.txt", ...) is
    // just an ordinary character inside a segment and can be left alone.
    size_t slashdot = path.find("/.");
    while (slashdot != std::string_view::npos) {
        const size_t after = slashdot + 2;
        if (after == path.size() || path[after] == '.' || path[after] == '/') return false;
        slashdot = path.find("/.", after);
    }
    return true;
}
}  // namespace

const std::string& urlparser::url::abspath() const noexcept {
    if (abspath_cache_.has_value()) return *abspath_cache_;

    // Resolves '.'/'..' path segments - a pure computation (no mutation of
    // any *other* internal state) - computed once and cached in
    // abspath_cache_ from here on. Like RFC 3986 section 5.2.4 (and the
    // WHATWG URL standard) a trailing '/' is kept: "/dir" and "/dir/" are two
    // different resources, so "/a/" stays "/a/", and a path that ends in a dot
    // segment names a directory too ("/a/b/.." -> "/a/", "/a/b/." -> "/a/b/").
    const std::string_view path = field(path_);

    if (path_is_already_normalized(path)) {
        abspath_cache_ = std::string(path);
        return *abspath_cache_;
    }

    std::string result;
    std::vector<size_t> segment_starts;

    if (!path.empty() && path[0] == '/') {
        result.append(1, '/');
        segment_starts.push_back(0);
    }

    size_t previous = 0;
    size_t index = path.find('/');
    auto emit_segment = [&](size_t start, size_t end) {
        if (end - start == 0) return;  // skip empty segments
        const std::string_view segment = path.substr(start, end - start);
        if (segment == ".") return;
        if (segment == "..") {
            if (segment_starts.size() > 1) {
                result.resize(segment_starts.back());
                segment_starts.pop_back();
            }
            return;
        }
        segment_starts.push_back(result.size());
        if (!result.empty() && result.back() != '/') result.append(1, '/');
        result.append(segment);
    };

    for (; index != std::string::npos; previous = index + 1, index = path.find('/', index + 1)) {
        emit_segment(previous, index);
    }
    emit_segment(previous, path.size());

    const bool names_a_directory = !path.empty() && (path.back() == '/' || path == "." || path == ".." ||
                                                     (path.size() >= 2 && path.compare(path.size() - 2, 2, "/.") == 0) ||
                                                     (path.size() >= 3 && path.compare(path.size() - 3, 3, "/..") == 0));
    if (names_a_directory && !result.empty() && result.back() != '/') result.append(1, '/');

    abspath_cache_ = std::move(result);
    return *abspath_cache_;
}

// WHATWG URL "special scheme" default ports - a URL like
// "https://host:443/..." and "https://host/..." are the same origin, so
// normalized() omits the port when it matches the scheme's default (an
// explicit non-default port, or any scheme not in this list - "ssh" isn't
// a WHATWG special scheme, for one - is always kept). The list is the
// WHATWG special schemes plus the SOCKS proxy schemes. Also public as
// url::default_port() / url::effective_port().
int urlparser::url::default_port(std::string_view scheme) noexcept {
    if (scheme == "http" || scheme == "ws") return 80;
    if (scheme == "https" || scheme == "wss") return 443;
    if (scheme == "ftp") return 21;
    if (scheme == "socks5" || scheme == "socks5h") return 1080;  // RFC 1928; what curl uses for a proxy URL without a port
    return 0;
}

std::string urlparser::url::normalized() const {
    std::string result;
    result.reserve(storage_.size() + 16);

    const std::string_view scheme = field(scheme_);
    const std::string_view userinfo = field(userinfo_);
    const std::string_view host = field(host_);
    const std::string_view params = field(params_);
    const std::string_view query = field(query_);
    const std::string_view fragment = field(fragment_);

    // scheme/host are already lowercased at parse time (see the
    // appendLower() calls in the constructor) - nothing to do for that
    // here. IDNA is the one host transform str() doesn't already apply.
    const std::string ascii_host = urlparser::idna::to_ascii(host);

    const bool has_authority = !host.empty() || !userinfo.empty() || port_ != 0;
    if (!scheme.empty()) {
        result.append(scheme);
        result.append(scheme_separator(scheme, has_authority));
    } else if (!host.empty()) {
        result.append("//");
    }

    if (!userinfo.empty()) {
        result.append(userinfo);
        result.append("@");
    }

    if (!ascii_host.empty()) {
        result.append(ascii_host);
    }

    if (port_ != 0 && port_ != default_port(scheme)) {
        result.append(":");
        result.append(std::to_string(port_));
    }

    // abspath(), not the raw path field - the one piece of this that's a
    // real dot-segment *resolution*, not just a straight re-serialization
    // of already-parsed fields. Known, documented differences from ada's
    // normalize_url() here: abspath()'s existing (separately-tested, so
    // left as-is) dot-segment algorithm also collapses empty segments -
    // "//a//b" -> "/a/b" - where ada's leaves them alone. A trailing '/'
    // is kept ("/a/" stays "/a/"), as in ada: "/a" and "/a/" are two
    // different resources.
    const std::string& path = abspath();
    if (path.empty()) {
        if (!result.empty()) result.append("/");
    } else {
        if (!host.empty() && path[0] != '/') result.append(1, '/');
        result.append(path);
    }

    if (has_params_) {
        result.append(";");
        result.append(params);
    }

    // Query and fragment are kept exactly as given - see the doc comment
    // on normalized() in urlparser.h for why (no canonical parameter
    // order to collapse a query string to).
    if (has_query_) {
        result.append("?");
        result.append(query);
    }

    if (!fragment.empty()) {
        result.append("#");
        result.append(fragment);
    }

    return result;
}

urlparser::query_params urlparser::url::params() const noexcept {
    return split(std::string(field(query_)), '&');
}

namespace {
// application/x-www-form-urlencoded component decode - what WHATWG's
// URLSearchParams applies to each key/value: a literal '+' is a space,
// %XX is its byte, anything malformed ("%zz", a trailing "%") is left as-is.
// Deliberately NOT percent_codec::decode(): that one is the generic
// RFC 3986 "unquote" and (like Python's urllib.parse.unquote) leaves '+'
// alone - correct for a path or a userinfo, wrong for a query string.
//
// Decodes straight into `out` (no temporary string), and most components
// contain neither '%' nor '+', so the common case is one scan + one copy
// instead of a push_back per byte.
inline int form_hex_value(unsigned char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    c |= 0x20;  // fold to lowercase
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

void form_decode_into(std::string_view in, std::string& out) {
    const size_t n = in.size();
    size_t i = 0;
    while (i < n && in[i] != '%' && in[i] != '+') ++i;
    if (i == n) {
        out.assign(in.data(), n);
        return;
    }
    out.reserve(n);
    out.assign(in.data(), i);  // the clean prefix, in one copy
    for (; i < n; ++i) {
        const unsigned char c = static_cast<unsigned char>(in[i]);
        if (c == '+') {
            out.push_back(' ');
        } else if (c == '%' && i + 2 < n && form_hex_value(in[i + 1]) >= 0 &&
                   form_hex_value(in[i + 2]) >= 0) {
            out.push_back(static_cast<char>((form_hex_value(in[i + 1]) << 4) |
                                            form_hex_value(in[i + 2])));
            i += 2;
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
}

// application/x-www-form-urlencoded component encode - the inverse of
// form_decode_into() above, and WHATWG's own query-serialization rule
// (verified against ada_url.replace_search_params()): a space becomes
// '+' (not "%20"), and the safe/unescaped set is ASCII alphanumeric plus
// `* - . _` only. Narrower than percent_codec::unreserved_set() (which
// also leaves '~' unescaped) - deliberately not reused here, since '~'
// unescaped is correct for a path but not for a query string.
constexpr bool is_form_safe(unsigned char c) noexcept {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
           c == '*' || c == '-' || c == '.' || c == '_';
}
constexpr char kHexDigits[] = "0123456789ABCDEF";

void form_encode_into(std::string_view in, std::string& out) {
    size_t i = 0;
    while (i < in.size() && is_form_safe(static_cast<unsigned char>(in[i]))) ++i;
    out.append(in.data(), i);  // the clean prefix, in one copy
    for (; i < in.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(in[i]);
        if (is_form_safe(c)) {
            out.push_back(static_cast<char>(c));
        } else if (c == ' ') {
            out.push_back('+');
        } else {
            out.push_back('%');
            out.push_back(kHexDigits[c >> 4]);
            out.push_back(kHexDigits[c & 0x0F]);
        }
    }
}
}  // namespace

urlparser::url::search_params urlparser::url::get_search_params() const {
    // Walks the query as a string_view directly rather than going through
    // params() (which copies the whole query into a std::string and
    // allocates a vector<string> of raw pairs, only to be re-split here).
    // Empty segments ("a=1&&b=2") are skipped, exactly as params() does.
    //
    // No result.reserve(): measured (see the commit that added this) - for
    // the typical handful of pairs, computing the initial bucket count
    // costs more than letting the map grow.
    search_params result;
    const std::string_view query = field(query_);

    size_t pos = 0;
    while (pos < query.size()) {
        size_t end = query.find('&', pos);
        if (end == std::string_view::npos) end = query.size();
        const std::string_view pair = query.substr(pos, end - pos);
        pos = end + 1;
        if (pair.empty()) continue;

        const size_t eq = pair.find('=');
        const std::string_view key_raw = (eq == std::string_view::npos) ? pair : pair.substr(0, eq);
        const std::string_view value_raw = (eq == std::string_view::npos) ? std::string_view()
                                                                            : pair.substr(eq + 1);
        std::string key;
        form_decode_into(key_raw, key);
        auto& values = result[std::move(key)];
        values.emplace_back();
        form_decode_into(value_raw, values.back());
    }
    return result;
}

std::string urlparser::build_search_params(
    const std::vector<std::pair<std::string, std::string>>& pairs) {
    std::string out;
    if (pairs.empty()) return out;

    // Reserve generously rather than exactly: every byte can expand to at
    // most 3 ("%XX"), computing the exact size ahead of time would mean
    // scanning everything twice for no real benefit at typical (short)
    // query-parameter sizes.
    size_t estimate = 0;
    for (const auto& [k, v] : pairs) estimate += k.size() + v.size() + 2;
    out.reserve(estimate);

    bool first = true;
    for (const auto& [key, value] : pairs) {
        if (!first) out.push_back('&');
        first = false;
        form_encode_into(key, out);
        out.push_back('=');
        form_encode_into(value, out);
    }
    return out;
}

std::string urlparser::build_search_params(const urlparser::url::search_params& params) {
    std::vector<std::pair<std::string, std::string>> pairs;
    size_t total = 0;
    for (const auto& [key, values] : params) total += values.size();
    pairs.reserve(total);
    for (const auto& [key, values] : params)
        for (const auto& value : values) pairs.emplace_back(key, value);
    return build_search_params(pairs);
}

namespace {
// Shared by both extract_host() overloads: locates the [pos, end_pos) span
// of the host within a URL, using the exact same scan_authority() logic
// url::url() itself uses - so port ("host:80"), a trailing fragment with no
// path ("host#frag"), and userinfo containing a colon ("user:pass@host")
// are all handled identically here and in the full parser.
std::pair<size_t, size_t> find_host_bounds(std::string_view url) noexcept {
    size_t pos = url.find("://");
    pos = (pos != std::string::npos) ? pos + 3 : 0;
    const auto authority = scan_authority(url, pos);
    return {authority.host_start, authority.host_end};
}
}  // namespace

std::string urlparser::url::extract_host(std::string_view url) noexcept {
    const auto [pos, end_pos] = find_host_bounds(url);
    return std::string(url.substr(pos, end_pos - pos));
}

// A raw C-string literal has no allocation to hand over in the first place
// (it's static storage, not a heap buffer), so route it to the non-owning
// string_view overload above instead of letting it implicitly convert to a
// std::string and land in the string&& overload below. Without this,
// extract_host("literal") is ambiguous: a `const char*` converts equally
// well to std::string_view or to std::string, and those are two different,
// incomparable user-defined conversions from the compiler's point of view.
std::string urlparser::url::extract_host(const char* url) noexcept {
    return extract_host(std::string_view(url));
}

std::string urlparser::url::extract_host(std::string&& url) noexcept {
    // The caller owns url and is giving it up (rvalue), so its buffer is
    // already-allocated capacity we're free to reuse. Trimming both ends
    // with erase() keeps that same allocation - no new heap allocation for
    // the returned host string, unlike the string_view overload above which
    // must always allocate a fresh (smaller) string since it only has a
    // non-owning view to copy out of.
    const auto [pos, end_pos] = find_host_bounds(url);
    url.erase(end_pos);
    url.erase(0, pos);
    return std::move(url);
}

bool urlparser::url::operator==(const urlparser::url& other) const noexcept {
    return field(scheme_) == other.field(other.scheme_) &&
           field(userinfo_) == other.field(other.userinfo_) &&
           field(host_) == other.field(other.host_) && port_ == other.port_ &&
           field(path_) == other.field(other.path_) &&
           field(params_) == other.field(other.params_) &&
           field(query_) == other.field(other.query_) &&
           field(fragment_) == other.field(other.fragment_);
}

/// Builds (once, cached) the host for this URL: whichever of
/// hostname/ipv4/ipv6 it actually is. ignore_www is always passed as false
/// here since host_ has already had "www." stripped, at construction time,
/// if requested.
const urlparser::host& urlparser::url::ensure_host() const noexcept {
    if (!host_cache_) {
        host_cache_ = urlparser::host(field(host_), false);
    }
    return *host_cache_;
}

const urlparser::host& urlparser::url::host() const noexcept { return ensure_host(); }

std::ostream& operator<<(std::ostream& os, const urlparser::query_params& v) {
    os << "[";
    for (size_t i = 0; i < v.size(); ++i) {
        if (i != 0) os << ", ";
        os << v[i];
    }
    os << "]";
    return os;
}

std::ostream& operator<<(std::ostream& os, const urlparser::url& dt) {
    os << dt.str();
    return os;
}

// ---------------------------------------------------------------------------
// host: Public-Suffix-List matching (suffix/domain/subdomain split).
// ---------------------------------------------------------------------------

// Defined here (not in urlparser.h) so the public header never needs to
// include the vendored src/ankerl/unordered_dense.h - see
// urlparser.h's forward declaration and src/ankerl/README.md.
class urlparser::detail::suffix_table {
   public:
    ankerl::unordered_dense::map<std::string, size_t> data;
    // The longest single loaded rule, in characters (reversed form, so
    // this is directly comparable to a candidate tld's size() - see
    // add_rule()). suffix_of() checks a candidate's length against this
    // - an O(1) comparison - before ever hashing it: no key in `data`
    // is longer than this, so a longer candidate is a guaranteed miss,
    // and skipping the hash lookup for it costs nothing beyond a single
    // integer compare already on hand.
    size_t max_length = 0;
    // The most labels any single loaded rule has (after wildcard/
    // exception level_adjust - see add_rule()). Used together with
    // max_length above (see suffix_of()) to bound the initial
    // truncation scan by *whichever* limit is reached first - some
    // hostnames hit the depth limit long before the length limit (many
    // short subdomain labels), others hit the length limit long before
    // the depth limit (few long labels) - so checking both in the same
    // scan, stopping at the first one hit, bounds the scan tightly for
    // either shape instead of only one of them.
    size_t max_depth = 0;
};

urlparser::psl::psl() noexcept : levels_(std::make_unique<detail::suffix_table>()) {}
urlparser::psl::psl(psl&&) noexcept = default;
urlparser::psl& urlparser::psl::operator=(psl&&) noexcept = default;
urlparser::psl::~psl() = default;

bool urlparser::psl::is_loaded() const noexcept { return !levels_->data.empty(); }

urlparser::psl::psl(std::istream& stream) : levels_(std::make_unique<detail::suffix_table>()) {
    levels_->data.reserve(10'000);
    std::string line;
    size_t line_no = 0;
    while (std::getline(stream, line)) {
        if (version_.empty() && ++line_no <= 16) {
            constexpr std::string_view tag = "// VERSION:";
            if (line.compare(0, tag.size(), tag) == 0) {
                size_t start = line.find_first_not_of(' ', tag.size());
                if (start != std::string::npos) version_ = line.substr(start);
            }
        }

        // Only take up to the first whitespace.
        auto it = std::find_if(line.begin(), line.end(), [](char c) {
            return std::isspace(static_cast<unsigned char>(c));
        });
        line.resize(it - line.begin());

        if (line.empty()) continue;                  // blank line
        if (line.compare(0, 2, "//") == 0) continue;  // comment

        if (line[0] == '*') {
            if (line.size() <= 2 || line[1] != '.') {
                throw std::invalid_argument("Wildcard rule must be of form *.<host>");
            }
            add_rule(line, 1, 2);
        } else if (line[0] == '!') {
            if (line.size() <= 1) {
                throw std::invalid_argument("Exception rule has no hostname.");
            }
            add_rule(line, -1, 1);
        } else {
            add_rule(line, 0, 0);
        }
    }
}

/// The one, lazily-and-safely-initialized PSL instance, embedded at compile
/// time (see public_suffix_list_dat.h). A function-local static gives us
/// thread-safe, deferred-until-first-use initialization for free (unlike a
/// namespace-scope static, which would be subject to the usual static-
/// initialization-order-fiasco risk across translation units).
urlparser::psl& urlparser::psl::instance() noexcept {
    static psl the_instance = [] {
        std::stringstream stream{std::string(templates::public_suffix_list_dat)};
        return psl(stream);
    }();
    return the_instance;
}

std::string_view urlparser::psl::source_url() const noexcept { return URLPARSER_PUBLIC_SUFFIX_LIST_URL; }

void urlparser::psl::load_from_path(const std::string& filepath) {
    std::ifstream stream(filepath);
    if (!stream.good()) {
        throw std::invalid_argument("Path '" + filepath + "' is inaccessible.");
    }
    *this = psl(stream);
}

void urlparser::psl::load_from_string(const std::string& filestr) {
    std::stringstream stream(filestr);
    *this = psl(stream);
}

bool urlparser::psl::is_suffix(std::string_view text) const noexcept {
    if (text.empty()) return false;
    std::string reversed(text.rbegin(), text.rend());
    std::transform(reversed.begin(), reversed.end(), reversed.begin(), ascii_tolower);
    return levels_->data.find(reversed) != levels_->data.end();
}

/**
 * Get just the public suffix of a hostname. Works for either punycoded or
 * unpunycoded hostnames (but not mixed).
 *
 * Single pass: PSL rules are indexed by reversed text (see add_rule), so
 * matching walks a reversed+lowercased copy of hostname_text from its
 * most-specific label down toward the registrable-suffix boundary,
 * shrinking that same buffer in place (resize() to smaller never
 * reallocates) rather than re-scanning hostname_text a second time to
 * re-derive and re-copy the same substring, the way this used to be
 * split across suffix_length() + last_segments().
 *
 * Each candidate's length is checked against suffix_table::max_length
 * (the longest single loaded rule, in characters - see add_rule()) before
 * hashing it: no key in `data` is longer than that, so a longer candidate
 * is a guaranteed miss, and an O(1) length compare is cheaper than
 * computing a hash that was never going to find anything. This matters
 * most for a hostname with many labels ("a.b.c.d.example.com") or just a
 * long first label - either way the first candidate or two tried can
 * easily be longer than any real rule, and this skips hashing those
 * without needing to know anything about labels or depth, just length.
 *
 * An earlier version *also* truncated tld up front by label count
 * (max_depth) as a separate step before this loop, specifically to
 * handle the many-labels case. It was gated behind its own length check
 * to stay cheap for short hostnames, but that check only bounded the
 * *total* length, not how many actual labels were packed into it - so a
 * hostname with few labels that each happened to be long (AWS/CDN-style
 * endpoints with long hashed subdomain labels are a real example) still
 * passed the length gate, then paid for a full scan that found nothing
 * to truncate. Measured as a real regression on exactly that shape of
 * hostname. The max_length check above, alone, covers the same
 * many-labels case just as well - each too-long candidate still skips
 * its hash lookup - without that separate scan's risk on this other,
 * equally real shape of hostname.
 */
std::string urlparser::psl::suffix_of(const std::string& hostname_text) const {
    std::string tld(hostname_text.rbegin(), hostname_text.rend());
    std::transform(tld.begin(), tld.end(), tld.begin(), ascii_tolower);

    // Bound the very first candidate up front by *whichever* of
    // max_depth (label count) or max_length (character count) is hit
    // first while scanning left to right - see suffix_table for why
    // both, not just one: a hostname with many short subdomain labels
    // hits the depth limit long before the length limit, while one with
    // few long labels hits the length limit long before the depth limit
    // (an earlier version bounded by length alone still had to scan all
    // the way to that length limit for the second shape, even though
    // depth alone would have stopped much sooner - checking both in one
    // pass, stopping at the first hit, is never worse than either limit
    // alone and is often tighter than both).
    //
    // The scan itself never looks past max_length characters regardless
    // of which limit ends up triggering, or how long the actual
    // hostname is - unlike counting dots with no length bound at all
    // (an even earlier version), which scanned the *whole* hostname for
    // a hostname with few, long labels and found nothing to truncate: a
    // real measured regression on exactly that shape of hostname.
    //
    // Landing exactly on the length limit can land mid-label (partway
    // through a label that continues past that cut) rather than exactly
    // on a label boundary; last_dot (the rightmost '.' found during the
    // scan) is what "no rule this long" and "stopped mid-label" both
    // fall back to, so neither case hands the loop below a partial,
    // meaningless fragment of a label.
    if (levels_->max_length > 0 && tld.size() > levels_->max_length) {
        const size_t scan_limit = std::min(tld.size(), levels_->max_length);
        size_t dot_count = 0;
        size_t last_dot = std::string::npos;
        size_t cut = std::string::npos;

        for (size_t i = 0; i < scan_limit; ++i) {
            if (tld[i] == '.') {
                last_dot = i;
                if (levels_->max_depth > 0 && ++dot_count == levels_->max_depth) {
                    cut = i;
                    break;
                }
            }
        }

        if (cut == std::string::npos) {
            cut = (tld[levels_->max_length] == '.') ? levels_->max_length : last_dot;
        }

        tld.resize((cut == std::string::npos || cut == 0) ? 0 : cut);
    }

    while (!tld.empty()) {
        if (tld.size() <= levels_->max_length) {
            if (auto it = levels_->data.find(tld); it != levels_->data.end()) {
                // tld already *is* the matched suffix, reversed and
                // lowercased - reverse it back in place and we're done.
                std::reverse(tld.begin(), tld.end());
                return tld;
            }
        }
        size_t position = tld.rfind('.');
        tld.resize((position == std::string::npos || position == 0) ? 0 : position);
    }

    // No rule matched at all, not even the bare top-level label (e.g. an
    // unrecognized/malformed TLD) - same fallback the old
    // suffix_length()==1 + last_segments(hostname_text, 1) combination
    // produced: just the last label of the original hostname.
    const size_t last_dot = hostname_text.rfind('.');
    std::string result = (last_dot == std::string::npos) ? hostname_text
                                                           : hostname_text.substr(last_dot + 1);
    std::transform(result.begin(), result.end(), result.begin(), ascii_tolower);
    return result;
}

size_t urlparser::psl::segment_count(const std::string& text) const {
    size_t count = 1;
    size_t position = text.find('.');
    while (position != std::string::npos) {
        count += 1;
        position = text.find('.', position + 1);
    }
    return count;
}

void urlparser::psl::add_rule(std::string& rule, int level_adjust, size_t trim) {
    std::string copy(rule.rbegin(), rule.rend() - trim);
    size_t length = segment_count(copy) + level_adjust;
    if (copy.size() > levels_->max_length) levels_->max_length = copy.size();
    if (length > levels_->max_depth) levels_->max_depth = length;
    levels_->data[std::move(copy)] = length;
}

std::string_view urlparser::hostname::remove_www(const std::string_view& host) noexcept {
    if (host.compare(0, 4, "www.") != 0) {
        return host;
    }
    return host.substr(4);
}

urlparser::hostname::hostname(std::string host, const bool ignore_www)
    : host_(std::move(host)), ignore_www_(ignore_www) {}

urlparser::hostname urlparser::hostname::from_url(std::string_view url, const bool ignore_www) {
    return urlparser::hostname(urlparser::url::extract_host(url), ignore_www);
}

urlparser::hostname urlparser::hostname::from_url(const char* url, const bool ignore_www) {
    return from_url(std::string_view(url), ignore_www);
}

urlparser::hostname urlparser::hostname::from_url(const std::string& url, const bool ignore_www) {
    return urlparser::hostname(urlparser::url::extract_host(url), ignore_www);
}

urlparser::hostname urlparser::hostname::from_url(std::string&& url, const bool ignore_www) {
    return urlparser::hostname(urlparser::url::extract_host(std::move(url)), ignore_www);
}

void urlparser::hostname::ensure_parsed() const noexcept {
    if (parsed_) return;
    parsed_ = true;

    fulldomain_ = host_;
    suffix_ = urlparser::psl::instance().suffix_of(host_);
    // suffix_ is, by construction, always the tail of fulldomain_ (suffix_of()
    // matches against a reversed copy of host_, so whatever it returns is
    // exactly the trailing suffix.size() characters). So the position of the
    // '.' right before it is a direct arithmetic offset - no need to
    // allocate "." + suffix_ and rfind() it back out of fulldomain_.
    size_t suffix_pos = (suffix_.size() < fulldomain_.size())
                             ? fulldomain_.size() - suffix_.size() - 1
                             : std::string::npos;
    size_t subdomain_pos = 0;
    if (suffix_pos == std::string::npos || suffix_pos < 1) return;

    domain_ = host_.substr(0, suffix_pos);
    size_t domain_pos = domain_.find_last_of('.');
    if (domain_pos != std::string::npos) {
        if (ignore_www_) {
            size_t www_pos = domain_.find("www.");
            if (www_pos != 0) {
                if (www_pos != std::string::npos) return;
            } else {
                subdomain_pos = 4;  // length of "www."
                fulldomain_ = fulldomain_.substr(4);
            }
        }
        if (subdomain_pos < domain_pos) {
            subdomain_ = domain_.substr(subdomain_pos, domain_pos - subdomain_pos);
        }
        domain_ = domain_.substr(domain_pos + 1);
    }
}

const std::string& urlparser::hostname::suffix() const noexcept {
    ensure_parsed();
    return suffix_;
}

const std::string& urlparser::hostname::subdomain() const noexcept {
    ensure_parsed();
    return subdomain_;
}

const std::string& urlparser::hostname::domain() const noexcept {
    ensure_parsed();
    return domain_;
}

// Fast path: with ignore_www == false, full_domain is always exactly the
// original host string (the PSL-dependent split above never touches
// fulldomain_ in that case), so this skips the PSL lookup entirely for what
// is, by far, the most common call pattern.
const std::string& urlparser::hostname::full_domain() const noexcept {
    if (!ignore_www_) return host_;
    ensure_parsed();
    return fulldomain_;
}

const std::string& urlparser::hostname::str() const noexcept { return full_domain(); }

std::string urlparser::hostname::normalized_ascii() const {
    return urlparser::idna::to_ascii(str());
}

std::string urlparser::hostname::domain_name() const noexcept {
    ensure_parsed();
    return domain_ + "." + suffix_;
}

bool urlparser::hostname::operator==(const urlparser::hostname& other) const noexcept {
    return full_domain() == other.full_domain();
}

bool urlparser::hostname::operator==(const std::string& other) const noexcept {
    return full_domain() == other;
}

std::ostream& operator<<(std::ostream& os, const urlparser::hostname& dt) {
    os << dt.str();
    return os;
}

// --- ipv4 / ipv6 ------------------------------------------------------------

namespace {
// URLs write IPv6 host literals wrapped in brackets ("[::1]"); the parser
// below wants the bare address ("::1"). IPv4 addresses are never
// bracketed, so this is a no-op for them.
std::string_view strip_ip_brackets(std::string_view s) noexcept {
    if (s.size() >= 2 && s.front() == '[' && s.back() == ']') {
        return s.substr(1, s.size() - 2);
    }
    return s;
}

// Parses one dotted-quad octet ("0".."255", no sign, no leading zeros
// beyond a single "0") from [begin, end). Returns end-of-octet iterator
// on success, or `begin` (i.e. no progress) on failure - the empty range
// signals "not a valid octet" without needing a separate bool out-param.
std::string_view::const_iterator parse_ipv4_octet(std::string_view::const_iterator begin,
                                                    std::string_view::const_iterator end,
                                                    uint8_t& out) noexcept {
    if (begin == end || !std::isdigit(static_cast<unsigned char>(*begin))) return begin;
    if (*begin == '0') {
        out = 0;
        return begin + 1;  // "0" is valid; "00", "01" (leading zeros) are not
    }
    unsigned value = 0;
    auto it = begin;
    for (; it != end && std::isdigit(static_cast<unsigned char>(*it)) && it - begin < 3; ++it) {
        value = value * 10 + static_cast<unsigned>(*it - '0');
    }
    if (value > 255) return begin;
    out = static_cast<uint8_t>(value);
    return it;
}

// Strict dotted-quad IPv4 parser: exactly 4 octets, each 0-255, separated
// by literal '.', nothing else in the string (no leading/trailing junk,
// no whitespace, no alternate bases like the octal/hex forms some libc
// inet_aton()s historically accepted).
bool parse_ipv4(std::string_view text, std::array<uint8_t, 4>& out) noexcept {
    auto it = text.begin();
    const auto end = text.end();
    for (int i = 0; i < 4; ++i) {
        if (i > 0) {
            if (it == end || *it != '.') return false;
            ++it;
        }
        auto next = parse_ipv4_octet(it, end, out[i]);
        if (next == it) return false;
        it = next;
    }
    return it == end;
}

std::string format_ipv4(const std::array<uint8_t, 4>& bytes) {
    std::string out;
    out.reserve(15);
    for (int i = 0; i < 4; ++i) {
        if (i > 0) out += '.';
        out += std::to_string(bytes[i]);
    }
    return out;
}

// Parses one IPv6 hextet (1-4 hex digits) from [begin, end) into a 16-bit
// value. Same no-progress-on-failure convention as parse_ipv4_octet.
std::string_view::const_iterator parse_ipv6_hextet(std::string_view::const_iterator begin,
                                                     std::string_view::const_iterator end,
                                                     uint16_t& out) noexcept {
    unsigned value = 0;
    auto it = begin;
    for (; it != end && std::isxdigit(static_cast<unsigned char>(*it)) && it - begin < 4; ++it) {
        char c = *it;
        unsigned digit = std::isdigit(static_cast<unsigned char>(c))
                              ? static_cast<unsigned>(c - '0')
                              : static_cast<unsigned>(std::tolower(static_cast<unsigned char>(c)) - 'a' + 10);
        value = (value << 4) | digit;
    }
    if (it == begin) return begin;
    out = static_cast<uint16_t>(value);
    return it;
}

// Full IPv6 text-form parser: 8 colon-separated hextets, with an optional
// single "::" run standing in for one or more all-zero hextets, and an
// optional trailing embedded IPv4 ("::ffff:192.0.2.1"). Splits on the
// (at most one) "::" first, then parses each side independently and
// zero-fills the gap - the standard approach for this grammar.
bool parse_ipv6(std::string_view text, std::array<uint8_t, 16>& out) noexcept {
    if (text.size() < 2) return false;

    size_t compress_pos = text.find("::");
    if (compress_pos != std::string_view::npos && text.find("::", compress_pos + 1) != std::string_view::npos) {
        return false;  // "::" may appear at most once
    }

    std::string_view left = compress_pos == std::string_view::npos ? text : text.substr(0, compress_pos);
    std::string_view right =
        compress_pos == std::string_view::npos ? std::string_view{} : text.substr(compress_pos + 2);

    // Parses a run of ':'-separated hextets into `groups` (max 8), with
    // support for one trailing embedded IPv4 literal (counts as 2
    // hextets). Returns false on any malformed content.
    auto parse_side = [](std::string_view side, std::array<uint16_t, 8>& groups, int& count) noexcept -> bool {
        count = 0;
        if (side.empty()) return true;
        auto it = side.begin();
        const auto end = side.end();
        while (true) {
            // Embedded IPv4 tail: only valid as the last group, detected
            // by a '.' appearing before the next ':'.
            auto colon_or_end = std::find(it, end, ':');
            if (std::find(it, colon_or_end, '.') != colon_or_end) {
                std::array<uint8_t, 4> v4{};
                if (!parse_ipv4(std::string_view(&*it, static_cast<size_t>(end - it)), v4)) return false;
                if (count > 6) return false;
                groups[count++] = static_cast<uint16_t>((v4[0] << 8) | v4[1]);
                groups[count++] = static_cast<uint16_t>((v4[2] << 8) | v4[3]);
                it = end;
                break;
            }
            uint16_t hextet = 0;
            auto next = parse_ipv6_hextet(it, colon_or_end, hextet);
            if (next != colon_or_end || count >= 8) return false;
            groups[count++] = hextet;
            it = colon_or_end;
            if (it == end) break;
            ++it;                 // skip ':'
            if (it == end) return false;  // trailing lone ':'
        }
        return true;
    };

    std::array<uint16_t, 8> left_groups{}, right_groups{};
    int left_count = 0, right_count = 0;
    if (!parse_side(left, left_groups, left_count)) return false;
    if (!parse_side(right, right_groups, right_count)) return false;

    int total = left_count + right_count;
    if (compress_pos == std::string_view::npos) {
        if (total != 8) return false;
    } else {
        if (total >= 8) return false;  // "::" must stand in for >=1 hextet
    }

    std::array<uint16_t, 8> groups{};
    for (int i = 0; i < left_count; ++i) groups[i] = left_groups[i];
    for (int i = 0; i < right_count; ++i) groups[8 - right_count + i] = right_groups[i];

    for (int i = 0; i < 8; ++i) {
        out[2 * i] = static_cast<uint8_t>(groups[i] >> 8);
        out[2 * i + 1] = static_cast<uint8_t>(groups[i] & 0xFF);
    }
    return true;
}

// Formats per RFC 5952: lowercase hex, the longest run of >=2 zero
// hextets (leftmost wins on ties) compressed to "::", no leading zeros
// within a hextet.
std::string format_ipv6(const std::array<uint8_t, 16>& bytes) {
    std::array<uint16_t, 8> groups{};
    for (int i = 0; i < 8; ++i) {
        groups[i] = static_cast<uint16_t>((bytes[2 * i] << 8) | bytes[2 * i + 1]);
    }

    int best_start = -1, best_len = 0;
    for (int i = 0; i < 8;) {
        if (groups[i] != 0) {
            ++i;
            continue;
        }
        int j = i;
        while (j < 8 && groups[j] == 0) ++j;
        if (j - i > best_len) {
            best_len = j - i;
            best_start = i;
        }
        i = j;
    }
    if (best_len < 2) best_start = -1;  // RFC 5952: don't compress a single zero group

    std::string out;
    out.reserve(39);
    char buf[5];
    for (int i = 0; i < 8;) {
        if (i == best_start) {
            out += "::";
            i += best_len;
            continue;
        }
        if (!out.empty() && out.back() != ':') out += ':';
        int n = std::snprintf(buf, sizeof(buf), "%x", groups[i]);
        out.append(buf, static_cast<size_t>(n));
        ++i;
    }
    if (out.empty()) out = "::";
    return out;
}

uint64_t be_bytes_to_u64(const uint8_t* p) noexcept {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v = (v << 8) | p[i];
    return v;
}

void u64_to_be_bytes(uint64_t v, uint8_t* p) noexcept {
    for (int i = 7; i >= 0; --i) {
        p[i] = static_cast<uint8_t>(v & 0xFF);
        v >>= 8;
    }
}
}  // namespace

// --- ipv4 --------------------------------------------------------------

bool urlparser::ipv4::is_valid(std::string_view text) noexcept {
    std::array<uint8_t, 4> bytes{};
    return parse_ipv4(text, bytes);
}

urlparser::ipv4::ipv4(std::string_view text) {
    std::array<uint8_t, 4> bytes{};
    if (parse_ipv4(text, bytes)) {
        value_ = (static_cast<uint32_t>(bytes[0]) << 24) | (static_cast<uint32_t>(bytes[1]) << 16) |
                 (static_cast<uint32_t>(bytes[2]) << 8) | static_cast<uint32_t>(bytes[3]);
        return;
    }
    throw std::invalid_argument("ipv4: not a valid IPv4 address: " + std::string(text));
}

urlparser::ipv4 urlparser::ipv4::from_uint32(uint32_t address) noexcept { return ipv4(address); }

urlparser::ipv4 urlparser::ipv4::from_url(std::string_view url_text) {
    return ipv4(std::string_view(urlparser::url::extract_host(url_text)));
}

std::array<uint8_t, 4> urlparser::ipv4::bytes() const noexcept {
    return {static_cast<uint8_t>(value_ >> 24), static_cast<uint8_t>(value_ >> 16),
            static_cast<uint8_t>(value_ >> 8), static_cast<uint8_t>(value_)};
}

std::string urlparser::ipv4::str() const { return format_ipv4(bytes()); }

std::ostream& operator<<(std::ostream& os, const urlparser::ipv4& dt) {
    os << dt.str();
    return os;
}

// --- ipv6 --------------------------------------------------------------

bool urlparser::ipv6::is_valid(std::string_view text) noexcept {
    std::array<uint8_t, 16> bytes{};
    return parse_ipv6(strip_ip_brackets(text), bytes);
}

urlparser::ipv6::ipv6(std::string_view text) {
    std::array<uint8_t, 16> bytes{};
    if (parse_ipv6(strip_ip_brackets(text), bytes)) {
        hi_ = be_bytes_to_u64(bytes.data());
        lo_ = be_bytes_to_u64(bytes.data() + 8);
        return;
    }
    throw std::invalid_argument("ipv6: not a valid IPv6 address: " + std::string(text));
}

urlparser::ipv6 urlparser::ipv6::from_uint64_pair(uint64_t high, uint64_t low) noexcept {
    return ipv6(high, low);
}

urlparser::ipv6 urlparser::ipv6::from_url(std::string_view url_text) {
    return ipv6(std::string_view(urlparser::url::extract_host(url_text)));
}

std::array<uint8_t, 16> urlparser::ipv6::bytes() const noexcept {
    std::array<uint8_t, 16> out{};
    u64_to_be_bytes(hi_, out.data());
    u64_to_be_bytes(lo_, out.data() + 8);
    return out;
}

std::string urlparser::ipv6::str() const { return format_ipv6(bytes()); }

void urlparser::ipv6::add_bits(uint64_t low64_bits) noexcept {
    const uint64_t old_lo = lo_;
    lo_ += low64_bits;
    const bool carried = lo_ < old_lo;
    const bool negative = (low64_bits >> 63) & 1;
    hi_ += static_cast<uint64_t>(carried) + (negative ? ~uint64_t{0} : 0);
}

std::ostream& operator<<(std::ostream& os, const urlparser::ipv6& dt) {
    os << dt.str();
    return os;
}

std::string_view urlparser::bare_host(std::string_view host_text) noexcept { return strip_ip_brackets(host_text); }

std::string urlparser::append_query(std::string_view url, std::string_view query) {
    if (query.empty()) return std::string(url);
    const size_t hash = url.find('#');
    const std::string_view head = url.substr(0, hash); // everything before the fragment (all of it when there is none)
    const std::string_view fragment = hash == std::string_view::npos ? std::string_view() : url.substr(hash);
    std::string out;
    out.reserve(url.size() + query.size() + 1);
    out.append(head);
    const size_t mark = head.find('?');
    if (mark == std::string_view::npos) out.push_back('?');
    else if (mark + 1 != head.size() && head.back() != '&') out.push_back('&'); // "u?" and "u?a=1&" take the query as it is
    out.append(query);
    out.append(fragment);
    return out;
}

// --- host classification (hostname / ipv4 / ipv6) -----------------------

urlparser::host::host(std::string_view host_text, bool ignore_www) noexcept {
    if (ipv4::is_valid(host_text)) {
        value_ = ipv4(host_text);
    } else if (ipv6::is_valid(host_text)) {
        value_ = ipv6(host_text);
    } else {
        value_ = hostname(std::string(host_text), ignore_www);
    }
}

urlparser::host::host(const char* host_text, bool ignore_www) noexcept
    : host(std::string_view(host_text), ignore_www) {}

urlparser::host::host(std::string&& host_text, bool ignore_www) noexcept {
    // is_valid() only reads host_text - checking IP-ness first, before
    // deciding whether to consume it, is what lets the hostname branch
    // below still steal the buffer via std::move().
    if (ipv4::is_valid(host_text)) {
        value_ = ipv4(host_text);
    } else if (ipv6::is_valid(host_text)) {
        value_ = ipv6(host_text);
    } else {
        value_ = hostname(std::move(host_text), ignore_www);
    }
}

urlparser::host urlparser::host::from_url(std::string_view url_text, bool ignore_www) noexcept {
    return host(urlparser::url::extract_host(url_text), ignore_www);
}

urlparser::host urlparser::host::from_url(const char* url_text, bool ignore_www) noexcept {
    return from_url(std::string_view(url_text), ignore_www);
}

urlparser::host urlparser::host::from_url(std::string&& url_text, bool ignore_www) noexcept {
    // extract_host(string&&) reuses url_text's own buffer (erase() in
    // place) instead of allocating a new host-sized string; the
    // host(string&&) constructor then reuses *that* buffer again for the
    // hostname case - so a URL string the caller already owns and doesn't
    // need afterward goes from "URL" to classified "hostname" with zero
    // new allocations beyond the host object itself (none - it just takes
    // ownership of the buffer it's handed).
    return host(urlparser::url::extract_host(std::move(url_text)), ignore_www);
}

std::string urlparser::host::str() const {
    return std::visit([](const auto& v) -> std::string { return v.str(); }, value_);
}

std::ostream& operator<<(std::ostream& os, const urlparser::host& dt) {
    os << dt.str();
    return os;
}

// ============================================================================
// IDNA (Internationalized Domain Names): Unicode <-> ASCII/Punycode.
//
// Standalone Punycode (RFC 3492) + minimal IDNA label-splitting - no
// external dependency. This intentionally does not implement the full
// UTS-46 pipeline (case-folding beyond basic-Latin, NFC normalization,
// disallowed-codepoint tables, look-alike character mapping such as
// U+2011 NON-BREAKING HYPHEN -> '-'): those matter for hostile/malformed
// input, but for well-formed, already-composed UTF-8 hostnames (the
// overwhelming common case) plain per-label Punycode encoding of the
// decoded, lowercased codepoints reproduces the reference/ada-url output.
// ============================================================================

namespace urlparser {
namespace idna {

namespace {

// --- RFC 3492 constants (Bootstring/Punycode parameters for IDNA) ---
constexpr uint32_t kBase = 36;
constexpr uint32_t kTMin = 1;
constexpr uint32_t kTMax = 26;
constexpr uint32_t kSkew = 38;
constexpr uint32_t kDamp = 700;
constexpr uint32_t kInitialBias = 72;
constexpr uint32_t kInitialN = 128;

uint32_t adapt_bias(uint32_t delta, uint32_t num_points, bool first_time) {
    delta = first_time ? delta / kDamp : delta / 2;
    delta += delta / num_points;
    uint32_t k = 0;
    while (delta > ((kBase - kTMin) * kTMax) / 2) {
        delta /= (kBase - kTMin);
        k += kBase;
    }
    return k + (((kBase - kTMin + 1) * delta) / (delta + kSkew));
}

char encode_digit(uint32_t d) {
    // 0-25 -> 'a'-'z', 26-35 -> '0'-'9'
    return static_cast<char>(d < 26 ? d + 'a' : d - 26 + '0');
}

// Decode a UTF-8 byte string into Unicode codepoints. Malformed sequences
// are passed through byte-by-byte (never throws).
std::vector<uint32_t> utf8_decode(std::string_view s) {
    std::vector<uint32_t> out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        uint32_t cp;
        size_t len;
        if (c < 0x80) { cp = c; len = 1; }
        else if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; len = 2; }
        else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; len = 3; }
        else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; len = 4; }
        else { out.push_back(c); ++i; continue; }

        if (i + len > s.size()) { out.push_back(c); ++i; continue; }
        bool valid = true;
        uint32_t acc = cp;
        for (size_t k = 1; k < len; ++k) {
            unsigned char cc = static_cast<unsigned char>(s[i + k]);
            if ((cc & 0xC0) != 0x80) { valid = false; break; }
            acc = (acc << 6) | (cc & 0x3F);
        }
        if (!valid) { out.push_back(c); ++i; continue; }
        out.push_back(acc);
        i += len;
    }
    return out;
}

std::string punycode_encode(const std::vector<uint32_t>& input) {
    std::string output;
    uint32_t n = kInitialN;
    uint32_t delta = 0;
    uint32_t bias = kInitialBias;

    size_t basic_count = 0;
    for (uint32_t cp : input) {
        if (cp < 0x80) {
            output.push_back(static_cast<char>(cp));
            ++basic_count;
        }
    }
    size_t h = basic_count;
    if (basic_count > 0) output.push_back('-');

    while (h < input.size()) {
        uint32_t m = UINT32_MAX;
        for (uint32_t cp : input)
            if (cp >= n && cp < m) m = cp;

        delta += (m - n) * static_cast<uint32_t>(h + 1);
        n = m;

        for (uint32_t cp : input) {
            if (cp < n) ++delta;
            if (cp == n) {
                uint32_t q = delta;
                for (uint32_t k = kBase;; k += kBase) {
                    uint32_t t = (k <= bias) ? kTMin
                                 : (k >= bias + kTMax) ? kTMax
                                                        : k - bias;
                    if (q < t) break;
                    output.push_back(encode_digit(t + (q - t) % (kBase - t)));
                    q = (q - t) / (kBase - t);
                }
                output.push_back(encode_digit(q));
                bias = adapt_bias(delta, static_cast<uint32_t>(h + 1), h == basic_count);
                delta = 0;
                ++h;
            }
        }
        ++delta;
        ++n;
    }
    return output;
}

// IDNA case-folds ASCII letters to lowercase before encoding (part of the
// UTS-46 mapping step) - basic Latin only, which covers every case this
// project's own hostnames/tests exercise.
std::string encode_label(std::string_view label) {
    // Fast path: an all-ASCII label (the overwhelmingly common case - most
    // real hostnames never touch IDNA at all) needs neither UTF-8 decoding
    // nor Punycode, just a lowercase fold. Skipping straight to that
    // avoids utf8_decode()'s vector<uint32_t> (4 bytes per input byte,
    // heap-allocated) for input that was never going to need it. Found
    // while comparing normalized() against ada's normalize_url() -
    // ada's IDNA has this same short-circuit (its "domain to ASCII"
    // algorithm), which is a large part of why it was ~2x faster here.
    bool all_ascii = true;
    for (unsigned char c : label) {
        if (c >= 0x80) { all_ascii = false; break; }
    }
    if (all_ascii) {
        std::string out(label);
        for (char& c : out)
            if (c >= 'A' && c <= 'Z') c += ('a' - 'A');
        return out;
    }

    std::vector<uint32_t> cps = utf8_decode(label);
    for (uint32_t& cp : cps)
        if (cp >= 'A' && cp <= 'Z') cp += ('a' - 'A');
    // is_ascii_label(cps) is unreachable here - the scan above already
    // ruled that out, or this label wouldn't have left the fast path.
    return "xn--" + punycode_encode(cps);
}

}  // namespace

std::string to_ascii(std::string_view utf8_domain) {
    std::string out;
    out.reserve(utf8_domain.size());
    size_t start = 0;
    for (size_t i = 0; i <= utf8_domain.size(); ++i) {
        if (i == utf8_domain.size() || utf8_domain[i] == '.') {
            out += encode_label(utf8_domain.substr(start, i - start));
            if (i != utf8_domain.size()) out.push_back('.');
            start = i + 1;
        }
    }
    return out;
}

}  // namespace idna
}  // namespace urlparser

// ============================================================================
// Percent-encoding ("quote") / percent-decoding ("unquote").
// ============================================================================

namespace urlparser {
namespace percent_codec {

namespace {

constexpr char hex_digits[] = "0123456789ABCDEF";

constexpr std::array<int8_t, 256> make_hex_value_table() {
    std::array<int8_t, 256> table{};
    for (auto& v : table) v = -1;
    for (int c = '0'; c <= '9'; ++c) table[c] = static_cast<int8_t>(c - '0');
    for (int c = 'a'; c <= 'f'; ++c) table[c] = static_cast<int8_t>(c - 'a' + 10);
    for (int c = 'A'; c <= 'F'; ++c) table[c] = static_cast<int8_t>(c - 'A' + 10);
    return table;
}

constexpr std::array<int8_t, 256> hex_value = make_hex_value_table();

constexpr character_set make_unreserved_set() {
    character_set set{};
    auto mark = [&](unsigned char c) { set[c >> 6] |= (1ULL << (c & 63)); };
    for (unsigned char c = 'A'; c <= 'Z'; ++c) mark(c);
    for (unsigned char c = 'a'; c <= 'z'; ++c) mark(c);
    for (unsigned char c = '0'; c <= '9'; ++c) mark(c);
    mark('-');
    mark('_');
    mark('.');
    mark('~');
    return set;
}

}  // namespace

character_set unreserved_set() {
    static constexpr character_set set = make_unreserved_set();
    return set;
}

character_set path_safe_set() {
    character_set set = unreserved_set();
    set['/' >> 6] |= (1ULL << ('/' & 63));
    return set;
}

std::string decode(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    const size_t n = input.size();
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = static_cast<unsigned char>(input[i]);
        if (c == '%' && i + 2 < n) {
            int8_t hi = hex_value[static_cast<unsigned char>(input[i + 1])];
            int8_t lo = hex_value[static_cast<unsigned char>(input[i + 2])];
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(static_cast<char>(c));
    }
    return out;
}

std::string encode(std::string_view input, const character_set& safe) {
    std::string out;
    out.reserve(input.size());
    for (unsigned char c : input) {
        if (contains(safe, c)) {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(hex_digits[c >> 4]);
            out.push_back(hex_digits[c & 0x0F]);
        }
    }
    return out;
}

}  // namespace percent_codec
}  // namespace urlparser

// ============================================================================
// URL reference resolution ("join"): RFC 3986 §5.
// ============================================================================

namespace urlparser {

namespace {

// Same "remove dot segments" algorithm url::abspath() implements for a
// single URL's own path (RFC 3986 §5.2.4) - duplicated here (rather than
// shared) so this section stays a self-contained, independently reviewable
// unit; it's ~20 lines either way.
std::string resolve_remove_dot_segments(std::string_view path) {
    std::string result;
    std::vector<size_t> segment_starts;

    if (!path.empty() && path[0] == '/') {
        result.push_back('/');
        segment_starts.push_back(0);
    }

    bool last_was_dot_segment = false;
    auto emit_segment = [&](size_t start, size_t end) {
        if (end == start) { last_was_dot_segment = false; return; }
        std::string_view segment = path.substr(start, end - start);
        if (segment == ".") { last_was_dot_segment = true; return; }
        if (segment == "..") {
            last_was_dot_segment = true;
            if (segment_starts.size() > 1) {
                result.resize(segment_starts.back());
                segment_starts.pop_back();
            }
            return;
        }
        last_was_dot_segment = false;
        segment_starts.push_back(result.size());
        if (!result.empty() && result.back() != '/') result.push_back('/');
        result.append(segment);
    };

    size_t previous = 0;
    size_t index = path.find('/');
    for (; index != std::string_view::npos; previous = index + 1, index = path.find('/', index + 1))
        emit_segment(previous, index);
    emit_segment(previous, path.size());

    // A path ending in a "." or ".." segment denotes a directory - RFC
    // 3986's algorithm (and every browser/library implementing it) keeps
    // the trailing '/' for that case (e.g. "/a/b/.." -> "/a/", not "/a").
    if (last_was_dot_segment && (result.empty() || result.back() != '/'))
        result.push_back('/');

    return result;
}

// True iff `s` starts with a valid URI scheme followed by ':' (RFC 3986
// §3.1: ALPHA *( ALPHA / DIGIT / "+" / "-" / "." ) ":").
bool starts_with_scheme(std::string_view s, size_t& colon_pos) {
    if (s.empty() || !std::isalpha(static_cast<unsigned char>(s[0]))) return false;
    for (size_t i = 1; i < s.size(); ++i) {
        char c = s[i];
        if (c == ':') { colon_pos = i; return true; }
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '+' && c != '-' && c != '.')
            return false;
    }
    return false;
}

struct ParsedReference {
    std::string_view scheme;
    bool has_authority = false;
    std::string_view authority;
    std::string_view path;
    bool has_query = false;
    std::string_view query;
    bool has_fragment = false;
    std::string_view fragment;
};

ParsedReference parse_reference(std::string_view ref) {
    ParsedReference r;

    size_t frag_pos = ref.find('#');
    if (frag_pos != std::string_view::npos) {
        r.has_fragment = true;
        r.fragment = ref.substr(frag_pos + 1);
        ref = ref.substr(0, frag_pos);
    }

    size_t query_pos = ref.find('?');
    if (query_pos != std::string_view::npos) {
        r.has_query = true;
        r.query = ref.substr(query_pos + 1);
        ref = ref.substr(0, query_pos);
    }

    size_t colon_pos;
    if (starts_with_scheme(ref, colon_pos)) {
        r.scheme = ref.substr(0, colon_pos);
        ref = ref.substr(colon_pos + 1);
    }

    if (ref.size() >= 2 && ref[0] == '/' && ref[1] == '/') {
        r.has_authority = true;
        size_t authority_end = ref.find('/', 2);
        if (authority_end == std::string_view::npos) {
            r.authority = ref.substr(2);
            ref = "";
        } else {
            r.authority = ref.substr(2, authority_end - 2);
            ref = ref.substr(authority_end);
        }
    }

    r.path = ref;
    return r;
}

// RFC 3986 §5.3 merge(): the base's path up to (and including) its last
// '/' - i.e. its "directory" - with the reference's path appended. This
// needs the base's *raw* path (trailing '/' intact - it's what makes a
// path look like "a directory" to merge into), not abspath() (which has
// already resolved the dot segments and collapsed repeated slashes, while
// merge() works on the text as written and removes dot segments afterwards).
std::string merge_paths(bool base_has_authority, std::string_view base_path,
                         std::string_view ref_path) {
    if (base_has_authority && base_path.empty()) {
        return "/" + std::string(ref_path);
    }
    size_t last_slash = base_path.rfind('/');
    if (last_slash == std::string_view::npos) return std::string(ref_path);
    return std::string(base_path.substr(0, last_slash + 1)) + std::string(ref_path);
}

}  // namespace

std::string resolve(std::string_view base, std::string_view ref_str) {
    url base_url;
    try {
        base_url = url(base);
    } catch (const std::exception&) {
        return "";
    }
    if (base_url.protocol().empty()) return "";

    ParsedReference ref = parse_reference(ref_str);

    // string_view, not std::string: every value ever assigned to these
    // four - ref.* (a view into the caller's ref_str), base_url's own
    // accessors, and base_authority below - already lives at least as
    // long as this call, so there's nothing to copy before the final
    // out.append() calls do the one real copy each needs. Found while
    // comparing resolve()'s throughput against ada's (see benchmarks/):
    // this and dropping url(std::string(base)) below (url's constructor
    // already takes string_view) turned a ~22% gap into rough parity.
    // t_path stays std::string - it's a freshly-allocated result in 3 of
    // its 4 assignment sites (resolve_remove_dot_segments()).
    std::string_view t_scheme, t_authority, t_query, t_fragment;
    std::string t_path;
    bool t_has_query = false;

    std::string base_authority;
    {
        std::string_view ui = base_url.userinfo();
        if (!ui.empty()) { base_authority += ui; base_authority += '@'; }
        base_authority += base_url.host_text();
        if (base_url.port() != 0) {
            base_authority += ':';
            base_authority += std::to_string(base_url.port());
        }
    }
    std::string_view base_raw_path = base_url.path();  // for merging (see merge_paths())

    if (!ref.scheme.empty()) {
        t_scheme = ref.scheme;
        t_authority = ref.has_authority ? ref.authority : base_authority;
        t_path = resolve_remove_dot_segments(ref.path);
        t_has_query = ref.has_query;
        t_query = ref.query;
    } else if (ref.has_authority) {
        t_scheme = base_url.protocol();
        t_authority = ref.authority;
        t_path = resolve_remove_dot_segments(ref.path);
        t_has_query = ref.has_query;
        t_query = ref.query;
    } else if (ref.path.empty()) {
        t_scheme = base_url.protocol();
        t_authority = base_authority;
        t_path = std::string(base_raw_path);  // ref adds nothing -> keep base's path exactly
        t_has_query = ref.has_query;
        t_query = ref.has_query ? ref.query : base_url.query();
    } else {
        t_scheme = base_url.protocol();
        t_authority = base_authority;
        if (ref.path[0] == '/') {
            t_path = resolve_remove_dot_segments(ref.path);
        } else {
            t_path = resolve_remove_dot_segments(merge_paths(true, base_raw_path, ref.path));
        }
        t_has_query = ref.has_query;
        t_query = ref.query;
    }
    t_fragment = ref.fragment;  // RFC 3986 §5.2.2: T.fragment = R.fragment,
                                  // always - never falls back to Base.fragment
                                  // even when R has none.

    std::string out(t_scheme);
    out += "://";
    out += t_authority;
    out += t_path;
    if (t_has_query || !t_query.empty()) { out += '?'; out += t_query; }
    if (!t_fragment.empty()) { out += '#'; out += t_fragment; }
    return out;
}

}  // namespace urlparser

// ============================================================================
// scp_url: SSH "scp-like" address parsing ([user@]host:path -> ssh://user@host/path)
//
// Rule verified against git's own documentation (`git help clone`, "GIT
// URLS"): scp-like syntax is recognized only when there's no "://" and no
// '/' before the first ':'. No port disambiguation - git's rule really is
// just that simple.
// ============================================================================

namespace urlparser {

bool scp_url::is_scp_like(std::string_view input) noexcept {
    if (input.find("://") != std::string_view::npos) return false;
    size_t colon = input.find(':');
    if (colon == std::string_view::npos) return false;
    size_t slash = input.find('/');
    if (slash != std::string_view::npos && slash < colon) return false;
    return true;
}

std::string scp_url::normalize(std::string_view input) {
    if (!is_scp_like(input)) return std::string(input);
    size_t colon = input.find(':');
    std::string_view authority = input.substr(0, colon);
    std::string_view path = input.substr(colon + 1);
    std::string out = "ssh://";
    out += authority;
    if (path.empty() || path[0] != '/') out += '/';
    out += path;
    return out;
}

scp_url::scp_url(std::string_view input) : was_scp_like_(is_scp_like(input)) {
    url_ = url(was_scp_like_ ? normalize(input) : std::string(input));
}

}  // namespace urlparser
