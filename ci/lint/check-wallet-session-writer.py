#!/usr/bin/env python3
# Copyright (c) 2026 The Bitcoin Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.

"""Enforce the QML execution and Session single-writer contract (doc/architecture.md).

Rules enforced under qml/:
1. Session::borrow() is restricted to qml/walletopening.{h,cpp} (cleanup/internal);
   open-wallet models must route through Session::perform(), Session::read(), or
   Session::withWallet() on the owning WalletStrand.
2. Owned interfaces::Wallet smart pointers (unique_ptr, shared_ptr, weak_ptr),
   stored raw pointers, stored interfaces::Wallet& references, and
   std::reference_wrapper<interfaces::Wallet> are restricted to Session
   (qml/walletopening.*), pre-session setup/lifecycle files (walletlifecycle.*,
   walletloading.*, walletcreation.*, walletrestoration.*, walletcontroller.*),
   initial handoff (walletmanager.*, walletmodel.*), and stateless optional-wallet
   PSBT helpers (qml/psbtwork.* invoked only inside Session callbacks).
   Console RPCs (Node::executeRpc) and Core threads are explicitly exempt and ordered
   by Core's internal locks (doc/architecture.md).
3. Direct wallet.abortRescan() calls are allowed only in qml/walletopening.*
   or on lines explicitly annotated with 'NOLINT(wallet-session-cancel)' for
   owning-strand ShowProgress cooperative cancel.
4. interfaces::WalletLoader lifecycle calls (loadWallet / createWallet /
   restoreWallet / migrateWallet / getWallets / handleLoadWallet) — whether
   direct on walletLoader() or through an aliased reference/pointer — are
   restricted to pre-session setup and controller files.
5. QProcess / QProcessEnvironment are forbidden in qml/ (-no-feature-process).
6. std::string_view is forbidden in qml/executor.{h,cpp} (typed strand handles only).
"""

from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[2]
QML_DIR = ROOT / "qml"

BORROW_ALLOWED = {
    "qml/walletopening.h",
    "qml/walletopening.cpp",
}

WALLET_HANDLE_ALLOWED = {
    "qml/walletopening.h",
    "qml/walletopening.cpp",
    "qml/walletlifecycle.h",
    "qml/walletlifecycle.cpp",
    "qml/walletloading.h",
    "qml/walletloading.cpp",
    "qml/walletcreation.h",
    "qml/walletcreation.cpp",
    "qml/walletrestoration.h",
    "qml/walletrestoration.cpp",
    "qml/walletcontroller.h",
    "qml/walletcontroller.cpp",
    "qml/walletmanager.h",
    "qml/walletmanager.cpp",
    "qml/models/walletmodel.h",
    "qml/models/walletmodel.cpp",
    "qml/psbtwork.h",
    "qml/psbtwork.cpp",
}

ABORT_RESCAN_ALLOWED = {
    "qml/walletopening.h",
    "qml/walletopening.cpp",
}

WALLET_LOADER_ALLOWED = {
    "qml/walletcontroller.h",
    "qml/walletcontroller.cpp",
    "qml/walletcreation.h",
    "qml/walletcreation.cpp",
    "qml/walletrestoration.h",
    "qml/walletrestoration.cpp",
    "qml/walletlifecycle.h",
    "qml/walletlifecycle.cpp",
    "qml/walletlist.h",
    "qml/walletlist.cpp",
    "qml/walletmanager.h",
    "qml/walletmanager.cpp",
    "qml/bitcoin.cpp",
}

RE_BORROW = re.compile(r"(?:->|\.)borrow\s*\(")
RE_WALLET_HANDLE = re.compile(
    r"(?:std::(?:unique_ptr|shared_ptr|weak_ptr|reference_wrapper)\s*<\s*(?:const\s+)?interfaces::Wallet\s*>|"
    r"\binterfaces::Wallet\s*\*)"
)
RE_WALLET_REF_MEMBER = re.compile(
    r"(?:^|[;{}])\s*(?:(?:const|mutable)\s+)*\binterfaces::Wallet\s*&\s*[A-Za-z_]\w*\s*(?:;|=|\{|,\s*&)"
)
RE_ABORT_RESCAN = re.compile(r"(?:->|\.)abortRescan\s*\(")
WALLET_LOADER_METHODS = (
    r"(?:loadWallet|createWallet|restoreWallet|migrateWallet|getWallets|handleLoadWallet)"
)
RE_WALLET_LOADER_CALL = re.compile(
    rf"walletLoader\s*\(\s*\)\s*(?:\.|->)\s*{WALLET_LOADER_METHODS}\s*\("
)
RE_WALLET_LOADER_ALIAS = re.compile(
    r"(?:\b(?:auto|decltype\s*\(\s*auto\s*\)|interfaces::WalletLoader)\s*[&*]+\s*([A-Za-z_]\w*)\s*(?:=\s*&?|\{|\()\s*[^;]*\bwalletLoader\s*\(\s*\)|"
    r"\binterfaces::WalletLoader\s*[&*]+\s*([A-Za-z_]\w*)\b)"
)
RE_QPROCESS = re.compile(r"\bQProcess(?:Environment)?\b")
RE_STRING_VIEW = re.compile(r"\bstd::string_view\b")


