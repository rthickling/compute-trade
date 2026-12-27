## @file
# @brief Generate API documentation with Doxygen.
# @see Doxyfile for INPUT paths (docs, include, src, README) and HTML under build/doxygen.

# Build HTML API docs into build/doxygen/html.
doxygen:
    #!/usr/bin/env bash
    set -euo pipefail
    if ! command -v doxygen >/dev/null; then
        echo "doxygen is not installed (e.g. sudo apt install doxygen)" >&2
        exit 1
    fi
    mkdir -p build/doxygen
    doxygen Doxyfile
    python3 tools/doxygen_html_links.py
    echo "Wrote $PWD/build/doxygen/html/index.html"

# Build the docs and open them in the default browser.
doxygen-open: doxygen
    xdg-open build/doxygen/html/index.html
