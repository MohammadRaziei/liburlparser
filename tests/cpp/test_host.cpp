#include "utest.h"
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <variant>
#include <vector>

#include "urlparser.h"
#include "conftest.h"



struct HostData : public BaseData{
    std::string url;
    bool ignore_www;
    std::string host;
    std::string subdomain;
    std::string domain;
    std::string domain_name;
    std::string suffix;

    std::string toString() const{
        std::stringstream ss;
        ss << std::boolalpha;
        ss << "{" << "url: " << url << ", ignore_www: " << ignore_www
            << ", host: " << host << ", subdomain: " << subdomain
            << ", domain: " << domain << ", domain_name: " << domain_name
            << ", suffix: " << suffix << "}";
        return ss.str();
    }
};


std::vector<HostData> load_host_data(const std::string& filename) {
    std::vector<HostData> host_data_list;
    std::ifstream f(filename);
    std::string line;
    std::getline(f, line); // Skip the header line
    while (std::getline(f, line)) {
        std::istringstream ss(line);
        HostData host_data;
        std::string ignore_www;
        std::getline(ss, host_data.url, ',');
        std::getline(ss, ignore_www, ',');
        std::getline(ss, host_data.host, ',');
        std::getline(ss, host_data.subdomain, ',');
        std::getline(ss, host_data.domain, ',');
        std::getline(ss, host_data.domain_name, ',');
        std::getline(ss, host_data.suffix);
        host_data.ignore_www = ignore_www == "True";
        host_data_list.push_back(host_data);
    }
    return host_data_list;
}


// Runs all field checks for a single CSV row. Non-fatal (EXPECT_*) so every
// mismatched field is reported, not just the first one. Every row in
// host_data.csv is a domain name (see tests/data/host_data.csv), so
// from_url() always lands on the hostname alternative.
static void check_host_row(int *utest_result, const HostData& host_data) {
    urlparser::hostname host = urlparser::hostname::from_url(host_data.url, host_data.ignore_www);
    EXPECT_STREQ(host.str().c_str(), host_data.host.c_str());
    EXPECT_STREQ(host.subdomain().c_str(), host_data.subdomain.c_str());
    EXPECT_STREQ(host.domain().c_str(), host_data.domain.c_str());
    EXPECT_STREQ(host.domain_name().c_str(), host_data.domain_name.c_str());
    EXPECT_STREQ(host.suffix().c_str(), host_data.suffix.c_str());
}

#ifndef URLPARSER_TEST_NO_PSL  // these need the embedded Public Suffix List (URLPARSER_PSL=ON)
UTEST(CSVHostTest, CheckPSLisLoaded){
    ASSERT_TRUE(urlparser::psl::instance().is_loaded());
}

UTEST(CSVHostTest, HostDataInput) {
    const std::vector<HostData> rows = load_host_data(makeAbsolutePath("data/host_data.csv"));
    for (size_t i = 0; i < rows.size(); ++i) {
        const HostData& row = rows[i];
        int row_result = 0;
        check_host_row(&row_result, row);
        if (row_result) {
            UTEST_PRINTF("  ^ failed on row %zu: %s\n", i, row.toString().c_str());
            *utest_result = 1;
        }
    }
}
#endif  // URLPARSER_TEST_NO_PSL

// --- str()/full_domain(): the PSL-free fast path -------------------------

UTEST(HostTest, StrEqualsFulldomain) {
    urlparser::hostname host("www.example.com");
    EXPECT_STREQ(host.str().c_str(), host.full_domain().c_str());
}

UTEST(HostTest, FulldomainWithoutIgnoreWwwKeepsWww) {
    urlparser::hostname host("www.example.com", false);
    EXPECT_STREQ(host.full_domain().c_str(), "www.example.com");
}

UTEST(HostTest, FulldomainWithIgnoreWwwStripsWww) {
    urlparser::hostname host("www.example.com", true);
    EXPECT_STREQ(host.full_domain().c_str(), "example.com");
}

// --- operator==: value equality (hostname-vs-hostname and hostname-vs-string) -

UTEST(HostTest, EqualityComparesByValue) {
    urlparser::hostname a("example.com");
    urlparser::hostname b("example.com");
    urlparser::hostname c("other.com");
    EXPECT_TRUE(a == b);
    EXPECT_FALSE(a == c);
    EXPECT_TRUE(a == std::string("example.com"));
    EXPECT_FALSE(a == std::string("other.com"));
}

