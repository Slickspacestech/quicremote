#!/usr/bin/env python3
"""Rebrand TailRemote -> QuicRemote over the parts of the tree we build and ship.

This is the ONLY way the brand changes. Upstream is rebranded with this script
on the `upstream-rebranded` branch (see scripts/quicremote/sync-upstream.ps1)
before it is merged into main, so our own commits never carry rename noise and
upstream merges only conflict where we really changed code.

Rules (applied in order, per file):
  1. Known tailremote.com URLs -> our repository.
  2. Any other http(s) URL on *.tailremote.com -> https://quicremote.invalid/...
     `.invalid` never resolves (RFC 2606), so nothing can ever phone home to a
     domain someone else owns, even if a later upstream change adds a new one.
  3. TailRemote / tailremote / TAILREMOTE / Tailremote -> QuicRemote forms.
  4. Files whose names contain the brand are renamed (git mv when in a repo).
  5. web/i18n.js's I18N_VERSION is recomputed from the (rebranded) language packs
     with scripts/minify-web.py's own hash, which its --check compares.

The script is idempotent: running it twice changes nothing the second time.

Out of scope on purpose (left exactly as upstream):
  LICENSE, THIRD_PARTY_LICENSES.md, CHANGELOG.md   attribution and history
  README.md, SKILL.md, NOTICE.md, CLAUDE.md        ours (README/SKILL replace upstream's)
  docs/                                            upstream's prose, kept as reference
  .github/                                         ours
  macos/, linux/, tests/macos, tests/linux         not built yet (macOS: phase 7)
  tailrtc/                                         the WebRTC stack being replaced

Usage: python scripts/quicremote/rebrand.py [--check] [repo_root]
  --check   exit 1 and list files that would change, change nothing.
"""
from __future__ import annotations

import os
import re
import subprocess
import sys

REPO_URL = "https://github.com/Slickspacestech/quicremote"

INCLUDE_DIRS = ("windows", "web", "shared", "tests", "scripts")
INCLUDE_FILES: tuple[str, ...] = ()  # README.md and SKILL.md are ours (see .gitattributes)
EXCLUDE_PREFIXES = (
    "tests/macos/",
    "tests/linux/",
    "scripts/quicremote/",  # this script and its friends mention the old name on purpose
    "scripts/webrtc/",      # macOS WebRTC build helper, not ours to ship
)
TEXT_EXTENSIONS = {
    ".c", ".h", ".cpp", ".hpp", ".cc", ".rc", ".in", ".txt", ".cmake", ".ps1", ".psm1",
    ".py", ".js", ".mjs", ".html", ".css", ".json", ".webmanifest", ".md", ".manifest",
    ".svg", ".yml", ".yaml", ".sh", ".xml", ".ini", ".iss", ".nsi",
}
BINARY_RENAME_ONLY = {".ico", ".png", ".icns"}

URL_RULES: list[tuple[re.Pattern[str], str]] = [
    (re.compile(r"https://tailremote\.com/SKILL(\.[a-z]{2})?\.md"), REPO_URL + "/blob/main/SKILL.md"),
    (re.compile(r"https://tailremote\.com/privacy"), REPO_URL + "#privacy"),
    # A bare site root (often followed by a path built at runtime) -> the repo.
    (re.compile(r"https://tailremote\.com(?=[\"'`)\s]|$)"), REPO_URL),
    # Anything else on the domain or a subdomain: dead by design.
    (re.compile(r"https?://(?:[a-z0-9-]+\.)*tailremote\.com(/[^\s\"'`)<>]*)?"),
     lambda m: "https://quicremote.invalid" + (m.group(1) or "/")),
]

NAME_RULES: list[tuple[str, str]] = [
    ("TailRemote", "QuicRemote"),
    ("TAILREMOTE", "QUICREMOTE"),
    ("Tailremote", "Quicremote"),
    ("tailremote", "quicremote"),
]


def in_scope(rel: str) -> bool:
    rel = rel.replace("\\", "/")
    if any(rel.startswith(p) for p in EXCLUDE_PREFIXES):
        return False
    if rel in INCLUDE_FILES:
        return True
    return any(rel.startswith(d + "/") for d in INCLUDE_DIRS)


