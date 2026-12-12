#!/bin/sh
# Signs a release's vista.nro for Vista's Software Update: writes vista.nro.sig
# beside it. Upload both to the GitHub release (aks796/Vista, tagged v<version>);
# a release without vista.nro.sig is only shown in Software Update, not
# installed from it.
#
#   switch32/sign_update.sh <vista.nro> [version]
#
# The version defaults to VISTA_VERSION in vita3k/switch/vista_version.h and
# must match the release's tag (without its v). The private key is
# $VISTA_UPDATE_KEY, by default ~/.config/vista/update-ed25519.pem: keep it
# off GitHub and backed up. Everyone who makes releases has their own, and its
# public half is in UPDATE_KEYS in vita3k/switch/switch_update.cpp. A Vista
# built before a key was added there refuses what that key signs.
#
# The file: four lines signed (Ed25519), then the signature in hex:
#   Vista update
#   version 1.0.0-rc2
#   size <bytes>
#   sha256 <hex>
#   signature <hex>
set -eu

nro=${1:?usage: sign_update.sh <vista.nro> [version]}
here=$(cd "$(dirname "$0")/.." && pwd)
header="$here/vita3k/switch/vista_version.h"
version=${2:-$(sed -n 's/^#define VISTA_VERSION "\(.*\)"$/\1/p' "$header")}
beta=$(sed -n 's/^#define VISTA_BETA \([0-9]*\)$/\1/p' "$header")
key=${VISTA_UPDATE_KEY:-$HOME/.config/vista/update-ed25519.pem}

[ -f "$nro" ] || { echo "no file $nro" >&2; exit 1; }
[ -f "$key" ] || { echo "no update key at $key" >&2; exit 1; }
[ -n "$version" ] || { echo "no version" >&2; exit 1; }
if [ -z "${2:-}" ] && [ "${beta:-0}" != "0" ]; then
  echo "vista_version.h says VISTA_BETA $beta: a release is built with VISTA_BETA 0" >&2
  exit 1
fi

# OpenSSL 3 or newer (Ed25519 with -rawin); macOS's own is LibreSSL.
openssl=openssl
for o in /opt/homebrew/bin/openssl /opt/homebrew/opt/openssl@3/bin/openssl /usr/local/opt/openssl@3/bin/openssl; do
  [ -x "$o" ] && { openssl=$o; break; }
done

# Only a key Vista knows.
public=$("$openssl" pkey -in "$key" -pubout -outform DER | tail -c 32 | od -An -tx1 -v | tr -d ' \n')
known=$(sed -n '/ UPDATE_KEYS\[/,/^};/p' "$here/vita3k/switch/switch_update.cpp" | grep -o '0x[0-9a-f][0-9a-f]' | sed 's/^0x//' | tr -d '\n')
case "$known" in
  *"$public"*) ;;
  *) echo "$key is not one of UPDATE_KEYS in vita3k/switch/switch_update.cpp: Vista would refuse the update" >&2; exit 1 ;;
esac

size=$(wc -c < "$nro" | tr -d ' ')
sha=$("$openssl" dgst -sha256 -r "$nro" | cut -d' ' -f1)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
printf 'Vista update\nversion %s\nsize %s\nsha256 %s\n' "$version" "$size" "$sha" > "$work/message"
"$openssl" pkeyutl -sign -rawin -inkey "$key" -in "$work/message" -out "$work/signature"
# Checked with the key's public half before it is written.
"$openssl" pkey -in "$key" -pubout -out "$work/public.pem"
"$openssl" pkeyutl -verify -rawin -pubin -inkey "$work/public.pem" -in "$work/message" -sigfile "$work/signature" > /dev/null
{ cat "$work/message"; printf 'signature %s\n' "$(od -An -tx1 -v "$work/signature" | tr -d ' \n')"; } > "$nro.sig"
echo "$nro.sig: Vista $version, $size bytes, sha256 $sha"