UTEST(HostTest, CopyIsIndependentValue) {
    urlparser::hostname original("www.example.co.uk", true);
    urlparser::hostname copy = original;
    EXPECT_TRUE(original == copy);
    // Force the lazy PSL-dependent split on the copy only.
    (void)copy.suffix();
    EXPECT_STREQ(original.suffix().c_str(), copy.suffix().c_str());
    EXPECT_STREQ(original.domain().c_str(), copy.domain().c_str());
}

UTEST(HostTest, DefaultConstructedHostIsEmpty) {
    urlparser::hostname host;
    EXPECT_STREQ(host.str().c_str(), "");
    EXPECT_STREQ(host.domain().c_str(), "");
    EXPECT_STREQ(host.suffix().c_str(), "");
}

// --- from_url(std::string&&) overload: same result as the const& overload -

UTEST(HostTest, FromUrlRvalueOverloadMatchesLvalueOverload) {
    const std::string url = "http://mohammad:123@www.google.com/about";  // NOSONAR: URL parser test data, not a real credential

    urlparser::hostname from_lvalue = urlparser::hostname::from_url(url, true);
    urlparser::hostname from_rvalue = urlparser::hostname::from_url(std::string(url), true);

    EXPECT_TRUE(from_lvalue == from_rvalue);
    EXPECT_STREQ(from_lvalue.str().c_str(), from_rvalue.str().c_str());
}

UTEST(HostTest, ExtractHostRvalueOverloadMatchesViewOverload) {
    const std::string url = "https://user@sub.example.co.uk:8080/path?q=1";

    std::string from_view = urlparser::url::extract_host(url);
    std::string from_rvalue = urlparser::url::extract_host(std::string(url));

    EXPECT_STREQ(from_view.c_str(), from_rvalue.c_str());
}

// --- extract_host()/from_url(): host boundary must agree with url::url() -

// Regression test: extract_host() used to find its end-of-host boundary
// with find_first_of("?/", pos), which doesn't know about ':' (port) or '#'
// (fragment) at all. So a URL with an explicit port had its port digits
// silently glued onto the returned host string, and everything downstream
// (suffix/domain/subdomain, computed from that polluted string) came out
// wrong too - all while url::url()'s own, separately-written parser handled
// the exact same input correctly. Both now share one scan_authority() so
// they can't drift apart like that again.
UTEST(HostTest, ExtractHostStripsPort) {
    EXPECT_STREQ(
        urlparser::url::extract_host("https://www.example.com:8080/path").c_str(),
        "www.example.com");
}

UTEST(HostTest, ExtractHostStopsAtFragmentWithNoPath) {
    // No '/' or '?' at all - only a '#' - previously fell through to
    // "end of string", swallowing the fragment into the host.
    EXPECT_STREQ(urlparser::url::extract_host("https://example.com#frag").c_str(),
                 "example.com");
}

UTEST(HostTest, ExtractHostDoesNotConfusePortWithUserinfoColon) {
    // The userinfo itself contains a ':' (user:pass@...); that must not be
    // mistaken for the port separator that comes later, after the '@'.
    EXPECT_STREQ(
        urlparser::url::extract_host("https://user:pass@host.example.com:80/x").c_str(),
        "host.example.com");
}

// Regression test: an IPv6 literal's own colons must not be mistaken for
// the port separator either - that's exactly why URLs bracket them.
UTEST(HostTest, ExtractHostDoesNotConfusePortWithIPv6Colons) {
    EXPECT_STREQ(
        urlparser::url::extract_host("http://[2001:db8::1]:8080/x").c_str(),
        "[2001:db8::1]");
}

UTEST(HostTest, FromUrlWithPortMatchesFullUrlParserForDomainAndSuffix) {
    const std::string full_url =
        "https://m.raziei:1234@www.ee.aut.ac.ir:80/home?o=10&k=v#frag";  // NOSONAR: URL parser test data, not a real credential

    urlparser::hostname h = urlparser::hostname::from_url(full_url, true);
    const auto* u_host = urlparser::url(full_url, true).host().try_hostname();
    ASSERT_TRUE(u_host != nullptr);
    EXPECT_STREQ(h.str().c_str(), u_host->str().c_str());
    EXPECT_STREQ(h.suffix().c_str(), u_host->suffix().c_str());
    EXPECT_STREQ(h.domain().c_str(), u_host->domain().c_str());
    EXPECT_STREQ(h.subdomain().c_str(), u_host->subdomain().c_str());
}

