#!/usr/bin/env python3
# Rewrite leftover Doxygen HTML links so the published guides and API pages resolve.
from __future__ import annotations

import re
from pathlib import Path

GITHUB_BLOB = "https://github.com/rthickling/compute-trade/blob/main/"
HREF = re.compile(r'href="([^"]+)"')
DOC_HTML = {
    f"md_docs_2{path.stem}.html" for path in Path("docs").glob("*.md")
}


def split_fragment(href: str) -> tuple[str, str]:
    if "#" not in href:
        return href, ""
    path, fragment = href.split("#", 1)
    return path, f"#{fragment}"


def strip_parents(path: str) -> str:
    while path.startswith("./"):
        path = path[2:]
    while path.startswith("../"):
        path = path[3:]
    return path


def page_ids(page: Path) -> set[str]:
    return set(re.findall(r'(?:id|name)="([^"]+)"', page.read_text(errors="replace")))


def resolve_fragment(html_root: Path, page: Path, href: str) -> str:
    path, fragment = split_fragment(href)
    if not fragment or href.startswith(("http://", "https://", "mailto:")):
        return href
    target = page if not path else (page.parent / path)
    try:
        target = target.resolve()
        target.relative_to(html_root)
    except ValueError:
        return href
    if not target.is_file():
        return href
    ids = cached_ids(target)
    wanted = fragment[1:]
    if wanted in ids:
        return href
    suffix = 1
    while f"{wanted}-{suffix}" in ids:
        return f"{path}#{wanted}-{suffix}" if path else f"#{wanted}-{suffix}"
    return href


def rewrite_href(href: str, page: Path, html_root: Path, repo: Path) -> str:
    if re.match(r"^[a-zA-Z][a-zA-Z0-9+.-]*:", href) or href.startswith("#"):
        return href

    path, fragment = split_fragment(href)
    if not path:
        return href

    local = (page.parent / path).resolve()
    try:
        local.relative_to(html_root)
        if local.exists():
            return href
    except ValueError:
        pass

    trimmed = strip_parents(path)
    name = Path(trimmed).name
    if name in DOC_HTML:
        return f"{name}{fragment}"
    if trimmed.startswith("docs/") and Path(trimmed).name.endswith(".md"):
        generated = f"md_docs_2{Path(trimmed).stem}.html"
        if generated in DOC_HTML:
            return f"{generated}{fragment}"
    if name.endswith(".md") and f"md_docs_2{Path(name).stem}.html" in DOC_HTML:
        return f"md_docs_2{Path(name).stem}.html{fragment}"
    if trimmed == "README.md":
        return f"index.html{fragment}"

    repo_target = (repo / trimmed).resolve()
    try:
        relative = repo_target.relative_to(repo).as_posix()
    except ValueError:
        return href
    if repo_target.exists():
        return f"{GITHUB_BLOB}{relative}{fragment}"
    return href


ID_CACHE: dict[Path, set[str]] = {}


def cached_ids(page: Path) -> set[str]:
    if page not in ID_CACHE:
        ID_CACHE[page] = page_ids(page)
    return ID_CACHE[page]


def rewrite_page(page: Path, html_root: Path, repo: Path) -> None:
    text = page.read_text(errors="replace")

    def replace(match: re.Match[str]) -> str:
        href = rewrite_href(match.group(1), page, html_root, repo)
        href = resolve_fragment(html_root, page, href)
        return f'href="{href}"'

    page.write_text(HREF.sub(replace, text))


def main() -> None:
    repo = Path.cwd().resolve()
    html_root = (repo / "build/doxygen/html").resolve()
    if not html_root.is_dir():
        raise SystemExit(f"missing Doxygen HTML directory: {html_root}")
    for page in html_root.rglob("*.html"):
        rewrite_page(page, html_root, repo)


if __name__ == "__main__":
    main()
