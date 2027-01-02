#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Boot-time self-healing and idempotent launchd sync from the read-only Project Overlay.
#
# Runs as root at boot via /System/Library/LaunchDaemons/org.muyu.project-links.plist
# (RunAtLoad=true, LaunchOnlyOnce=true) using only POSIX /bin/sh and native macOS tools.
#
# Phases (all idempotent, leaving base-data-seed.img / SHNGSEED2 untouched):
#   1. Auto-retire stale seed /Library/GPUBundles/NativeAdrenoMetalV2.{bundle,publish}
#      into /Library/GPUBundles/.legacy-seed-retired/ when the 16K overlay bundle at
#      /System/Library/Extensions/NativeAdrenoMetalV2.bundle is mounted, preserving
#      /Library/GPUBundles/NativeAdrenoMetal.cache untouched, and signaling
#      WindowServer once if any stale entry was retired.
#   2. One-shot fresh-Data SSH bootstrap guarded by /private/var/db/.muyu-ssh-bootstrapped:
#      generate missing host keys via /usr/bin/ssh-keygen -A, enable
#      system/com.openssh.sshd, and bootstrap /System/Library/LaunchDaemons/ssh.plist
#      (never kickstart an inetd-style socket-activated daemon).
#   3. Optional lab SSH public-key setup (NOT gated by .muyu-ssh-bootstrapped):
#      when /Library/Application Support/Muyu/share/lab_authorized_keys exists,
#      ensure ssh.plist is enabled/bootstrapped, merge unique keys into root and
#      local user authorized_keys (StrictModes-safe), write sshd_config.d drop-in
#      verified by sshd -t, and best-effort add users to com.apple.access_ssh.
#   4. Boot-healthy LaunchDaemon & boot-switch wiring (idempotent): when staged
#      under /Library/Application Support/Muyu, link /usr/local/bin/boot-switch
#      and (unless /System/Library/LaunchDaemons/org.muyu.boot-healthy.plist is
#      already mounted) install/bootstrap /Library/LaunchDaemons/org.muyu.boot-healthy.plist.
#      Also wire /Library/LaunchDaemons/org.muyu.nvram-persist.plist and
#      /Library/LaunchDaemons/org.muyu.state-watch.plist when staged under
#      /Library/Application Support/Muyu/LaunchDaemons and absent from
#      /System/Library/LaunchDaemons.
#   5. Spotlight-off LaunchDaemon wiring (idempotent): when staged under
#      /Library/Application Support/Muyu/LaunchDaemons/org.unixnu.spotlight-off.plist
#      (and not opted back in via .unixnu-spotlight-enable), install and bootstrap
#      /Library/LaunchDaemons/org.unixnu.spotlight-off.plist.
#   6. Display override, muyu-rotate LaunchAgent/libexec symlinks,
#      MuyuTouchKeyboard.app Input Method symlink, and Aqua
#      org.muyu.gui-quiet.plist LaunchAgent (idempotent): wire HiDPI override,
#      link /usr/local/libexec/muyu-rotate, /Library/LaunchAgents/org.muyu.rotate.plist,
#      and /Library/Input Methods/MuyuTouchKeyboard.app when staged in the overlay, and install /Library/LaunchAgents/org.muyu.gui-quiet.plist
#      so noisy GUI agents (mediaanalysisd, photoanalysisd, ModelCatalogAgent,
#      SoftwareUpdateNotificationManager) are disabled and booted out after gui/<uid>
#      is live (defeating launchd overwriting disabled.501.plist at login).
#   7. Idempotent erhai runtime defaults: SkipBluetoothAutomaticFirmwareUpdate,
#      SetupAssistant.managed.plist (chflags uchg), SecureToken tag cleanup for
#      UID 501 (paired with no-effaceable-storage=1), BT GATT MTU 512, Screen
#      Sharing preventHighPerformanceConnections, AirPlay 4:2:0 fallback
#      (senderSupports4k60444=0), and AirDrop PINPairingAirDrop.
#   8. Unconditional re-enable of legacy system services (cryptexd, PerfPowerServices,
#      PerfPowerServicesExtended, powerlogHelperd) that older overlays may have left
#      stuck disabled outside $STATE, followed by incremental launchd disabled-jobs
#      sync from image/disabled-jobs staged into the overlay (default:
#      /Library/Application Support/Muyu/share/disabled-jobs), compared by SHA-256
#      against /private/var/db/muyu-disabled-jobs.sha256.
#      For gui/<uid> jobs, updates disabled.<uid>.plist directly via PlistBuddy
#      so early boot succeeds before the user session exists, and also notifies
#      launchd when the session is already up.
#
# SAFETY: NEVER bootout com.apple.watchdogd or any currently running job
# ("state = running") — stopping a live watchdogd triggers a kernel panic.
# Loaded non-running disabled jobs are safely booted out via launchctl bootout.

set -eu

SRC="${1:-/Library/Application Support/Muyu/share/disabled-jobs}"

SYS_ROOT="${MUYU_SYS_ROOT:-}"
while :; do
    case "$SYS_ROOT" in
        */) SYS_ROOT="${SYS_ROOT%/}" ;;
        *) break ;;
    esac
done

DATA_ROOT="${MUYU_DATA_ROOT:-}"
while :; do
    case "$DATA_ROOT" in
        */) DATA_ROOT="${DATA_ROOT%/}" ;;
        *) break ;;
    esac
done

STATE_DIR="${MUYU_DISABLED_JOBS_STATE_DIR:-${DATA_ROOT}/private/var/db}"
STATE="${STATE_DIR}/muyu-disabled-jobs"
STATE_HASH="${STATE_DIR}/muyu-disabled-jobs.sha256"
LAUNCHCTL="${MUYU_LAUNCHCTL:-/bin/launchctl}"
GUI_UIDS="${MUYU_GUI_UIDS:-501}"

SLE_METAL_BIN="${MUYU_SLE_METAL_BIN:-${SYS_ROOT}/System/Library/Extensions/NativeAdrenoMetalV2.bundle/Contents/MacOS/NativeAdrenoMetalV2}"
GPU_BUNDLES_DIR="${MUYU_GPU_BUNDLES_DIR:-${DATA_ROOT}/Library/GPUBundles}"
KILLALL="${MUYU_KILLALL:-/usr/bin/killall}"

