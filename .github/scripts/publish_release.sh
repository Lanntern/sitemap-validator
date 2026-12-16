#!/usr/bin/env bash
set -euo pipefail

[[ "$VERSION" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]]
test "$(git rev-parse HEAD)" = "$GITHUB_SHA"
tag="v$VERSION"
case "$PLATFORM" in
  both) suffix=; latest=--latest ;;
  windows) suffix=" for Windows"; latest=--latest=false ;;
  macos) suffix=" for macOS"; latest=--latest=false ;;
  *) exit 1 ;;
esac

feeds=()
if [[ "$PLATFORM" != windows ]]; then feeds+=(appcast-arm64.xml); fi
if [[ "$PLATFORM" != macos ]]; then feeds+=(windows-x64.txt windows-x64.txt.sig); fi
python3 .github/scripts/update_feeds.py preflight "$PLATFORM" "$VERSION"
meta=$(mktemp)
trap 'rm -f "$meta"' EXIT

if gh release view "$tag" --json isDraft,tagName,targetCommitish,author,assets > "$meta" 2>/dev/null; then
  # A retry after publication only advances the feeds. The release tag and assets stay immutable.
  jq -e --arg sha "$GITHUB_SHA" '
    .targetCommitish == $sha and .author.login == "github-actions[bot]" and .isDraft == false
  ' "$meta" >/dev/null
else
  test -n "$SPARKLE_PRIVATE_KEY" || { echo "The signing secret is missing." >&2; exit 1; }
  shopt -s nullglob
  if [[ "$PLATFORM" != windows ]]; then
    patches=(dist/Site-Audit-arm64-*.delta)
    python3 macos/release.py appcast dist/Site-Audit-macOS-arm64.zip dist/appcast-arm64.xml "$VERSION" "${patches[@]}"
  fi
  if [[ "$PLATFORM" != macos ]]; then
    previous_windows=()
    while IFS= read -r previous; do
      [[ "$previous" =~ ^v[0-9]+\.[0-9]+\.[0-9]+$ && "$previous" != "$tag" ]] || continue
      [[ $(printf '%s\n' "$previous" "$tag" | sort -V | head -n 1) == "$previous" ]] || continue
      folder="$RUNNER_TEMP/windows-delta/$previous"
      mkdir -p "$folder"
      if gh release download "$previous" --pattern Site-Audit-Windows-x64.zip --dir "$folder"; then
        previous_windows+=("$folder/Site-Audit-Windows-x64.zip")
        if (( ${#previous_windows[@]} >= 4 )); then break; fi
      fi
    done < <(gh release list --exclude-drafts --exclude-pre-releases --limit 20 --json tagName --jq '.[].tagName')
    python3 desktop/release.py "${previous_windows[@]}"
  fi
  (cd dist && sha256sum * > SHA256SUMS)
  assets=(dist/*)
  gh release create "$tag" "${assets[@]}" --target "$GITHUB_SHA" --draft \
    --title "Site Audit $VERSION$suffix" --notes-file macos/ReleaseNotes.md
  gh release edit "$tag" --draft=false "$latest"
fi

for name in "${feeds[@]}"; do
  gh release download "$tag" --pattern "$name" --dir "$RUNNER_TEMP/release-feeds" --clobber
done
python3 .github/scripts/update_feeds.py publish "$PLATFORM" "$VERSION" "$RUNNER_TEMP/release-feeds"