def strip_comments(text: str) -> list[tuple[int, str, str]]:
    """Return list of (lineno, raw_line, code_without_comments).

    Preserves string/char literals so sequences like "file://" do not truncate code.
    """
    raw_lines = text.splitlines()
    out_chars: list[str] = []
    i = 0
    n = len(text)
    while i < n:
        ch = text[i]
        # C++ raw string literal: R"delim(...)delim"
        if ch == "R" and i + 1 < n and text[i + 1] == '"':
            paren = text.find("(", i + 2)
            if paren != -1 and "\n" not in text[i + 2 : paren]:
                delim = text[i + 2 : paren]
                end_marker = f'){delim}"'
                end = text.find(end_marker, paren + 1)
                if end != -1:
                    end += len(end_marker)
                    out_chars.append(text[i:end])
                    i = end
                    continue
        # Double-quoted string literal
        if ch == '"':
            out_chars.append(ch)
            i += 1
            while i < n:
                c = text[i]
                out_chars.append(c)
                i += 1
                if c == "\\" and i < n:
                    out_chars.append(text[i])
                    i += 1
                elif c == '"' or c == "\n":
                    break
            continue
        # Char literal (avoid C++14 digit separators like 32'768)
        if ch == "'" and i + 1 < n and (
            text[i + 1] == "\\" or (i + 2 < n and text[i + 2] == "'")
        ):
            out_chars.append(ch)
            i += 1
            while i < n:
                c = text[i]
                out_chars.append(c)
                i += 1
                if c == "\\" and i < n:
                    out_chars.append(text[i])
                    i += 1
                elif c == "'" or c == "\n":
                    break
            continue
        # Line comment
        if ch == "/" and i + 1 < n and text[i + 1] == "/":
            i += 2
            while i < n and text[i] != "\n":
                i += 1
            continue
        # Block comment (preserve newlines for accurate line numbers)
        if ch == "/" and i + 1 < n and text[i + 1] == "*":
            i += 2
            while i < n:
                if text[i] == "*" and i + 1 < n and text[i + 1] == "/":
                    i += 2
                    break
                if text[i] == "\n":
                    out_chars.append("\n")
                i += 1
            continue
        out_chars.append(ch)
        i += 1
    stripped_lines = "".join(out_chars).splitlines()
    return [
        (idx + 1, raw, stripped_lines[idx] if idx < len(stripped_lines) else "")
        for idx, raw in enumerate(raw_lines)
    ]


def check_file(path: Path) -> list[str]:
    rel = path.relative_to(ROOT).as_posix()
    errors: list[str] = []
    text = path.read_text(encoding="utf-8")
    stripped = strip_comments(text)

    loader_aliases: set[str] = set()
    if rel not in WALLET_LOADER_ALLOWED:
        for _, _, code in stripped:
            for match in RE_WALLET_LOADER_ALIAS.finditer(code):
                alias = match.group(1) or match.group(2)
                if alias:
                    loader_aliases.add(alias)
    re_aliased_loader_call = (
        re.compile(
            rf"\b(?:{'|'.join(re.escape(a) for a in sorted(loader_aliases))})\s*(?:\.|->)\s*{WALLET_LOADER_METHODS}\s*\("
        )
        if loader_aliases
        else None
    )

    for lineno, raw_line, code in stripped:
        if rel not in BORROW_ALLOWED and RE_BORROW.search(code):
            errors.append(
                f"{rel}:{lineno}: Session::borrow() is forbidden outside qml/walletopening.* "
                f"(use Session::perform/read/withWallet)"
            )

        if rel not in WALLET_HANDLE_ALLOWED and (
            RE_WALLET_HANDLE.search(code) or RE_WALLET_REF_MEMBER.search(code)
        ):
            errors.append(
                f"{rel}:{lineno}: raw/owned/stored interfaces::Wallet handle or reference outside Session or pre-session setup"
            )

        if rel not in ABORT_RESCAN_ALLOWED and RE_ABORT_RESCAN.search(code):
            if "NOLINT(wallet-session-cancel)" not in raw_line:
                errors.append(
                    f"{rel}:{lineno}: direct abortRescan() outside ShowProgress cooperative-cancel hook "
                    f"(annotate with NOLINT(wallet-session-cancel) only on owning-strand ShowProgress)"
                )

        if rel not in WALLET_LOADER_ALLOWED and (
            RE_WALLET_LOADER_CALL.search(code)
            or (re_aliased_loader_call is not None and re_aliased_loader_call.search(code))
        ):
            errors.append(
                f"{rel}:{lineno}: WalletLoader lifecycle call outside pre-session setup/controller files"
            )

        if RE_QPROCESS.search(code):
            errors.append(
                f"{rel}:{lineno}: QProcess is forbidden in qml/ (Linux depends uses -no-feature-process)"
            )

        if rel in {"qml/executor.h", "qml/executor.cpp"} and RE_STRING_VIEW.search(code):
            errors.append(
                f"{rel}:{lineno}: std::string_view is forbidden in scheduler state (use typed strand handles)"
            )

    return errors


def main() -> int:
    errors: list[str] = []
    for suffix in ("*.h", "*.cpp", "*.mm"):
        for path in sorted(QML_DIR.rglob(suffix)):
            errors.extend(check_file(path))
    if errors:
        print("Wallet Session single-writer / execution contract violations:", file=sys.stderr)
        for err in errors:
            print(f"  {err}", file=sys.stderr)
        return 1
    print("check-wallet-session-writer: OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
