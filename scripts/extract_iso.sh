#!/usr/bin/env bash
# Usage: scripts/extract_iso.sh <path-to-LOTR-The-Third-Age-USA.iso>
# Extracts the disc into game/ (the runtime mounts cdrom0: on the ELF's directory).
source "$(dirname "$0")/common.sh"
ISO="${1:-}"
[ -f "$ISO" ] || { echo "usage: $0 <iso>"; exit 1; }
mkdir -p "$GAME_DIR"
bsdtar -xf "$ISO" -C "$GAME_DIR"
chmod -R u+w "$GAME_DIR"
# The executable of another release extracted here before.
boot="$(sed -n 's/^BOOT2.*\\\([^;\\]*\);.*/\1/p' "$GAME_DIR/SYSTEM.CNF" 2>/dev/null || true)"
for other in SLUS_210.27 SLES_528.03; do
    if [ -n "$boot" ] && [ "$other" != "$boot" ]; then rm -f "$GAME_DIR/$other"; fi
done
source "$(dirname "$0")/common.sh" # ELF again: the release just extracted
[ -f "$ELF" ] || { echo "ELF not found after extraction: $ELF (is this the USA SLUS-21027 or the German SLES-52803 disc?)"; exit 1; }
echo "Extracted to $GAME_DIR"