// --- version class --------------------------------------------------------

UTEST(VersionTest, MatchesVersionMacros) {
    EXPECT_EQ(urlparser::version::major(), (unsigned int)URLPARSER_VERSION_MAJOR);
    EXPECT_EQ(urlparser::version::minor(), (unsigned int)URLPARSER_VERSION_MINOR);
    EXPECT_EQ(urlparser::version::patch(), (unsigned int)URLPARSER_VERSION_PATCH);
    EXPECT_STREQ(std::string(urlparser::version::string()).c_str(), URLPARSER_VERSION_STRING);
}

#ifndef URLPARSER_TEST_NO_PSL  // these need the embedded Public Suffix List (URLPARSER_PSL=ON)

// --- PSL reload: load_from_string should take effect immediately -------

UTEST(HostTest, LoadPslFromStringChangesFutureLookups) {
    // A minimal, deliberately different PSL: only "co.uk" (not "com") is a
    // registered multi-level suffix here, so "example.com" now resolves
    // with "com" as a plain single-level suffix (which it already was),
    // but "example.co.uk" must now resolve suffix="co.uk", domain="example" -
    // the same as the real PSL would give, just confirming a reload of the
    // *same* content round-trips correctly (we restore the real PSL right
    // after, so we don't leak this into other tests).
    urlparser::hostname before("example.co.uk");
    const std::string suffix_before = before.suffix();

    urlparser::psl::instance().load_from_string("uk\nco.uk\n");
    urlparser::hostname after("example.co.uk");
    EXPECT_STREQ(after.suffix().c_str(), "co.uk");

    // Restore the real PSL so later tests in this binary aren't affected.
    urlparser::psl::instance().load_from_path(makeAbsolutePath("../src/public_suffix_list.dat"));
    urlparser::hostname restored("example.co.uk");
    EXPECT_STREQ(restored.suffix().c_str(), suffix_before.c_str());
}

// --- urlparser::psl: the real, singleton PSL matcher --------------------

UTEST(PslTest, IsLoadedAndSourceUrl) {
    auto& p = urlparser::psl::instance();
    EXPECT_TRUE(p.is_loaded());
    EXPECT_TRUE(!p.source_url().empty());
}

UTEST(PslTest, InstanceIsATrueSingleton) {
    EXPECT_TRUE(&urlparser::psl::instance() == &urlparser::psl::instance());
}

UTEST(PslTest, IsSuffixRecognizesRealEntries) {
    auto& p = urlparser::psl::instance();
    EXPECT_TRUE(p.is_suffix("com"));
    EXPECT_TRUE(p.is_suffix("co.uk"));
    EXPECT_TRUE(p.is_suffix("com.au"));
    EXPECT_TRUE(p.is_suffix("github.io"));
}

UTEST(PslTest, IsSuffixRejectsNonSuffixes) {
    auto& p = urlparser::psl::instance();
    EXPECT_FALSE(p.is_suffix("comm"));            // made-up word, not a real TLD
    EXPECT_FALSE(p.is_suffix("example.com"));     // a full domain, not a suffix itself
    EXPECT_FALSE(p.is_suffix(""));
}

UTEST(PslTest, IsSuffixIsCaseInsensitive) {
    auto& p = urlparser::psl::instance();
    EXPECT_TRUE(p.is_suffix("COM"));
    EXPECT_TRUE(p.is_suffix("Co.Uk"));
}

// Regression/consistency test: hostname::suffix()'s fallback for an
// unrecognized single-label TLD (see ensure_parsed()) returns that label
// as a best-effort guess even though it isn't a real, listed suffix -
// is_suffix() must not be fooled by that fallback into reporting true.
UTEST(PslTest, IsSuffixDistinguishesFromSuffixFallbackGuess) {
    auto& p = urlparser::psl::instance();
    urlparser::hostname h("google.comm");
    EXPECT_STREQ(h.suffix().c_str(), "comm");
    EXPECT_FALSE(p.is_suffix(h.suffix()));
}

