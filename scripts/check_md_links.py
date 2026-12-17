#!/usr/bin/env python3
"""scripts/check_md_links.py -- every relative link and anchor in the tracked markdown resolves.

Usage:
    python3 scripts/check_md_links.py [FILE ...]

Offline: checks only links within the repository. For every tracked *.md file (git ls-files), or
only the FILE arguments, every inline link or image `[text](target)` and every HTML `href="..."` /
`src="..."` outside code fences and code spans must point at a file or directory that exists, and
a `#fragment` into a markdown file must name a heading of that file (GitHub's anchor rules: lower
case, punctuation and emoji dropped, spaces to '-', a repeated heading gets -1, -2, ...) or an
explicit `<a name="...">` / `id="..."` anchor. Links with a scheme (https:, mailto:, ...) are not
fetched.

Prints one line per broken link and a summary; exit 1 when any link is broken.
"""
import os
import re
import subprocess
import sys

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

FENCE_RE = re.compile(r"^\s*(```|~~~)")
CODE_SPAN_RE = re.compile(r"`[^`\n]*`")
# [text](target "title") and ![alt](target); text may hold one level of nested brackets
# (an image inside a link).
MD_LINK_RE = re.compile(r"!?\[(?:[^\[\]]|\[[^\[\]]*\])*\]\(\s*<?([^)\s>]+)>?(?:\s+\"[^\"]*\")?\s*\)")
HTML_LINK_RE = re.compile(r"""\b(?:href|src)\s*=\s*["']([^"']+)["']""", re.IGNORECASE)
HEADING_RE = re.compile(r"^(#{1,6})\s+(.*?)\s*#*\s*$")
HTML_ANCHOR_RE = re.compile(r"""<a\s+[^>]*\b(?:name|id)\s*=\s*["']([^"']+)["']|\bid\s*=\s*["']([^"']+)["']""",
                            re.IGNORECASE)
SCHEME_RE = re.compile(r"^[A-Za-z][A-Za-z0-9+.-]*:")


def tracked_markdown():
    out = subprocess.run(["git", "-C", REPO_ROOT, "ls-files", "-z", "--", "*.md"], capture_output=True,
                         text=True, check=True).stdout
    return sorted(p for p in out.split("\0") if p)


def prose_lines(text):
    """(line number, line) outside code fences, with code spans blanked out."""
    fence = None
    for i, line in enumerate(text.splitlines(), 1):
        m = FENCE_RE.match(line)
        if m:
            if fence is None:
                fence = m.group(1)
            elif m.group(1) == fence:
                fence = None
            continue
        if fence is None:
            yield i, CODE_SPAN_RE.sub(lambda s: " " * len(s.group(0)), line)


def github_slug(heading):
    """The anchor GitHub derives from a heading's text."""
    h = re.sub(r"!?\[([^\]]*)\]\([^)]*\)", r"\1", heading)  # a link keeps its text
    h = re.sub(r"<[^>]+>", "", h)                            # inline HTML disappears
    h = h.replace("`", "").lower()
    h = re.sub(r"[^\w\- ]", "", h)                           # punctuation and emoji go
    return h.replace(" ", "-")


_anchor_cache = {}


def anchors(path):
    if path in _anchor_cache:
        return _anchor_cache[path]
    found, seen = set(), {}
    with open(path, encoding="utf-8") as f:
        text = f.read()
    fence = None
    for line in text.splitlines():
        m = FENCE_RE.match(line)
        if m:
            fence = m.group(1) if fence is None else (None if m.group(1) == fence else fence)
            continue
        if fence is not None:
            continue
        h = HEADING_RE.match(line)
        if h:
            slug = github_slug(h.group(2))
            n = seen.get(slug, 0)
            seen[slug] = n + 1
            found.add(slug if n == 0 else f"{slug}-{n}")
        for a, b in HTML_ANCHOR_RE.findall(line):
            found.add(a or b)
    _anchor_cache[path] = found
    return found


def check_file(rel):
    path = os.path.join(REPO_ROOT, rel)
    with open(path, encoding="utf-8") as f:
        text = f.read()
    broken = []
    for line_no, line in prose_lines(text):
        for target in MD_LINK_RE.findall(line) + HTML_LINK_RE.findall(line):
            if SCHEME_RE.match(target) or target.startswith("//"):
                continue
            target_path, _, fragment = target.partition("#")
            target_path = target_path.split("?", 1)[0]
            if target_path.startswith("/"):
                resolved = os.path.join(REPO_ROOT, target_path.lstrip("/"))
            elif target_path:
                resolved = os.path.normpath(os.path.join(os.path.dirname(path), target_path))
            else:
                resolved = path
            if not os.path.exists(resolved):
                broken.append((rel, line_no, target, "no such file"))
                continue
            if fragment and resolved.endswith(".md") and os.path.isfile(resolved):
                if fragment not in anchors(resolved) and fragment.lower() not in anchors(resolved):
                    broken.append((rel, line_no, target, "no such heading or anchor"))
    return broken


def main():
    files = sys.argv[1:] or tracked_markdown()
    broken = []
    for rel in files:
        broken += check_file(rel)
    for rel, line_no, target, why in broken:
        print(f"FAIL\t{rel}:{line_no}\t{target}\t{why}")
    print(f"check_md_links: {len(files)} files, {len(broken)} broken links")
    return 1 if broken else 0


if __name__ == "__main__":
    sys.exit(main())
