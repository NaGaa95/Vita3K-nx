#!/usr/bin/env bash
# Extracts a console's Mesa SDK (NVK, EGL and GL with nvc0 and Zink) and prints
# its prefix.
#
#   prepare-mesa-sdk.sh switch|switch2 [ZIP]
#
# Without ZIP it takes the newest one in ../mesa-nx/dist. The extracted SDK
# (build-<console>-deps/mesa-sdk) is kept as long as the zip stays the same.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

case "${1:-}" in
	switch) KIND=switch-unified ;;
	switch2) KIND=switch2 ;;
	*) echo "Usage: $0 switch|switch2 [ZIP]" >&2; exit 2 ;;
esac
ZIP="${2:-}"
[[ -n "${ZIP}" ]] ||
	ZIP="$(printf '%s\n' "${ROOT}"/../mesa-nx/dist/mesa-*-"${KIND}"-horizon-sdk.zip | sort -V | tail -n 1)"
[[ -f "${ZIP}" ]] || { echo "Missing: ${ZIP}" >&2; exit 1; }
ZIP="$(cd "$(dirname "${ZIP}")" && pwd)/$(basename "${ZIP}")"

SDK="${ROOT}/build-$1-deps/mesa-sdk"
SHA256="$(sha256sum < "${ZIP}")"
if [[ "$(cat "${SDK}/.sha256" 2>/dev/null)" != "${SHA256}" ]]; then
	rm -rf -- "${SDK}"
	mkdir -p "${SDK}"
	(cd "${SDK}" && cmake -E tar xf "${ZIP}" --touch)
	echo "${SHA256}" > "${SDK}/.sha256"
fi
echo "${SDK}/opt/devkitpro/portlibs/$1"