SSH_MARKER="${MUYU_SSH_MARKER:-${STATE_DIR}/.muyu-ssh-bootstrapped}"
SSH_DIR="${MUYU_SSH_DIR:-${DATA_ROOT}/private/etc/ssh}"
SSH_ED25519_KEY="${SSH_DIR}/ssh_host_ed25519_key"
SSH_KEYGEN="${MUYU_SSH_KEYGEN:-/usr/bin/ssh-keygen}"
SSH_PLIST="${MUYU_SSH_PLIST:-${SYS_ROOT}/System/Library/LaunchDaemons/ssh.plist}"
SSHD_BIN="${MUYU_SSHD:-/usr/sbin/sshd}"
DSEDITGROUP="${MUYU_DSEDITGROUP:-/usr/sbin/dseditgroup}"
ID_CMD="${MUYU_ID_CMD:-/usr/bin/id}"
USERS_DIR_NAME="Users"
USERS_ROOT="${MUYU_USERS_DIR:-${DATA_ROOT}/${USERS_DIR_NAME}}"
LAB_KEYS_SRC="${MUYU_LAB_AUTHORIZED_KEYS:-${SYS_ROOT}/Library/Application Support/Muyu/share/lab_authorized_keys}"
VAR_RUN_DIR="${MUYU_VAR_RUN_DIR:-${DATA_ROOT}/private/var/run}"
BOOT_SWITCH_SRC="${MUYU_BOOT_SWITCH_SRC:-${SYS_ROOT}/Library/Application Support/Muyu/bin/boot-switch}"
BOOT_SWITCH_LINK="${MUYU_BOOT_SWITCH_LINK:-${DATA_ROOT}/usr/local/bin/boot-switch}"
BOOT_SWITCH_TARGET="${MUYU_BOOT_SWITCH_TARGET:-/Library/Application Support/Muyu/bin/boot-switch}"
BOOT_HEALTHY_SYS_PLIST="${MUYU_BOOT_HEALTHY_SYS_PLIST:-${SYS_ROOT}/System/Library/LaunchDaemons/org.muyu.boot-healthy.plist}"
BOOT_HEALTHY_OVERLAY_PLIST="${MUYU_BOOT_HEALTHY_OVERLAY_PLIST:-${SYS_ROOT}/Library/Application Support/Muyu/LaunchDaemons/org.muyu.boot-healthy.plist}"
BOOT_HEALTHY_DATA_PLIST="${MUYU_BOOT_HEALTHY_DATA_PLIST:-${DATA_ROOT}/Library/LaunchDaemons/org.muyu.boot-healthy.plist}"
NVRAM_PERSIST_SYS_PLIST="${MUYU_NVRAM_PERSIST_SYS_PLIST:-${SYS_ROOT}/System/Library/LaunchDaemons/org.muyu.nvram-persist.plist}"
NVRAM_PERSIST_OVERLAY_PLIST="${MUYU_NVRAM_PERSIST_OVERLAY_PLIST:-${SYS_ROOT}/Library/Application Support/Muyu/LaunchDaemons/org.muyu.nvram-persist.plist}"
NVRAM_PERSIST_DATA_PLIST="${MUYU_NVRAM_PERSIST_DATA_PLIST:-${DATA_ROOT}/Library/LaunchDaemons/org.muyu.nvram-persist.plist}"
STATE_WATCH_SYS_PLIST="${MUYU_STATE_WATCH_SYS_PLIST:-${SYS_ROOT}/System/Library/LaunchDaemons/org.muyu.state-watch.plist}"
STATE_WATCH_OVERLAY_PLIST="${MUYU_STATE_WATCH_OVERLAY_PLIST:-${SYS_ROOT}/Library/Application Support/Muyu/LaunchDaemons/org.muyu.state-watch.plist}"
STATE_WATCH_DATA_PLIST="${MUYU_STATE_WATCH_DATA_PLIST:-${DATA_ROOT}/Library/LaunchDaemons/org.muyu.state-watch.plist}"
NPUD_BIN_SRC="${MUYU_NPUD_BIN_SRC:-${SYS_ROOT}/Library/Application Support/Muyu/bin/muyu-npud}"
NPUD_PLIST_SYS="${MUYU_NPUD_PLIST_SYS:-${SYS_ROOT}/System/Library/LaunchDaemons/org.muyu.npud.plist}"
NPUD_PLIST_OVERLAY="${MUYU_NPUD_PLIST_OVERLAY:-${SYS_ROOT}/Library/Application Support/Muyu/LaunchDaemons/org.muyu.npud.plist}"
NPUD_PLIST_DATA="${MUYU_NPUD_PLIST_DATA:-${DATA_ROOT}/Library/LaunchDaemons/org.muyu.npud.plist}"
WIFI_SUPPLICANT_BIN_SRC="${MUYU_WIFI_SUPPLICANT_BIN_SRC:-${SYS_ROOT}/Library/Application Support/Muyu/libexec/piano-wifi-supplicant}"
WIFI_SUPPLICANT_BIN_LINK="${MUYU_WIFI_SUPPLICANT_BIN_LINK:-${DATA_ROOT}/usr/local/libexec/piano-wifi-supplicant}"
WIFI_SUPPLICANT_BIN_TARGET="${MUYU_WIFI_SUPPLICANT_BIN_TARGET:-/Library/Application Support/Muyu/libexec/piano-wifi-supplicant}"
WIFI_SUPPLICANT_SYS_PLIST="${MUYU_WIFI_SUPPLICANT_SYS_PLIST:-${SYS_ROOT}/System/Library/LaunchDaemons/org.muyu.piano-wifi-supplicant.plist}"
WIFI_SUPPLICANT_OVERLAY_PLIST="${MUYU_WIFI_SUPPLICANT_OVERLAY_PLIST:-${SYS_ROOT}/Library/Application Support/Muyu/LaunchDaemons/org.muyu.piano-wifi-supplicant.plist}"
WIFI_SUPPLICANT_DATA_PLIST="${MUYU_WIFI_SUPPLICANT_DATA_PLIST:-${DATA_ROOT}/Library/LaunchDaemons/org.muyu.piano-wifi-supplicant.plist}"
TOUCH_KB_SRC="${MUYU_TOUCH_KB_SRC:-${SYS_ROOT}/Library/Application Support/Muyu/Input Methods/MuyuTouchKeyboard.app}"
TOUCH_KB_LINK="${MUYU_TOUCH_KB_LINK:-${DATA_ROOT}/Library/Input Methods/MuyuTouchKeyboard.app}"
TOUCH_KB_TARGET="${MUYU_TOUCH_KB_TARGET:-/Library/Application Support/Muyu/Input Methods/MuyuTouchKeyboard.app}"
LW_QUIET_BIN_SRC="${MUYU_LW_QUIET_BIN_SRC:-${SYS_ROOT}/Library/Application Support/Muyu/libexec/piano-lw-quiet}"
LW_QUIET_BIN_LINK="${MUYU_LW_QUIET_BIN_LINK:-${DATA_ROOT}/usr/local/libexec/piano-lw-quiet}"
LW_QUIET_BIN_TARGET="${MUYU_LW_QUIET_BIN_TARGET:-/Library/Application Support/Muyu/libexec/piano-lw-quiet}"
LW_QUIET_SYS_PLIST="${MUYU_LW_QUIET_SYS_PLIST:-${SYS_ROOT}/System/Library/LaunchDaemons/com.unixnu.piano-lw-quiet.plist}"
LW_QUIET_OVERLAY_PLIST="${MUYU_LW_QUIET_OVERLAY_PLIST:-${SYS_ROOT}/Library/Application Support/Muyu/LaunchDaemons/com.unixnu.piano-lw-quiet.plist}"
LW_QUIET_DATA_PLIST="${MUYU_LW_QUIET_DATA_PLIST:-${DATA_ROOT}/Library/LaunchDaemons/com.unixnu.piano-lw-quiet.plist}"
SPOTLIGHT_OFF_SYS_PLIST="${MUYU_SPOTLIGHT_OFF_SYS_PLIST:-${SYS_ROOT}/System/Library/LaunchDaemons/org.unixnu.spotlight-off.plist}"
SPOTLIGHT_OFF_OVERLAY_PLIST="${MUYU_SPOTLIGHT_OFF_OVERLAY_PLIST:-${SYS_ROOT}/Library/Application Support/Muyu/LaunchDaemons/org.unixnu.spotlight-off.plist}"
SPOTLIGHT_OFF_DATA_PLIST="${MUYU_SPOTLIGHT_OFF_DATA_PLIST:-${DATA_ROOT}/Library/LaunchDaemons/org.unixnu.spotlight-off.plist}"
SPOTLIGHT_ENABLE_MARKER="${MUYU_SPOTLIGHT_ENABLE_MARKER:-${STATE_DIR}/.unixnu-spotlight-enable}"
DISPLAY_OVERRIDE_SRC="${MUYU_DISPLAY_OVERRIDE_SRC:-${SYS_ROOT}/Library/Application Support/Muyu/share/Displays/DisplayVendorID-610/DisplayProductID-8635}"
DISPLAY_OVERRIDE_DST="${MUYU_DISPLAY_OVERRIDE_DST:-${DATA_ROOT}/Library/Displays/Contents/Resources/Overrides/DisplayVendorID-610/DisplayProductID-8635}"
ROTATE_BIN_SRC="${MUYU_ROTATE_BIN_SRC:-${SYS_ROOT}/Library/Application Support/Muyu/libexec/muyu-rotate}"
ROTATE_BIN_LINK="${MUYU_ROTATE_BIN_LINK:-${DATA_ROOT}/usr/local/libexec/muyu-rotate}"
ROTATE_BIN_TARGET="${MUYU_ROTATE_BIN_TARGET:-/Library/Application Support/Muyu/libexec/muyu-rotate}"
ROTATE_PLIST_SRC="${MUYU_ROTATE_PLIST_SRC:-${SYS_ROOT}/Library/Application Support/Muyu/LaunchAgents/org.muyu.rotate.plist}"
ROTATE_PLIST_LINK="${MUYU_ROTATE_PLIST_LINK:-${DATA_ROOT}/Library/LaunchAgents/org.muyu.rotate.plist}"
ROTATE_PLIST_TARGET="${MUYU_ROTATE_PLIST_TARGET:-/Library/Application Support/Muyu/LaunchAgents/org.muyu.rotate.plist}"
VIDEO_SVC_SYS_BUNDLE="${MUYU_VIDEO_SVC_SYS_BUNDLE:-${SYS_ROOT}/System/Library/Video/Plug-Ins/PianoVideoService.bundle}"
VIDEO_SVC_OVERLAY_BUNDLE="${MUYU_VIDEO_SVC_OVERLAY_BUNDLE:-${SYS_ROOT}/Library/Application Support/Muyu/Video/Plug-Ins/PianoVideoService.bundle}"
VIDEO_SVC_LINK="${MUYU_VIDEO_SVC_LINK:-${DATA_ROOT}/Library/Video/Plug-Ins/PianoVideoService.bundle}"
VIDEO_SVC_TARGET="${MUYU_VIDEO_SVC_TARGET:-/Library/Application Support/Muyu/Video/Plug-Ins/PianoVideoService.bundle}"
GUI_QUIET_PLIST="${MUYU_GUI_QUIET_PLIST:-${DATA_ROOT}/Library/LaunchAgents/org.muyu.gui-quiet.plist}"
LAUNCHD_DB_DIR="${MUYU_LAUNCHD_DB_DIR:-${DATA_ROOT}/private/var/db/com.apple.xpc.launchd}"
PLISTBUDDY="${MUYU_PLISTBUDDY:-/usr/libexec/PlistBuddy}"
CHFLAGS="${MUYU_CHFLAGS:-/usr/bin/chflags}"
DSCL="${MUYU_DSCL:-/usr/bin/dscl}"
DEFAULTS_BIN="${MUYU_DEFAULTS:-/usr/bin/defaults}"
BT_SKIP_FW="${MUYU_BT_SKIP_FW:-${DATA_ROOT}/private/etc/bluetool/SkipBluetoothAutomaticFirmwareUpdate}"
SETUP_DONE="${MUYU_SETUP_DONE:-${DATA_ROOT}/private/var/db/.AppleSetupDone}"
SETUP_MANAGED="${MUYU_SETUP_MANAGED:-${DATA_ROOT}/Library/Managed Preferences/com.apple.SetupAssistant.managed.plist}"
LOG_SUBSYSTEMS_DIR="${MUYU_LOG_SUBSYSTEMS_DIR:-${DATA_ROOT}/Library/Preferences/Logging/Subsystems}"

# Step A: Auto-retire stale seed /Library/GPUBundles/NativeAdrenoMetalV2.{bundle,publish}
# that would shadow /System/Library/Extensions/NativeAdrenoMetalV2.bundle.
# NEVER touches /Library/GPUBundles/NativeAdrenoMetal.cache.
retire_legacy_gpubundles() {
    if [ ! -f "$SLE_METAL_BIN" ]; then
        return 0
    fi
    legacy_bundle="${GPU_BUNDLES_DIR}/NativeAdrenoMetalV2.bundle"
    legacy_publish="${GPU_BUNDLES_DIR}/NativeAdrenoMetalV2.publish"
    if [ ! -e "$legacy_bundle" ] && [ ! -e "$legacy_publish" ]; then
        return 0
    fi

    retire_dir="${GPU_BUNDLES_DIR}/.legacy-seed-retired"
    if [ -L "$retire_dir" ] || { [ -e "$retire_dir" ] && [ ! -d "$retire_dir" ]; }; then
        printf 'muyu-project-links: %s is not a directory; skipping legacy GPU bundle retirement\n' "$retire_dir" >&2
        return 0
    fi
    if ! mkdir -p "$retire_dir"; then
        printf 'muyu-project-links: failed to create %s; skipping legacy GPU bundle retirement\n' "$retire_dir" >&2
        return 0
    fi

    retired=0
    for item_name in NativeAdrenoMetalV2.bundle NativeAdrenoMetalV2.publish; do
        item_src="${GPU_BUNDLES_DIR}/${item_name}"
        if [ ! -e "$item_src" ]; then
            continue
        fi
        item_dst="${retire_dir}/${item_name}"
        if [ -e "$item_dst" ] || [ -L "$item_dst" ]; then
            suffix=1
            while [ -e "${item_dst}.${suffix}" ] || [ -L "${item_dst}.${suffix}" ]; do
                suffix=$((suffix + 1))
            done
            item_dst="${item_dst}.${suffix}"
        fi
        if mv -- "$item_src" "$item_dst"; then
            retired=$((retired + 1))
            printf 'muyu-project-links: retired stale %s -> %s\n' "$item_src" "$item_dst" >&2
        else
            printf 'muyu-project-links: failed to retire %s -> %s\n' "$item_src" "$item_dst" >&2
        fi
    done

    if [ "$retired" -gt 0 ]; then
        printf 'muyu-project-links: retired %d stale GPU bundle item(s); signaling WindowServer\n' "$retired" >&2
        if [ -x "$KILLALL" ]; then
            "$KILLALL" -TERM WindowServer >/dev/null 2>&1 || true
        fi
    fi
}

# Ensure host keys exist (best-effort) without touching already-generated keys.
ensure_ssh_host_keys() {
    if [ -f "$SSH_ED25519_KEY" ]; then
        return 0
    fi
    if ! mkdir -p "$SSH_DIR" 2>/dev/null; then
        printf 'muyu-project-links: failed to create %s\n' "$SSH_DIR" >&2
        return 1
    fi
    if [ -x "$SSH_KEYGEN" ]; then
        if [ -n "$DATA_ROOT" ]; then
            if ! "$SSH_KEYGEN" -A -f "$DATA_ROOT" >/dev/null 2>&1; then
                printf 'muyu-project-links: ssh-keygen -A failed\n' >&2
            fi
        else
            if ! "$SSH_KEYGEN" -A >/dev/null 2>&1; then
                printf 'muyu-project-links: ssh-keygen -A failed\n' >&2
            fi
        fi
    else
        printf 'muyu-project-links: ssh-keygen not executable (%s)\n' "$SSH_KEYGEN" >&2
    fi
}

