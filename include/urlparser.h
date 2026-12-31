/**
* @file urlparser.h
* @brief Types for parsing URLs and classifying/handling their host part.
*
* RFC 3986 defines a URL's host grammar as:
*
*     host = IP-literal / IPv4address / reg-name
*
* i.e. a host is either an IP address or a domain name - never both, never
* something in between. This library's types mirror that split directly:
*
*   - `hostname` is a domain name ("www.example.com"): subdomain, domain,
*     and suffix, via a lazily-computed Public Suffix List lookup.
*   - `ipv4` / `ipv6` are IP addresses: no PSL, no subdomain/domain/suffix
*     (those concepts don't apply to "192.0.2.1"), but arithmetic
*     (++, --, +=, -=), comparisons, and integer conversions instead.
*   - `host = std::variant<hostname, ipv4, ipv6>` is whichever of the three
*     a given URL's host actually is - what `url::host()` returns, and what
*     `parse_host()`/`parse_host_from_url()` build directly.
*
* All are plain value types: no PIMPL, no heap allocation for the object
* itself beyond what a std::string/std::variant already needs. The only
* deferred work is the PSL-dependent domain/suffix split (hostname) and,
* for url, building/classifying its host at all - both are computed once,
* on first access, and cached in `mutable` members.
*
* Example usage:
* @code
*   urlparser::url u("https://www.example.com/path");
*   std::cout << "protocol: " << u.protocol() << "\n";
*   if (auto* h = std::get_if<urlparser::hostname>(&u.host())) {
*       std::cout << "domain: " << h->domain() << ", suffix: " << h->suffix() << "\n";
*   }
*
*   urlparser::url ipurl("http://192.168.1.1:8080/");
*   if (auto* v4 = std::get_if<urlparser::ipv4>(&ipurl.host())) {
*       std::cout << "IP as int: " << v4->to_uint32() << "\n";
*       std::cout << "next IP: " << (*v4 + 1).str() << "\n";
*   }
* @endcode
*/

#ifndef URLPARSER_H
#define URLPARSER_H

// Single source of truth for the project version. Read by:
//   - cmake/DynamicVersion.cmake (sets PROJECT_VERSION for the CMake build)
//   - pyproject.toml's [tool.scikit-build.metadata.version] regex provider
//   - connective (`cnv version`: bump/tag helper)
#define URLPARSER_VERSION_MAJOR 2
#define URLPARSER_VERSION_MINOR 3
#define URLPARSER_VERSION_PATCH 6

#define URLPARSER_VERSION_ENCODE(maj,min,pat) (((maj)*10000)+((min)*100)+(pat))
#define URLPARSER_VERSION \
    URLPARSER_VERSION_ENCODE(URLPARSER_VERSION_MAJOR,URLPARSER_VERSION_MINOR,URLPARSER_VERSION_PATCH)

/** The version of liburlparser in hex: `(major << 16) | (minor << 8) | (patch)`. */
#define URLPARSER_VERSION_HEX \
    ((URLPARSER_VERSION_MAJOR << 16) | (URLPARSER_VERSION_MINOR << 8) | URLPARSER_VERSION_PATCH)

/* Internal helpers for URLPARSER_VERSION_STRING */
#define _URLPARSER_VERSION_XSTR(a,b,c) #a"."#b"."#c
#define _URLPARSER_VERSION_STR(a,b,c)  _URLPARSER_VERSION_XSTR(a,b,c)

/** The version string of liburlparser, e.g. "2.0.0". */
#define URLPARSER_VERSION_STRING \
    _URLPARSER_VERSION_STR(URLPARSER_VERSION_MAJOR,URLPARSER_VERSION_MINOR,URLPARSER_VERSION_PATCH)

// Single source of truth for the Public Suffix List URL. Read by:
//   - cmake/PublicSuffixList.cmake (downloads the .dat file this URL
//     points to, to embed into the compiled extension at build time)
//   - urlparser::psl::source_url() below (src/urlparser.cpp), so
//     psl.url / psl.update() in Python point at the same place the
//     build itself downloaded from - one URL, not two to keep in sync.
#define URLPARSER_PUBLIC_SUFFIX_LIST_URL "https://publicsuffix.org/list/public_suffix_list.dat"

/**
 * URLPARSER_API marks every public symbol of the library, so it can be built
 * as a shared library with hidden default visibility (and as a DLL on
 * Windows) while the public API stays reachable.
 *
 *   - URLPARSER_STATIC   define it when building or linking the static
 *                        library (CMake does this for you through the
 *                        liburlparser::urlparser target); URLPARSER_API is
 *                        then empty.
 *   - URLPARSER_BUILDING is defined only while compiling the shared library
 *                        itself (dllexport on Windows).
 *   - otherwise          consumers of the shared library get dllimport on
 *                        Windows and default visibility elsewhere.
 */
#ifndef URLPARSER_API
#  if defined(URLPARSER_STATIC)
#    define URLPARSER_API
#  elif defined(_WIN32) || defined(__CYGWIN__)
#    ifdef URLPARSER_BUILDING
#      define URLPARSER_API __declspec(dllexport)
#    else
#      define URLPARSER_API __declspec(dllimport)
#    endif
#  elif defined(__GNUC__) || defined(__clang__)
#    define URLPARSER_API __attribute__((visibility("default")))
#  else
#    define URLPARSER_API
#  endif
#endif

#ifdef _MSC_VER
// Exported classes hold std:: members (std::string, std::optional, ...);
// MSVC warns that they lack a dll-interface. They are only touched through
// the exported members, so the warning is noise here.
#  pragma warning(push)
#  pragma warning(disable : 4251)
#endif

#include <array>
#include <cstdint>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace urlparser {
constexpr bool DEFAULT_IGNORE_WWW = false;

/**
 * @class version
 * @brief Exposes the library version (from the URLPARSER_VERSION_* macros)
 *        at runtime, without needing to `#include` the macros directly.
 */
class version {
   public:
    static unsigned int major() noexcept { return URLPARSER_VERSION_MAJOR; }
    static unsigned int minor() noexcept { return URLPARSER_VERSION_MINOR; }
    static unsigned int patch() noexcept { return URLPARSER_VERSION_PATCH; }
    static unsigned int hex() noexcept { return URLPARSER_VERSION_HEX; }
    static std::string_view string() noexcept { return URLPARSER_VERSION_STRING; }

   private:
    version();
};

/**
 * @typedef query_params
 * @brief A vector of strings representing query parameters in a URL.
 */
using query_params = std::vector<std::string>;

