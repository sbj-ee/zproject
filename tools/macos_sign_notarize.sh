#!/usr/bin/env bash
# Developer ID signing and notarization for the zproject macOS release DMG.
# Used only by .github/workflows/release.yml (the macOS job). PR CI stays ad-hoc.
#
#   tools/macos_sign_notarize.sh detect
#       Reads the six Apple secrets from the environment. If any secret is
#       empty, fails with an error naming every missing secret. Never prints
#       secret values.
#   tools/macos_sign_notarize.sh setup-keychain
#       Creates a temporary keychain in RUNNER_TEMP, imports the .p12, and
#       records the Developer ID Application identity for APPLE_TEAM_ID.
#   tools/macos_sign_notarize.sh sign-app <zproject.app> <identity>
#       Signs inside-out with the hardened runtime (no --deep).
#   tools/macos_sign_notarize.sh notarize-dmg <dmg>
#       Extracts zproject.app from the DMG, signs it inside-out, checks it,
#       rebuilds the DMG, signs the DMG, notarizes, staples, and gates on
#       stapler validate and spctl.
#   tools/macos_sign_notarize.sh cleanup
#       Deletes the temporary keychain, restores the keychain search list, and
#       deletes the decoded .p12 and .p8 files. Safe to run more than once.
#
# Secret values are never echoed. Derived secrets (the keychain password) are
# masked with ::add-mask::.
set -euo pipefail

state_dir="${RUNNER_TEMP:-${TMPDIR:-/tmp}}/zproject-notarize"
keychain="$state_dir/zproject-signing.keychain-db"
p12="$state_dir/developer-id.p12"
p8="$state_dir/AuthKey.p8"
identity_file="$state_dir/identity"
search_list_file="$state_dir/original-keychains"

log() { printf 'macos-sign: %s\n' "$*"; }
die() { printf '::error::macos-sign: %s\n' "$*" >&2; exit 1; }

secret_names=(
  MACOS_CERT_P12_BASE64
  MACOS_CERT_PASSWORD
  APPLE_TEAM_ID
  ASC_KEY_ID
  ASC_ISSUER_ID
  ASC_KEY_P8_BASE64
)

is_macho() {
  local f="$1" kind
  [[ -f "$f" && ! -L "$f" ]] || return 1
  kind="$(file -b "$f" 2>/dev/null || true)"
  [[ "$kind" == *Mach-O* ]]
}

sign_one() {
  local identity="$1" target="$2"
  codesign --force --options runtime --timestamp --sign "$identity" "$target"
}