# Step B: One-shot fresh-Data SSH bootstrap.
# Guarded by SSH_MARKER so user changes to Remote Login are respected afterwards.
# ssh.plist is socket-activated (inetdCompatibility Wait=false): enable + bootstrap
# opens TCP port 22 cleanly via launchd without kickstarting an inetd job directly.
bootstrap_ssh() {
    if [ -f "$SSH_MARKER" ]; then
        return 0
    fi

    ensure_ssh_host_keys || true

    ssh_enable_ok=0
    if "$LAUNCHCTL" enable system/com.openssh.sshd >/dev/null 2>&1; then
        ssh_enable_ok=1
    else
        printf 'muyu-project-links: launchctl enable system/com.openssh.sshd failed\n' >&2
    fi

    if [ "$ssh_enable_ok" -eq 1 ]; then
        if [ -f "$SSH_PLIST" ]; then
            "$LAUNCHCTL" bootstrap system "$SSH_PLIST" >/dev/null 2>&1 || true
        else
            printf 'muyu-project-links: ssh plist missing (%s); skipping bootstrap\n' "$SSH_PLIST" >&2
        fi
    fi

    if [ "$ssh_enable_ok" -eq 1 ] && [ -f "$SSH_ED25519_KEY" ]; then
        marker_dir="$(dirname "$SSH_MARKER")"
        if mkdir -p "$marker_dir" 2>/dev/null; then
            marker_tmp="${SSH_MARKER}.tmp.$$"
            if touch "$marker_tmp" 2>/dev/null && chmod 0644 "$marker_tmp" 2>/dev/null && mv -f "$marker_tmp" "$SSH_MARKER" 2>/dev/null; then
                printf 'muyu-project-links: bootstrapped com.openssh.sshd\n' >&2
            else
                rm -f "$marker_tmp" 2>/dev/null || true
                printf 'muyu-project-links: failed to write %s\n' "$SSH_MARKER" >&2
            fi
        else
            printf 'muyu-project-links: failed to create %s\n' "$marker_dir" >&2
        fi
    fi
}

