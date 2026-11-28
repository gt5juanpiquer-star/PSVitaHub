#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT_DIR="${ROOT_DIR}/assets/plugins"
TMP_DIR="$(mktemp -d)"
trap 'rm -rf "${TMP_DIR}"' EXIT

mkdir -p "${OUT_DIR}"

echo "[fetch_plugins] Downloading official NoNpDrm v1.2..."
curl -fsSL "https://github.com/TheOfficialFloW/NoNpDrm/releases/download/v1.2/nonpdrm.skprx" \
  -o "${OUT_DIR}/nonpdrm.skprx"

echo "[fetch_plugins] Downloading official 0syscall6 v1.3..."
curl -fsSL "https://github.com/SKGleba/0syscall6/releases/download/v1.3/0syscall6.skprx" \
  -o "${OUT_DIR}/0syscall6.skprx"

echo "[fetch_plugins] Downloading official iTLS-Enso v3.2.1 and extracting kernel.skprx -> itls.skprx..."
curl -fsSL "https://github.com/SKGleba/iTLS-Enso/releases/download/v3.2.1/iTLS-Enso.vpk" \
  -o "${TMP_DIR}/iTLS-Enso.vpk"

ITLS_ENTRY="$(unzip -Z1 "${TMP_DIR}/iTLS-Enso.vpk" | grep -iE '(itls|kernel)\.skprx$' | head -n 1 || true)"
if [[ -z "${ITLS_ENTRY}" ]]; then
  echo "[fetch_plugins] ERROR: kernel.skprx/itls.skprx not found inside iTLS-Enso.vpk" >&2
  exit 1
fi

unzip -p "${TMP_DIR}/iTLS-Enso.vpk" "${ITLS_ENTRY}" > "${OUT_DIR}/itls.skprx"

echo "[fetch_plugins] Verified bundled kernel plugins:"
ls -lh "${OUT_DIR}/nonpdrm.skprx" "${OUT_DIR}/0syscall6.skprx" "${OUT_DIR}/itls.skprx"