UTEST(PslTest, SuffixOfMatchesHostnameSuffix) {
    auto& p = urlparser::psl::instance();
    EXPECT_STREQ(p.suffix_of("example.co.uk").c_str(), "co.uk");
    urlparser::hostname h("example.co.uk");
    EXPECT_STREQ(p.suffix_of("example.co.uk").c_str(), h.suffix().c_str());
}

#else  // URLPARSER_TEST_NO_PSL

// --- built with URLPARSER_PSL=OFF -------------------------------------

UTEST(NoPslTest, NothingIsLoadedAndSuffixIsTheLastLabel) {
    EXPECT_FALSE(urlparser::psl::instance().is_loaded());
    EXPECT_FALSE(urlparser::url::is_psl_loaded());
    // Without a list every host falls back to "the last label is the suffix".
    urlparser::hostname h("www.example.co.uk");
    EXPECT_STREQ(h.suffix().c_str(), "uk");
    EXPECT_STREQ(h.str().c_str(), "www.example.co.uk");
}

#endif  // URLPARSER_TEST_NO_PSL

// --- ipv4 ------------------------------------------------------------------

UTEST(Ipv4Test, ConstructAndStrRoundTrip) {
    urlparser::ipv4 a("192.168.1.1");
    EXPECT_STREQ(a.str().c_str(), "192.168.1.1");
}

UTEST(Ipv4Test, ToUint32AndBack) {
    urlparser::ipv4 a("192.168.1.1");
    EXPECT_EQ(a.to_uint32(), 0xC0A80101u);
    auto b = urlparser::ipv4::from_uint32(0x08080808u);
    EXPECT_STREQ(b.str().c_str(), "8.8.8.8");
}

UTEST(Ipv4Test, IsValidRejectsGarbageAndHostnames) {
    EXPECT_TRUE(urlparser::ipv4::is_valid("1.2.3.4"));
    EXPECT_FALSE(urlparser::ipv4::is_valid("www.example.com"));
    EXPECT_FALSE(urlparser::ipv4::is_valid(""));
    EXPECT_FALSE(urlparser::ipv4::is_valid("1.2.3.4.5"));
    EXPECT_FALSE(urlparser::ipv4::is_valid("999.1.1.1"));
}

// Only a strict dotted quad is IPv4. Windows' own parser (WSAStringToAddress)
// also takes shorthand, leading zeros and hex/octal parts, inet_pton does not;
// the answer must be the same on every platform.
UTEST(Ipv4Test, IsValidIsStrictDottedQuad) {
    EXPECT_TRUE(urlparser::ipv4::is_valid("0.0.0.0"));
    EXPECT_TRUE(urlparser::ipv4::is_valid("255.255.255.255"));
    EXPECT_TRUE(urlparser::ipv4::is_valid("10.0.0.1"));
    EXPECT_TRUE(urlparser::ipv4::is_valid("192.168.100.200"));

    // Shorthand and integer forms.
    EXPECT_FALSE(urlparser::ipv4::is_valid("1"));
    EXPECT_FALSE(urlparser::ipv4::is_valid("1.2"));
    EXPECT_FALSE(urlparser::ipv4::is_valid("1.2.3"));
    EXPECT_FALSE(urlparser::ipv4::is_valid("2130706433"));
    // Leading zeros (octal in some parsers).
    EXPECT_FALSE(urlparser::ipv4::is_valid("01.2.3.4"));
    EXPECT_FALSE(urlparser::ipv4::is_valid("1.2.3.04"));
    EXPECT_FALSE(urlparser::ipv4::is_valid("00.0.0.0"));
    EXPECT_FALSE(urlparser::ipv4::is_valid("127.0.0.001"));
    // Hex parts.
    EXPECT_FALSE(urlparser::ipv4::is_valid("0x7f.1"));
    EXPECT_FALSE(urlparser::ipv4::is_valid("0x7f.0.0.1"));
    EXPECT_FALSE(urlparser::ipv4::is_valid("0x7f000001"));
    // Range and length of an octet.
    EXPECT_FALSE(urlparser::ipv4::is_valid("256.0.0.1"));
    EXPECT_FALSE(urlparser::ipv4::is_valid("1.2.3.1000"));
    EXPECT_FALSE(urlparser::ipv4::is_valid("1.2.3.-4"));
    EXPECT_FALSE(urlparser::ipv4::is_valid("+1.2.3.4"));
    // Separators and stray characters.
    EXPECT_FALSE(urlparser::ipv4::is_valid(".1.2.3"));
    EXPECT_FALSE(urlparser::ipv4::is_valid("1..2.3"));
    EXPECT_FALSE(urlparser::ipv4::is_valid("1.2.3."));
    EXPECT_FALSE(urlparser::ipv4::is_valid(" 1.2.3.4"));
    EXPECT_FALSE(urlparser::ipv4::is_valid("1.2.3.4 "));
    EXPECT_FALSE(urlparser::ipv4::is_valid("1.2.3.4\n"));
    EXPECT_FALSE(urlparser::ipv4::is_valid("1.2.3.4/24"));
    EXPECT_FALSE(urlparser::ipv4::is_valid("1.2.3.4:80"));
    // An IPv4-mapped IPv6 text is not an IPv4 address.
    EXPECT_FALSE(urlparser::ipv4::is_valid("::ffff:1.2.3.4"));
}