# Helper: merge unique non-empty non-comment lines into authorized_keys atomically.
# Only chowns when running as root so unprivileged host tests work cleanly.
install_authorized_keys_for_home() {
    home_dir="$1"
    owner_spec="$2"
    label="$3"

    if [ ! -d "$home_dir" ] || [ -L "$home_dir" ]; then
        return 0
    fi

    # StrictModes requires home dir not writable by group/other.
    chmod go-w "$home_dir" 2>/dev/null || true

    ssh_user_dir="${home_dir}/.ssh"
    if [ -L "$ssh_user_dir" ] || { [ -e "$ssh_user_dir" ] && [ ! -d "$ssh_user_dir" ]; }; then
        printf 'muyu-project-links: %s is not a directory; skipping lab SSH keys for %s\n' "$ssh_user_dir" "$label" >&2
        return 0
    fi
    if ! mkdir -p "$ssh_user_dir" 2>/dev/null; then
        printf 'muyu-project-links: failed to create %s\n' "$ssh_user_dir" >&2
        return 0
    fi
    chmod 0700 "$ssh_user_dir" 2>/dev/null || true

    auth_file="${ssh_user_dir}/authorized_keys"
    auth_tmp="${auth_file}.tmp.$$"
    if ! (
        if [ -f "$auth_file" ] && [ ! -L "$auth_file" ]; then
            tr -d '\r' < "$auth_file"
        fi
        tr -d '\r' < "$LAB_KEYS_SRC"
    ) | awk '
        {
            line = $0
            sub(/^[[:space:]]+/, "", line)
            sub(/[[:space:]]+$/, "", line)
            if (line == "" || line ~ /^#/) next
            if (!seen[line]++) print line
        }
    ' > "$auth_tmp" 2>/dev/null; then
        rm -f "$auth_tmp" 2>/dev/null || true
        printf 'muyu-project-links: failed to stage %s\n' "$auth_file" >&2
        return 0
    fi

    if [ ! -s "$auth_tmp" ]; then
        rm -f "$auth_tmp" 2>/dev/null || true
        printf 'muyu-project-links: lab_authorized_keys has no usable lines; skipping %s\n' "$label" >&2
        return 0
    fi

    chmod 0600 "$auth_tmp" 2>/dev/null || true
    if [ "$(id -u)" -eq 0 ] && [ -n "$owner_spec" ]; then
        chown "$owner_spec" "$ssh_user_dir" 2>/dev/null || true
        chown "$owner_spec" "$auth_tmp" 2>/dev/null || true
    fi
    if mv -f "$auth_tmp" "$auth_file" 2>/dev/null; then
        printf 'muyu-project-links: installed lab SSH keys for %s (%s)\n' "$label" "$auth_file" >&2
    else
        rm -f "$auth_tmp" 2>/dev/null || true
        printf 'muyu-project-links: failed to install %s\n' "$auth_file" >&2
    fi
}

# Helper: best-effort numeric uid:gid lookup for a home dir (macOS stat or GNU fallback).
stat_uid_gid() {
    target_path="$1"
    if stat -f '%u:%g' "$target_path" >/dev/null 2>&1; then
        stat -f '%u:%g' "$target_path"
    elif stat -c '%u:%g' "$target_path" >/dev/null 2>&1; then
        stat -c '%u:%g' "$target_path"
    else
        printf '\n'
    fi
}

# Step C: Unconditional per-boot lab SSH key & sshd drop-in installer.
# Triggered strictly by presence of LAB_KEYS_SRC (NEVER gated by SSH_MARKER).
install_lab_ssh_keys() {
    if [ ! -f "$LAB_KEYS_SRC" ]; then
        return 0
    fi

    # Ensure /private/var/run and host keys exist before enabling sshd.
    mkdir -p "$VAR_RUN_DIR" 2>/dev/null || true
    ensure_ssh_host_keys || true

    # Always keep ssh.plist enabled & bootstrapped if not loaded (never kickstart inetd job).
    if [ -x "$LAUNCHCTL" ]; then
        "$LAUNCHCTL" enable system/com.openssh.sshd >/dev/null 2>&1 || true
        if ! "$LAUNCHCTL" print system/com.openssh.sshd >/dev/null 2>&1; then
            if [ -f "$SSH_PLIST" ]; then
                "$LAUNCHCTL" bootstrap system "$SSH_PLIST" >/dev/null 2>&1 || true
                printf 'muyu-project-links: bootstrapped system/com.openssh.sshd for lab keys\n' >&2
            else
                printf 'muyu-project-links: ssh plist missing (%s); cannot bootstrap\n' "$SSH_PLIST" >&2
            fi
        fi
    fi

    # 1. root (/private/var/root preferred on macOS, fallback /var/root).
    root_home="${DATA_ROOT}/private/var/root"
    if [ ! -d "$root_home" ] && [ -d "${DATA_ROOT}/var/root" ] && [ ! -L "${DATA_ROOT}/var/root" ]; then
        root_home="${DATA_ROOT}/var/root"
    fi
    if [ ! -d "$root_home" ]; then
        mkdir -p "$root_home" 2>/dev/null || true
        chmod 0750 "$root_home" 2>/dev/null || true
    fi
    install_authorized_keys_for_home "$root_home" "0:0" "root"

    # 2. Local users: muyu explicitly, plus any real UID>=500 home dir under Users.
    ssh_users="root"
    muyu_home="${USERS_ROOT}/muyu"
    if [ -d "$muyu_home" ] && [ ! -L "$muyu_home" ]; then
        muyu_owner=""
        if [ -x "$ID_CMD" ] && muyu_uid="$("$ID_CMD" -u muyu 2>/dev/null)" && muyu_gid="$("$ID_CMD" -g muyu 2>/dev/null)"; then
            muyu_owner="${muyu_uid}:${muyu_gid}"
        else
            muyu_owner="$(stat_uid_gid "$muyu_home")"
        fi
        install_authorized_keys_for_home "$muyu_home" "$muyu_owner" "muyu"
        ssh_users="${ssh_users} muyu"
    fi

    if [ -d "$USERS_ROOT" ]; then
        for udir in "$USERS_ROOT"/*; do
            [ -d "$udir" ] && [ ! -L "$udir" ] || continue
            uname="$(basename "$udir")"
            case "$uname" in
                muyu|Shared|"Deleted Users"|.*) continue ;;
            esac
            owner_spec="$(stat_uid_gid "$udir")"
            u_uid="${owner_spec%%:*}"
            case "$u_uid" in
                ''|*[!0-9]*) continue ;;
            esac
            if [ "$u_uid" -ge 500 ] 2>/dev/null; then
                install_authorized_keys_for_home "$udir" "$owner_spec" "$uname"
                ssh_users="${ssh_users} ${uname}"
            fi
        done
    fi

    # 3. Write sshd_config.d/99-muyu-lab.conf and validate with sshd -t.
    sshd_cfg="${SSH_DIR}/sshd_config"
    sshd_d="${SSH_DIR}/sshd_config.d"
    dropin="${sshd_d}/99-muyu-lab.conf"

    include_ok=0
    for _attempt in 1 2 3 4 5; do
        if [ -f "$sshd_cfg" ] && grep -Eq '^[[:space:]]*Include[[:space:]]+/etc/ssh/sshd_config\.d/' "$sshd_cfg"; then
            include_ok=1
            break
        fi
        if [ -f "$sshd_cfg" ]; then
            # File exists and does not include sshd_config.d; don't sleep needlessly.
            break
        fi
        sleep 1
    done
    if [ "$include_ok" -ne 1 ]; then
        printf 'muyu-project-links: warning: %s missing or lacks Include /etc/ssh/sshd_config.d/*\n' "$sshd_cfg" >&2
    fi

    if mkdir -p "$sshd_d" 2>/dev/null; then
        dropin_tmp="${dropin}.tmp.$$"
        if cat > "$dropin_tmp" <<'EOF'
PubkeyAuthentication yes
PermitRootLogin prohibit-password
PasswordAuthentication yes
KbdInteractiveAuthentication yes
EOF
        then
            chmod 0644 "$dropin_tmp" 2>/dev/null || true
            if [ "$(id -u)" -eq 0 ]; then
                chown 0:0 "$dropin_tmp" 2>/dev/null || true
            fi
            if mv -f "$dropin_tmp" "$dropin" 2>/dev/null; then
                if [ -x "$SSHD_BIN" ]; then
                    if [ -n "$DATA_ROOT" ] && [ -f "$sshd_cfg" ]; then
                        sshd_out="$("$SSHD_BIN" -t -f "$sshd_cfg" 2>&1)" && sshd_rc=0 || sshd_rc=$?
                    else
                        sshd_out="$("$SSHD_BIN" -t 2>&1)" && sshd_rc=0 || sshd_rc=$?
                    fi
                    if [ "$sshd_rc" -ne 0 ]; then
                        rm -f "$dropin" 2>/dev/null || true
                        printf 'muyu-project-links: sshd -t failed (rc=%d), removed %s: %s\n' "$sshd_rc" "$dropin" "$sshd_out" >&2
                    else
                        printf 'muyu-project-links: installed and verified %s\n' "$dropin" >&2
                    fi
                else
                    printf 'muyu-project-links: installed %s (sshd not executable at %s; skipped -t)\n' "$dropin" "$SSHD_BIN" >&2
                fi
            else
                rm -f "$dropin_tmp" 2>/dev/null || true
                printf 'muyu-project-links: failed to move %s\n' "$dropin" >&2
            fi
        else
            rm -f "$dropin_tmp" 2>/dev/null || true
            printf 'muyu-project-links: failed to write %s\n' "$dropin_tmp" >&2
        fi
    else
        printf 'muyu-project-links: failed to create %s\n' "$sshd_d" >&2
    fi

    # 4. Best-effort add SSH users to com.apple.access_ssh (ignore if group missing).
    if [ -x "$DSEDITGROUP" ]; then
        if "$DSEDITGROUP" -o read com.apple.access_ssh >/dev/null 2>&1; then
            for ssh_user in $ssh_users; do
                "$DSEDITGROUP" -o edit -a "$ssh_user" -t user com.apple.access_ssh >/dev/null 2>&1 || true
            done
        fi
    fi
}

# Step D: Idempotent boot-switch symlink and org.muyu.boot-healthy LaunchDaemon wiring.
# No-op unless the corresponding files are staged under /Library/Application Support/Muyu.
wire_boot_healthy() {
    if [ -f "$BOOT_SWITCH_SRC" ]; then
        link_dir="$(dirname "$BOOT_SWITCH_LINK")"
        if mkdir -p "$link_dir" 2>/dev/null; then
            cur_target=""
            if [ -L "$BOOT_SWITCH_LINK" ]; then
                cur_target="$(readlink "$BOOT_SWITCH_LINK" 2>/dev/null || true)"
            fi
            if [ "$cur_target" != "$BOOT_SWITCH_TARGET" ]; then
                if ln -sfn "$BOOT_SWITCH_TARGET" "$BOOT_SWITCH_LINK" 2>/dev/null; then
                    printf 'muyu-project-links: linked %s -> %s\n' "$BOOT_SWITCH_LINK" "$BOOT_SWITCH_TARGET" >&2
                else
                    printf 'muyu-project-links: failed to link %s -> %s\n' "$BOOT_SWITCH_LINK" "$BOOT_SWITCH_TARGET" >&2
                fi
            fi
        else
            printf 'muyu-project-links: failed to create %s\n' "$link_dir" >&2
        fi
    fi

    # If System/Library/LaunchDaemons already provides org.muyu.boot-healthy.plist,
    # launchd loads it directly at boot; avoid duplicating it in /Library/LaunchDaemons.
    if [ -f "$BOOT_HEALTHY_SYS_PLIST" ] || [ ! -f "$BOOT_HEALTHY_OVERLAY_PLIST" ]; then
        return 0
    fi

    plist_dir="$(dirname "$BOOT_HEALTHY_DATA_PLIST")"
    if ! mkdir -p "$plist_dir" 2>/dev/null; then
        printf 'muyu-project-links: failed to create %s\n' "$plist_dir" >&2
        return 0
    fi

    need_copy=1
    if [ -f "$BOOT_HEALTHY_DATA_PLIST" ] && [ ! -L "$BOOT_HEALTHY_DATA_PLIST" ] && \
        cmp -s "$BOOT_HEALTHY_OVERLAY_PLIST" "$BOOT_HEALTHY_DATA_PLIST"; then
        need_copy=0
    fi
    if [ "$need_copy" -eq 1 ]; then
        plist_tmp="${BOOT_HEALTHY_DATA_PLIST}.tmp.$$"
        if cp "$BOOT_HEALTHY_OVERLAY_PLIST" "$plist_tmp" 2>/dev/null && \
            chmod 0644 "$plist_tmp" 2>/dev/null; then
            if [ "$(id -u)" -eq 0 ]; then
                chown 0:0 "$plist_tmp" 2>/dev/null || true
            fi
            if mv -f "$plist_tmp" "$BOOT_HEALTHY_DATA_PLIST" 2>/dev/null; then
                printf 'muyu-project-links: installed %s\n' "$BOOT_HEALTHY_DATA_PLIST" >&2
            else
                rm -f "$plist_tmp" 2>/dev/null || true
                printf 'muyu-project-links: failed to install %s\n' "$BOOT_HEALTHY_DATA_PLIST" >&2
                return 0
            fi
        else
            rm -f "$plist_tmp" 2>/dev/null || true
            printf 'muyu-project-links: failed to stage %s\n' "$BOOT_HEALTHY_DATA_PLIST" >&2
            return 0
        fi
    fi

    if [ -x "$LAUNCHCTL" ]; then
        "$LAUNCHCTL" enable system/org.muyu.boot-healthy >/dev/null 2>&1 || true
        if ! "$LAUNCHCTL" print system/org.muyu.boot-healthy >/dev/null 2>&1; then
            if "$LAUNCHCTL" bootstrap system "$BOOT_HEALTHY_DATA_PLIST" >/dev/null 2>&1; then
                printf 'muyu-project-links: bootstrapped system/org.muyu.boot-healthy\n' >&2
            else
                printf 'muyu-project-links: launchctl bootstrap system %s failed\n' "$BOOT_HEALTHY_DATA_PLIST" >&2
            fi
        fi
    fi
}

# Step D2: Idempotent org.muyu.nvram-persist LaunchDaemon wiring.
# No-op unless staged in the overlay (and absent from /System/Library/LaunchDaemons).
wire_nvram_persist() {
    # If System/Library/LaunchDaemons already provides org.muyu.nvram-persist.plist,
    # launchd loads it directly at boot; avoid duplicating it in /Library/LaunchDaemons.
    if [ -f "$NVRAM_PERSIST_SYS_PLIST" ] || [ ! -f "$NVRAM_PERSIST_OVERLAY_PLIST" ]; then
        return 0
    fi

    np_dir="$(dirname "$NVRAM_PERSIST_DATA_PLIST")"
    if ! mkdir -p "$np_dir" 2>/dev/null; then
        printf 'muyu-project-links: failed to create %s\n' "$np_dir" >&2
        return 0
    fi

    np_need_copy=1
    if [ -f "$NVRAM_PERSIST_DATA_PLIST" ] && [ ! -L "$NVRAM_PERSIST_DATA_PLIST" ] && \
        cmp -s "$NVRAM_PERSIST_OVERLAY_PLIST" "$NVRAM_PERSIST_DATA_PLIST"; then
        np_need_copy=0
    fi
    if [ "$np_need_copy" -eq 1 ]; then
        np_tmp="${NVRAM_PERSIST_DATA_PLIST}.tmp.$$"
        if cp "$NVRAM_PERSIST_OVERLAY_PLIST" "$np_tmp" 2>/dev/null && \
            chmod 0644 "$np_tmp" 2>/dev/null; then
            if [ "$(id -u)" -eq 0 ]; then
                chown 0:0 "$np_tmp" 2>/dev/null || true
            fi
            if mv -f "$np_tmp" "$NVRAM_PERSIST_DATA_PLIST" 2>/dev/null; then
                printf 'muyu-project-links: installed %s\n' "$NVRAM_PERSIST_DATA_PLIST" >&2
            else
                rm -f "$np_tmp" 2>/dev/null || true
                printf 'muyu-project-links: failed to install %s\n' "$NVRAM_PERSIST_DATA_PLIST" >&2
                return 0
            fi
        else
            rm -f "$np_tmp" 2>/dev/null || true
            printf 'muyu-project-links: failed to stage %s\n' "$NVRAM_PERSIST_DATA_PLIST" >&2
            return 0
        fi
    fi

    if [ -x "$LAUNCHCTL" ]; then
        "$LAUNCHCTL" enable system/org.muyu.nvram-persist >/dev/null 2>&1 || true
        if ! "$LAUNCHCTL" print system/org.muyu.nvram-persist >/dev/null 2>&1; then
            if "$LAUNCHCTL" bootstrap system "$NVRAM_PERSIST_DATA_PLIST" >/dev/null 2>&1; then
                printf 'muyu-project-links: bootstrapped system/org.muyu.nvram-persist\n' >&2
            else
                printf 'muyu-project-links: launchctl bootstrap system %s failed\n' "$NVRAM_PERSIST_DATA_PLIST" >&2
            fi
        fi
    fi
}

# Step D3: Idempotent org.muyu.state-watch LaunchDaemon wiring.
# No-op unless staged in the overlay (and absent from /System/Library/LaunchDaemons).
wire_state_watch() {
    # If System/Library/LaunchDaemons already provides org.muyu.state-watch.plist,
    # launchd loads it directly at boot; avoid duplicating it in /Library/LaunchDaemons.
    if [ -f "$STATE_WATCH_SYS_PLIST" ] || [ ! -f "$STATE_WATCH_OVERLAY_PLIST" ]; then
        return 0
    fi

    sw_dir="$(dirname "$STATE_WATCH_DATA_PLIST")"
    if ! mkdir -p "$sw_dir" 2>/dev/null; then
        printf 'muyu-project-links: failed to create %s\n' "$sw_dir" >&2
        return 0
    fi

    sw_need_copy=1
    if [ -f "$STATE_WATCH_DATA_PLIST" ] && [ ! -L "$STATE_WATCH_DATA_PLIST" ] && \
        cmp -s "$STATE_WATCH_OVERLAY_PLIST" "$STATE_WATCH_DATA_PLIST"; then
        sw_need_copy=0
    fi
    if [ "$sw_need_copy" -eq 1 ]; then
        sw_tmp="${STATE_WATCH_DATA_PLIST}.tmp.$$"
        if cp "$STATE_WATCH_OVERLAY_PLIST" "$sw_tmp" 2>/dev/null && \
            chmod 0644 "$sw_tmp" 2>/dev/null; then
            if [ "$(id -u)" -eq 0 ]; then
                chown 0:0 "$sw_tmp" 2>/dev/null || true
            fi
            if mv -f "$sw_tmp" "$STATE_WATCH_DATA_PLIST" 2>/dev/null; then
                printf 'muyu-project-links: installed %s\n' "$STATE_WATCH_DATA_PLIST" >&2
            else
                rm -f "$sw_tmp" 2>/dev/null || true
                printf 'muyu-project-links: failed to install %s\n' "$STATE_WATCH_DATA_PLIST" >&2
                return 0
            fi
        else
            rm -f "$sw_tmp" 2>/dev/null || true
            printf 'muyu-project-links: failed to stage %s\n' "$STATE_WATCH_DATA_PLIST" >&2
            return 0
        fi
    fi

    if [ -x "$LAUNCHCTL" ]; then
        "$LAUNCHCTL" enable system/org.muyu.state-watch >/dev/null 2>&1 || true
        if ! "$LAUNCHCTL" print system/org.muyu.state-watch >/dev/null 2>&1; then
            if "$LAUNCHCTL" bootstrap system "$STATE_WATCH_DATA_PLIST" >/dev/null 2>&1; then
                printf 'muyu-project-links: bootstrapped system/org.muyu.state-watch\n' >&2
            else
                printf 'muyu-project-links: launchctl bootstrap system %s failed\n' "$STATE_WATCH_DATA_PLIST" >&2
            fi
        fi
    fi
}

# Step D3: Idempotent persistent CDSP/NPU UserPD multiplexer wiring.
# The daemon owns one unsigned UserPD session and exits cleanly when CDSP is
# intentionally disabled, so this remains safe on the default boot path.
wire_npud() {
    if [ ! -x "$NPUD_BIN_SRC" ] || [ ! -f "$NPUD_PLIST_OVERLAY" ]; then
        return 0
    fi
    if [ -f "$NPUD_PLIST_SYS" ]; then
        return 0
    fi

    npud_dir="$(dirname "$NPUD_PLIST_DATA")"
    if ! mkdir -p "$npud_dir" 2>/dev/null; then
        printf 'muyu-project-links: failed to create %s\n' "$npud_dir" >&2
        return 0
    fi

    npud_need_copy=1
    if [ -f "$NPUD_PLIST_DATA" ] && [ ! -L "$NPUD_PLIST_DATA" ] && \
        cmp -s "$NPUD_PLIST_OVERLAY" "$NPUD_PLIST_DATA"; then
        npud_need_copy=0
    fi
    if [ "$npud_need_copy" -eq 1 ]; then
        npud_tmp="${NPUD_PLIST_DATA}.tmp.$$"
        if cp "$NPUD_PLIST_OVERLAY" "$npud_tmp" 2>/dev/null && \
            chmod 0644 "$npud_tmp" 2>/dev/null; then
            if [ "$(id -u)" -eq 0 ]; then
                chown 0:0 "$npud_tmp" 2>/dev/null || true
            fi
            if mv -f "$npud_tmp" "$NPUD_PLIST_DATA" 2>/dev/null; then
                printf 'muyu-project-links: installed %s\n' "$NPUD_PLIST_DATA" >&2
            else
                rm -f "$npud_tmp" 2>/dev/null || true
                printf 'muyu-project-links: failed to install %s\n' "$NPUD_PLIST_DATA" >&2
                return 0
            fi
        else
            rm -f "$npud_tmp" 2>/dev/null || true
            printf 'muyu-project-links: failed to stage %s\n' "$NPUD_PLIST_DATA" >&2
            return 0
        fi
    fi

    if [ -x "$LAUNCHCTL" ]; then
        "$LAUNCHCTL" enable system/org.muyu.npud >/dev/null 2>&1 || true
        if ! "$LAUNCHCTL" print system/org.muyu.npud >/dev/null 2>&1; then
            if "$LAUNCHCTL" bootstrap system "$NPUD_PLIST_DATA" >/dev/null 2>&1; then
                printf 'muyu-project-links: bootstrapped system/org.muyu.npud\n' >&2
            else
                printf 'muyu-project-links: launchctl bootstrap system %s failed\n' "$NPUD_PLIST_DATA" >&2
            fi
        fi
    fi
}

# Step D4: Idempotent piano-wifi-supplicant symlink and org.muyu.piano-wifi-supplicant
# LaunchDaemon wiring. No-op unless staged in the overlay (and absent from /System/Library/LaunchDaemons).
wire_wifi_supplicant() {
    if [ -f "$WIFI_SUPPLICANT_BIN_SRC" ] && [ -r "$WIFI_SUPPLICANT_BIN_SRC" ]; then
        ws_bin_dir="$(dirname "$WIFI_SUPPLICANT_BIN_LINK")"
        if mkdir -p "$ws_bin_dir" 2>/dev/null; then
            cur_target=""
            if [ -L "$WIFI_SUPPLICANT_BIN_LINK" ]; then
                cur_target="$(readlink "$WIFI_SUPPLICANT_BIN_LINK" 2>/dev/null || true)"
            fi
            if [ "$cur_target" != "$WIFI_SUPPLICANT_BIN_TARGET" ]; then
                if ln -sfn "$WIFI_SUPPLICANT_BIN_TARGET" "$WIFI_SUPPLICANT_BIN_LINK" 2>/dev/null; then
                    if [ "$(id -u)" -eq 0 ]; then
                        chown -h 0:0 "$WIFI_SUPPLICANT_BIN_LINK" 2>/dev/null || true
                    fi
                    printf 'muyu-project-links: linked %s -> %s\n' "$WIFI_SUPPLICANT_BIN_LINK" "$WIFI_SUPPLICANT_BIN_TARGET" >&2
                else
                    printf 'muyu-project-links: failed to link %s -> %s\n' "$WIFI_SUPPLICANT_BIN_LINK" "$WIFI_SUPPLICANT_BIN_TARGET" >&2
                fi
            fi
        else
            printf 'muyu-project-links: failed to create %s\n' "$ws_bin_dir" >&2
        fi
    fi

    # If System/Library/LaunchDaemons already provides org.muyu.piano-wifi-supplicant.plist,
    # launchd loads it directly at boot; avoid duplicating it in /Library/LaunchDaemons.
    if [ -f "$WIFI_SUPPLICANT_SYS_PLIST" ] || [ ! -f "$WIFI_SUPPLICANT_OVERLAY_PLIST" ]; then
        return 0
    fi

    ws_dir="$(dirname "$WIFI_SUPPLICANT_DATA_PLIST")"
    if ! mkdir -p "$ws_dir" 2>/dev/null; then
        printf 'muyu-project-links: failed to create %s\n' "$ws_dir" >&2
        return 0
    fi

    ws_need_copy=1
    if [ -f "$WIFI_SUPPLICANT_DATA_PLIST" ] && [ ! -L "$WIFI_SUPPLICANT_DATA_PLIST" ] && \
        cmp -s "$WIFI_SUPPLICANT_OVERLAY_PLIST" "$WIFI_SUPPLICANT_DATA_PLIST"; then
        ws_need_copy=0
    fi
    if [ "$ws_need_copy" -eq 1 ]; then
        ws_tmp="${WIFI_SUPPLICANT_DATA_PLIST}.tmp.$$"
        if cp "$WIFI_SUPPLICANT_OVERLAY_PLIST" "$ws_tmp" 2>/dev/null && \
            chmod 0644 "$ws_tmp" 2>/dev/null; then
            if [ "$(id -u)" -eq 0 ]; then
                chown 0:0 "$ws_tmp" 2>/dev/null || true
            fi
            if mv -f "$ws_tmp" "$WIFI_SUPPLICANT_DATA_PLIST" 2>/dev/null; then
                printf 'muyu-project-links: installed %s\n' "$WIFI_SUPPLICANT_DATA_PLIST" >&2
            else
                rm -f "$ws_tmp" 2>/dev/null || true
                printf 'muyu-project-links: failed to install %s\n' "$WIFI_SUPPLICANT_DATA_PLIST" >&2
                return 0
            fi
        else
            rm -f "$ws_tmp" 2>/dev/null || true
            printf 'muyu-project-links: failed to stage %s\n' "$WIFI_SUPPLICANT_DATA_PLIST" >&2
            return 0
        fi
    fi

    if [ -x "$LAUNCHCTL" ]; then
        "$LAUNCHCTL" enable system/org.muyu.piano-wifi-supplicant >/dev/null 2>&1 || true
        if ! "$LAUNCHCTL" print system/org.muyu.piano-wifi-supplicant >/dev/null 2>&1; then
            if "$LAUNCHCTL" bootstrap system "$WIFI_SUPPLICANT_DATA_PLIST" >/dev/null 2>&1; then
                printf 'muyu-project-links: bootstrapped system/org.muyu.piano-wifi-supplicant\n' >&2
            else
                printf 'muyu-project-links: launchctl bootstrap system %s failed\n' "$WIFI_SUPPLICANT_DATA_PLIST" >&2
            fi
        fi
    fi
}

# Step E: Idempotent org.unixnu.spotlight-off LaunchDaemon wiring.
# No-op unless staged in the overlay and not opted back in via .unixnu-spotlight-enable.
wire_spotlight_off() {
    if [ -f "$SPOTLIGHT_ENABLE_MARKER" ]; then
        return 0
    fi
    if [ -f "$SPOTLIGHT_OFF_SYS_PLIST" ] || [ ! -f "$SPOTLIGHT_OFF_OVERLAY_PLIST" ]; then
        return 0
    fi

    sp_dir="$(dirname "$SPOTLIGHT_OFF_DATA_PLIST")"
    if ! mkdir -p "$sp_dir" 2>/dev/null; then
        printf 'muyu-project-links: failed to create %s\n' "$sp_dir" >&2
        return 0
    fi

    sp_need_copy=1
    if [ -f "$SPOTLIGHT_OFF_DATA_PLIST" ] && [ ! -L "$SPOTLIGHT_OFF_DATA_PLIST" ] && \
        cmp -s "$SPOTLIGHT_OFF_OVERLAY_PLIST" "$SPOTLIGHT_OFF_DATA_PLIST"; then
        sp_need_copy=0
    fi
    if [ "$sp_need_copy" -eq 1 ]; then
        sp_tmp="${SPOTLIGHT_OFF_DATA_PLIST}.tmp.$$"
        if cp "$SPOTLIGHT_OFF_OVERLAY_PLIST" "$sp_tmp" 2>/dev/null && \
            chmod 0644 "$sp_tmp" 2>/dev/null; then
            if [ "$(id -u)" -eq 0 ]; then
                chown 0:0 "$sp_tmp" 2>/dev/null || true
            fi
            if mv -f "$sp_tmp" "$SPOTLIGHT_OFF_DATA_PLIST" 2>/dev/null; then
                printf 'muyu-project-links: installed %s\n' "$SPOTLIGHT_OFF_DATA_PLIST" >&2
            else
                rm -f "$sp_tmp" 2>/dev/null || true
                printf 'muyu-project-links: failed to install %s\n' "$SPOTLIGHT_OFF_DATA_PLIST" >&2
                return 0
            fi
        else
            rm -f "$sp_tmp" 2>/dev/null || true
            printf 'muyu-project-links: failed to stage %s\n' "$SPOTLIGHT_OFF_DATA_PLIST" >&2
            return 0
        fi
    fi

    if [ -x "$LAUNCHCTL" ]; then
        "$LAUNCHCTL" enable system/org.unixnu.spotlight-off >/dev/null 2>&1 || true
        if ! "$LAUNCHCTL" print system/org.unixnu.spotlight-off >/dev/null 2>&1; then
            if "$LAUNCHCTL" bootstrap system "$SPOTLIGHT_OFF_DATA_PLIST" >/dev/null 2>&1; then
                printf 'muyu-project-links: bootstrapped system/org.unixnu.spotlight-off\n' >&2
            else
                printf 'muyu-project-links: launchctl bootstrap system %s failed\n' "$SPOTLIGHT_OFF_DATA_PLIST" >&2
            fi
        fi
    fi
}

# Step E2: Idempotent HiDPI DisplayProductID-8635 override staging into Data
# (/Library/Displays stays writable in Data and is disallowed from .project-mounts).
wire_lw_quiet() {
    if [ -f "$LW_QUIET_BIN_SRC" ]; then
        lw_bin_dir="$(dirname "$LW_QUIET_BIN_LINK")"
        if mkdir -p "$lw_bin_dir" 2>/dev/null; then
            lw_need_link=1
            if [ -L "$LW_QUIET_BIN_LINK" ]; then
                lw_cur="$(readlink "$LW_QUIET_BIN_LINK" 2>/dev/null || true)"
                if [ "$lw_cur" = "$LW_QUIET_BIN_TARGET" ]; then
                    lw_need_link=0
                fi
            fi
            if [ "$lw_need_link" -eq 1 ]; then
                if ln -sfn "$LW_QUIET_BIN_TARGET" "$LW_QUIET_BIN_LINK" 2>/dev/null; then
                    printf 'muyu-project-links: linked %s -> %s\n' "$LW_QUIET_BIN_LINK" "$LW_QUIET_BIN_TARGET" >&2
                else
                    printf 'muyu-project-links: failed to link %s -> %s\n' "$LW_QUIET_BIN_LINK" "$LW_QUIET_BIN_TARGET" >&2
                fi
            fi
        else
            printf 'muyu-project-links: failed to create %s\n' "$lw_bin_dir" >&2
        fi
    fi

    # If System/Library/LaunchDaemons already provides com.unixnu.piano-lw-quiet.plist,
    # launchd loads it directly at boot; avoid duplicating it in /Library/LaunchDaemons.
    if [ -f "$LW_QUIET_SYS_PLIST" ] || [ ! -f "$LW_QUIET_OVERLAY_PLIST" ]; then
        return 0
    fi

    lw_dir="$(dirname "$LW_QUIET_DATA_PLIST")"
    if ! mkdir -p "$lw_dir" 2>/dev/null; then
        printf 'muyu-project-links: failed to create %s\n' "$lw_dir" >&2
        return 0
    fi

    lw_need_copy=1
    if [ -f "$LW_QUIET_DATA_PLIST" ] && [ ! -L "$LW_QUIET_DATA_PLIST" ] && \
        cmp -s "$LW_QUIET_OVERLAY_PLIST" "$LW_QUIET_DATA_PLIST"; then
        lw_need_copy=0
    fi
    if [ "$lw_need_copy" -eq 1 ]; then
        lw_tmp="${LW_QUIET_DATA_PLIST}.tmp.$$"
        if cp "$LW_QUIET_OVERLAY_PLIST" "$lw_tmp" 2>/dev/null && \
            chmod 0644 "$lw_tmp" 2>/dev/null; then
            if [ "$(id -u)" -eq 0 ]; then
                chown 0:0 "$lw_tmp" 2>/dev/null || true
            fi
            if mv -f "$lw_tmp" "$LW_QUIET_DATA_PLIST" 2>/dev/null; then
                printf 'muyu-project-links: installed %s\n' "$LW_QUIET_DATA_PLIST" >&2
            else
                rm -f "$lw_tmp" 2>/dev/null || true
                printf 'muyu-project-links: failed to install %s\n' "$LW_QUIET_DATA_PLIST" >&2
                return 0
            fi
        else
            rm -f "$lw_tmp" 2>/dev/null || true
            printf 'muyu-project-links: failed to stage %s\n' "$LW_QUIET_DATA_PLIST" >&2
            return 0
        fi
    fi

    if [ -x "$LAUNCHCTL" ]; then
        "$LAUNCHCTL" enable system/com.unixnu.piano-lw-quiet >/dev/null 2>&1 || true
        if ! "$LAUNCHCTL" print system/com.unixnu.piano-lw-quiet >/dev/null 2>&1; then
            if "$LAUNCHCTL" bootstrap system "$LW_QUIET_DATA_PLIST" >/dev/null 2>&1; then
                printf 'muyu-project-links: bootstrapped system/com.unixnu.piano-lw-quiet\n' >&2
            else
                printf 'muyu-project-links: launchctl bootstrap system %s failed\n' "$LW_QUIET_DATA_PLIST" >&2
            fi
        fi
    fi
}

wire_display_override() {
    if [ ! -f "$DISPLAY_OVERRIDE_SRC" ]; then
        return 0
    fi

    ov_dir="$(dirname "$DISPLAY_OVERRIDE_DST")"
    if ! mkdir -p "$ov_dir" 2>/dev/null; then
        printf 'muyu-project-links: failed to create %s\n' "$ov_dir" >&2
        return 0
    fi

    if [ -f "$DISPLAY_OVERRIDE_DST" ] && [ ! -L "$DISPLAY_OVERRIDE_DST" ] && \
        cmp -s "$DISPLAY_OVERRIDE_SRC" "$DISPLAY_OVERRIDE_DST"; then
        return 0
    fi

    ov_tmp="${DISPLAY_OVERRIDE_DST}.tmp.$$"
    if cp "$DISPLAY_OVERRIDE_SRC" "$ov_tmp" 2>/dev/null && chmod 0644 "$ov_tmp" 2>/dev/null; then
        if [ "$(id -u)" -eq 0 ]; then
            chown 0:0 "$ov_tmp" 2>/dev/null || true
        fi
        if mv -f "$ov_tmp" "$DISPLAY_OVERRIDE_DST" 2>/dev/null; then
            printf 'muyu-project-links: installed %s\n' "$DISPLAY_OVERRIDE_DST" >&2
        else
            rm -f "$ov_tmp" 2>/dev/null || true
            printf 'muyu-project-links: failed to install %s\n' "$DISPLAY_OVERRIDE_DST" >&2
        fi
    else
        rm -f "$ov_tmp" 2>/dev/null || true
        printf 'muyu-project-links: failed to stage %s\n' "$DISPLAY_OVERRIDE_DST" >&2
    fi
}

# Step E3: Idempotent muyu-rotate binary and LaunchAgent symlink wiring.
# org.muyu.rotate.plist invokes /usr/local/libexec/muyu-rotate, so link both
# the libexec binary and the LaunchAgent plist from the read-only Project Overlay.
wire_rotate_agent() {
    if [ -f "$ROTATE_BIN_SRC" ] && [ -r "$ROTATE_BIN_SRC" ]; then
        rbin_dir="$(dirname "$ROTATE_BIN_LINK")"
        if mkdir -p "$rbin_dir" 2>/dev/null; then
            cur_target=""
            if [ -L "$ROTATE_BIN_LINK" ]; then
                cur_target="$(readlink "$ROTATE_BIN_LINK" 2>/dev/null || true)"
            fi
            if [ "$cur_target" != "$ROTATE_BIN_TARGET" ]; then
                if ln -sfn "$ROTATE_BIN_TARGET" "$ROTATE_BIN_LINK" 2>/dev/null; then
                    if [ "$(id -u)" -eq 0 ]; then
                        chown -h 0:0 "$ROTATE_BIN_LINK" 2>/dev/null || true
                    fi
                    printf 'muyu-project-links: linked %s -> %s\n' "$ROTATE_BIN_LINK" "$ROTATE_BIN_TARGET" >&2
                else
                    printf 'muyu-project-links: failed to link %s -> %s\n' "$ROTATE_BIN_LINK" "$ROTATE_BIN_TARGET" >&2
                fi
            fi
        else
            printf 'muyu-project-links: failed to create %s\n' "$rbin_dir" >&2
        fi
    fi

    if [ -f "$ROTATE_PLIST_SRC" ] && [ -r "$ROTATE_PLIST_SRC" ]; then
        rpl_dir="$(dirname "$ROTATE_PLIST_LINK")"
        if mkdir -p "$rpl_dir" 2>/dev/null; then
            cur_target=""
            if [ -L "$ROTATE_PLIST_LINK" ]; then
                cur_target="$(readlink "$ROTATE_PLIST_LINK" 2>/dev/null || true)"
            fi
            if [ "$cur_target" != "$ROTATE_PLIST_TARGET" ]; then
                if ln -sfn "$ROTATE_PLIST_TARGET" "$ROTATE_PLIST_LINK" 2>/dev/null; then
                    if [ "$(id -u)" -eq 0 ]; then
                        chown -h 0:0 "$ROTATE_PLIST_LINK" 2>/dev/null || true
                    fi
                    printf 'muyu-project-links: linked %s -> %s\n' "$ROTATE_PLIST_LINK" "$ROTATE_PLIST_TARGET" >&2
                else
                    printf 'muyu-project-links: failed to link %s -> %s\n' "$ROTATE_PLIST_LINK" "$ROTATE_PLIST_TARGET" >&2
                fi
            fi
        else
            printf 'muyu-project-links: failed to create %s\n' "$rpl_dir" >&2
        fi
    fi
}

# Step E3a: Idempotent MuyuTouchKeyboard.app Input Method symlink wiring.
# Keeps /Library/Input Methods writable in Data (outside .project-mounts).
# Prunes only broken symlinks pointing under /Library/Application Support/Muyu/*.
wire_touch_keyboard() {
    im_dir="$(dirname "$TOUCH_KB_LINK")"
    if [ -d "$im_dir" ]; then
        for im_entry in "$im_dir"/*; do
            [ -L "$im_entry" ] || continue
            im_target="$(readlink "$im_entry" 2>/dev/null || true)"
            case "$im_target" in
                "/Library/Application Support/Muyu/"*)
                    if [ ! -e "${SYS_ROOT}${im_target}" ]; then
                        rm -f "$im_entry" 2>/dev/null || true
                        printf 'muyu-project-links: pruned broken link %s -> %s\n' "$im_entry" "$im_target" >&2
                    fi
                    ;;
            esac
        done
    fi

    if [ ! -f "${TOUCH_KB_SRC}/Contents/Info.plist" ]; then
        return 0
    fi
    if ! mkdir -p "$im_dir" 2>/dev/null; then
        printf 'muyu-project-links: failed to create %s\n' "$im_dir" >&2
        return 0
    fi

    cur_target=""
    if [ -L "$TOUCH_KB_LINK" ]; then
        cur_target="$(readlink "$TOUCH_KB_LINK" 2>/dev/null || true)"
    fi
    if [ "$cur_target" != "$TOUCH_KB_TARGET" ]; then
        if [ -e "$TOUCH_KB_LINK" ] && [ ! -L "$TOUCH_KB_LINK" ]; then
            printf 'muyu-project-links: %s exists and is not a symlink; skipping\n' "$TOUCH_KB_LINK" >&2
            return 0
        fi
        if ln -sfn "$TOUCH_KB_TARGET" "$TOUCH_KB_LINK" 2>/dev/null; then
            if [ "$(id -u)" -eq 0 ]; then
                chown -h 0:0 "$TOUCH_KB_LINK" 2>/dev/null || true
            fi
            printf 'muyu-project-links: linked %s -> %s\n' "$TOUCH_KB_LINK" "$TOUCH_KB_TARGET" >&2
        else
            printf 'muyu-project-links: failed to link %s -> %s\n' "$TOUCH_KB_LINK" "$TOUCH_KB_TARGET" >&2
        fi
    fi
}

# Step E3b: Idempotent PianoVideoService.bundle fallback symlink wiring.
# Primary path is /System/Library/Video/Plug-Ins/PianoVideoService.bundle via
# MNT_RDONLY | MNT_UNION in the Project Overlay; when already present there, do
# not duplicate it under /Library/Video/Plug-Ins. If an overlay staged the
# bundle under /Library/Application Support/Muyu/Video/Plug-Ins instead, link
# /Library/Video/Plug-Ins/PianoVideoService.bundle idempotently.
wire_video_service() {
    if [ -f "${VIDEO_SVC_SYS_BUNDLE}/Contents/Info.plist" ]; then
        return 0
    fi
    if [ ! -f "${VIDEO_SVC_OVERLAY_BUNDLE}/Contents/Info.plist" ]; then
        return 0
    fi

    vsvc_dir="$(dirname "$VIDEO_SVC_LINK")"
    if ! mkdir -p "$vsvc_dir" 2>/dev/null; then
        printf 'muyu-project-links: failed to create %s\n' "$vsvc_dir" >&2
        return 0
    fi

    cur_target=""
    if [ -L "$VIDEO_SVC_LINK" ]; then
        cur_target="$(readlink "$VIDEO_SVC_LINK" 2>/dev/null || true)"
    fi
    if [ "$cur_target" != "$VIDEO_SVC_TARGET" ]; then
        if [ -e "$VIDEO_SVC_LINK" ] && [ ! -L "$VIDEO_SVC_LINK" ]; then
            printf 'muyu-project-links: %s exists and is not a symlink; skipping\n' "$VIDEO_SVC_LINK" >&2
            return 0
        fi
        if ln -sfn "$VIDEO_SVC_TARGET" "$VIDEO_SVC_LINK" 2>/dev/null; then
            if [ "$(id -u)" -eq 0 ]; then
                chown -h 0:0 "$VIDEO_SVC_LINK" 2>/dev/null || true
            fi
            printf 'muyu-project-links: linked %s -> %s\n' "$VIDEO_SVC_LINK" "$VIDEO_SVC_TARGET" >&2
        else
            printf 'muyu-project-links: failed to link %s -> %s\n' "$VIDEO_SVC_LINK" "$VIDEO_SVC_TARGET" >&2
        fi
    fi
}

# Step E4: Idempotent Aqua LaunchAgent to disable and bootout noisy user-session
# agents (mediaanalysisd, photoanalysisd, ModelCatalogAgent, SoftwareUpdateNotificationManager)
# after gui/<uid> is live. Early-boot edits to disabled.501.plist via PlistBuddy can be
# overwritten by launchd at UID 501 login; running inside the Aqua session commits the
# disable state directly into the live gui/<uid> domain.
wire_gui_quiet_agent() {
    gq_dir="$(dirname "$GUI_QUIET_PLIST")"
    if ! mkdir -p "$gq_dir" 2>/dev/null; then
        printf 'muyu-project-links: failed to create %s\n' "$gq_dir" >&2
        return 0
    fi

    gq_tmp="${GUI_QUIET_PLIST}.tmp.$$"
    if ! cat > "$gq_tmp" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
<plist version="1.0">
<dict>
	<key>Label</key>
	<string>org.muyu.gui-quiet</string>
	<key>LimitLoadToSessionType</key>
	<string>Aqua</string>
	<key>RunAtLoad</key>
	<true/>
	<key>ProcessType</key>
	<string>Background</string>
	<key>LowPriorityIO</key>
	<true/>
	<key>ProgramArguments</key>
	<array>
		<string>/bin/sh</string>
		<string>-c</string>
		<string>PATH="/usr/bin:/bin:/usr/sbin:/sbin:${PATH:-}"
LAUNCHCTL="${MUYU_LAUNCHCTL:-/bin/launchctl}"
UID_VAL="${MUYU_GUI_QUIET_UID:-$(id -u)}"
JOBS_SRC="${MUYU_DISABLED_JOBS_SRC:-/Library/Application Support/Muyu/share/disabled-jobs}"
case "$UID_VAL" in
    ''|*[!0-9]*) exit 0 ;;
esac
[ "$UID_VAL" -ge 500 ] || exit 0
if [ -f "$JOBS_SRC" ]; then
    labels="$(tr -d '\r' &lt; "$JOBS_SRC" | sed -e 's/#.*//' -e 's/^[[:space:]]*//' -e 's/[[:space:]]*$//' | sed -n 's|^gui/||p')"
else
    labels="com.apple.mediaanalysisd
com.apple.photoanalysisd
com.apple.ModelCatalogAgent
com.apple.SoftwareUpdateNotificationManager"
fi
printf '%s\n' "$labels" | while IFS= read -r label || [ -n "$label" ]; do
    case "$label" in
        ''|*[!A-Za-z0-9._-]*|*watchdogd*|*sshd*|*WindowServer*) continue ;;
    esac
    "$LAUNCHCTL" disable "gui/${UID_VAL}/${label}" &gt;/dev/null 2&gt;&amp;1 || true
    "$LAUNCHCTL" bootout "gui/${UID_VAL}/${label}" &gt;/dev/null 2&gt;&amp;1 || true
done
exit 0</string>
	</array>
</dict>
</plist>
EOF
    then
        rm -f "$gq_tmp" 2>/dev/null || true
        printf 'muyu-project-links: failed to stage %s\n' "$GUI_QUIET_PLIST" >&2
        return 0
    fi

    if [ -f "$GUI_QUIET_PLIST" ] && [ ! -L "$GUI_QUIET_PLIST" ] && cmp -s "$gq_tmp" "$GUI_QUIET_PLIST"; then
        rm -f "$gq_tmp" 2>/dev/null || true
        return 0
    fi

    chmod 0644 "$gq_tmp" 2>/dev/null || true
    if [ "$(id -u)" -eq 0 ]; then
        chown 0:0 "$gq_tmp" 2>/dev/null || true
    fi
    if mv -f "$gq_tmp" "$GUI_QUIET_PLIST" 2>/dev/null; then
        printf 'muyu-project-links: installed %s\n' "$GUI_QUIET_PLIST" >&2
    else
        rm -f "$gq_tmp" 2>/dev/null || true
        printf 'muyu-project-links: failed to install %s\n' "$GUI_QUIET_PLIST" >&2
    fi
}