/**
 * @brief A domain name used as a URL's host, e.g. "www.example.com".
 *
 * `hostname` encapsulates the domain-specific details of a host: suffix,
 * domain, subdomain, and the full (possibly www-stripped) domain. For an IP
 * address host, use `ipv4`/`ipv6` instead - see the file-level docs.
 *
 * A hostname is a plain value type: constructing one is just a string
 * copy. The Public-Suffix-List lookup that domain()/subdomain()/suffix()/
 * domain_name() need is deferred until one of them is first called, and
 * cached from then on.
 */
class URLPARSER_API hostname {
   public:
    /**
     * @brief Create a hostname from a URL string, without taking ownership.
     * Prefer this overload when the caller only has a borrowed view of the
     * URL (e.g. a buffer owned by something else, like a Python string) -
     * it never allocates anything beyond the final hostname string itself.
     * @param url The URL string to parse.
     * @param ignore_www Whether to ignore the "www" subdomain. Default is false.
     * @return A hostname object representing the host part of the URL.
     */
    static hostname from_url(std::string_view url,
                        const bool ignore_www = DEFAULT_IGNORE_WWW);

    /**
     * @brief Create a hostname from a URL string literal.
     * Disambiguation overload: without this, from_url("literal") would be
     * an ambiguous call between the string_view and string&& overloads (a
     * const char* converts equally well to either).
     */
    static hostname from_url(const char* url,
                        const bool ignore_www = DEFAULT_IGNORE_WWW);

    /**
     * @brief Create a hostname from a URL string.
     * @param url The URL string to parse.
     * @param ignore_www Whether to ignore the "www" subdomain. Default is false.
     * @return A hostname object representing the host part of the URL.
     */
    static hostname from_url(const std::string& url,
                        const bool ignore_www = DEFAULT_IGNORE_WWW);

    /**
     * @brief Create a hostname from a URL string, taking ownership of it.
     * Prefer this overload when you already have an owned/temporary
     * std::string you don't need afterward (e.g. a std::move'd variable):
     * it reuses that string's existing allocation to build the hostname in
     * place, instead of copying the host substring into a brand new one.
     * @param url The URL string to parse. Left in a valid but unspecified
     * state after the call.
     * @param ignore_www Whether to ignore the "www" subdomain. Default is false.
     * @return A hostname object representing the host part of the URL.
     */
    static hostname from_url(std::string&& url,
                        const bool ignore_www = DEFAULT_IGNORE_WWW);

    /**
     * @brief Remove "www." from the beginning of a hostname string.
     * @param host The hostname text to process.
     * @return The text without a leading "www." if it was present.
     */
    static std::string_view remove_www(const std::string_view& host) noexcept;

   public:
    /**
     * @brief Construct a hostname object from a hostname string.
     * @param host The hostname to parse.
     * @param ignore_www Whether to ignore the "www" subdomain. Default is false.
     */
    hostname(std::string host, const bool ignore_www = DEFAULT_IGNORE_WWW);

    /**
     * @brief Default constructor for the hostname class.
     * Creates an empty hostname object.
     */
    hostname() noexcept = default;

    /**
     * @brief Equality operator for comparing two hostname objects.
     */
    bool operator==(const hostname& other) const noexcept;

    /**
     * @brief Equality operator for comparing a hostname object with a string.
     */
    bool operator==(const std::string& other) const noexcept;

    /** @brief The suffix of the host (e.g., "com" in "example.com"). */
    const std::string& suffix() const noexcept;
    /** @brief The domain of the host (e.g., "example" in "www.example.com"). */
    const std::string& domain() const noexcept;
    /** @brief The domain name, i.e. "<domain>.<suffix>". */
    std::string domain_name() const noexcept;
    /** @brief The subdomain of the host (e.g., "www" in "www.example.com"). */
    const std::string& subdomain() const noexcept;
    /** @brief The full domain of the host (e.g., "example.com"). */
    const std::string& full_domain() const noexcept;
    /** @brief The complete host string (same as full_domain()). */
    const std::string& str() const noexcept;
    /**
     * @brief The IDNA/Punycode-normalized, all-ASCII form of str(). Unlike
     * str(), which keeps whatever the input looked like (Unicode included),
     * this always returns the canonical ASCII form - so two hostnames that
     * denote the same domain (e.g. "café.com" and "xn--caf-dma.com")
     * normalize to the same string here even though str() differs. See
     * urlparser::idna::to_ascii() in idna.h.
     */
    std::string normalized_ascii() const;

   private:
    // Runs the PSL lookup + domain/subdomain/suffix split exactly once, the
    // first time any of those fields is actually requested.
    void ensure_parsed() const noexcept;

    std::string host_;
    bool ignore_www_ = false;
    mutable bool parsed_ = false;
    mutable std::string domain_;
    mutable std::string subdomain_;
    mutable std::string suffix_;
    mutable std::string fulldomain_;
};

/**
 * @brief The library's Public Suffix List matcher.
 *
 * There's exactly one PSL for the whole process - loaded lazily, on first
 * use - so this is a singleton: get the shared instance via `instance()`,
 * never construct one directly. `hostname::suffix()`/`domain()`/etc. use
 * `instance().suffix_of(...)` internally; `is_suffix()` is for code that
 * wants to check suffix membership directly, independent of any
 * particular hostname.
 */
namespace detail {
// Wraps ankerl::unordered_dense::map<std::string, size_t> (vendored in
// src/ankerl/ - see src/ankerl/README.md). Forward-
// declared here and defined only in urlparser.cpp so that including this
// public header doesn't require the vendored third-party header too -
// psl::levels_ is a private implementation detail, and callers of the
// public API never need to know what's actually inside it.
class suffix_table;
}  // namespace detail

class URLPARSER_API psl {
   public:
    /** @brief The one, lazily-built, shared PSL instance. */
    static psl& instance() noexcept;

    /** @brief The URL the bundled PSL data was downloaded from. */
    std::string_view source_url() const noexcept;

    /** @brief The "// VERSION: ..." timestamp from the loaded PSL data, empty if absent. */
    std::string_view version() const noexcept { return version_; }

    /** @brief Whether a PSL is currently loaded (true even for the bundled default). */
    bool is_loaded() const noexcept;

    /**
     * @brief Load the Public Suffix List from a file, replacing whatever
     * was loaded before (including the bundled default).
     * @throws std::invalid_argument If the file cannot be opened or parsed.
     */
    void load_from_path(const std::string& filepath);

