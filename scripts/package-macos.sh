#!/usr/bin/env bash
# Packages the DeckLink framework and standalone SDL player for macOS.
#
# Signing and notarization are optional. The package is signed when these are set:
#   APPLE_CERTIFICATE                 Base64 .p12 with a "Developer ID Application" identity
#                                     (and, optionally, a "Developer ID Installer" identity)
#   APPLE_CERTIFICATE_PASSWORD        Password of that .p12
#   APPLE_SIGNING_IDENTITY            Name or SHA-1 of the Developer ID Application identity
#   APPLE_INSTALLER_CERTIFICATE       Optional Base64 .p12 holding the "Developer ID Installer" identity
#   APPLE_INSTALLER_CERTIFICATE_PASSWORD   Its password (defaults to APPLE_CERTIFICATE_PASSWORD)
# It is notarized and stapled when additionally set:
#   APPLE_API_KEY_ID, APPLE_API_PRIVATE_KEY, APPLE_ISSUER_ID
# REQUIRE_SIGNED=1 turns a missing signature or notarization into an error.

# Never trace certificate passwords or private key material, including with bash -x.
set +x
set -euo pipefail

cd "$(dirname "${BASH_SOURCE[0]}")/.."

if [[ $(uname -s) != Darwin ]]; then
    echo "Packaging requires macOS." >&2
    exit 1
fi

version=${VERSION:?Set VERSION, for example through make pkg.}
framework=build/DeckLinkAPI.framework
player=build/virtual-decklink
player_license=build/SDL3-LICENSE.txt
output="build/virtual-decklink-$version.pkg"
[[ -d $framework ]] || { echo "Run make framework first." >&2; exit 1; }
[[ -x $player && -f $player_license ]] || { echo "Run make player first." >&2; exit 1; }