# Step F: Idempotent erhai runtime defaults (BlueTool skip flag, SetupAssistant uchg,
# SecureToken tag cleanup for UID 501, Bluetooth GATT MTU, Screen Sharing, AirPlay 4:2:0, AirDrop).
apply_erhai_runtime_defaults() {
    # BlueTool treats a UART controller as having serial flash to update, fails, and restarts bluetoothd.
    if [ ! -e "$BT_SKIP_FW" ]; then
        bt_skip_dir="$(dirname "$BT_SKIP_FW")"
        if mkdir -p "$bt_skip_dir" 2>/dev/null && : > "$BT_SKIP_FW" 2>/dev/null; then
            printf 'muyu-project-links: created %s\n' "$BT_SKIP_FW" >&2
        fi
    fi

    # Skip Setup Assistant pages on subsequent macOS updates; chflags uchg prevents macOS from wiping it.
    if [ -e "$SETUP_DONE" ] && [ ! -e "$SETUP_MANAGED" ]; then
        setup_dir="$(dirname "$SETUP_MANAGED")"
        if mkdir -p "$setup_dir" 2>/dev/null; then
            setup_tmp="${SETUP_MANAGED}.tmp.$$"
            if printf '%s\n' \
                '<?xml version="1.0" encoding="UTF-8"?>' \
                '<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">' \
                '<plist version="1.0"><dict><key>SkipSetupItems</key><array><string>All</string></array></dict></plist>' \
                > "$setup_tmp" 2>/dev/null && chmod 0644 "$setup_tmp" 2>/dev/null && mv -f "$setup_tmp" "$SETUP_MANAGED" 2>/dev/null; then
                if [ -x "$CHFLAGS" ]; then
                    "$CHFLAGS" uchg "$SETUP_MANAGED" >/dev/null 2>&1 || true
                fi
                printf 'muyu-project-links: installed %s\n' "$SETUP_MANAGED" >&2
            else
                rm -f "$setup_tmp" 2>/dev/null || true
            fi
        fi
    fi

    # Clear legacy ;DisabledTags;SecureToken on UID 501 now that no-effaceable-storage=1 is enabled.
    if [ -z "$DATA_ROOT" ] || [ -n "${MUYU_DSCL:-}" ]; then
        if [ -x "$DSCL" ]; then
            st_mark=';DisabledTags;SecureToken'
            st_users_path="/${USERS_DIR_NAME}"
            st_user="$("$DSCL" . -search "$st_users_path" UniqueID 501 2>/dev/null | sed -n '1s/[[:space:]].*//p' || true)"
            if [ -n "$st_user" ] && "$DSCL" . -read "${st_users_path}/${st_user}" AuthenticationAuthority 2>/dev/null | grep -qF "$st_mark"; then
                if "$DSCL" . -delete "${st_users_path}/${st_user}" AuthenticationAuthority "$st_mark" >/dev/null 2>&1; then
                    printf 'muyu-project-links: cleared %s for UID 501\n' "$st_mark" >&2
                fi
            fi
        fi
    fi

    # Runtime preference defaults (only run against live root or explicit sandbox MUYU_DEFAULTS stub).
    if [ -z "$DATA_ROOT" ] || [ -n "${MUYU_DEFAULTS:-}" ]; then
        if [ -x "$DEFAULTS_BIN" ]; then
            bt_pref="${DATA_ROOT}/Library/Preferences/com.apple.MobileBluetooth.debug"
            if ! "$DEFAULTS_BIN" read "$bt_pref" GATT 2>/dev/null | grep -q 'MTU = 512;'; then
                if "$DEFAULTS_BIN" write "$bt_pref" GATT -dict-add MTU -int 512 >/dev/null 2>&1; then
                    printf 'muyu-project-links: %s GATT MTU 512\n' "$bt_pref" >&2
                fi
            fi
            ss_pref="${DATA_ROOT}/Library/Preferences/com.apple.ScreenSharingServer"
            if ! "$DEFAULTS_BIN" read "$ss_pref" hostSettings 2>/dev/null | grep -q 'preventHighPerformanceConnections = 1;'; then
                if "$DEFAULTS_BIN" write "$ss_pref" hostSettings -dict-add preventHighPerformanceConnections -bool true >/dev/null 2>&1; then
                    printf 'muyu-project-links: %s preventHighPerformanceConnections\n' "$ss_pref" >&2
                fi
            fi
            # AirPlay requests HEVC 4:4:4 to receivers that accept it unless senderSupports4k60444=0;
            # the hardware video encoder supports Main / Main 10 (4:2:0) only.
            # AVConference-based screen mirroring always picks 4:4:4 regardless of senderSupports4k60444,
            # and the fallback path picks Apple's private HEVC encoder unless wirelessdisplay_encoder_codec_type=avc1.
            # Ref: erhai dev c371ca16 (BSD-2-Clause-Patent).
            airplay_pref="${DATA_ROOT}/Library/Preferences/com.apple.airplay"
            if [ "$("$DEFAULTS_BIN" read "$airplay_pref" senderSupports4k60444 2>/dev/null || true)" != "0" ]; then
                if "$DEFAULTS_BIN" write "$airplay_pref" senderSupports4k60444 -int 0 >/dev/null 2>&1; then
                    printf 'muyu-project-links: %s senderSupports4k60444\n' "$airplay_pref" >&2
                fi
            fi
            if [ "$("$DEFAULTS_BIN" read "$airplay_pref" AVConferenceBasedScreenMirroring 2>/dev/null || true)" != "0" ]; then
                if "$DEFAULTS_BIN" write "$airplay_pref" AVConferenceBasedScreenMirroring -int 0 >/dev/null 2>&1; then
                    printf 'muyu-project-links: %s AVConferenceBasedScreenMirroring\n' "$airplay_pref" >&2
                fi
            fi
            coremedia_pref="${DATA_ROOT}/Library/Preferences/com.apple.coremedia"
            if [ "$("$DEFAULTS_BIN" read "$coremedia_pref" wirelessdisplay_encoder_codec_type 2>/dev/null || true)" != "avc1" ]; then
                if "$DEFAULTS_BIN" write "$coremedia_pref" wirelessdisplay_encoder_codec_type -string avc1 >/dev/null 2>&1; then
                    printf 'muyu-project-links: %s wirelessdisplay_encoder_codec_type\n' "$coremedia_pref" >&2
                fi
            fi
            airdrop_pref="${DATA_ROOT}/Library/Preferences/com.apple.Sharing"
            if ! "$DEFAULTS_BIN" read "$airdrop_pref" PINPairingAirDrop >/dev/null 2>&1; then
                if "$DEFAULTS_BIN" write "$airdrop_pref" PINPairingAirDrop -bool false >/dev/null 2>&1; then
                    printf 'muyu-project-links: %s PINPairingAirDrop\n' "$airdrop_pref" >&2
                fi
            fi
        fi
    fi
}

