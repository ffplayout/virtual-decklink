#!/bin/bash
# State-transition tests use fake originals because no Blackmagic signing key is
# available. Production signature checks are not bypassed by environment flags.
set -euo pipefail
source "$(dirname "$0")/../packaging/macos/scripts/lifecycle.sh"
eval "$(declare -f vdl_is_blackmagic | sed '1s/vdl_is_blackmagic/vdl_real_is_blackmagic/')"

work=$(mktemp -d "${TMPDIR:-/tmp}/vdl-lifecycle-test.XXXXXX")
trap 'rm -rf "$work"' EXIT
confirm_count=0
allow_confirm=false
vdl_confirm_replace() {
    confirm_count=$((confirm_count + 1))
    [[ $allow_confirm == true ]]
}
vdl_is_blackmagic() {
    if [[ ${reject_copy:-false} == true && $1 == */.pending.*/* ]]; then return 1; fi
    [[ $(vdl_bundle_id "$1") == com.blackmagic-design.DeckLinkAPI && -f $1/original-marker ]]
}
make_framework() {
    local path=$1 id=$2
    mkdir -p "$path/Versions/A/Resources"
    ln -s A "$path/Versions/Current"
    ln -s Versions/Current/Resources "$path/Resources"
    ln -s Versions/Current/DeckLinkAPI "$path/DeckLinkAPI"
    /usr/libexec/PlistBuddy -c "Add :CFBundleIdentifier string $id" "$path/Resources/Info.plist" >/dev/null
    /usr/libexec/PlistBuddy -c 'Add :CFBundleExecutable string DeckLinkAPI' "$path/Resources/Info.plist"
    printf 'Original executable\n' > "$path/Versions/A/DeckLinkAPI"
}
install_emulator() { make_framework "$vdl_framework" "$vdl_our_id"; }
check() { if ! "$@"; then echo "Assertion failed: $*" >&2; exit 1; fi; }

# No original: no confirmation and no backup.
vdl_prepare_install "$work/empty"
check test "$confirm_count" = 0
check test ! -e "$vdl_backup"
install_emulator
vdl_remove_framework "$work/empty"
check test ! -e "$vdl_framework"

# Cancellation leaves original intact and makes no backup.
vdl_paths "$work/cancel"
make_framework "$vdl_framework" com.blackmagic-design.DeckLinkAPI
touch "$vdl_framework/original-marker"
if vdl_real_is_blackmagic "$vdl_framework"; then
    echo 'Production signature check accepted an unsigned fake original' >&2
    exit 1
fi
if vdl_prepare_install "$work/cancel"; then exit 1; fi
check test "$confirm_count" = 1
check test -f "$vdl_framework/original-marker"
check test ! -e "$vdl_state"

# Approval creates a verified backup, preserving symlinks and permissions.
allow_confirm=true
chmod 751 "$vdl_framework/Versions/A/DeckLinkAPI"
reject_copy=true
if vdl_prepare_install "$work/cancel"; then exit 1; fi
check test -f "$vdl_framework/original-marker"
check test ! -e "$vdl_backup"
reject_copy=false
vdl_prepare_install "$work/cancel"
check test "$confirm_count" = 3
check test ! -e "$vdl_framework"
check test -f "$vdl_backup/original-marker"
check test -L "$vdl_backup/Resources"
check test "$(stat -f %Lp "$vdl_backup/Versions/A/DeckLinkAPI")" = 751
install_emulator

# Reinstalling the emulator retains the first original backup, without prompting.
vdl_prepare_install "$work/cancel"
check test "$confirm_count" = 3
check test -f "$vdl_backup/original-marker"
install_emulator
vdl_remove_framework "$work/cancel"
check test -f "$vdl_framework/original-marker"
check test -L "$vdl_framework/Resources"
check test "$(stat -f %Lp "$vdl_framework/Versions/A/DeckLinkAPI")" = 751
check test ! -e "$vdl_backup"

# Unknown frameworks are never deleted or backed up, even if a user would consent.
vdl_paths "$work/unknown"
make_framework "$vdl_framework" org.somebody.Else
if vdl_prepare_install "$work/unknown"; then exit 1; fi
check test "$confirm_count" = 3
check test -d "$vdl_framework"

# Recovery after an interrupted install works when the framework is absent.
vdl_paths "$work/interrupted"
mkdir -p "$(dirname "$vdl_backup")"
make_framework "$vdl_backup" com.blackmagic-design.DeckLinkAPI
touch "$vdl_backup/original-marker"
vdl_remove_framework "$work/interrupted"
check test -f "$vdl_framework/original-marker"

# An original installed later and an older backup must both survive a conflict.
vdl_paths "$work/conflict"
make_framework "$vdl_framework" com.blackmagic-design.DeckLinkAPI
touch "$vdl_framework/original-marker"
mkdir -p "$(dirname "$vdl_backup")"
make_framework "$vdl_backup" com.blackmagic-design.DeckLinkAPI
touch "$vdl_backup/original-marker"
printf 'Newer original\n' > "$vdl_framework/Versions/A/DeckLinkAPI"
if vdl_prepare_install "$work/conflict"; then exit 1; fi
if vdl_remove_framework "$work/conflict"; then exit 1; fi
check test -f "$vdl_framework/original-marker"
check test -f "$vdl_backup/original-marker"

# Damaged backups never cause removal of the installed emulator.
rm "$vdl_backup/original-marker"
rm -rf "$vdl_framework"
install_emulator
if vdl_remove_framework "$work/conflict"; then exit 1; fi
check test "$(vdl_bundle_id "$vdl_framework")" = "$vdl_our_id"

# A stop after backup commit but before replacement leaves two identical originals.
vdl_paths "$work/duplicate"
make_framework "$vdl_framework" com.blackmagic-design.DeckLinkAPI
touch "$vdl_framework/original-marker"
mkdir -p "$(dirname "$vdl_backup")"
ditto "$vdl_framework" "$vdl_backup"
vdl_remove_framework "$work/duplicate"
check test -f "$vdl_framework/original-marker"
check test ! -e "$vdl_backup"

# The same partial state can also resume installation after another explicit approval.
mkdir -p "$(dirname "$vdl_backup")"
ditto "$vdl_framework" "$vdl_backup"
vdl_prepare_install "$work/duplicate"
check test "$confirm_count" = 4
check test ! -e "$vdl_framework"
check test -f "$vdl_backup/original-marker"
install_emulator
vdl_remove_framework "$work/duplicate"
check test -f "$vdl_framework/original-marker"
echo 'Installer confirmation, backup, update, conflict and restore tests passed'