    /**
     * @brief Load the Public Suffix List from a string, replacing whatever
     * was loaded before (including the bundled default).
     * @throws std::invalid_argument If the content cannot be parsed.
     */
    void load_from_string(const std::string& filestr);

    /**
     * @brief Check whether `text` is itself a recognized public suffix
     * (e.g. "co.uk", "com") - not the suffix *of* some hostname the way
     * suffix_of() extracts one, but whether this exact text is a listed
     * entry. Unlike suffix_of()'s fallback for unknown TLDs, an
     * unrecognized word like "comm" correctly returns false here.
     */
    bool is_suffix(std::string_view text) const noexcept;

    /**
     * @brief The public suffix *of* a hostname (e.g. "co.uk" for
     * "example.co.uk"), with a best-effort single-label fallback when the
     * TLD isn't recognized (e.g. "comm" for "example.comm") - this is what
     * hostname::suffix() uses. Works for punycoded or unpunycoded
     * hostnames (but not mixed).
     */
    std::string suffix_of(const std::string& hostname_text) const;

   private:
    // levels_ is a std::unique_ptr<detail::suffix_table> (an incomplete
    // type here), so the compiler-generated destructor/move members
    // would need that type complete to know how to delete/move it -
    // declared here, defined in urlparser.cpp where suffix_table is
    // fully visible. Both the singleton instance (instance()'s static
    // local) and the self-move-assignments in load_from_path()/
    // load_from_string() are psl's own member functions, so these stay
    // private along with the constructors - nothing outside the class
    // should ever construct, move, or destroy a psl directly. Copy is
    // deleted outright for the same reason (a unique_ptr member already
    // makes an implicit copy ill-formed; an explicit delete fails at the
    // call site with a clear reason instead of a unique_ptr error deep
    // in a template instantiation).
    ~psl();
    psl(const psl&) = delete;
    psl& operator=(const psl&) = delete;
    psl(psl&&) noexcept;
    psl& operator=(psl&&) noexcept;

    psl() noexcept;
    explicit psl(std::istream& stream);

    size_t segment_count(const std::string& text) const;
    void add_rule(std::string& rule, int level_adjust, size_t trim);

    std::unique_ptr<detail::suffix_table> levels_;
    std::string version_;
};

/**
 * @brief An IPv4 address used as a URL's host, e.g. "192.0.2.1".
 *
 * A plain 32-bit value type (internally just a uint32_t), so every
 * operation - comparisons, ++/--/+=/-=, to_uint32() - is a single native
 * integer instruction; there's no PSL, no subdomain/domain/suffix, and no
 * family tag to branch on the way a combined IPv4-or-IPv6 type would need.
 *
 * Parsing is a strict, platform-independent dotted-quad grammar: exactly
 * four decimal octets 0-255 separated by '.', no leading zeros, and none of
 * the legacy shorthand or octal/hex forms ("1.2.3", "1", "01.2.3.4",
 * "0x7f.1"). The platform's own parsers disagree on those (Windows'
 * WSAStringToAddress accepts them, inet_pton does not), so the same text
 * must not be left to whichever one the build happens to use.
 */
class URLPARSER_API ipv4 {
   public:
    /** @brief Default-constructs 0.0.0.0. */
    ipv4() noexcept = default;

    /**
     * @brief Parse an IPv4 address from text.
     * @throws std::invalid_argument if `text` isn't a valid IPv4 address.
     */
    ipv4(std::string_view text);

    /** @brief Checks validity without throwing or constructing. */
    static bool is_valid(std::string_view text) noexcept;

    /** @brief Constructs from a 32-bit representation (host byte order), e.g. 0xC0A80101 = 192.168.1.1. */
    static ipv4 from_uint32(uint32_t address) noexcept;

    /**
     * @brief Extract the host from a URL and parse it as an IPv4 address.
     * @throws std::invalid_argument if the URL's host isn't a valid IPv4 address.
     */
    static ipv4 from_url(std::string_view url);

    /** @brief Canonical dotted-decimal text form, e.g. "192.0.2.1". */
    std::string str() const;

    /** @brief The address as a 32-bit integer (host byte order). Always valid - never throws. */
    uint32_t to_uint32() const noexcept { return value_; }

    /** @brief The address as 4 bytes, most significant first. */
    std::array<uint8_t, 4> bytes() const noexcept;

    ipv4& operator++() noexcept {
        ++value_;
        return *this;
    }
    ipv4 operator++(int) noexcept {
        ipv4 tmp = *this;
        ++value_;
        return tmp;
    }
    ipv4& operator--() noexcept {
        --value_;
        return *this;
    }
    ipv4 operator--(int) noexcept {
        ipv4 tmp = *this;
        --value_;
        return tmp;
    }
    /** @brief Steps the address by `delta`, wrapping around mod 2^32. */
    ipv4& operator+=(int64_t delta) noexcept {
        value_ += static_cast<uint32_t>(delta);
        return *this;
    }
    ipv4& operator-=(int64_t delta) noexcept {
        value_ -= static_cast<uint32_t>(delta);
        return *this;
    }

    friend ipv4 operator+(ipv4 lhs, int64_t delta) noexcept { return lhs += delta; }
    friend ipv4 operator-(ipv4 lhs, int64_t delta) noexcept { return lhs -= delta; }
    /** @brief Distance between two addresses (always fits in int64_t: the range is only 2^32). */
    friend int64_t operator-(const ipv4& a, const ipv4& b) noexcept {
        return static_cast<int64_t>(a.value_) - static_cast<int64_t>(b.value_);
    }

    friend bool operator==(const ipv4& a, const ipv4& b) noexcept { return a.value_ == b.value_; }
    friend bool operator!=(const ipv4& a, const ipv4& b) noexcept { return a.value_ != b.value_; }
    friend bool operator<(const ipv4& a, const ipv4& b) noexcept { return a.value_ < b.value_; }
    friend bool operator<=(const ipv4& a, const ipv4& b) noexcept { return a.value_ <= b.value_; }
    friend bool operator>(const ipv4& a, const ipv4& b) noexcept { return a.value_ > b.value_; }
    friend bool operator>=(const ipv4& a, const ipv4& b) noexcept { return a.value_ >= b.value_; }

   private:
    explicit ipv4(uint32_t v) noexcept : value_(v) {}
    uint32_t value_ = 0;
};

