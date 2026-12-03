#!/bin/bash
# Removes Virtual DeckLink completely.
# Run with: sudo /usr/local/share/virtual-decklink/uninstall.sh
set -euo pipefail
export PATH=/usr/bin:/bin:/usr/sbin:/sbin
source "$(dirname "$0")/lifecycle.sh"

# VIRTUAL_DECKLINK_ROOT relocates all paths, which allows testing without root.
root=${VIRTUAL_DECKLINK_ROOT:-}
share="$root/usr/local/share/virtual-decklink"
player="$root/usr/local/bin/virtual-decklink"
package_id=org.virtual-decklink.pkg

if [[ -z $root && $EUID -ne 0 ]]; then
    echo "Run as root: sudo $0" >&2
    exit 1
fi

vdl_remove_framework "$root"

if [[ -z $root ]]; then
    pkgutil --forget "$package_id" >/dev/null 2>&1 || true
fi
rm -f "$player"
# The running script lives in $share, so remove it last.
rm -rf "$share"
echo "Virtual DeckLink uninstalled. Restart DaVinci Resolve or other DeckLink applications."
