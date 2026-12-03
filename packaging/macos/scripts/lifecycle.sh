#!/bin/bash
# Shared by package scripts and the installed uninstaller.

vdl_our_id=org.virtual-decklink.DeckLinkAPI

vdl_bundle_id() {
    /usr/libexec/PlistBuddy -c 'Print :CFBundleIdentifier' "$1/Resources/Info.plist" 2>/dev/null || true
}

vdl_is_blackmagic() {
    local executable
    executable=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleExecutable' "$1/Resources/Info.plist" 2>/dev/null) || return 1
    [[ $executable == DeckLinkAPI ]] || return 1
    # Accept an intact Apple-certified Blackmagic signature, not just a bundle name.
    /usr/bin/codesign --verify --strict -R \
        'anchor apple generic and certificate leaf[subject.OU] = "9ZGFBWLSYP"' "$1" >/dev/null 2>&1
}

vdl_kind() {
    if [[ -L $1 ]]; then echo unknown
    elif [[ ! -e $1 ]]; then echo absent
    elif [[ $(vdl_bundle_id "$1") == "$vdl_our_id" ]]; then echo emulator
    elif vdl_is_blackmagic "$1"; then echo blackmagic
    else echo unknown
    fi
}

vdl_same_contents() {
    /usr/bin/diff -qr --no-dereference "$1" "$2" >/dev/null 2>&1
}

vdl_paths() {
    local root=${1%/}
    vdl_framework="$root/Library/Frameworks/DeckLinkAPI.framework"
    vdl_state="$root/Library/Application Support/virtual-decklink"
    vdl_backup="$vdl_state/backup/DeckLinkAPI.framework"
}

vdl_confirm_replace() {
    local user uid reply script
    script="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/confirm-replacement.applescript"
    user=$(/usr/bin/stat -f '%Su' /dev/console)
    if [[ $user != root && $user != loginwindow && $user != _mbsetupuser ]]; then
        uid=$(/usr/bin/id -u "$user") || return 1
        if [[ $EUID == 0 ]]; then
            reply=$(/bin/launchctl asuser "$uid" /usr/bin/sudo -u "$user" \
                /usr/bin/osascript - < "$script") || return 1
        else
            reply=$(/usr/bin/osascript - < "$script") || return 1
        fi
        [[ $reply == Continue ]]
        return
    fi
    if [[ -t 0 ]]; then
        echo "WARNING: The Blackmagic DeckLink framework will be backed up and replaced globally."
        echo "Real DeckLink devices will be unavailable through this framework until uninstall."
        read -r -p 'Continue? Type YES to replace the original: ' reply || return 1
        [[ $reply == YES ]]
        return
    fi
    echo "An interactive confirmation is required to replace the Blackmagic framework." >&2
    return 1
}

vdl_prepare_install() {
    vdl_paths "$1"
    local kind backup_kind stage
    if [[ -L $vdl_state || -L $vdl_state/backup ]]; then
        echo "Backup directories must not be symbolic links; installation stopped." >&2
        return 1
    fi
    kind=$(vdl_kind "$vdl_framework")
    backup_kind=$(vdl_kind "$vdl_backup")
    if [[ $kind == unknown || ( $backup_kind != absent && $backup_kind != blackmagic ) ]]; then
        echo "Unrecognized framework or backup; leaving all existing files unchanged." >&2
        return 1
    fi
    if [[ $kind == blackmagic ]]; then
        if [[ $backup_kind != absent ]] && ! vdl_same_contents "$vdl_framework" "$vdl_backup"; then
            echo "An original backup already exists at $vdl_backup; refusing to overwrite either original." >&2
            return 1
        fi
        vdl_confirm_replace || { echo "Installation cancelled; original framework unchanged." >&2; return 1; }
        # A previous installation may have stopped after saving the backup but
        # before removing the identical original. Reuse that backup safely.
        if [[ $backup_kind == blackmagic ]]; then
            rm -rf "$vdl_framework" || return 1
            return 0
        fi
        # Commit a verified copy before removing anything at the original path.
        mkdir -p "$vdl_state/backup" || return 1
        chmod 700 "$vdl_state" "$vdl_state/backup" || return 1
        stage=$(mktemp -d "$vdl_state/backup/.pending.XXXXXX") || return 1
        if ! /usr/bin/ditto "$vdl_framework" "$stage/DeckLinkAPI.framework" ||
           ! vdl_is_blackmagic "$stage/DeckLinkAPI.framework" ||
           ! vdl_same_contents "$vdl_framework" "$stage/DeckLinkAPI.framework"; then
            rm -rf "$stage"
            echo "Could not verify original backup; original framework unchanged." >&2
            return 1
        fi
        if ! mv "$stage/DeckLinkAPI.framework" "$vdl_backup"; then
            rm -rf "$stage"
            return 1
        fi
        rmdir "$stage" || return 1
        echo "Original framework backed up to $vdl_backup"
    fi
    if [[ $kind == emulator || $kind == blackmagic ]]; then
        rm -rf "$vdl_framework" || return 1
    fi
}

vdl_remove_framework() {
    vdl_paths "$1"
    local kind backup_kind
    if [[ -L $vdl_state || -L $vdl_state/backup ]]; then
        echo "Backup directories must not be symbolic links; uninstall stopped." >&2
        return 1
    fi
    kind=$(vdl_kind "$vdl_framework")
    backup_kind=$(vdl_kind "$vdl_backup")
    if [[ $backup_kind != absent && $backup_kind != blackmagic ]]; then
        echo "Original backup is unrecognized or damaged; leaving installation unchanged: $vdl_backup" >&2
        return 1
    fi
    if [[ $backup_kind == blackmagic && $kind == blackmagic ]] &&
       vdl_same_contents "$vdl_framework" "$vdl_backup"; then
        # The original is already restored, for example after an interrupted install.
        rm -rf "$vdl_backup" || return 1
        rmdir "$vdl_state/backup" "$vdl_state" 2>/dev/null || true
        echo "Blackmagic original is already in place."
        return 0
    fi
    if [[ $backup_kind == blackmagic && $kind != emulator && $kind != absent ]]; then
        echo "A different framework is now installed. Leaving it and the original backup unchanged: $vdl_backup" >&2
        return 1
    fi
    if [[ $kind == emulator ]]; then
        rm -rf "$vdl_framework" || return 1
        echo "Removed $vdl_framework"
    elif [[ $kind != absent ]]; then
        echo "Leaving $vdl_framework in place: it is not the Virtual DeckLink framework." >&2
    fi
    if [[ $backup_kind == blackmagic ]]; then
        mkdir -p "$(dirname "$vdl_framework")" || return 1
        mv "$vdl_backup" "$vdl_framework" || return 1
        echo "Restored Blackmagic framework to $vdl_framework"
        rmdir "$vdl_state/backup" "$vdl_state" 2>/dev/null || true
    fi
}