UTEST(Ipv4Test, ConstructorThrowsOnNonStrictForms) {
    for (const char* bad : {"1.2.3", "01.2.3.4", "0x7f.1", "256.0.0.1"}) {
        bool threw = false;
        try { urlparser::ipv4 a(bad); (void)a; }
        catch (const std::invalid_argument&) { threw = true; }
        EXPECT_TRUE(threw);
    }
}

UTEST(Ipv4Test, ConstructorThrowsOnGarbage) {
    bool threw = false;
    try { urlparser::ipv4 bad("not-an-ip"); (void)bad; }
    catch (const std::invalid_argument&) { threw = true; }
    EXPECT_TRUE(threw);
}

UTEST(Ipv4Test, FromUrlExtractsAndConstructs) {
    auto a = urlparser::ipv4::from_url("http://192.168.1.5:8080/x");
    EXPECT_STREQ(a.str().c_str(), "192.168.1.5");
}

UTEST(Ipv4Test, FromUrlThrowsWhenHostIsNotIpv4) {
    bool threw = false;
    try { (void)urlparser::ipv4::from_url("http://example.com/x"); }
    catch (const std::invalid_argument&) { threw = true; }
    EXPECT_TRUE(threw);
}

UTEST(Ipv4Test, IncrementDecrementWrapAround) {
    urlparser::ipv4 a("255.255.255.255");
    ++a;
    EXPECT_STREQ(a.str().c_str(), "0.0.0.0");
    --a;
    EXPECT_STREQ(a.str().c_str(), "255.255.255.255");

    urlparser::ipv4 b("0.0.0.0");
    --b;
    EXPECT_STREQ(b.str().c_str(), "255.255.255.255");
}

UTEST(Ipv4Test, PlusEqualsMinusEqualsAcrossOctetBoundary) {
    urlparser::ipv4 a("10.0.0.0");
    a += 256;
    EXPECT_STREQ(a.str().c_str(), "10.0.1.0");
    a -= 512;
    EXPECT_STREQ(a.str().c_str(), "9.255.255.0");
}

UTEST(Ipv4Test, MinusInt64MinDoesNotCrash) {
    // Edge case: negating INT64_MIN as a signed int64_t is undefined
    // behavior; operator-= must compute this without ever doing that.
    urlparser::ipv4 a("1.2.3.4");
    a -= INT64_MIN;
    (void)a.str();  // just must not crash/UB; exact wraparound value isn't the point here
}

UTEST(Ipv4Test, FreeOperatorsAndDistance) {
    urlparser::ipv4 a("1.2.3.4");
    auto b = a + 1;
    EXPECT_STREQ(b.str().c_str(), "1.2.3.5");
    EXPECT_EQ(b - a, 1);
}

UTEST(Ipv4Test, Comparisons) {
    EXPECT_TRUE(urlparser::ipv4("1.0.0.0") < urlparser::ipv4("2.0.0.0"));
    EXPECT_TRUE(urlparser::ipv4("1.0.0.0") == urlparser::ipv4("1.0.0.0"));
}

// --- ipv6 ------------------------------------------------------------------

UTEST(Ipv6Test, ConstructBracketedAndBareAgree) {
    urlparser::ipv6 a("[2001:db8::1]");
    urlparser::ipv6 b("2001:db8::1");
    EXPECT_TRUE(a == b);
    EXPECT_STREQ(a.str().c_str(), "2001:db8::1");
}