/**
 * @brief An IPv6 address used as a URL's host, e.g. "2001:db8::1".
 *
 * A plain 128-bit value type, stored as two 64-bit halves (high64()/
 * low64()) since C++ has no portable 128-bit integer - arithmetic is two
 * native 64-bit add-with-carry operations, not a byte-array loop.
 *
 * Parsing and formatting are done by the library itself, not by the
 * platform's inet_pton/inet_ntop, so the accepted grammar (:: compression,
 * embedded IPv4 tails) and the canonical RFC 5952 output (lowercase,
 * longest zero run compressed) are identical on every platform.
 */
class URLPARSER_API ipv6 {
   public:
    /** @brief Default-constructs "::" (all zero). */
    ipv6() noexcept = default;

    /**
     * @brief Parse an IPv6 address from text.
     * Accepts a bracketed literal ("[::1]", as it appears in a URL's host
     * component) or a bare one ("::1").
     * @throws std::invalid_argument if `text` isn't a valid IPv6 address.
     */
    ipv6(std::string_view text);

    /** @brief Checks validity (bracketed or bare) without throwing or constructing. */
    static bool is_valid(std::string_view text) noexcept;

    /** @brief Constructs from the two 64-bit halves (high64, then low64), in host byte order. */
    static ipv6 from_uint64_pair(uint64_t high, uint64_t low) noexcept;

    /**
     * @brief Extract the host from a URL and parse it as an IPv6 address.
     * @throws std::invalid_argument if the URL's host isn't a valid IPv6 address.
     */
    static ipv6 from_url(std::string_view url);

    /** @brief Canonical (RFC 5952) text form, no brackets: "2001:db8::1", not "[2001:db8::1]". */
    std::string str() const;

    /** @brief The address as 16 bytes, most significant first. */
    std::array<uint8_t, 16> bytes() const noexcept;

    /** @brief The high 64 bits (first 8 bytes). */
    uint64_t high64() const noexcept { return hi_; }
    /** @brief The low 64 bits (last 8 bytes). */
    uint64_t low64() const noexcept { return lo_; }

    ipv6& operator++() noexcept {
        add_bits(1);
        return *this;
    }
    ipv6 operator++(int) noexcept {
        ipv6 tmp = *this;
        ++(*this);
        return tmp;
    }
    ipv6& operator--() noexcept {
        add_bits(~uint64_t{0});  // two's-complement bit pattern of -1
        return *this;
    }
    ipv6 operator--(int) noexcept {
        ipv6 tmp = *this;
        --(*this);
        return tmp;
    }
    /** @brief Steps the address by `delta`, wrapping around mod 2^128. */
    ipv6& operator+=(int64_t delta) noexcept {
        add_bits(static_cast<uint64_t>(delta));
        return *this;
    }
    ipv6& operator-=(int64_t delta) noexcept {
        // -delta's bit pattern, computed in unsigned arithmetic so this is
        // well-defined even when delta == INT64_MIN (no positive int64_t
        // counterpart, so negating it as a signed value would overflow).
        add_bits(~static_cast<uint64_t>(delta) + 1);
        return *this;
    }

    friend ipv6 operator+(ipv6 lhs, int64_t delta) noexcept { return lhs += delta; }
    friend ipv6 operator-(ipv6 lhs, int64_t delta) noexcept { return lhs -= delta; }

    friend bool operator==(const ipv6& a, const ipv6& b) noexcept {
        return a.hi_ == b.hi_ && a.lo_ == b.lo_;
    }
    friend bool operator!=(const ipv6& a, const ipv6& b) noexcept { return !(a == b); }
    friend bool operator<(const ipv6& a, const ipv6& b) noexcept {
        return a.hi_ != b.hi_ ? a.hi_ < b.hi_ : a.lo_ < b.lo_;
    }
    friend bool operator<=(const ipv6& a, const ipv6& b) noexcept { return !(b < a); }
    friend bool operator>(const ipv6& a, const ipv6& b) noexcept { return b < a; }
    friend bool operator>=(const ipv6& a, const ipv6& b) noexcept { return !(a < b); }

   private:
    ipv6(uint64_t hi, uint64_t lo) noexcept : hi_(hi), lo_(lo) {}

    // Adds the 128-bit sign-extension of the two's-complement 64-bit
    // pattern `low64_bits` to (hi_, lo_), wrapping mod 2^128.
    void add_bits(uint64_t low64_bits) noexcept;

    uint64_t hi_ = 0;
    uint64_t lo_ = 0;
};

/**
 * @brief `hostname`, `ipv4`, or `ipv6`: whatever a URL's host actually is
 * (RFC 3986's `host` grammar), wrapped in a uniform API that matches
 * hostname/ipv4/ipv6/url themselves: a constructor that just parses, plus
 * from_url() and str().
 *
 * Internally this is a std::variant<hostname, ipv4, ipv6> held by value
 * (composition, not inheritance - deriving public classes from a standard
 * container is a well-known footgun: no virtual destructor, and an
 * interface you don't fully control). is_hostname()/is_ipv4()/is_ipv6(),
 * get_hostname()/get_ipv4()/get_ipv6() (throwing, like std::get<T>()), and
 * try_hostname()/try_ipv4()/try_ipv6() (non-throwing, like
 * std::get_if<T>()) cover the common cases without needing std::variant at
 * all; variant() gives direct access to the underlying std::variant for
 * std::visit or structured, exhaustive handling.
 */
class URLPARSER_API host {
   public:
    using variant_type = std::variant<hostname, ipv4, ipv6>;

    /** @brief Default-constructs an empty hostname. */
    host() noexcept = default;

    /** @brief Wraps an already-classified hostname/ipv4/ipv6 as a host. */
    static host wrap(hostname h) noexcept {
        host result;
        result.value_ = std::move(h);
        return result;
    }
    static host wrap(ipv4 v) noexcept {
        host result;
        result.value_ = v;
        return result;
    }
    static host wrap(ipv6 v) noexcept {
        host result;
        result.value_ = v;
        return result;
    }

    /**
     * @brief Classify and parse an already-isolated host string (no
     * scheme, no path - e.g. what url::host_text() gives you) as whichever
     * of hostname/ipv4/ipv6 it actually is. Never throws: anything that
     * isn't a valid IPv4/IPv6 address becomes a hostname.
     * @param host_text The host text, e.g. "example.com", "192.0.2.1", or
     * "[2001:db8::1]" (a bracketed IPv6 literal, as it appears in a URL).
     * @param ignore_www Only meaningful if the result is a hostname; ignored for IPs.
     */
    host(std::string_view host_text, bool ignore_www = DEFAULT_IGNORE_WWW) noexcept;

    /**
     * @brief Classify a host string literal.
     * Disambiguation overload: without this, host("literal") would be
     * ambiguous between the string_view and string&& overloads.
     */
    host(const char* host_text, bool ignore_www = DEFAULT_IGNORE_WWW) noexcept;

