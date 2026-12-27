#!/usr/bin/env bash
# Prepare a Codespaces checkout: GCC 16, a current just, the pinned Simplx sibling, and a release build.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

if [[ "$(id -u)" -eq 0 ]]; then
    SUDO=()
else
    SUDO=(sudo)
fi

export DEBIAN_FRONTEND=noninteractive
"${SUDO[@]}" apt-get update
"${SUDO[@]}" apt-get install --yes --no-install-recommends \
    ca-certificates curl git cmake ninja-build python3 pkg-config libjson-c-dev \
    iproute2 uidmap util-linux software-properties-common tar

if ! command -v g++-16 >/dev/null; then
    "${SUDO[@]}" add-apt-repository --yes ppa:ubuntu-toolchain-r/test
    "${SUDO[@]}" apt-get update
    "${SUDO[@]}" apt-get install --yes --no-install-recommends g++-16
fi

# Ubuntu 24.04 ships just 1.21, which cannot parse this repository's recipes.
JUST_VERSION=1.60.0
case "$(uname -m)" in
    x86_64) JUST_ARCH=x86_64 ;;
    aarch64) JUST_ARCH=aarch64 ;;
    *) echo "Unsupported architecture for just: $(uname -m)" >&2; exit 1 ;;
esac
if ! command -v just >/dev/null || [[ "$(just --version)" != "just ${JUST_VERSION}" ]]; then
    tmp="$(mktemp -d)"
    curl --fail --location --silent --show-error \
        "https://github.com/casey/just/releases/download/${JUST_VERSION}/just-${JUST_VERSION}-${JUST_ARCH}-unknown-linux-musl.tar.gz" \
        | tar -xz -C "$tmp" just
    "${SUDO[@]}" install -m 0755 "$tmp/just" /usr/local/bin/just
    rm -rf "$tmp"
fi

SIMPLX_REV=afe6a481344c21dcd5f30cc3057f22e59406f695
SIMPLX_DIR="$(dirname "$ROOT")/simplx"
if [[ ! -d "$SIMPLX_DIR/.git" ]]; then
    git clone https://github.com/rthickling/simplx.git "$SIMPLX_DIR"
fi
git -C "$SIMPLX_DIR" fetch origin "$SIMPLX_REV"
git -C "$SIMPLX_DIR" switch --detach "$SIMPLX_REV"

just build release