UTEST(Ipv6Test, IsValidRejectsGarbageAndIPv4) {
    EXPECT_TRUE(urlparser::ipv6::is_valid("::1"));
    EXPECT_TRUE(urlparser::ipv6::is_valid("[::1]"));
    EXPECT_FALSE(urlparser::ipv6::is_valid("192.168.1.1"));
    EXPECT_FALSE(urlparser::ipv6::is_valid("not-an-ip"));
}

UTEST(Ipv6Test, ConstructorThrowsOnGarbage) {
    bool threw = false;
    try { urlparser::ipv6 bad("not-an-ip"); (void)bad; }
    catch (const std::invalid_argument&) { threw = true; }
    EXPECT_TRUE(threw);
}

UTEST(Ipv6Test, FromUrlExtractsAndConstructs) {
    auto a = urlparser::ipv6::from_url("http://[2001:db8::1]:8080/x");
    EXPECT_STREQ(a.str().c_str(), "2001:db8::1");
}

UTEST(Ipv6Test, FromUrlThrowsWhenHostIsNotIpv6) {
    bool threw = false;
    try { (void)urlparser::ipv6::from_url("http://example.com/x"); }
    catch (const std::invalid_argument&) { threw = true; }
    EXPECT_TRUE(threw);
}

UTEST(Ipv6Test, IncrementWrapsAcross64BitBoundary) {
    urlparser::ipv6 a("::");
    ++a;
    EXPECT_STREQ(a.str().c_str(), "::1");

    urlparser::ipv6 b("::");
    --b;
    EXPECT_STREQ(b.str().c_str(), "ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff");

    // Carry must propagate from the low 64 bits into the high 64 bits.
    auto c = urlparser::ipv6::from_uint64_pair(0, 0xFFFFFFFFFFFFFFFFull);
    ++c;
    EXPECT_EQ(c.high64(), 1u);
    EXPECT_EQ(c.low64(), 0u);
}

UTEST(Ipv6Test, MinusInt64MinDoesNotCrash) {
    urlparser::ipv6 a("::1");
    a -= INT64_MIN;
    (void)a.str();
}