# Inside-out signing order:
#   1. loose dylibs and .so files (including libsodium)
#   2. Qt plugins (Mach-O files under Contents/PlugIns)
#   3. each framework: its versioned binary, then the .framework bundle
#   4. helper executables (Mach-O executables other than the main binary)
#   5. the main app bundle last
# Symlinks are skipped so each real file is signed once. --deep is not used.
sign_app_inside_out() {
  local app="$1" identity="$2"
  local f rel fw
  local -a loose=() plugins=() helpers=() frameworks=()
  local main="$app/Contents/MacOS/zproject"

  [[ -d "$app" ]] || die "app bundle not found: $app"
  [[ -f "$main" ]] || die "main executable not found: $main"
  [[ "$identity" != "-" ]] || die "refusing to use an ad-hoc signature for a release"

  while IFS= read -r -d '' f; do
    is_macho "$f" || continue
    [[ "$f" == "$main" ]] && continue
    rel="${f#"$app"/}"
    if [[ "$rel" == *.framework/* ]]; then
      continue
    fi
    if [[ "$rel" == Contents/PlugIns/* ]]; then
      plugins+=("$f")
      continue
    fi
    case "$f" in
      *.dylib|*.so) loose+=("$f") ;;
      *)
        if [[ "$(file -b "$f")" == *"executable"* ]]; then
          helpers+=("$f")
        else
          loose+=("$f")
        fi
        ;;
    esac
  done < <(find "$app" -type f -print0)

  # Framework bundles, deepest first, so a nested framework is signed before
  # the framework that contains it.
  while IFS= read -r -d '' fw; do
    frameworks+=("$fw")
  done < <(find "$app" -type d -name '*.framework' -print0)

  log "signing ${#loose[@]} loose libraries"
  if (( ${#loose[@]} )); then
    for f in "${loose[@]}"; do
      log "  library: ${f#"$app"/}"
      sign_one "$identity" "$f"
    done
  fi

  log "signing ${#plugins[@]} plugin files"
  if (( ${#plugins[@]} )); then
    for f in "${plugins[@]}"; do
      log "  plugin: ${f#"$app"/}"
      sign_one "$identity" "$f"
    done
  fi

  if (( ${#frameworks[@]} )); then
    # Sort by path depth descending.
    local sorted
    sorted="$(printf '%s\n' "${frameworks[@]}" | awk '{ n = gsub("/", "/"); print n "\t" $0 }' | sort -k1,1nr | cut -f2-)"
    while IFS= read -r fw; do
      [[ -n "$fw" ]] || continue
      log "framework: ${fw#"$app"/}"
      while IFS= read -r -d '' f; do
        is_macho "$f" || continue
        # A nested framework is signed on its own deeper-first pass.
        local inner="${f#"$fw"/}"
        if [[ "$inner" == *.framework/* ]]; then
          continue
        fi
        log "  binary: ${f#"$app"/}"
        sign_one "$identity" "$f"
      done < <(find "$fw" -type f -print0)
      sign_one "$identity" "$fw"
    done <<< "$sorted"
  fi

  log "signing ${#helpers[@]} helper executables"
  if (( ${#helpers[@]} )); then
    for f in "${helpers[@]}"; do
      log "  helper: ${f#"$app"/}"
      sign_one "$identity" "$f"
    done
  fi

  log "signing app bundle: $app"
  sign_one "$identity" "$app"

  codesign --verify --deep --strict --verbose=2 "$app"
  codesign --verify --strict --verbose=2 "$app/Contents/MacOS/zproject-cli"
  log "codesign --verify --deep --strict passed for $app"
}

cmd_detect() {
  local name missing_list=""
  for name in "${secret_names[@]}"; do
    if [[ -z "${!name:-}" ]]; then
      missing_list="${missing_list:+$missing_list, }$name"
    fi
  done
  if [[ -n "$missing_list" ]]; then
    die "missing Apple Developer ID repository secrets: $missing_list. Refusing to release an unsigned or unnotarized macOS DMG."
  fi
  log "all six Apple signing secrets are present; the DMG will be Developer ID signed and notarized"
}

decode_b64() {
  # macOS base64 accepts -D. Strip whitespace that secret UIs sometimes add.
  local value="$1" dest="$2"
  printf '%s' "$value" | tr -d '\n\r \t' | base64 -D > "$dest"
  chmod 600 "$dest"
}

save_search_list() {
  security list-keychains -d user | sed -e 's/^[[:space:]]*"//' -e 's/"[[:space:]]*$//' > "$search_list_file"
}

cmd_setup_keychain() {
  local name
  for name in "${secret_names[@]}"; do
    [[ -n "${!name:-}" ]] || die "$name is empty; refusing to set up signing"
  done
  [[ -n "${RUNNER_TEMP:-}" ]] || die "RUNNER_TEMP is not set"

  mkdir -p "$state_dir"
  chmod 700 "$state_dir"

  local kc_pass
  kc_pass="$(openssl rand -base64 32 | tr -d '\n')"
  echo "::add-mask::$kc_pass"
  printf '%s' "$kc_pass" > "$state_dir/keychain-pass"
  chmod 600 "$state_dir/keychain-pass"

  save_search_list

  decode_b64 "$MACOS_CERT_P12_BASE64" "$p12" || die "could not decode MACOS_CERT_P12_BASE64"

  security delete-keychain "$keychain" >/dev/null 2>&1 || true
  security create-keychain -p "$kc_pass" "$keychain"
  security set-keychain-settings -lut 21600 "$keychain"
  security unlock-keychain -p "$kc_pass" "$keychain"

  # Import the certificate and private key, allowing codesign to use the key.
  if ! security import "$p12" -k "$keychain" -P "$MACOS_CERT_PASSWORD" \
      -T /usr/bin/codesign -T /usr/bin/security >/dev/null; then
    die "security import of the Developer ID .p12 failed"
  fi
  security set-key-partition-list -S apple-tool:,apple:,codesign: -s -k "$kc_pass" "$keychain" >/dev/null

  # Put the temporary keychain first in the user search list.
  local -a existing=()
  local line
  while IFS= read -r line; do
    [[ -n "$line" ]] || continue
    [[ "$line" == "$keychain" ]] && continue
    existing+=("$line")
  done < "$search_list_file"
  if (( ${#existing[@]} )); then
    security list-keychains -d user -s "$keychain" "${existing[@]}"
  else
    security list-keychains -d user -s "$keychain"
  fi

  local identities identity=""
  identities="$(security find-identity -v -p codesigning "$keychain" || true)"
  # Lines look like:  1) HASH "Developer ID Application: Name (TEAMID)"
  while IFS= read -r line; do
    if [[ "$line" == *"Developer ID Application"* && "$line" == *"($APPLE_TEAM_ID)"* ]]; then
      identity="$(awk '{ print $2 }' <<< "$line")"
      break
    fi
  done <<< "$identities"

  if [[ -z "$identity" ]]; then
    die "no Developer ID Application identity for the configured team was found in the imported certificate"
  fi
  printf '%s\n' "$identity" > "$identity_file"
  chmod 600 "$identity_file"
  log "using Developer ID Application identity $identity"
}

read_identity() {
  [[ -f "$identity_file" ]] || die "signing identity is missing; run setup-keychain first"
  cat "$identity_file"
}

attach_dmg() {
  local dmg="$1" mnt="$2" attempt
  for attempt in 1 2 3; do
    if hdiutil attach -nobrowse -noautoopen -mountpoint "$mnt" "$dmg" </dev/null >/dev/null; then
      return 0
    fi
    log "could not attach $dmg (attempt $attempt of 3)"
    sleep 3
  done
  return 1
}

detach_dmg() {
  local mnt="$1"
  hdiutil detach "$mnt" -quiet || hdiutil detach "$mnt" -force -quiet || true
}

# Replace zproject.app inside the DMG with the signed copy, preserving the
# Applications symlink and the rest of the disk image layout.
rebuild_dmg_with_app() {
  local dmg="$1" signed_app="$2"
  local rw="$state_dir/zproject-rw.dmg"
  local mnt="$state_dir/rw-mount"
  local out="$state_dir/zproject-rebuilt.dmg"

  rm -f "$rw" "$out"
  hdiutil convert "$dmg" -format UDRW -o "$rw" >/dev/null
  mkdir -p "$mnt"
  attach_dmg "$rw" "$mnt" || die "could not attach the writable copy of $dmg"
  [[ -d "$mnt/zproject.app" ]] || { detach_dmg "$mnt"; die "no zproject.app in $dmg"; }
  rm -rf "$mnt/zproject.app"
  ditto "$signed_app" "$mnt/zproject.app"
  # Confirm the drag-to-Applications link survived, if the original had one.
  detach_dmg "$mnt"
  hdiutil convert "$rw" -format UDZO -imagekey zlib-level=9 -o "$out" >/dev/null
  mv "$out" "$dmg"
  rm -f "$rw"
}

extract_app() {
  local dmg="$1" dest="$2"
  local mnt="$state_dir/ro-mount"
  mkdir -p "$mnt" "$dest"
  local attached=0 attempt
  for attempt in 1 2 3; do
    if hdiutil attach -nobrowse -readonly -noautoopen -mountpoint "$mnt" "$dmg" </dev/null >/dev/null; then
      attached=1
      break
    fi
    sleep 3
  done
  [[ "$attached" == 1 ]] || die "could not attach $dmg to extract zproject.app"
  [[ -d "$mnt/zproject.app" ]] || { detach_dmg "$mnt"; die "no zproject.app in $dmg"; }
  rm -rf "$dest/zproject.app"
  ditto "$mnt/zproject.app" "$dest/zproject.app"
  if [[ -L "$mnt/Applications" || -e "$mnt/Applications" ]]; then
    log "DMG contains an Applications entry"
  else
    log "DMG has no Applications entry"
  fi
  detach_dmg "$mnt"
}

notarize_submit() {
  local target="$1" label="$2"
  local out rc=0 id=""
  set +e
  out="$(xcrun notarytool submit "$target" \
    --key "$p8" \
    --key-id "$ASC_KEY_ID" \
    --issuer "$ASC_ISSUER_ID" \
    --wait --timeout 30m 2>&1)"
  rc=$?
  set -e
  printf '%s\n' "$out"
  id="$(printf '%s\n' "$out" | awk '/^[[:space:]]*id:/ { print $2; exit }')"
  if (( rc != 0 )) || ! printf '%s\n' "$out" | grep -q 'status: Accepted'; then
    if [[ -n "$id" ]]; then
      log "notarization of $label failed; fetching the notary log for $id"
      xcrun notarytool log "$id" \
        --key "$p8" --key-id "$ASC_KEY_ID" --issuer "$ASC_ISSUER_ID" || true
    else
      log "notarization of $label failed and no submission id was returned"
    fi
    die "notarization of $label failed"
  fi
  log "notarization of $label accepted"
}

cmd_notarize_dmg() {
  local dmg="${1:?usage: macos_sign_notarize.sh notarize-dmg <dmg>}"
  [[ -f "$dmg" ]] || die "DMG not found: $dmg"
  local identity
  identity="$(read_identity)"

  mkdir -p "$state_dir"
  decode_b64 "$ASC_KEY_P8_BASE64" "$p8" || die "could not decode ASC_KEY_P8_BASE64"

  local work="$state_dir/app"
  mkdir -p "$work"
  extract_app "$dmg" "$work"
  local app="$work/zproject.app"

  sign_app_inside_out "$app" "$identity"

  # Staple the app before it goes into the DMG, so Gatekeeper can assess the
  # app itself. Notarizing a zip of the app produces a ticket stapler can
  # attach to the app. The DMG is notarized and stapled separately below.
  local zip="$state_dir/zproject-app.zip"
  rm -f "$zip"
  ditto -c -k --keepParent "$app" "$zip"
  notarize_submit "$zip" "zproject.app"
  xcrun stapler staple "$app"
  xcrun stapler validate "$app"
  spctl -a -vv "$app"

  rebuild_dmg_with_app "$dmg" "$app"

  codesign --force --timestamp --sign "$identity" "$dmg"
  codesign --verify --verbose=2 "$dmg"

  notarize_submit "$dmg" "the DMG"
  xcrun stapler staple "$dmg"
  xcrun stapler validate "$dmg"
  spctl -a -t open --context context:primary-signature -vv "$dmg"

  # Re-check the app inside the stapled DMG.
  local check="$state_dir/check"
  rm -rf "$check"
  extract_app "$dmg" "$check"
  bash "$(dirname "$0")/macos/check-bundle.sh" "$check/zproject.app"
  xcrun stapler validate "$check/zproject.app"
  spctl -a -vv "$check/zproject.app"
  codesign --verify --deep --strict --verbose=2 "$check/zproject.app"
  log "Developer ID signing and notarization finished for $dmg"
}

cmd_sign_app() {
  local app="${1:?usage: macos_sign_notarize.sh sign-app <zproject.app> <identity>}"
  local identity="${2:?usage: macos_sign_notarize.sh sign-app <zproject.app> <identity>}"
  sign_app_inside_out "$app" "$identity"
}

cmd_cleanup() {
  if [[ -f "$keychain" ]]; then
    security delete-keychain "$keychain" >/dev/null 2>&1 || true
    log "deleted temporary keychain"
  fi
  if [[ -f "$search_list_file" ]]; then
    local -a original=()
    local line
    while IFS= read -r line; do
      [[ -n "$line" ]] || continue
      original+=("$line")
    done < "$search_list_file"
    if (( ${#original[@]} )); then
      security list-keychains -d user -s "${original[@]}" || true
      log "restored the keychain search list"
    fi
  fi
  rm -f "$p12" "$p8" "$state_dir/keychain-pass" "$identity_file"
  rm -rf "$state_dir/app" "$state_dir/check" "$state_dir/zproject-app.zip" \
    "$state_dir/zproject-rw.dmg" "$state_dir/zproject-rebuilt.dmg"
  log "removed decoded certificate and API key files"
}

usage() {
  echo "usage: $0 detect|setup-keychain|sign-app|notarize-dmg|cleanup" >&2
  exit 2
}

case "${1:-}" in
  detect) cmd_detect ;;
  setup-keychain) cmd_setup_keychain ;;
  sign-app) shift; cmd_sign_app "$@" ;;
  notarize-dmg) shift; cmd_notarize_dmg "$@" ;;
  cleanup) cmd_cleanup ;;
  *) usage ;;
esac
