#!/bin/sh
# Makes the three files of a GitHub release (aks796/Vista, tagged v<version>):
#   <out>/vista-<version>.zip  for a new SD card
#   <out>/vista.nro            for Software Update
#   <out>/vista.nro.sig        its signature (sign_update.sh)
#
#   switch32/release.sh <vista.nro> <out>
#
# The vista.nro is the one package.sh makes. The version is VISTA_VERSION in
# vita3k/switch/vista_version.h. The zip's README.txt is RELEASE_README.txt.
#
# Only Vista 1.0 RC12 and newer knows NaGaa95's key. To RC11 and older, a
# release signed with it is shown in Software Update but does not install.
set -eu

nro=${1:?usage: release.sh <vista.nro> <out>}
out=${2:?usage: release.sh <vista.nro> <out>}
here=$(cd "$(dirname "$0")" && pwd)
version=$(sed -n 's/^#define VISTA_VERSION "\(.*\)"$/\1/p' "$here/../vita3k/switch/vista_version.h")
[ -f "$nro" ] || { echo "no file $nro" >&2; exit 1; }
[ -n "$version" ] || { echo "no version" >&2; exit 1; }
[ ! -e "$out" ] || { echo "$out is already there" >&2; exit 1; }
short=$(echo "$version" | sed 's/^\([0-9]*\.[0-9]*\)\.0/\1/') # 1.0.0-rc12: 1.0-rc12
name=$(echo "$short" | sed 's/-rc/ RC/') # 1.0 RC12

mkdir -p "$out"
out=$(cd "$out" && pwd)
cp "$nro" "$out/vista.nro"
"$here/sign_update.sh" "$out/vista.nro"

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
card="$work/switch/vista"
mkdir -p "$card/music/home" "$card/music/store" "$card/install/System software" "$card/install/Homebrew" "$card/install/Games" "$card/install/Themes"
cp "$nro" "$card/vista.nro"
sed "s/@VERSION@/$name/" "$here/RELEASE_README.txt" > "$work/README.txt"
cp "$here/SD_README.txt" "$work/WHERE THINGS GO.txt"
(cd "$work" && zip -qrX "$out/vista-$short.zip" README.txt "WHERE THINGS GO.txt" switch)
ls -l "$out"