    /**
     * @brief Classify an already-isolated host string, taking ownership of
     * it. When the text turns out to be a domain name, this reuses its
     * existing allocation to build the resulting hostname instead of
     * copying into a new one.
     * @param host_text The host text. Left in a valid but unspecified state.
     */
    host(std::string&& host_text, bool ignore_www = DEFAULT_IGNORE_WWW) noexcept;

    /**
     * @brief Extract the host from a full URL and classify/parse it, in
     * one step.
     */
    static host from_url(std::string_view url, bool ignore_www = DEFAULT_IGNORE_WWW) noexcept;

    /**
     * @brief Classify and parse the host of a URL string literal.
     * Disambiguation overload, same reason as host(const char*, bool).
     */
    static host from_url(const char* url, bool ignore_www = DEFAULT_IGNORE_WWW) noexcept;

    /**
     * @brief Extract the host from a full URL and classify/parse it,
     * taking ownership of the URL string - reuses its allocation
     * end-to-end (extract, then classify) when the result is a hostname.
     * @param url The URL string. Left in a valid but unspecified state.
     */
    static host from_url(std::string&& url, bool ignore_www = DEFAULT_IGNORE_WWW) noexcept;

    bool is_hostname() const noexcept { return std::holds_alternative<hostname>(value_); }
    bool is_ipv4() const noexcept { return std::holds_alternative<ipv4>(value_); }
    bool is_ipv6() const noexcept { return std::holds_alternative<ipv6>(value_); }
    /** @brief True for either IP family - the opposite of is_hostname(). */
    bool is_ip() const noexcept { return !is_hostname(); }

    /** @throws std::bad_variant_access if this isn't a hostname. */
    const hostname& get_hostname() const { return std::get<hostname>(value_); }
    /** @throws std::bad_variant_access if this isn't an ipv4. */
    const ipv4& get_ipv4() const { return std::get<ipv4>(value_); }
    /** @throws std::bad_variant_access if this isn't an ipv6. */
    const ipv6& get_ipv6() const { return std::get<ipv6>(value_); }

    /** @brief nullptr if this isn't a hostname. */
    const hostname* try_hostname() const noexcept { return std::get_if<hostname>(&value_); }
    /** @brief nullptr if this isn't an ipv4. */
    const ipv4* try_ipv4() const noexcept { return std::get_if<ipv4>(&value_); }
    /** @brief nullptr if this isn't an ipv6. */
    const ipv6* try_ipv6() const noexcept { return std::get_if<ipv6>(&value_); }

    /** @brief The text form, whichever of hostname/ipv4/ipv6 this is. */
    std::string str() const;

    /** @brief Direct access to the underlying variant - for std::visit, std::get, etc. */
    const variant_type& variant() const noexcept { return value_; }

    friend bool operator==(const host& a, const host& b) noexcept { return a.value_ == b.value_; }
    friend bool operator!=(const host& a, const host& b) noexcept { return !(a == b); }

   private:
    variant_type value_;
};

/**
 * @brief Represents a URL.
 *
 * The url class provides functionalities for parsing and managing URLs. It
 * allows access to various components of a URL such as protocol, host,
 * query, fragment, userinfo, port, and parameters.
 *
 * Like hostname, url is a plain value type - parsing happens once in the
 * constructor; the only deferred work is classifying/building the (cheap)
 * host, which only happens if `.host()` is actually called.
 *
 * Internally, all string fields (scheme, userinfo, host, path, params,
 * query, fragment) are carved out of a single owned buffer, sized exactly
 * once at construction - instead of each field being its own separately
 * heap-allocated std::string. Since fields are stored as (offset, length)
 * pairs into that one buffer rather than raw pointers, copying a url is
 * automatically correct (no dangling views) with no custom copy/move logic
 * needed.
 */
class URLPARSER_API url {
   public:
    /**
     * @brief Check if the Public Suffix List (PSL) is loaded.
     */
    static bool is_psl_loaded() noexcept;

    /**
     * @brief Extract the host from a given URL, without fully parsing it.
     */
    static std::string extract_host(std::string_view url) noexcept;

    /**
     * @brief Extract the host from a given URL literal.
     * Disambiguation overload: without this, extract_host("literal") would
     * be an ambiguous call between the string_view and string&& overloads
     * (a const char* converts equally well to either). Routes to the
     * string_view overload, since a literal has no heap buffer to reuse.
     */
    static std::string extract_host(const char* url) noexcept;

    /**
     * @brief Extract the host from a given URL, taking ownership of it.
     * Reuses url's own buffer (via erase()) to build the result instead of
     * allocating a new string, so prefer this overload when you have an
     * owned/temporary std::string you don't need afterward.
     * @param url The URL string, left in a valid but unspecified state.
     */
    static std::string extract_host(std::string&& url) noexcept;

   public:
    /**
     * @brief Construct a url object from a given URL string.
     * @param url The URL string to parse.
     * @param ignore_www Whether to ignore the "www" subdomain. Default is false.
     * @throws std::invalid_argument If the URL is malformed or cannot be parsed.
     */
    url(std::string_view url, const bool ignore_www = DEFAULT_IGNORE_WWW);

    /**
     * @brief Same as the string_view constructor. These two overloads exist so a
     * std::string or a string literal converts to a url implicitly (one user
     * conversion): a function taking `const urlparser::url&` can then be called
     * as f("http://example.com/") or f(some_std_string), which the string_view
     * constructor alone does not allow (std::string -> string_view -> url is two).
     */
    url(const std::string& text, const bool ignore_www = DEFAULT_IGNORE_WWW)
        : url(std::string_view(text), ignore_www) {}
    url(const char* text, const bool ignore_www = DEFAULT_IGNORE_WWW)
        : url(std::string_view(text ? text : ""), ignore_www) {}

    /**
     * @brief Default constructor for the url class.
     * Creates an empty URL object.
     */
    url() noexcept = default;

    /**
     * @brief Equality operator for comparing two url objects.
     */
    bool operator==(const url& other) const noexcept;

