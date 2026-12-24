#!/usr/bin/env bash
# Puts mesa-nx's newest deko3d (drako3d for the Switch 2) over devkitPro's, when
# it is not there yet.
#
#   install-deko3d-sdk.sh switch|switch2 [ZIP]
#
# Without ZIP it takes the newest one in ../mesa-nx/dist, and what is installed
# if there is none.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DEVKITPRO="${DEVKITPRO:-/opt/devkitpro}"

case "${1:-}" in
	switch) NAME=deko3d DIR=libnx ;;
	switch2) NAME=drako3d DIR=libounce ;;
	*) echo "Usage: $0 switch|switch2 [ZIP]" >&2; exit 2 ;;
esac
ZIP="${2:-}"
[[ -n "${ZIP}" ]] ||
	ZIP="$(printf '%s\n' "${ROOT}"/../mesa-nx/dist/"${NAME}"-*-"$1"-horizon-sdk.zip | sort -V | tail -n 1)"

if [[ -f "${ZIP}" ]] &&
	! bsdtar -xOf "${ZIP}" "opt/devkitpro/${DIR}/${NAME}.sha256" | (cd "${DEVKITPRO}" && sha256sum --check --status 2>/dev/null); then
	echo "Installing ${ZIP##*/}"
	bsdtar -xmf "${ZIP}" -C "${DEVKITPRO}" --strip-components 2
fi
grep -qs DK_HORIZON_SDK "${DEVKITPRO}/${DIR}/include/${NAME}.h" || {
	echo "Missing: ${ZIP}" >&2
	exit 1
}