discover_gui_uids() {
    if [ -n "${MUYU_GUI_UIDS:-}" ]; then
        printf '%s\n' "$MUYU_GUI_UIDS"
        return 0
    fi
    found=""
    if [ -d "$USERS_ROOT" ]; then
        for udir in "$USERS_ROOT"/*; do
            [ -d "$udir" ] && [ ! -L "$udir" ] || continue
            uname="$(basename "$udir")"
            case "$uname" in
                Shared|"Deleted Users"|.*) continue ;;
            esac
            owner_spec="$(stat_uid_gid "$udir")"
            u_uid="${owner_spec%%:*}"
            case "$u_uid" in
                ''|*[!0-9]*) continue ;;
            esac
            if [ "$u_uid" -ge 501 ] 2>/dev/null; then
                case " $found " in
                    *" $u_uid "*) ;;
                    *) found="${found:+${found} }${u_uid}" ;;
                esac
            fi
        done
    fi
    if [ -n "$found" ]; then
        printf '%s\n' "$found"
    else
        printf '501\n'
    fi
}

# Step F2: Idempotent macOS unified logging subsystem overrides to silence
# high-frequency default-level (Df) os_log spam in WindowServer DirectTouch
# (com.apple.BackBoard BSCompoundAssertion + com.apple.SkyLight gesture debug
# formatting). Uses DEFAULT-OPTIONS -> Level -> Enable=Error, Persist=Off.
# Fail-safe non-fatal on any filesystem error.
wire_logging_subsystems() {
    if [ -L "$LOG_SUBSYSTEMS_DIR" ] || { [ -e "$LOG_SUBSYSTEMS_DIR" ] && [ ! -d "$LOG_SUBSYSTEMS_DIR" ]; }; then
        printf 'muyu-project-links: %s is not a directory; skipping logging subsystem setup\n' "$LOG_SUBSYSTEMS_DIR" >&2
        return 0
    fi
    if ! mkdir -p "$LOG_SUBSYSTEMS_DIR" 2>/dev/null; then
        printf 'muyu-project-links: failed to create %s\n' "$LOG_SUBSYSTEMS_DIR" >&2
        return 0
    fi

    for log_sub in com.apple.SkyLight com.apple.BackBoard; do
        log_plist="${LOG_SUBSYSTEMS_DIR}/${log_sub}.plist"
        if [ -d "$log_plist" ] && [ ! -L "$log_plist" ]; then
            printf 'muyu-project-links: %s is a directory; skipping\n' "$log_plist" >&2
            continue
        fi
        log_tmp="${log_plist}.tmp.$$"
        if ! cat > "$log_tmp" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
<plist version="1.0">
<dict>
	<key>DEFAULT-OPTIONS</key>
	<dict>
		<key>Level</key>
		<dict>
			<key>Enable</key>
			<string>Error</string>
			<key>Persist</key>
			<string>Off</string>
		</dict>
	</dict>
</dict>
</plist>
EOF
        then
            rm -f "$log_tmp" 2>/dev/null || true
            printf 'muyu-project-links: failed to stage %s\n' "$log_plist" >&2
            continue
        fi

        if [ -f "$log_plist" ] && [ ! -L "$log_plist" ] && cmp -s "$log_tmp" "$log_plist"; then
            rm -f "$log_tmp" 2>/dev/null || true
            continue
        fi

        chmod 0644 "$log_tmp" 2>/dev/null || true
        if [ "$(id -u)" -eq 0 ]; then
            chown 0:0 "$log_tmp" 2>/dev/null || true
        fi
        if mv -f "$log_tmp" "$log_plist" 2>/dev/null; then
            printf 'muyu-project-links: installed %s\n' "$log_plist" >&2
        else
            rm -f "$log_tmp" 2>/dev/null || true
            printf 'muyu-project-links: failed to install %s\n' "$log_plist" >&2
        fi
    done
}

# Step G: Unconditionally re-enable system services that legacy (Z51) overlays
# may have left stuck disabled in launchd's disabled.plist outside $STATE.
reenable_legacy_system_services() {
    if [ ! -x "$LAUNCHCTL" ]; then
        return 0
    fi
    for svc in \
        com.apple.PerfPowerServices \
        com.apple.PerfPowerServicesExtended \
        com.apple.powerlogHelperd; do
        "$LAUNCHCTL" enable "system/${svc}" >/dev/null 2>&1 || true
    done
}

retire_legacy_gpubundles
bootstrap_ssh
install_lab_ssh_keys
wire_boot_healthy
wire_nvram_persist
wire_state_watch
wire_npud
wire_wifi_supplicant
wire_spotlight_off
wire_lw_quiet
wire_display_override
wire_rotate_agent
wire_touch_keyboard
wire_video_service
wire_gui_quiet_agent
apply_erhai_runtime_defaults
wire_logging_subsystems
reenable_legacy_system_services

if [ ! -f "$SRC" ]; then
    printf 'muyu-project-links: source missing (%s); skipping\n' "$SRC" >&2
    exit 0
fi

GUI_UIDS="$(discover_gui_uids)"

sha256_file() {
    if command -v shasum >/dev/null 2>&1; then
        shasum -a 256 "$1" | awk '{print $1}'
    elif [ -x /usr/bin/shasum ]; then
        /usr/bin/shasum -a 256 "$1" | awk '{print $1}'
    elif command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | awk '{print $1}'
    elif command -v openssl >/dev/null 2>&1; then
        openssl dgst -sha256 "$1" | awk '{print $NF}'
    else
        printf 'muyu-project-links: no sha256 tool available\n' >&2
        return 1
    fi
}

parse_jobs() {
    src_file="$1"
    tr -d '\r' < "$src_file" |
        sed -e 's/#.*//' -e 's/^[[:space:]]*//' -e 's/[[:space:]]*$//' |
        while IFS= read -r entry || [ -n "$entry" ]; do
            [ -n "$entry" ] || continue
            case "$entry" in
                gui/*)
                    label="${entry#gui/}"
                    case "$label" in
                        ''|*[!A-Za-z0-9._-]*)
                            printf 'muyu-project-links: ignoring invalid gui job %s\n' "$entry" >&2
                            continue
                            ;;
                    esac
                    printf 'gui/%s\n' "$label"
                    ;;
                *[!A-Za-z0-9._-]*)
                    printf 'muyu-project-links: ignoring invalid system job %s\n' "$entry" >&2
                    continue
                    ;;
                *)
                    printf '%s\n' "$entry"
                    ;;
            esac
        done |
        LC_ALL=C sort -u
}

current_hash="$(sha256_file "$SRC")"
if [ -z "$current_hash" ]; then
    printf 'muyu-project-links: failed to hash %s\n' "$SRC" >&2
    exit 1
fi

if [ -f "$STATE" ] && [ -f "$STATE_HASH" ]; then
    stored_hash="$(tr -d '[:space:]' < "$STATE_HASH")"
    if [ "$stored_hash" = "$current_hash" ]; then
        exit 0
    fi
fi

tmp="$(mktemp -d "${TMPDIR:-/tmp}/muyu-project-links.XXXXXX")"
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

desired="$tmp/desired"
previous="$tmp/previous"
to_disable="$tmp/to_disable"
to_enable="$tmp/to_enable"
applied="$tmp/applied"

parse_jobs "$SRC" > "$desired"
if [ -f "$STATE" ]; then
    parse_jobs "$STATE" > "$previous"
else
    : > "$previous"
fi

# comm requires LC_ALL=C sorted inputs (guaranteed by parse_jobs).
LC_ALL=C comm -12 "$previous" "$desired" > "$applied"
LC_ALL=C comm -23 "$desired" "$previous" > "$to_disable"
LC_ALL=C comm -13 "$desired" "$previous" > "$to_enable"

disabled=0
enabled=0
failed=0

bootout_if_not_running() {
    target="$1"
    # Never bootout watchdogd or a currently running job (stopping watchdogd panics XNU).
    if [ "$target" = "system/com.apple.watchdogd" ]; then
        return 0
    fi
    job_state="$("$LAUNCHCTL" print "$target" 2>/dev/null || true)"
    if [ -z "$job_state" ]; then
        return 0
    fi
    case "$job_state" in
        *"state = running"*)
            return 0
            ;;
        *)
            if "$LAUNCHCTL" bootout "$target" >/dev/null 2>&1; then
                printf 'muyu-project-links: removed %s\n' "$target" >&2
            fi
            ;;
    esac
}

update_gui_disabled_plist() {
    uid="$1"
    label="$2"
    action="$3"
    if [ ! -x "$PLISTBUDDY" ]; then
        return 1
    fi
    if ! mkdir -p "$LAUNCHD_DB_DIR" 2>/dev/null; then
        return 1
    fi
    plist_file="${LAUNCHD_DB_DIR}/disabled.${uid}.plist"
    bool_val="true"
    if [ "$action" != "disable" ]; then
        bool_val="false"
    fi
    cur_val="$("$PLISTBUDDY" -c "Print :${label}" "$plist_file" 2>/dev/null || true)"
    case "$cur_val" in
        "$bool_val")
            return 0
            ;;
        true|false)
            "$PLISTBUDDY" -c "Set :${label} ${bool_val}" "$plist_file" >/dev/null 2>&1 || return 1
            ;;
        *)
            "$PLISTBUDDY" -c "Add :${label} bool ${bool_val}" "$plist_file" >/dev/null 2>&1 || return 1
            ;;
    esac
    chmod 0644 "$plist_file" 2>/dev/null || true
    return 0
}

apply_action() {
    action="$1"
    entry="$2"
    entry_failed=0
    case "$entry" in
        gui/*)
            label="${entry#gui/}"
            for uid in $GUI_UIDS; do
                domain="gui/${uid}"
                target="${domain}/${label}"
                plist_ok=0
                if update_gui_disabled_plist "$uid" "$label" "$action"; then
                    plist_ok=1
                fi
                if "$LAUNCHCTL" print "$domain" >/dev/null 2>&1; then
                    if "$LAUNCHCTL" "$action" "$target"; then
                        if [ "$action" = "disable" ]; then
                            disabled=$((disabled + 1))
                            bootout_if_not_running "$target"
                        else
                            enabled=$((enabled + 1))
                        fi
                    else
                        rc=$?
                        printf 'muyu-project-links: launchctl %s %s failed (rc=%d)\n' "$action" "$target" "$rc" >&2
                        failed=$((failed + 1))
                        entry_failed=1
                    fi
                elif [ "$plist_ok" -eq 1 ]; then
                    if [ "$action" = "disable" ]; then
                        disabled=$((disabled + 1))
                    else
                        enabled=$((enabled + 1))
                    fi
                else
                    if "$LAUNCHCTL" "$action" "$target"; then
                        if [ "$action" = "disable" ]; then
                            disabled=$((disabled + 1))
                        else
                            enabled=$((enabled + 1))
                        fi
                    else
                        rc=$?
                        printf 'muyu-project-links: launchctl %s %s failed (rc=%d)\n' "$action" "$target" "$rc" >&2
                        failed=$((failed + 1))
                        entry_failed=1
                    fi
                fi
            done
            ;;
        *)
            target="system/${entry}"
            if "$LAUNCHCTL" "$action" "$target"; then
                if [ "$action" = "disable" ]; then
                    disabled=$((disabled + 1))
                    bootout_if_not_running "$target"
                else
                    enabled=$((enabled + 1))
                fi
            else
                rc=$?
                printf 'muyu-project-links: launchctl %s %s failed (rc=%d)\n' "$action" "$target" "$rc" >&2
                failed=$((failed + 1))
                entry_failed=1
            fi
            ;;
    esac
    return "$entry_failed"
}

while IFS= read -r entry || [ -n "$entry" ]; do
    [ -n "$entry" ] || continue
    if apply_action disable "$entry"; then
        printf '%s\n' "$entry" >> "$applied"
    fi
done < "$to_disable"

while IFS= read -r entry || [ -n "$entry" ]; do
    [ -n "$entry" ] || continue
    if ! apply_action enable "$entry"; then
        printf '%s\n' "$entry" >> "$applied"
    fi
done < "$to_enable"

short_hash="$(printf '%.12s' "$current_hash")"
printf 'muyu-project-links: disabled=%d enabled=%d failed=%d hash=%s\n' "$disabled" "$enabled" "$failed" "$short_hash" >&2

# Always persist actually-applied entries to STATE so incremental system/*
# disable/enable tracking stays accurate even when a gui/<uid> job fails at
# early boot before the user domain exists. Only advance STATE_HASH when
# every entry succeeded so deferred entries are retried on the next boot.
mkdir -p "$STATE_DIR"
state_tmp="${STATE}.tmp.$$"
LC_ALL=C sort -u "$applied" > "$state_tmp"
chmod 0644 "$state_tmp"
mv -f "$state_tmp" "$STATE"

if [ "$failed" -ne 0 ]; then
    exit 1
fi

hash_tmp="${STATE_HASH}.tmp.$$"
printf '%s\n' "$current_hash" > "$hash_tmp"
chmod 0644 "$hash_tmp"
mv -f "$hash_tmp" "$STATE_HASH"