    /** @brief The complete URL as a string. */
    std::string str() const noexcept;
    /** @brief The protocol of the URL (e.g., "http", "https", "ftp"). */
    std::string_view protocol() const noexcept { return field(scheme_); }
    /** @brief The query string of the URL (e.g., "a=1&b=2"). */
    std::string_view query() const noexcept { return field(query_); }
    /** @brief The fragment of the URL (the part after '#'). */
    std::string_view fragment() const noexcept { return field(fragment_); }
    /** @brief The userinfo of the URL (e.g., "username:password"). */
    std::string_view userinfo() const noexcept { return field(userinfo_); }
    /**
     * @brief The part of userinfo() before the first ':' (the whole userinfo
     * when it has no ':'), raw and still percent-encoded like path() and
     * query(). Decode it with percent_codec::decode() when needed.
     */
    std::string_view username() const noexcept {
        const std::string_view u = userinfo();
        return u.substr(0, u.find(':'));
    }
    /**
     * @brief The part of userinfo() after the first ':', raw and still
     * percent-encoded; empty when userinfo() has no ':'. Decode it with
     * percent_codec::decode() when needed.
     */
    std::string_view password() const noexcept {
        const std::string_view u = userinfo();
        const size_t colon = u.find(':');
        return colon == std::string_view::npos ? std::string_view() : u.substr(colon + 1);
    }
    /** @brief The raw path of the URL, exactly as it appears in the source (no dot-segment resolution - see abspath() for that). */
    std::string_view path() const noexcept { return field(path_); }
    /**
     * @brief The path, with '.'/'..' segments resolved and repeated '/' collapsed. A trailing '/' is kept (RFC 3986 5.2.4):
     * "/a/" stays "/a/", and a path that ends in a dot segment ends in '/' too ("/a/b/.." is "/a/").
     */
    const std::string& abspath() const noexcept;
    /**
     * @brief The URL's canonical, normalized form (roughly WHATWG URL
     * "serialize a URL" / ada's normalize_url()): scheme/host already
     * lowercase at parse time here (nothing to do for those), plus what
     * str() alone doesn't give you - the scheme's default port omitted
     * (e.g. no ":443" for an explicit "https://host:443/..."), the host
     * IDNA-normalized to ASCII/Punycode (see idna::to_ascii - so a Unicode
     * host normalizes the same as its already-ASCII form), and the path
     * with '.'/'..' segments resolved (str() keeps the raw path; this
     * uses abspath() instead - so this also inherits abspath()'s
     * collapsing of repeated slashes ("/a//b" -> "/a/b"), deliberate there
     * (see AbspathCollapsesRepeatedSlashes in tests/cpp/test_url.cpp) but a
     * real, known difference from ada's normalize_url(), which keeps them
     * as-is. A trailing '/' is kept, as in ada: "/a" and "/a/" stay two
     * different paths. Query and fragment are kept exactly as given - unlike a
     * path, there's no single canonical form for a query string's
     * parameter order to collapse to, so this doesn't try.
     * Leading/trailing whitespace around the *original input* is already
     * handled at parse time (see the url(...) constructor), not here.
     */
    std::string normalized() const;
    /** @brief The raw host text (e.g., "example.com", "192.0.2.1", or "[::1]"), before hostname/ip classification. */
    std::string_view host_text() const noexcept { return field(host_); }
    /** @brief The port number of the URL, or 0 if not specified. */
    int port() const noexcept { return port_; }
    /**
     * @brief The default port of a scheme, or 0 when the scheme has none.
     * Covers the WHATWG "special" schemes (http 80, https 443, ws 80,
     * wss 443, ftp 21) and the SOCKS proxy schemes (socks5 and socks5h,
     * 1080, the port RFC 1928 and curl give them) - the same table
     * normalized() uses to drop a redundant port, so "socks5://h:1080"
     * normalizes to "socks5://h". Any other scheme has none (0), whatever
     * the protocol's own convention (ssh 22, ...): the table lists the
     * schemes a connection can be made to by this URL alone. The scheme is
     * matched as given (lowercase, as protocol() returns it).
     */
    static int default_port(std::string_view scheme) noexcept;
    /**
     * @brief The port a connection to this URL uses: port() when the URL
     * names one, else the default port of its scheme (see default_port()),
     * else 0. (Called port_or_default() up to 2.3.1.)
     */
    int effective_port() const noexcept { return port_ != 0 ? port_ : default_port(protocol()); }
    /** @brief The '&'-separated query parameters, split into a vector. */
    query_params params() const noexcept;
    /**
     * @brief A decoded key → values map of the query string (like JS's
     * URLSearchParams, or ada_url.parse_search_params()). A repeated key
     * (e.g. "a=1&a=3") collects every value under that key, in order; a key
     * with no '=' maps to one empty string.
     *
     * Decoding follows application/x-www-form-urlencoded, as URLSearchParams
     * does: a literal '+' is a space ("q=hello+world" -> "hello world";
     * "%2B" is how a real plus is written), %XX becomes its byte, and
     * malformed escapes are left as-is. That's deliberately different from
     * percent_codec::decode(), the generic RFC 3986 "unquote", which leaves
     * '+' alone.
     *
     * Gap this closes: params() above only ever gave the raw, still
     * percent-encoded "key=value" strings (by design - see percent_codec's
     * own doc comment on why liburlparser doesn't decode implicitly); there
     * was no built-in way to get "the value of query parameter x" without
     * manually splitting on '=' and decoding yourself.
     */
    using search_params = std::unordered_map<std::string, std::vector<std::string>>;
    /** @brief Build the decoded key → values map described on search_params above. */
    search_params get_search_params() const;
    /**
     * @brief The host part of the URL, classified as a hostname, ipv4, or ipv6.
     * Use std::get_if<hostname>/<ipv4>/<ipv6>(&url.host()) or std::visit to
     * access it - see the file-level docs for an example.
     */
    const urlparser::host& host() const noexcept;

   private:
    // An (offset, length) pair into storage_ - not a raw pointer/view, so
    // that copying a url (which deep-copies storage_) never needs to
    // "rebase" anything: the offsets stay correct as-is.
    struct Span {
        uint32_t pos = 0;
        uint32_t len = 0;
    };
    std::string_view field(Span s) const noexcept {
        return std::string_view(storage_).substr(s.pos, s.len);
    }

    const urlparser::host& ensure_host() const noexcept;

    std::string storage_;
    Span scheme_, userinfo_, host_, path_, params_, query_, fragment_;
    int port_ = 0;
    bool has_params_ = false;
    bool has_query_ = false;
    bool ignore_www_ = false;
    mutable std::optional<urlparser::host> host_cache_;
    mutable std::optional<std::string> abspath_cache_;
};

