#!/usr/bin/env bash
# Rewrites repository Markdown links for Doxygen HTML output.
# Peer guides become generated pages; ../ paths become GitHub blob URLs.
set -euo pipefail
sed -e 's|\.\./build/doxygen/html/||g' \
    -e 's|docs/glossary\.md|md_docs_2glossary.html|g' \
    -e 's|architecture\.md|md_docs_2architecture.html|g' \
    -e 's|debug-scenarios\.md|md_docs_2debug-scenarios.html|g' \
    -e 's|glossary\.md|md_docs_2glossary.html|g' \
    -e 's|matcher-benchmark\.md|md_docs_2matcher-benchmark.html|g' \
    -e 's|order-entry-latency\.md|md_docs_2order-entry-latency.html|g' \
    -e 's|redzone\.md|md_docs_2redzone.html|g' \
    -e 's|workloads\.md|md_docs_2workloads.html|g' \
    -e 's|](\.\./|](https://github.com/rthickling/compute-trade/blob/main/|g' \
    "$1"
