#!/bin/bash
# Removes Virtual DeckLink completely.
# Run with: sudo /usr/local/share/virtual-decklink/uninstall.sh
set -euo pipefail

# VIRTUAL_DECKLINK_ROOT relocates all paths, which allows testing without root.
root=${VIRTUAL_DECKLINK_ROOT:-}
frameworks="$root/Library/Frameworks"
framework="$frameworks/DeckLinkAPI.framework"
share="$root/usr/local/share/virtual-decklink"
our_id=org.virtual-decklink.DeckLinkAPI
package_id=org.virtual-decklink.pkg

if [[ -z $root && $EUID -ne 0 ]]; then
    echo "Run as root: sudo $0" >&2
    exit 1
fi

installed_id=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleIdentifier' \
    "$framework/Resources/Info.plist" 2>/dev/null || true)

if [[ $installed_id == "$our_id" ]]; then
    rm -rf "$framework"
    echo "Removed $framework"
elif [[ -e $framework || -L $framework ]]; then
    echo "Leaving $framework in place: it is not the Virtual DeckLink framework." >&2
fi

if [[ -z $root ]]; then
    pkgutil --forget "$package_id" >/dev/null 2>&1 || true
fi
# The running script lives in $share, so remove it last.
rm -rf "$share"
echo "Virtual DeckLink uninstalled. Restart DaVinci Resolve or other DeckLink applications."