/**
 * @brief Parses an SSH "scp-like" address - `user@host:path` (what `scp`,
 * `rsync`, `sshfs`, and `git` all accept, e.g.
 * "git@github.com:user/repo.git") - by normalizing it to a standard
 * `ssh://user@host/path` URI and handing that to url. Not URI syntax per
 * RFC 3986 (that colon is a path separator, not a port), so plain url()
 * either misparses it or throws.
 *
 * Composition (holds a url), not inheritance: url has no virtual
 * destructor and isn't marked final, so publicly deriving from it is the
 * same "delete through a base pointer -> UB" footgun the `host` class's
 * own doc comment above already calls out for a different class - and
 * since url's data members are private (not protected), inheriting
 * wouldn't even grant any access beyond what url's own public API (used
 * here via composition) already gives.
 */
class URLPARSER_API scp_url {
   public:
    /**
     * @brief True iff `input` matches the scp-like address shape:
     * `[user@]host:path`. Per git's own rule for this syntax (see
     * `git help clone`, "GIT URLS"): recognized only when there's no
     * "://" and no '/' before the first ':' - e.g. "host:22/repo" is
     * scp-like too (path "22/repo"), since there's no slash before that
     * colon; only an actual "scheme://" prevents the match.
     */
    static bool is_scp_like(std::string_view input) noexcept;

    /**
     * @brief Rewrite an scp-like address to an equivalent "ssh://" URI.
     * Input that doesn't match is_scp_like() is returned unchanged.
     */
    static std::string normalize(std::string_view input);

    /**
     * @brief Parse `input` - scp-like or already a normal URI - as a URL.
     * scp-like input is normalize()d to "ssh://" first; anything else is
     * parsed as-is (so this also accepts "https://...", "ssh://...", etc.
     * unchanged).
     * @throws std::invalid_argument If the (possibly normalized) result
     * isn't a parseable URL.
     */
    explicit scp_url(std::string_view input);

    /** @brief The parsed result, as a normal url. */
    const url& as_url() const noexcept { return url_; }
    /** @brief Implicit conversion, so an scp_url can be passed anywhere a `const url&` is expected. */
    operator const url&() const noexcept { return url_; }

    /** @brief Whether `input` (as given to the constructor) was scp-like, as opposed to already a normal URI. */
    bool was_scp_like() const noexcept { return was_scp_like_; }

   private:
    url url_;
    bool was_scp_like_;
};

/**
 * @brief Alias for scp_url. Most callers reaching for this class are
 * parsing a git remote specifically (its most common real-world use, e.g.
 * "git@github.com:user/repo.git") - scp_url itself is named for the
 * underlying address *syntax* (shared with scp/rsync/sshfs too), not tied
 * to git, so this alias exists purely so the name at a git-focused call
 * site can say what it's for.
 */
using git_url = scp_url;

/**
 * @brief Build an application/x-www-form-urlencoded query string from
 * ordered key/value pairs - the inverse of url::get_search_params()
 * (url::search_params). Matches WHATWG's own query-serialization rules,
 * verified against ada_url.replace_search_params(): a space becomes '+'
 * (not "%20"), the safe/unescaped set is ASCII alphanumeric plus
 * `* - . _` only - narrower than percent_codec::unreserved_set(), which
 * also leaves '~' unescaped; a query string does not. A repeated key
 * (multiple pairs with the same first element) writes multiple "key=value"
 * entries, in the order given - this never deduplicates or reorders.
 * @param pairs Key/value pairs, in the order they should appear.
 * @return The encoded query string (no leading '?').
 */
URLPARSER_API std::string build_search_params(const std::vector<std::pair<std::string, std::string>>& pairs);

/**
 * @brief Convenience overload: build from a url::search_params map
 * (url::get_search_params()'s return type) instead of an ordered pair
 * list. Each key's values are written out in their own vector order, but
 * the *keys* themselves follow std::unordered_map's iteration order -
 * unspecified, and not guaranteed to match the original query string's
 * key order. Use the vector<pair> overload above when order matters.
 */
URLPARSER_API std::string build_search_params(const url::search_params& params);

/**
 * @brief Convenience wrapper: url(input).normalized(). Prefer calling
 * .normalized() directly on a url you already have parsed - this just
 * parses one and immediately normalizes it, so it's no faster than doing
 * that yourself, only more convenient for a one-off string-in/string-out
 * call.
 */
inline std::string normalize(std::string_view input) { return url(input).normalized(); }

}  // namespace urlparser

/**
 * @brief Output stream operator for query_params.
 */
URLPARSER_API std::ostream& operator<<(std::ostream& os, const urlparser::query_params& dt);

/**
 * @brief Output stream operator for url.
 */
URLPARSER_API std::ostream& operator<<(std::ostream& os, const urlparser::url& dt);

/**
 * @brief Output stream operator for hostname.
 */
URLPARSER_API std::ostream& operator<<(std::ostream& os, const urlparser::hostname& dt);

/**
 * @brief Output stream operator for ipv4.
 */
URLPARSER_API std::ostream& operator<<(std::ostream& os, const urlparser::ipv4& dt);

/**
 * @brief Output stream operator for ipv6.
 */
URLPARSER_API std::ostream& operator<<(std::ostream& os, const urlparser::ipv6& dt);

/**
 * @brief Output stream operator for the host variant (hostname/ipv4/ipv6).
 */
URLPARSER_API std::ostream& operator<<(std::ostream& os, const urlparser::host& dt);

// ============================================================================
// IDNA (Internationalized Domain Names): Unicode <-> ASCII/Punycode.
// ============================================================================
namespace urlparser {

/**
 * @brief IDNA (Internationalized Domain Names in Applications) support.
 *
 * liburlparser's own host parsing is ASCII-only per RFC 3986: a Unicode
 * hostname like "café.com" is accepted (it will not throw), but it is kept
 * verbatim rather than normalized, so it will not compare equal to its
 * canonical ASCII/Punycode form "xn--caf-dma.com" even though they are the
 * same domain. This namespace closes that gap with a standalone, dependency-
 * free implementation of per-label Punycode encoding (RFC 3492) - the same
 * public algorithm ada-url/ada and every other IDNA implementation use, but
 * implemented here from scratch rather than linked against ada. See the
 * "IDNA" section of urlparser.cpp for the scope/limits of this
 * implementation (it covers well-formed, already-composed UTF-8 input - the
 * common case - but does not implement the full UTS-46 case-folding/
 * normalization pipeline).
 */
namespace idna {

/**
 * @brief Convert a UTF-8 domain (possibly containing international
 * characters) to its canonical all-ASCII form (using Punycode for any
 * non-ASCII labels). ASCII-only input, including an already-punycoded
 * domain, is returned unchanged (aside from ASCII lowercasing, which IDNA's
 * case-normalization step always applies).
 * @param utf8_domain The UTF-8-encoded domain/hostname to normalize.
 * @return The ASCII/Punycode form.
 */
URLPARSER_API std::string to_ascii(std::string_view utf8_domain);

}  // namespace idna
}  // namespace urlparser

