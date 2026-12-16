#!/usr/bin/env python3
# Copyright (c) 2026 The Bitcoin Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.

"""Verify ENABLE_WALLET=OFF source exclusions in CMakeLists.txt stay accurate."""

from pathlib import Path
import re
import unittest


REPO_ROOT = Path(__file__).resolve().parents[2]
CMAKELISTS = REPO_ROOT / "CMakeLists.txt"
QML_ROOT = REPO_ROOT / "qml"

NO_WALLET_BLOCK_RE = re.compile(r"if\(NOT ENABLE_WALLET\)(.*?)endif\(\)", re.S)
EXCLUDE_REGEX_RE = re.compile(r'EXCLUDE REGEX "([^"]+)"')
INCLUDE_RE = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]')
IF_DIRECTIVE_RE = re.compile(r'^\s*#\s*(if|ifdef|ifndef)\b(.*)$')
ELIF_DIRECTIVE_RE = re.compile(r'^\s*#\s*elif\b(.*)$')
ELSE_DIRECTIVE_RE = re.compile(r'^\s*#\s*else\b')
ENDIF_DIRECTIVE_RE = re.compile(r'^\s*#\s*endif\b')


def _is_wallet_guard(directive: str, expr: str) -> bool:
    if directive == "ifdef":
        return expr.strip().split()[0] == "ENABLE_WALLET" if expr.strip() else False
    if directive == "if":
        return bool(re.search(r'\bENABLE_WALLET\b', expr)) and "!defined" not in expr and "!ENABLE_WALLET" not in expr
    return False


def unguarded_wallet_includes(source: str, exclusions):
    stack = []
    unguarded = []
    for lineno, line in enumerate(source.splitlines(), 1):
        m_if = IF_DIRECTIVE_RE.match(line)
        if m_if:
            stack.append(_is_wallet_guard(m_if.group(1), m_if.group(2)))
            continue
        m_elif = ELIF_DIRECTIVE_RE.match(line)
        if m_elif:
            if stack:
                stack[-1] = _is_wallet_guard("if", m_elif.group(1))
            continue
        if ELSE_DIRECTIVE_RE.match(line):
            if stack:
                stack[-1] = False
            continue
        if ENDIF_DIRECTIVE_RE.match(line):
            if stack:
                stack.pop()
            continue
        m_inc = INCLUDE_RE.match(line)
        if not m_inc:
            continue
        inc = m_inc.group(1)
        is_wallet_inc = inc.startswith(("interfaces/wallet.h", "wallet/")) or any(
            rx.search(inc) for _, rx in exclusions
        )
        if is_wallet_inc and not any(stack):
            unguarded.append(f"L{lineno}:{inc}")
    return unguarded


def cmake_regex_to_python(pattern: str) -> re.Pattern:
    return re.compile(pattern.replace("\\\\", "\\"))


def load_exclusions():
    text = CMAKELISTS.read_text(encoding="utf-8")
    match = NO_WALLET_BLOCK_RE.search(text)
    if not match:
        raise AssertionError("Missing if(NOT ENABLE_WALLET) block in CMakeLists.txt")
    raw_patterns = EXCLUDE_REGEX_RE.findall(match.group(1))
    return [(raw, cmake_regex_to_python(raw)) for raw in raw_patterns]


def qml_cpp_and_headers():
    files = sorted(list(QML_ROOT.rglob("*.cpp")) + list(QML_ROOT.rglob("*.h")))
    return [p.relative_to(REPO_ROOT).as_posix() for p in files]


class CMakeWalletGuardTests(unittest.TestCase):
    def test_no_stale_wallet_exclusion_regexes(self):
        exclusions = load_exclusions()
        files = qml_cpp_and_headers()
        stale = [raw for raw, rx in exclusions if not any(rx.search(path) for path in files)]
        self.assertEqual(stale, [], f"Stale ENABLE_WALLET=OFF EXCLUDE REGEX entries: {stale}")

    def test_no_unguarded_wallet_includes_when_wallet_disabled(self):
        exclusions = load_exclusions()
        files = qml_cpp_and_headers()
        offenders = []
        for rel in files:
            if rel.endswith(("androidnotifier.cpp", "androidnotifier.h")) or "/test/" in rel:
                continue
            if any(rx.search(rel) for _, rx in exclusions):
                continue
            source = (REPO_ROOT / rel).read_text(encoding="utf-8", errors="ignore")
            bad = unguarded_wallet_includes(source, exclusions)
            if bad:
                offenders.append(f"{rel} ({', '.join(bad)})")
        self.assertEqual(
            offenders,
            [],
            f"Wallet headers/sources missing ENABLE_WALLET guard or CMakeLists.txt exclusion: {offenders}",
        )


if __name__ == "__main__":
    unittest.main()