work_dir=$(mktemp -d "${RUNNER_TEMP:-${TMPDIR:-/tmp}}/virtual-decklink-pkg.XXXXXX")
keychain="$work_dir/signing.keychain-db"
keychain_created=false
original_keychains=()
cleanup() {
    local status=$?
    trap - EXIT
    if [[ $keychain_created == true ]]; then
        security list-keychains -d user -s ${original_keychains[@]+"${original_keychains[@]}"} || status=1
        security delete-keychain "$keychain" >/dev/null 2>&1 || status=1
    fi
    rm -rf "$work_dir" || status=1
    exit "$status"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
umask 022

can_sign=false
if [[ -n ${APPLE_CERTIFICATE:-} && -n ${APPLE_CERTIFICATE_PASSWORD:-} && -n ${APPLE_SIGNING_IDENTITY:-} ]]; then
    can_sign=true
fi
can_notarize=false
if [[ -n ${APPLE_API_KEY_ID:-} && -n ${APPLE_API_PRIVATE_KEY:-} && -n ${APPLE_ISSUER_ID:-} ]]; then
    can_notarize=true
fi

import_certificate() {
    local data=$1 password=$2 file="$work_dir/certificate-$RANDOM.p12"
    printf '%s' "$data" | base64 --decode > "$file"
    security import "$file" -k "$keychain" -P "$password" -f pkcs12 \
        -T /usr/bin/codesign -T /usr/bin/productsign -T /usr/bin/security >/dev/null
    rm -f "$file"
}

installer_identity=''
if [[ $can_sign == true ]]; then
    keychain_password=$(openssl rand -hex 32)
    if [[ ${GITHUB_ACTIONS:-} == true ]]; then
        printf '::add-mask::%s\n' "$keychain_password"
    fi
    while IFS= read -r existing; do
        existing=$(printf '%s\n' "$existing" | sed -E 's/^[[:space:]]*"//; s/"[[:space:]]*$//')
        if [[ -n $existing ]]; then original_keychains+=("$existing"); fi
    done <<< "$(security list-keychains -d user)"
    security create-keychain -p "$keychain_password" "$keychain"
    keychain_created=true
    security set-keychain-settings -lut 21600 "$keychain"
    security unlock-keychain -p "$keychain_password" "$keychain"
    security list-keychains -d user -s "$keychain" ${original_keychains[@]+"${original_keychains[@]}"}
    echo "Import signing certificates."
    import_certificate "$APPLE_CERTIFICATE" "$APPLE_CERTIFICATE_PASSWORD"
    if [[ -n ${APPLE_INSTALLER_CERTIFICATE:-} ]]; then
        import_certificate "$APPLE_INSTALLER_CERTIFICATE" \
            "${APPLE_INSTALLER_CERTIFICATE_PASSWORD:-$APPLE_CERTIFICATE_PASSWORD}"
    fi
    security set-key-partition-list -S apple-tool:,apple:,codesign: \
        -s -k "$keychain_password" "$keychain" >/dev/null
    installer_identity=$(security find-identity -v "$keychain" \
        | sed -nE 's/^[[:space:]]*[0-9]+\)[[:space:]]+([[:xdigit:]]{40})[[:space:]]+"Developer ID Installer:.*/\1/p' \
        | head -n 1)
fi

root="$work_dir/root"
mkdir -p "$root/Library/Frameworks" "$root/usr/local/bin" "$root/usr/local/share/virtual-decklink"
ditto "$framework" "$root/Library/Frameworks/DeckLinkAPI.framework"
install -m 755 "$player" "$root/usr/local/bin/virtual-decklink"
install -m 644 "$player_license" "$root/usr/local/share/virtual-decklink/SDL3-LICENSE.txt"
install -m 755 packaging/macos/uninstall.sh "$root/usr/local/share/virtual-decklink/uninstall.sh"
install -m 644 packaging/macos/scripts/lifecycle.sh "$root/usr/local/share/virtual-decklink/lifecycle.sh"
xattr -cr "$root"

staged_framework="$root/Library/Frameworks/DeckLinkAPI.framework"
staged_player="$root/usr/local/bin/virtual-decklink"
if [[ $can_sign == true ]]; then
    echo "Sign framework and player."
    codesign --force --options runtime --timestamp --keychain "$keychain" \
        --sign "$APPLE_SIGNING_IDENTITY" "$staged_framework"
    codesign --force --options runtime --timestamp --keychain "$keychain" \
        --identifier org.virtual-decklink.player --sign "$APPLE_SIGNING_IDENTITY" "$staged_player"
else
    codesign --force --identifier org.virtual-decklink.player --sign - "$staged_player"
fi
codesign --verify --strict "$staged_framework"
codesign --verify --strict "$staged_player"

# The installer advertises the framework architectures; the player must run on each.
arch=$(lipo -archs "$framework/DeckLinkAPI")
lipo "$staged_player" -verify_arch $arch

# Installing must replace the framework in place instead of updating a relocated copy.
component_plist="$work_dir/component.plist"
pkgbuild --analyze --root "$root" "$component_plist" >/dev/null
count=$(grep -c RootRelativeBundlePath "$component_plist" || true)
for ((i = 0; i < count; i++)); do
    /usr/libexec/PlistBuddy -c "Add :$i:BundleIsRelocatable bool false" "$component_plist"
    /usr/libexec/PlistBuddy -c "Set :$i:BundleIsVersionChecked false" "$component_plist"
done

pkgbuild --root "$root" --component-plist "$component_plist" \
    --identifier org.virtual-decklink.pkg --version "$version" \
    --install-location / --scripts packaging/macos/scripts \
    "$work_dir/component.pkg" >/dev/null

sed -e "s/@VERSION@/$version/g" -e "s/@ARCH@/${arch// /,}/" \
    packaging/macos/distribution.xml.in > "$work_dir/distribution.xml"
unsigned="$work_dir/unsigned.pkg"
productbuild --distribution "$work_dir/distribution.xml" \
    --resources packaging/macos --package-path "$work_dir" "$unsigned" >/dev/null

mkdir -p build
rm -f "$output"
if [[ -n $installer_identity ]]; then
    echo "Sign installer package."
    productsign --keychain "$keychain" --timestamp --sign "$installer_identity" "$unsigned" "$output" >/dev/null
    pkgutil --check-signature "$output"
else
    cp "$unsigned" "$output"
    if [[ ${REQUIRE_SIGNED:-} == 1 ]]; then
        echo "No Developer ID Installer identity available." >&2
        exit 1
    fi
    echo "Warning: package is not signed." >&2
fi

if [[ -n $installer_identity && $can_notarize == true ]]; then
    key="$work_dir/AuthKey.p8"
    case "$APPLE_API_PRIVATE_KEY" in
        *'-----BEGIN PRIVATE KEY-----'*) printf '%s\n' "$APPLE_API_PRIVATE_KEY" > "$key" ;;
        *) printf '%s' "$APPLE_API_PRIVATE_KEY" | base64 --decode > "$key" ;;
    esac
    auth=(--key "$key" --key-id "$APPLE_API_KEY_ID" --issuer "$APPLE_ISSUER_ID")
    report="$work_dir/submission.json"
    submit_status=0
    xcrun notarytool submit "$output" "${auth[@]}" --wait --output-format json > "$report" || submit_status=$?
    submission=$(plutil -extract id raw -o - "$report" 2>/dev/null || true)
    status=$(plutil -extract status raw -o - "$report" 2>/dev/null || true)
    if [[ $submit_status != 0 || $status != Accepted ]]; then
        echo "Notarization failed: ${status:-no status}, submission ${submission:-unavailable}." >&2
        if [[ -n $submission ]]; then xcrun notarytool log "$submission" "${auth[@]}" || true; fi
        exit 1
    fi
    xcrun stapler staple "$output"
    spctl --assess --type install --verbose "$output"
elif [[ ${REQUIRE_SIGNED:-} == 1 ]]; then
    echo "Notarization credentials or installer signature missing." >&2
    exit 1
else
    echo "Warning: package is not notarized." >&2
fi

echo "Created $output"