// ============================================================================
// Percent-encoding ("quote") / percent-decoding ("unquote").
// ============================================================================
namespace urlparser {

/**
 * @brief Percent-encoding (RFC 3986 "quote") / percent-decoding ("unquote").
 *
 * liburlparser exposes path()/query()/params() as the *raw* (still
 * percent-encoded) substrings of the URL - same as the WHATWG URL standard
 * and every URL library that follows it (including ada). None of them
 * decode automatically, on purpose: it can be lossy/ambiguous to do so
 * implicitly. But unlike Python's urllib.parse (quote/unquote) or ada's
 * internal (and @private) ada::unicode::percent_encode/percent_decode,
 * liburlparser did not expose *any* public helper to do this decoding
 * explicitly - so callers had to reach for a second library just to read
 * "café" out of "caf%C3%A9". This closes that gap, implemented from scratch
 * (no external dependency): a 256-bit membership bitmap gives O(1) "does
 * this byte need encoding" checks, and both functions do a single
 * allocation sized to a conservative upper bound.
 */
namespace percent_codec {

/// A 256-bit set of bytes, used to mark which bytes are left untouched by
/// encode(). Bit `i` set means "byte value `i` is safe, do not encode it".
using character_set = std::array<uint64_t, 4>;

constexpr bool contains(const character_set& set, unsigned char c) noexcept {
    return (set[c >> 6] >> (c & 63)) & 1ULL;
}

/// RFC 3986 "unreserved" characters: A-Z a-z 0-9 - _ . ~
/// (the default safe set for encode()).
URLPARSER_API character_set unreserved_set();

/// unreserved_set() plus '/' - the common default when encoding a full path
/// component (mirrors Python's urllib.parse.quote(..., safe="/")).
URLPARSER_API character_set path_safe_set();

/**
 * @brief Percent-decode ("unquote") a string: every %XX triplet (two hex
 * digits) becomes the corresponding byte; anything that isn't a valid %XX
 * triplet (e.g. a trailing "%", or "%" followed by non-hex digits) is left
 * untouched, byte-for-byte, matching Python's urllib.parse.unquote()
 * behaviour for malformed input rather than throwing.
 */
URLPARSER_API std::string decode(std::string_view input);

/**
 * @brief Percent-encode ("quote") a string: every byte not in `safe` is
 * replaced by %XX (uppercase hex). Defaults to unreserved_set() (RFC 3986
 * unreserved characters only) when no character_set is given.
 */
URLPARSER_API std::string encode(std::string_view input,
                                 const character_set& safe = unreserved_set());

}  // namespace percent_codec
}  // namespace urlparser

// ============================================================================
// URL reference resolution ("join"): RFC 3986 §5.
// ============================================================================
namespace urlparser {

/**
 * @brief Resolve a URL reference (possibly relative) against a base URL,
 * per RFC 3986 §5 ("Reference Resolution"): the same algorithm behind
 * `new URL(ref, base)` in JavaScript / `ada_url.join_url(base, ref)` /
 * `urllib.parse.urljoin(base, ref)`.
 *
 * liburlparser had no equivalent at all before this: url::abspath() only
 * resolves '.'/'..' segments *within* a single already-parsed URL's own
 * path - it has no notion of a second, separate reference to merge in.
 * Concretely, before this a caller who had "https://example.com/a/b/c" and
 * wanted to follow a link to "../d" found in that page had nothing in
 * liburlparser to reach for.
 *
 * @param base An absolute URL (must have a scheme and, for the schemes
 * this covers, an authority - e.g. "https://example.com/a/b/c").
 * @param ref A URL reference, absolute or relative (e.g. "../d",
 * "/x", "?q=1", "#frag", or another absolute URL).
 * @return The resolved, absolute URL, or an empty string if `base` isn't
 * itself a parseable absolute URL.
 *
 * Verified against ada_url.join_url() (WHATWG-compliant) across a broad
 * randomized case set; one known, narrow divergence remains: when `base`
 * has *no* path at all (e.g. "https://example.com", not even a bare "/"),
 * this returns that path as empty, where WHATWG defaults it to "/" - a
 * liburlparser-wide URL-parsing characteristic (url::path() itself already
 * returns "" for such input), not something specific to resolve() itself,
 * so it's left as-is here rather than special-cased.
 */
URLPARSER_API std::string resolve(std::string_view base, std::string_view ref);

/**
 * @brief A host without the brackets of an IPv6 literal: "::1" for "[::1]". Any other text comes back unchanged.
 *
 * For a host that is held as text: a connection's target, a `Host:` value, a `no_proxy` entry; for the host of a url, `bare_host(u.host_text())`.
 * `host_text()` is the raw text and keeps the brackets. The brackets belong to the URL syntax
 * (a `Host:` header and a rebuilt URL need them), not to the address: a resolver, a TLS server name and a SOCKS5 request want it
 * bare. Only a matching pair around the whole text is removed; the text is not validated, so "[example.com]" gives "example.com".
 * Returns a view into `host_text`.
 */
URLPARSER_API std::string_view bare_host(std::string_view host_text) noexcept;

/**
 * @brief `url` with `query` added to the query string it has (joined with '&'), and everything else left as it is.
 *
 * `url` has no query: `query` becomes it ("https://a.com/x" + "q=1" -> "https://a.com/x?q=1"). It has one: `query` follows it after
 * a '&' ("?a=1" + "q=1" -> "?a=1&q=1"); an empty query ("?") and one that ends in '&' take `query` as it is, so no empty parameter
 * appears. A fragment stays at the end. An empty `query` returns `url` unchanged.
 *
 * Both arguments are used as text: `url` is not parsed or validated (the first '#' starts the fragment, the first '?' before it
 * the query, the delimiters of RFC 3986 §3), and `query` is not percent-encoded: encode its names and values with
 * percent_codec::encode() or build it with build_search_params(). It is what a caller needs to put form data into a URL
 * (`curl -G -d ...`) without a url class that can be changed: url has no setters, resolve(url, "?...") would replace the query
 * instead of extending it and drop the fragment.
 */
URLPARSER_API std::string append_query(std::string_view url, std::string_view query);

}  // namespace urlparser

#ifdef _MSC_VER
#  pragma warning(pop)
#endif

#endif  // URLPARSER_H