UTEST(Ipv6Test, HighLowRoundTrip) {
    auto a = urlparser::ipv6::from_uint64_pair(0x2001'0db8'0000'0000ull, 0x1ull);
    EXPECT_EQ(a.high64(), 0x2001'0db8'0000'0000ull);
    EXPECT_EQ(a.low64(), 0x1ull);
}

// --- host: hostname/ipv4/ipv6, wrapped in a uniform, ergonomic API ---------

UTEST(HostTest2, ConstructorClassifiesDomainIPv4AndIPv6) {
    EXPECT_TRUE(urlparser::host("example.com").is_hostname());
    EXPECT_TRUE(urlparser::host("192.0.2.1").is_ipv4());
    EXPECT_TRUE(urlparser::host("[::1]").is_ipv6());
}

UTEST(HostTest2, IsIpIsTrueForBothIpFamiliesOnly) {
    EXPECT_FALSE(urlparser::host("example.com").is_ip());
    EXPECT_TRUE(urlparser::host("192.0.2.1").is_ip());
    EXPECT_TRUE(urlparser::host("[::1]").is_ip());
}

UTEST(HostTest2, RvalueConstructorMatchesViewConstructor) {
    const std::string text = "example.com";
    urlparser::host a(text);
    urlparser::host b((std::string(text)));
    EXPECT_TRUE(a.is_hostname() && b.is_hostname());
    EXPECT_TRUE(a.get_hostname() == b.get_hostname());
}

UTEST(HostTest2, GetThrowsOnWrongAlternative) {
    urlparser::host h("example.com");
    bool threw = false;
    try { (void)h.get_ipv4(); }
    catch (const std::bad_variant_access&) { threw = true; }
    EXPECT_TRUE(threw);
}

UTEST(HostTest2, TryReturnsNullptrOnWrongAlternative) {
    urlparser::host h("192.168.1.1");
    EXPECT_TRUE(h.try_ipv4() != nullptr);
    EXPECT_TRUE(h.try_hostname() == nullptr);
    EXPECT_TRUE(h.try_ipv6() == nullptr);
}

UTEST(HostTest2, WrapConstructsFromConcreteTypes) {
    urlparser::host from_hostname = urlparser::host::wrap(urlparser::hostname("example.com"));
    urlparser::host from_ipv4 = urlparser::host::wrap(urlparser::ipv4("1.2.3.4"));
    urlparser::host from_ipv6 = urlparser::host::wrap(urlparser::ipv6("::1"));
    EXPECT_TRUE(from_hostname.is_hostname());
    EXPECT_TRUE(from_ipv4.is_ipv4());
    EXPECT_TRUE(from_ipv6.is_ipv6());
}

UTEST(HostTest2, FromUrlExtractsAndClassifies) {
    auto a = urlparser::host::from_url("http://192.168.1.1:8080/x");
    EXPECT_TRUE(a.is_ipv4());
    EXPECT_STREQ(a.str().c_str(), "192.168.1.1");

    auto b = urlparser::host::from_url("https://www.example.com/x", true);
    EXPECT_TRUE(b.is_hostname());
    EXPECT_STREQ(b.str().c_str(), "example.com");
}

UTEST(HostTest2, FromUrlIPv6WithPortIsClassifiedCorrectly) {
    auto a = urlparser::host::from_url("http://[2001:db8::1]:8080/x");
    EXPECT_TRUE(a.is_ipv6());
    EXPECT_STREQ(a.str().c_str(), "2001:db8::1");
}

// host::str() must work uniformly across all three alternatives - this is
// exactly what the README's C++ example demonstrates (h.str() without a
// try_*/get_*/visit).
UTEST(HostTest2, StrWorksForHostnameIpv4AndIpv6) {
    urlparser::host h1 = urlparser::host::wrap(urlparser::hostname("example.com"));
    urlparser::host h2 = urlparser::host::wrap(urlparser::ipv4("192.168.1.1"));
    urlparser::host h3 = urlparser::host::wrap(urlparser::ipv6("::1"));
    EXPECT_STREQ(h1.str().c_str(), "example.com");
    EXPECT_STREQ(h2.str().c_str(), "192.168.1.1");
    EXPECT_STREQ(h3.str().c_str(), "::1");
}

UTEST(HostTest2, VariantAccessorWorksWithStdVisitAndStdGetIf) {
    urlparser::host h("8.8.8.8");
    // .variant() is the escape hatch for callers who want std::visit/
    // std::get_if directly instead of the named is_*/get_*/try_* methods.
    EXPECT_TRUE(std::holds_alternative<urlparser::ipv4>(h.variant()));
    EXPECT_TRUE(std::get_if<urlparser::ipv4>(&h.variant()) != nullptr);
    std::string visited = std::visit([](const auto& v) -> std::string { return v.str(); }, h.variant());
    EXPECT_STREQ(visited.c_str(), "8.8.8.8");
}

UTEST(HostTest2, EqualityComparesByValue) {
    EXPECT_TRUE(urlparser::host("example.com") == urlparser::host("example.com"));
    EXPECT_TRUE(urlparser::host("example.com") != urlparser::host("other.com"));
    EXPECT_TRUE(urlparser::host("1.2.3.4") != urlparser::host("example.com"));
}

// --- url::host(): returns the classified host, not just a hostname --------

UTEST(UrlHostTest, DomainUrlHoldsHostname) {
    urlparser::url u("https://www.example.com/x", true);
    EXPECT_TRUE(u.host().is_hostname());
}

UTEST(UrlHostTest, IPv4UrlHoldsIpv4NotGarbagePsl) {
    // Regression test: before hostname/ipv4/ipv6 were split, an IPv4 host
    // was run through PSL matching as if it were a domain name, so
    // "192.168.1.1" produced suffix()="1", domain()="1", subdomain()=
    // "192.168" - nonsense. Now it's simply not a hostname at all.
    urlparser::url u("http://192.168.1.1/path", false);
    const auto* v4 = u.host().try_ipv4();
    ASSERT_TRUE(v4 != nullptr);
    EXPECT_STREQ(v4->str().c_str(), "192.168.1.1");
}

UTEST(UrlHostTest, IPv6UrlHoldsIpv6) {
    urlparser::url u("http://[2001:db8::1]:8080/x", false);
    const auto* v6 = u.host().try_ipv6();
    ASSERT_TRUE(v6 != nullptr);
    EXPECT_STREQ(v6->str().c_str(), "2001:db8::1");
}
