#include "utest.h"
#include <string>

#include "urlparser.h"

using urlparser::append_query;

// append_query(url, query) puts `query` into the query string `url` has (joined with '&'), keeps the fragment at the end
// and uses both arguments as text. Gap: url has no setters and resolve(url, "?q") replaces the query and drops the fragment.

UTEST(append_query, a_url_without_a_query_gets_one) {
    ASSERT_STREQ(append_query("https://example.com/x", "q=1").c_str(), "https://example.com/x?q=1");
    ASSERT_STREQ(append_query("https://example.com", "q=1").c_str(), "https://example.com?q=1");
    ASSERT_STREQ(append_query("https://example.com/", "a=1&b=2").c_str(), "https://example.com/?a=1&b=2");
}

UTEST(append_query, an_existing_query_is_extended_with_an_ampersand) {
    ASSERT_STREQ(append_query("https://example.com/x?a=1", "q=1").c_str(), "https://example.com/x?a=1&q=1");
    ASSERT_STREQ(append_query("https://example.com/x?a=1&b=2", "q=1").c_str(), "https://example.com/x?a=1&b=2&q=1");
}

UTEST(append_query, an_empty_query_mark_or_a_trailing_ampersand_adds_no_empty_parameter) {
    ASSERT_STREQ(append_query("https://example.com/x?", "q=1").c_str(), "https://example.com/x?q=1");
    ASSERT_STREQ(append_query("https://example.com/x?a=1&", "q=1").c_str(), "https://example.com/x?a=1&q=1");
}

UTEST(append_query, the_fragment_stays_at_the_end) {
    ASSERT_STREQ(append_query("https://example.com/x#top", "q=1").c_str(), "https://example.com/x?q=1#top");
    ASSERT_STREQ(append_query("https://example.com/x?a=1#top", "q=1").c_str(), "https://example.com/x?a=1&q=1#top");
    ASSERT_STREQ(append_query("https://example.com/x?#top", "q=1").c_str(), "https://example.com/x?q=1#top");
    // a '?' after the '#' belongs to the fragment, not to a query
    ASSERT_STREQ(append_query("https://example.com/x#a?b", "q=1").c_str(), "https://example.com/x?q=1#a?b");
}

UTEST(append_query, an_empty_query_returns_the_url_as_it_is) {
    ASSERT_STREQ(append_query("https://example.com/x?a=1#top", "").c_str(), "https://example.com/x?a=1#top");
    ASSERT_STREQ(append_query("", "").c_str(), "");
}

UTEST(append_query, both_arguments_are_text_and_nothing_is_encoded_or_checked) {
    ASSERT_STREQ(append_query("https://example.com/x", "q=a+b%20c").c_str(), "https://example.com/x?q=a+b%20c");
    ASSERT_STREQ(append_query("not a url", "q=1").c_str(), "not a url?q=1");
    ASSERT_STREQ(append_query("", "q=1").c_str(), "?q=1");
}
