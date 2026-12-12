#!/usr/bin/env bash
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
if [[ $(uname -s) != Darwin ]]; then
    echo "Build the app on macOS with the Xcode command-line tools installed." >&2
    exit 2
fi
output=${1:-"$root/build/macos"}
mkdir -p "$output"
output=$(cd "$output" && pwd)
work=$(mktemp -d "${TMPDIR:-/tmp}/site-audit.XXXXXX")
distribution=
trap 'rm -rf "$work"; if [[ -n "$distribution" ]]; then rm -rf "$distribution"; fi' EXIT
arch=$(uname -m)
app="$work/Site Audit.app"
contents="$app/Contents"
mkdir -p "$contents"/{MacOS,Helpers,Frameworks,Resources}
cp "$root/macos/Info.plist" "$contents/Info.plist"
plutil -lint "$contents/Info.plist" >/dev/null
# Require explicit opt-in rather than silently overwrite an earlier package.
archive="$output/Site-Audit-macOS-$arch.zip"
[[ ! -e "$archive" ]] || { echo "Package already exists: $archive" >&2; exit 2; }

target=all
if [[ ${SITE_AUDIT_MAC_SMOKE:-0} == 1 ]]; then target=test; fi
make -C "$root" -j"$(sysctl -n hw.logicalcpu)" BUILD_DIR="$work/engine" LDFLAGS="-Wl,-headerpad_max_install_names" "$target"
cp "$work/engine/site-audit" "$contents/Helpers/site-audit"
python3 "$root/macos/bundle-dependencies.py" "$contents/Helpers/site-audit" "$contents/Frameworks"

core_sources=(
    "$root/macos/Models.swift"
    "$root/macos/ReportArchive.swift"
    "$root/macos/ScanProgress.swift"
    "$root/macos/Favicons.swift"
    "$root/macos/Keychain.swift"
    "$root/macos/Workspace.swift"
)
app_sources=(
    "${core_sources[@]}"
    "$root/macos/ReportBrowser.swift"
    "$root/macos/OptionsViews.swift"
    "$root/macos/SiteAuditApp.swift"
)
swift_flags=(-parse-as-library -swift-version 5 -enable-bare-slash-regex -target "$arch-apple-macosx14.0")
xcrun swiftc "${swift_flags[@]}" -O "${app_sources[@]}" -o "$contents/MacOS/SiteAudit"

mkdir "$work/SiteAudit.iconset"
xcrun swift "$root/macos/Icon.swift" "$work/SiteAudit.iconset"
iconutil -c icns "$work/SiteAudit.iconset" -o "$contents/Resources/SiteAudit.icns"

minimum=$(python3 "$root/macos/minimum-system.py" "$contents/MacOS/SiteAudit" "$contents/Helpers/site-audit" "$contents"/Frameworks/*.dylib)
/usr/libexec/PlistBuddy -c "Set :LSMinimumSystemVersion $minimum" "$contents/Info.plist"
printf 'Minimum macOS version: %s\n' "$minimum"

identity=${SITE_AUDIT_MAC_SIGN_IDENTITY:--}
sign_args=(--force --sign "$identity")
if [[ "$identity" != "-" ]]; then sign_args+=(--options runtime --timestamp); fi
while IFS= read -r -d '' library; do
    codesign "${sign_args[@]}" "$library"
done < <(find "$contents/Frameworks" -type f -print0)
codesign "${sign_args[@]}" "$contents/Helpers/site-audit"
codesign "${sign_args[@]}" "$app"
codesign --verify --deep --strict "$app"
"$contents/Helpers/site-audit" --version

if [[ ${SITE_AUDIT_MAC_SMOKE:-0} == 1 ]]; then
    xcrun swiftc "${swift_flags[@]}" "${core_sources[@]}" "$root/macos/Smoke.swift" -o "$work/smoke"
    python3 "$root/macos/test_bundle.py" "$work/smoke" "$app"
fi
distribution=$(mktemp -d "$output/.site-audit.XXXXXX")
ditto -c -k --sequesterRsrc --keepParent "$app" "$distribution/package.zip"
python3 -c 'import os,sys; os.link(sys.argv[1], sys.argv[2])' "$distribution/package.zip" "$archive"
printf 'Created %s\n' "$archive"
