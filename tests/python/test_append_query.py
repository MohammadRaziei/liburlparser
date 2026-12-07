#!/bin/python3
from __future__ import annotations

import pytest

from liburlparser import append_query

# append_query(url, query): `query` goes into the query string `url` has (joined with '&'), the fragment stays at the end,
# both arguments are used as text.

CASES = [
    ("https://example.com/x", "q=1", "https://example.com/x?q=1"),
    ("https://example.com", "q=1", "https://example.com?q=1"),
    ("https://example.com/x?a=1", "q=1", "https://example.com/x?a=1&q=1"),
    ("https://example.com/x?", "q=1", "https://example.com/x?q=1"),
    ("https://example.com/x?a=1&", "q=1", "https://example.com/x?a=1&q=1"),
    ("https://example.com/x#top", "q=1", "https://example.com/x?q=1#top"),
    ("https://example.com/x?a=1#top", "q=1", "https://example.com/x?a=1&q=1#top"),
    ("https://example.com/x#a?b", "q=1", "https://example.com/x?q=1#a?b"),
    ("https://example.com/x?a=1#top", "", "https://example.com/x?a=1#top"),
    ("https://example.com/x", "q=a+b%20c", "https://example.com/x?q=a+b%20c"),
    ("not a url", "q=1", "not a url?q=1"),
]


@pytest.mark.parametrize("url, query, expected", CASES)
def test_append_query(url, query, expected):
    assert append_query(url, query) == expected
