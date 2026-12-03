#!/bin/bash
# Filesystem tests isolate all paths and replace cache/terminal access with test doubles.
set -euo pipefail
# shellcheck source=packaging/linux/lifecycle.sh
source "$(dirname "$0")/../packaging/linux/lifecycle.sh"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
vdl_linux_paths "$work"
mkdir -p "$vdl_libdir" "$work/original"
printf emulator > "$vdl_library"
original="$work/original/libDeckLinkAPI.so"
allow=false
prompts=0
cache=
fail_updates=0
vdl_provider_paths() { if [[ -f $original ]]; then printf '%s\n' "$original"; fi; }
vdl_confirm_provider() { prompts=$((prompts + 1)); [[ $allow == true ]]; }
vdl_update_cache() {
    if (( fail_updates > 0 )); then fail_updates=$((fail_updates - 1)); return 1; fi
    cache=
    if vdl_config_owned; then cache=$vdl_library; elif [[ -f $original ]]; then cache=$original; fi
}
vdl_selected_provider() { echo "$cache"; }
check() { if ! "$@"; then echo "Assertion failed: $*" >&2; exit 1; fi; }

vdl_linux_prepare_install
vdl_linux_configure
check test "$prompts" = 0
vdl_linux_disable
check test ! -e "$vdl_config"
check test -f "$vdl_disabled"
vdl_linux_prepare_install
vdl_linux_configure
check test ! -e "$vdl_config"
check test "$cache" = ''
check test "$prompts" = 0
vdl_linux_enable
check test ! -e "$vdl_disabled"
vdl_linux_deactivate
vdl_linux_cleanup

# Legacy packages had no preference marker: missing config on upgrade was disabled.
vdl_linux_prepare_install upgrade
vdl_linux_configure
check test -f "$vdl_disabled"
check test ! -e "$vdl_config"
check test "$prompts" = 0
vdl_linux_enable
vdl_linux_deactivate
vdl_linux_cleanup

printf original > "$original"
if vdl_linux_prepare; then exit 1; fi
check test "$prompts" = 1
check test ! -e "$vdl_state/backup"
check test "$(cat "$original")" = original
allow=true
vdl_linux_prepare
vdl_linux_activate
check test "$prompts" = 2
check cmp "$original" "$vdl_state/backup/provider-1.so"
vdl_linux_prepare
check test "$prompts" = 2

# A failed disable restores exact configuration, cache and preference.
config_before=$(sha256sum "$vdl_config")
fail_updates=1
if vdl_linux_disable; then exit 1; fi
check test "$(sha256sum "$vdl_config")" = "$config_before"
check test "$cache" = "$vdl_library"
check test ! -e "$vdl_disabled"

# Even when both cache refresh attempts fail, the old config/preference survive.
fail_updates=2
if vdl_linux_disable; then exit 1; fi
check test "$(sha256sum "$vdl_config")" = "$config_before"
check test "$cache" = "$vdl_library"
check test ! -e "$vdl_disabled"

# Failed refreshes during an enabled upgrade must not delete its configuration.
fail_updates=1
if vdl_linux_activate; then exit 1; fi
check test "$(sha256sum "$vdl_config")" = "$config_before"
check test "$cache" = "$vdl_library"

# Failed manual enable must restore the disabled preference and original cache.
vdl_linux_disable
fail_updates=1
if vdl_linux_enable; then exit 1; fi
check test -f "$vdl_disabled"
check test ! -e "$vdl_config"
check test "$cache" = "$original"
before=$prompts
vdl_linux_prepare_install
vdl_linux_configure
check test "$prompts" = "$before"
check test ! -e "$vdl_config"
vdl_linux_enable
check test ! -e "$vdl_disabled"

# Vendor updates stay in the vendor's path. Deactivation never rolls them back.
printf newer-original > "$original"
vdl_linux_deactivate
vdl_linux_cleanup
check test "$(cat "$original")" = newer-original
check test "$(cat "$vdl_state/backup/provider-1.so")" = original

# Corrupt backups and unknown config files are retained for manual recovery.
printf damaged >> "$vdl_state/backup/provider-1.so"
if vdl_linux_prepare; then exit 1; fi
vdl_linux_disable
check test ! -e "$vdl_config"
check test -f "$vdl_disabled"
check test "$cache" = "$original"
before=$prompts
vdl_linux_prepare_install
vdl_linux_configure
check test "$prompts" = "$before"
if vdl_linux_enable; then exit 1; fi
check test -f "$vdl_disabled"
vdl_linux_cleanup
check test -f "$vdl_state/backup/provider-1.so"
check test ! -e "$vdl_disabled"
rm -rf "$vdl_state"
printf 'Foreign configuration\n' > "$vdl_config"
if vdl_linux_prepare; then exit 1; fi
check test "$(cat "$vdl_config")" = 'Foreign configuration'
echo 'Linux activation, disabled upgrades, cache rollback, damaged backup and conflict tests passed'
