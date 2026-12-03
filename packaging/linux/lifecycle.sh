#!/bin/bash
# Loader activation leaves the files owned by Desktop Video untouched.
vdl_linux_paths() {
    local root=${1%/}
    vdl_libdir="$root/usr/lib/virtual-decklink"
    vdl_library="$vdl_libdir/libDeckLinkAPI.so"
    vdl_config="$root/etc/ld.so.conf.d/00-virtual-decklink.conf"
    vdl_state="$root/var/lib/virtual-decklink"
    vdl_disabled="$vdl_state/disabled"
}

vdl_config_text() { printf '# Managed by virtual-decklink\n/usr/lib/virtual-decklink\n'; }
vdl_config_owned() {
    [[ -f $vdl_config && ! -L $vdl_config ]] &&
        [[ $(cat "$vdl_config") == "$(vdl_config_text)" ]]
}

vdl_provider_paths() {
    local path
    {
        /sbin/ldconfig -p 2>/dev/null | awk '$1 == "libDeckLinkAPI.so" {print $NF}'
        for path in /usr/lib/libDeckLinkAPI.so /usr/lib64/libDeckLinkAPI.so \
                    /usr/lib/*-linux-gnu/libDeckLinkAPI.so /usr/local/lib/libDeckLinkAPI.so; do
            [[ ! -e $path ]] || printf '%s\n' "$path"
        done
    } | sort -u | while IFS= read -r path; do
        [[ $path == "$vdl_library" || ! -f $path ]] || printf '%s\n' "$path"
    done
}

vdl_selected_provider() {
    local abi
    case $(uname -m) in x86_64) abi=x86-64 ;; aarch64|arm64) abi=AArch64 ;; *) return 1 ;; esac
    /sbin/ldconfig -p 2>/dev/null | awk -v abi="$abi" \
        '$1 == "libDeckLinkAPI.so" && index($0, abi) && !found {print $NF; found=1}'
}
# Debian's wrapper normally defers this during package scripts. Verification
# needs the cache immediately; on RPM systems the extra variable is harmless.
vdl_update_cache() { LDCONFIG_NOTRIGGER=1 /sbin/ldconfig; }

vdl_confirm_provider() {
    local answer
    echo 'WARNING: An existing DeckLink provider was found.' >&2
    echo 'Virtual DeckLink will take precedence globally for applications using the loader search path.' >&2
    echo 'The existing files stay in place and a recovery backup will be saved.' >&2
    if [[ ${DEBIAN_FRONTEND:-} == noninteractive ]]; then return 1; fi
    if ! { exec 3<>/dev/tty; } 2>/dev/null; then
        echo 'A terminal and explicit confirmation are required. Run the package install from a terminal.' >&2
        return 1
    fi
    printf 'Type YES to continue, or press Enter to cancel: ' >&3
    IFS= read -r answer <&3 || answer=
    exec 3>&-
    [[ $answer == YES ]]
}

vdl_check_configuration() {
    if [[ -L $vdl_state || -L $vdl_disabled ]]; then
        echo 'Refusing symbolic links in the activation state.' >&2; return 1
    fi
    if [[ -e $vdl_config || -L $vdl_config ]]; then
        vdl_config_owned || { echo "Unrecognized loader configuration: $vdl_config" >&2; return 1; }
    fi
    if [[ -e $vdl_disabled && ! -f $vdl_disabled ]]; then
        echo "Unrecognized activation preference: $vdl_disabled" >&2; return 1
    fi
}

vdl_check_backup() {
    if [[ -L $vdl_state/backup ]]; then
        echo 'Refusing a symbolic link as backup.' >&2; return 1
    fi
    if [[ -e $vdl_state/backup ]]; then
        [[ -f $vdl_state/backup/SHA256SUMS && -f $vdl_state/backup/providers ]] &&
            (cd "$vdl_state/backup" && sha256sum --status -c SHA256SUMS) || {
                echo "Backup is incomplete or damaged: $vdl_state/backup" >&2; return 1;
            }
    fi
}

vdl_check_state() { vdl_check_configuration && vdl_check_backup; }
vdl_is_disabled() { [[ -f $vdl_disabled && ! -L $vdl_disabled ]]; }

vdl_mark_disabled() {
    local stage
    mkdir -p "$vdl_state" && chmod 700 "$vdl_state" || return 1
    stage=$(mktemp "$vdl_state/.disabled.XXXXXX") || return 1
    if ! printf 'disabled\n' > "$stage" || ! chmod 600 "$stage" || ! mv -fT -- "$stage" "$vdl_disabled"; then
        rm -f -- "$stage"; return 1
    fi
}

# Package upgrades/reconfiguration preserve an explicit user choice. Manual
# enable bypasses these wrappers and asks for consent again when appropriate.
vdl_linux_prepare_install() {
    vdl_check_configuration || return 1
    # Older packages recorded disable only by removing the loader config.
    # During a real upgrade, preserve that inactive state as a user preference.
    if [[ ${1:-install} == upgrade ]] && ! vdl_config_owned && ! vdl_is_disabled; then
        vdl_mark_disabled || return 1
    fi
    if vdl_is_disabled; then return 0; fi
    vdl_linux_prepare
}

vdl_linux_configure() {
    vdl_check_configuration || return 1
    if vdl_is_disabled; then
        vdl_linux_deactivate || return 1
        echo 'Virtual DeckLink remains disabled by user preference.'
        return 0
    fi
    vdl_linux_activate
}

vdl_linux_prepare() {
    local providers stage path index=0
    vdl_check_state || return 1
    # An emulator upgrade neither prompts again nor overwrites the first backup.
    if vdl_config_owned; then return 0; fi
    providers=$(vdl_provider_paths) || return 1
    if [[ -z $providers ]]; then return 0; fi
    vdl_confirm_provider || { echo 'Installation cancelled; existing provider unchanged.' >&2; return 1; }
    if [[ -e $vdl_state/backup ]]; then return 0; fi
    mkdir -p "$vdl_state" || return 1
    chmod 700 "$vdl_state" || return 1
    stage=$(mktemp -d "$vdl_state/.pending.XXXXXX") || return 1
    while IFS= read -r path; do
        index=$((index + 1))
        if ! cp -pL -- "$path" "$stage/provider-$index.so" ||
           ! cmp -s -- "$path" "$stage/provider-$index.so"; then
            rm -rf -- "$stage"; return 1
        fi
        printf '%s\t%s\n' "provider-$index.so" "$path" >> "$stage/providers"
        (cd "$stage" && sha256sum "provider-$index.so") >> "$stage/SHA256SUMS" || {
            rm -rf -- "$stage"; return 1;
        }
    done <<< "$providers"
    (cd "$stage" && sha256sum providers) >> "$stage/SHA256SUMS" || return 1
    mv -T -- "$stage" "$vdl_state/backup" || return 1
    echo "Existing provider backed up to $vdl_state/backup"
}

vdl_linux_activate() {
    local stage providers was_active=false
    vdl_check_state || return 1
    [[ -f $vdl_library ]] || { echo "Missing emulator library: $vdl_library" >&2; return 1; }
    providers=$(vdl_provider_paths) || return 1
    if ! vdl_config_owned && [[ -n $providers && ! -d $vdl_state/backup ]]; then
        echo 'A provider appeared after pre-install; explicit confirmation is required before activation.' >&2
        return 1
    fi
    if vdl_config_owned; then
        was_active=true
    else
        mkdir -p "$(dirname "$vdl_config")" || return 1
        stage=$(mktemp "$(dirname "$vdl_config")/.virtual-decklink.XXXXXX") || return 1
        if ! vdl_config_text > "$stage" || ! chmod 644 "$stage" || ! mv -fT -- "$stage" "$vdl_config"; then
            rm -f -- "$stage"; return 1
        fi
    fi
    if ! vdl_update_cache || [[ $(vdl_selected_provider) != "$vdl_library" ]]; then
        if [[ $was_active == false ]]; then rm -f -- "$vdl_config" || return 1; fi
        vdl_update_cache || echo 'Loader cache refresh also failed during rollback; retry after resolving the error.' >&2
        echo 'Could not activate Virtual DeckLink; previous loader configuration retained.' >&2
        return 1
    fi
    echo 'Virtual DeckLink activated. Restart DeckLink applications.'
}

vdl_linux_deactivate() {
    local rollback
    # Original provider files never changed, so a broken recovery copy must not
    # prevent disabling the emulator or removing its package.
    vdl_check_configuration || return 1
    if vdl_config_owned; then
        rollback=$(mktemp "$(dirname "$vdl_config")/.virtual-decklink.rollback.XXXXXX") || return 1
        if ! mv -fT -- "$vdl_config" "$rollback"; then rm -f -- "$rollback"; return 1; fi
        if ! vdl_update_cache; then
            mv -fT -- "$rollback" "$vdl_config" || { echo "Restore loader configuration manually from $rollback" >&2; return 1; }
            vdl_update_cache || echo 'Loader cache refresh also failed during rollback; retry after resolving the error.' >&2
            echo 'Could not disable Virtual DeckLink; previous loader configuration restored.' >&2
            return 1
        fi
        rm -f -- "$rollback" || echo "Could not remove temporary rollback file: $rollback" >&2
    else
        vdl_update_cache || return 1
    fi
    echo 'Original loader selection restored. Original provider files were not modified.'
}

vdl_linux_disable() {
    local was_disabled=false
    vdl_check_configuration || return 1
    if vdl_is_disabled; then was_disabled=true; else vdl_mark_disabled || return 1; fi
    if ! vdl_linux_deactivate; then
        if [[ $was_disabled == false ]]; then rm -f -- "$vdl_disabled" || return 1; fi
        return 1
    fi
}

vdl_linux_enable() {
    local was_disabled=false
    vdl_linux_prepare || return 1
    if vdl_is_disabled; then
        was_disabled=true
        rm -f -- "$vdl_disabled" || return 1
    fi
    if ! vdl_linux_activate; then
        if [[ $was_disabled == true ]]; then vdl_mark_disabled || return 1; fi
        return 1
    fi
}

vdl_linux_cleanup() {
    # Keep recovery copies if originals disappeared or changed while we were installed.
    local file path complete=true
    vdl_check_configuration || return 1
    rm -f -- "$vdl_disabled" || return 1
    if ! vdl_check_backup; then
        echo "Damaged recovery backup retained for manual recovery: $vdl_state/backup" >&2
        return 0
    fi
    if [[ ! -f $vdl_state/backup/providers ]]; then
        rmdir "$vdl_state" 2>/dev/null || true
        return 0
    fi
    while IFS=$'\t' read -r file path; do
        if ! cmp -s -- "$vdl_state/backup/$file" "$path"; then complete=false; fi
    done < "$vdl_state/backup/providers"
    if [[ $complete == true ]]; then
        rm -rf -- "$vdl_state/backup"
        rmdir "$vdl_state" 2>/dev/null || true
    else
        echo "Recovery backup retained because original files changed or disappeared: $vdl_state/backup" >&2
    fi
}
