#!/usr/bin/env python3
# Copyright (c) 2026 The Bitcoin Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.

"""Enforce the per-wallet Session single-writer boundary under qml/.

In the GUI app model, each open interfaces::Wallet has one owning
walletopening::Session whose Core strand serializes all app-side wallet reads
and mutations. Pre-session load/create/restore/migrate/handoff code may hold a
temporary interfaces::Wallet until it is transferred into a Session, and the
owning pre-session strand may call abortRescan() from its ShowProgress hook.

Exemptions outside this app-model boundary:
- Debug console RPC execution (interfaces::Node::executeRpc) and Bitcoin Core's
  internal threads remain serialized by Core's own wallet locking.
"""

import argparse
from pathlib import Path
import re


ROOT = Path(__file__).resolve().parents[2]

SESSION_FILES = frozenset({
    "qml/walletopening.h",
    "qml/walletopening.cpp",
})

OWNERSHIP_ALLOWLIST = SESSION_FILES | frozenset({
    "qml/walletcontroller.h",
    "qml/walletcontroller.cpp",
    "qml/walletcreation.h",
    "qml/walletcreation.cpp",
    "qml/walletlifecycle.h",
    "qml/walletlifecycle.cpp",
    "qml/walletloading.h",
    "qml/walletloading.cpp",
    "qml/walletmanager.h",
    "qml/walletmanager.cpp",
    "qml/walletrestoration.cpp",
})

ABORT_RESCAN_ALLOWLIST = frozenset({
    "qml/walletcreation.cpp",
})

STARTUP_GET_WALLETS_FILE = "qml/walletcontroller.cpp"
STARTUP_GET_WALLETS_MAX = 1

COMMENT_OR_STRING = re.compile(
    r"//[^\n]*|/\*[\s\S]*?\*/|\"(?:\\.|[^\"\\])*\"|'(?:\\.|[^'\\])*'"
)

BORROW_RE = re.compile(r"(?:->|\.)\s*(?:borrow(?:ForTesting)?\s*\(|borrower\b)")
GET_WALLETS_RE = re.compile(r"(?:->|\.)\s*getWallets\s*\(")
WALLET_OWNER_RE = re.compile(
    r"\b(?:unique_ptr|shared_ptr|weak_ptr)\s*<\s*(?:const\s+)?interfaces::Wallet\s*>"
)
LOADER_ACQUIRE_RE = re.compile(
    r"\bwalletLoader\s*\(\s*\)\s*\.\s*"
    r"(?:loadWallet|createWallet|restoreWallet|migrateWallet|handleLoadWallet)\s*\("
)
ABORT_RESCAN_RE = re.compile(r"(?:->|\.)\s*abortRescan\s*\(")


def strip_comments_and_strings(text: str) -> str:
    """Replace C++ comments and string literals with spaces, preserving lines."""
    def _replace(match: re.Match[str]) -> str:
        return "\n" * match.group(0).count("\n")

    return COMMENT_OR_STRING.sub(_replace, text)


def check_root(root: Path) -> list[str]:
    qml_dir = root / "qml"
    if not qml_dir.is_dir():
        return [f"Missing qml directory under {root}"]

    errors: list[str] = []
    startup_get_wallets = 0
    sources = sorted(
        p for p in qml_dir.rglob("*")
        if p.is_file() and p.suffix in {".h", ".cpp", ".mm"}
    )
    for path in sources:
        rel = path.relative_to(root).as_posix()
        stripped = strip_comments_and_strings(path.read_text(encoding="utf-8"))
        for lineno, line in enumerate(stripped.splitlines(), 1):
            if rel not in SESSION_FILES and BORROW_RE.search(line):
                errors.append(
                    f"{rel}:{lineno}: forbidden Session borrow/borrower outside "
                    "qml/walletopening.{h,cpp}; use Session::read(), perform(), or readOnStrand()"
                )
            if GET_WALLETS_RE.search(line):
                if rel == STARTUP_GET_WALLETS_FILE:
                    startup_get_wallets += 1
                    if startup_get_wallets > STARTUP_GET_WALLETS_MAX:
                        errors.append(
                            f"{rel}:{lineno}: extra getWallets() call; only the "
                            "one-shot startup LoadSubscription capture is permitted"
                        )
                else:
                    errors.append(
                        f"{rel}:{lineno}: forbidden getWallets() outside startup "
                        "initialization; use WalletManager::walletNames() or Session"
                    )
            if rel not in OWNERSHIP_ALLOWLIST:
                if WALLET_OWNER_RE.search(line):
                    errors.append(
                        f"{rel}:{lineno}: forbidden interfaces::Wallet ownership "
                        "outside Session and pre-session lifecycle/handoff files"
                    )
                if LOADER_ACQUIRE_RE.search(line):
                    errors.append(
                        f"{rel}:{lineno}: forbidden walletLoader() wallet handle "
                        "acquisition outside pre-session lifecycle/handoff files"
                    )
            if rel not in ABORT_RESCAN_ALLOWLIST and ABORT_RESCAN_RE.search(line):
                errors.append(
                    f"{rel}:{lineno}: forbidden abortRescan() outside owning-strand "
                    "ShowProgress allowlist"
                )
    return errors


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=ROOT)
    args = parser.parse_args()
    errors = check_root(args.root.resolve())
    for error in errors:
        print(error)
    if errors:
        return 1
    print("Wallet single-writer lint: OK", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
