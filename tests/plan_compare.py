"""Compare JSON trees and report the path of the first mismatch."""

from decimal import Decimal


def assert_almost_equal(actual, expected, *, atol=0.01, path="$"):
    if isinstance(actual, dict) and isinstance(expected, dict):
        assert actual.keys() == expected.keys(), (
            f"{path}: differing keys {actual.keys() ^ expected.keys()}"
        )
        for key in expected:
            assert_almost_equal(actual[key], expected[key], atol=atol, path=f"{path}.{key}")
    elif isinstance(actual, list) and isinstance(expected, list):
        assert len(actual) == len(expected), f"{path}: length {len(actual)} != {len(expected)}"
        for i, (a, e) in enumerate(zip(actual, expected, strict=True)):
            assert_almost_equal(a, e, atol=atol, path=f"{path}[{i}]")
    elif type(actual) in (int, float) and type(expected) in (int, float):
        assert abs(Decimal(str(actual)) - Decimal(str(expected))) <= Decimal(str(atol)), (
            f"{path}: {actual} != {expected}"
        )
    else:
        assert type(actual) is type(expected) and actual == expected, (
            f"{path}: {actual!r} != {expected!r}"
        )