# Upstream's own repository is attribution: it must keep pointing at TailRemote.
PROTECTED = ("LewisOrton/tailremote", "LewisOrton/TailRemote")


def rebrand_text(text: str) -> str:
    for pattern, repl in URL_RULES:
        text = pattern.sub(repl, text)
    held = {}
    for i, p in enumerate(PROTECTED):
        token = f"\x00QR{i}\x00"
        if p in text:
            held[token] = p
            text = text.replace(p, token)
    for old, new in NAME_RULES:
        text = text.replace(old, new)
    for token, p in held.items():
        text = text.replace(token, p)
    return text


def rebrand_name(name: str) -> str:
    for old, new in NAME_RULES:
        name = name.replace(old, new)
    return name


def tracked_files(root: str) -> list[str]:
    try:
        out = subprocess.run(["git", "-C", root, "ls-files", "-z"], check=True,
                             capture_output=True).stdout.decode("utf-8")
        return [p for p in out.split("\0") if p]
    except (OSError, subprocess.CalledProcessError):
        files = []
        for dirpath, _dirs, names in os.walk(root):
            if ".git" in dirpath.split(os.sep):
                continue
            for n in names:
                files.append(os.path.relpath(os.path.join(dirpath, n), root).replace("\\", "/"))
        return files


def i18n_version(root: str, check: bool) -> str | None:
    """Rule 5: the hash of web/i18n/*.json in web/i18n.js. Rebranded packs change it."""
    i18n_js = os.path.join(root, "web", "i18n.js")
    minify = os.path.join(root, "scripts", "minify-web.py")
    if not (os.path.isfile(i18n_js) and os.path.isdir(os.path.join(root, "web", "i18n")) and os.path.isfile(minify)):
        return None
    import importlib.util

    spec = importlib.util.spec_from_file_location("minify_web", minify)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    want, _ = mod._compute_i18n_packs(os.path.join(root, "web", "i18n"))
    with open(i18n_js, "rb") as f:
        text = f.read().decode("utf-8")
    new = re.sub(r"""(export\s+const\s+I18N_VERSION\s*=\s*['"])[0-9a-f]+(['"])""", lambda m: m.group(1) + want + m.group(2), text, count=1)
    if new == text:
        return None
    if not check:
        with open(i18n_js, "wb") as f:
            f.write(new.encode("utf-8"))
    return "web/i18n.js (I18N_VERSION)"


def main(argv: list[str]) -> int:
    check = "--check" in argv
    args = [a for a in argv if a != "--check"]
    root = os.path.abspath(args[0] if args else os.path.join(os.path.dirname(__file__), "..", ".."))
    in_git = os.path.isdir(os.path.join(root, ".git"))

    changed: list[str] = []
    for rel in tracked_files(root):
        if not in_scope(rel):
            continue
        path = os.path.join(root, rel)
        if not os.path.isfile(path):
            continue
        ext = os.path.splitext(rel)[1].lower()

        if ext in TEXT_EXTENSIONS or ext == "":
            with open(path, "rb") as f:
                raw = f.read()
            try:
                text = raw.decode("utf-8")
            except UnicodeDecodeError:
                text = None
            if text is not None:
                new = rebrand_text(text)
                if new != text:
                    changed.append(rel)
                    if not check:
                        with open(path, "wb") as f:
                            f.write(new.encode("utf-8"))
        elif ext not in BINARY_RENAME_ONLY:
            continue

        new_rel = "/".join(rebrand_name(part) for part in rel.split("/"))
        if new_rel != rel:
            changed.append(f"{rel} -> {new_rel}")
            if not check:
                os.makedirs(os.path.dirname(os.path.join(root, new_rel)), exist_ok=True)
                if in_git:
                    subprocess.run(["git", "-C", root, "mv", rel, new_rel], check=True)
                else:
                    os.replace(path, os.path.join(root, new_rel))

    v = i18n_version(root, check)
    if v:
        changed.append(v)

    for c in changed:
        print(("would change: " if check else "changed: ") + c)
    if check:
        return 1 if changed else 0
    print(f"{len(changed)} change(s)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
