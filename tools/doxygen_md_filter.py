#!/usr/bin/env python3
# Rewrite repository Markdown links for Doxygen HTML output.
# Guide pages become generated HTML; remaining repository paths become GitHub URLs.
from __future__ import annotations

import re
import sys
from pathlib import Path

GITHUB_BLOB = "https://github.com/rthickling/compute-trade/blob/main/"
LINK = re.compile(r"\[([^\]]*)\]\(([^)]+)\)")
DOC_NAMES = {path.name for path in Path("docs").glob("*.md")}


def generated_doc(name: str) -> str:
    return f"md_docs_2{Path(name).stem}.html"


def split_fragment(href: str) -> tuple[str, str]:
    if "#" not in href:
        return href, ""
    path, fragment = href.split("#", 1)
    return path, f"#{fragment}"


def rewrite_href(href: str, source: Path) -> str:
    if re.match(r"^[a-zA-Z][a-zA-Z0-9+.-]*:", href) or href.startswith("#"):
        return href

    path, fragment = split_fragment(href)
    if not path:
        return href

    resolved = (source.parent / path).resolve()
    repo = Path.cwd().resolve()
    try:
        relative = resolved.relative_to(repo).as_posix()
    except ValueError:
        return href

    if relative == "README.md":
        return f"index.html{fragment}"
    if relative.startswith("docs/") and Path(relative).name in DOC_NAMES:
        return f"{generated_doc(Path(relative).name)}{fragment}"
    if relative.startswith("build/doxygen/html/"):
        return f"{relative.removeprefix('build/doxygen/html/')}{fragment}"
    return f"{GITHUB_BLOB}{relative}{fragment}"


def main() -> None:
    source = Path(sys.argv[1])
    text = source.read_text()

    def replace(match: re.Match[str]) -> str:
        label, href = match.group(1), match.group(2)
        if match.start() > 0 and text[match.start() - 1] == "!":
            return match.group(0)
        return f"[{label}]({rewrite_href(href, source)})"

    sys.stdout.write(LINK.sub(replace, text))


if __name__ == "__main__":
    main()
