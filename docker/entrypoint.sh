#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail

DATA="${IDROID_DATA:-/data}"
DEVICE="${IDROID_DEVICE:-iPhone14,7}"
FW_DIR="$DATA/firmware"
ROOT_DIR="$DATA/root"
PANEL_PORT="${IDROID_PANEL_PORT:-27042}"
WEB_PORT="${IDROID_WEB_PORT:-8080}"
REFRESH="${IDROID_REFRESH:-60}"

export IDROID_SETUP_STATUS="${IDROID_SETUP_STATUS:-$DATA/setup.json}"
mkdir -p "$FW_DIR"

setup_stage() {
  python3 /opt/idroid/docker/setup_status.py "$1" "$DEVICE" "$FIRST_RUN"
}

# What the model table says of the device (tools/fwprep/devices.json, by devices.py): its
# family, whether it takes packages, and its firmware's ExclaveOS image where it has one.
if ! MODEL="$(python3 -I /opt/idroid/docker/devices.py shell "$DEVICE")"; then
  echo "Unknown device $DEVICE" >&2
  exit 1
fi
eval "$MODEL"

# The stock kernel lacks the older loader ABI and the bridged listener policy.
IKERNEL=/usr/local/bin/ikernel
if { [ "${MODEL_LOCAL_KERNEL:-false}" = true ] || [ "${IDROID_BRIDGED:-0}" = 1 ]; } && [ -x /opt/idroid/legacy/ikernel ]; then
  IKERNEL=/opt/idroid/legacy/ikernel
fi

WATCH=false
VISION=false
TV=false
if [ "$MODEL_FAMILY" = watch ]; then
  WATCH=true
  # Adapted from upstream tiann/iDroid 8122616. Avoid Nightstand until plugged in.
  export IDROID_BATTERY_CHARGING="${IDROID_BATTERY_CHARGING:-false}"
elif [ "$MODEL_FAMILY" = vision ]; then
  VISION=true
elif [ "$MODEL_FAMILY" = tv ] || [ "$MODEL_FAMILY" = home ]; then
  # A HomeView runs tvOS, with BreadBoard in PineBoard's place.
  TV=true
fi
NO_IOS_HELPERS=false
if "$WATCH" || "$VISION" || "$TV"; then NO_IOS_HELPERS=true; fi

# Only the original iPhone uses ikernel's default identity. The iPad serial comes from padFills.
if [ -f "$ROOT_DIR/.system-volume" ]; then
  identity="$ROOT_DIR/System/Library/Caches/idroid/identity"
  installed=iPhone14,7
  # (The iPhone 14's identity names no machine: it is there for the device's own serial number.)
  if grep -q '^machine=' "$identity" 2>/dev/null; then installed="$(sed -n 's/^machine=//p' "$identity")"; fi
  if [ "$installed" != "$DEVICE" ]; then
    echo "Disk contains $installed, expected $DEVICE" >&2
    exit 1
  fi
fi

FIRST_RUN=false

if [ ! -f "$ROOT_DIR/.system-volume" ] || [ ! -f "$ROOT_DIR/private/var/.data-volume" ]; then
  FIRST_RUN=true
  setup_stage download
else
  setup_stage boot
fi

# What idroid-installd says of this boot (the Home Screen is up, the app in front, a paste's
# result) starts unsaid: the last boot's would be taken for this one's. Before the panel below, which
# answers from these files.
rm -f "$ROOT_DIR/private/var/idroid/home-ready" "$ROOT_DIR/private/var/idroid/front-app" \
  "$ROOT_DIR/private/var/idroid/paste-text" "$ROOT_DIR/private/var/idroid/paste-result" \
  "$ROOT_DIR/private/var/idroid/open-result"

if [ "$WEB_PORT" != "0" ]; then
  python3 /opt/idroid/docker/web-panel.py \
    --battery-socket "$DATA/battery.sock" --battery-state "$DATA/battery.json" \
    --panel-host 127.0.0.1 \
    --panel-port "$PANEL_PORT" \
    --listen-host "${IDROID_PANEL_BIND:-0.0.0.0}" \
    --listen-port "$WEB_PORT" &
fi

if [ "$FIRST_RUN" = true ]; then
  echo "[idroid] rootfs not initialized in $ROOT_DIR (device=$DEVICE)"
  LOCAL_IPSW="$(find "$FW_DIR" -maxdepth 1 -name '*.ipsw' | head -n 1 || true)"
  KEEP_FLAG=()
  if [ "${IDROID_KEEP_FIRMWARE:-0}" = "1" ]; then
    KEEP_FLAG=(-keep)
  fi
  if [ -n "${IDROID_FIRMWARE_DISK:-}" ]; then
    echo "[idroid] installing from the firmware file chosen for this device"
    setup_stage prepare
    fwprep install -local-ipsw -local-size "$IDROID_FIRMWARE_SIZE" -firmware "$FW_DIR" -root "$ROOT_DIR" -ikernel "$IKERNEL" -device "$DEVICE" < "$IDROID_FIRMWARE_DISK"
  elif [ -n "$LOCAL_IPSW" ]; then
    echo "[idroid] installing from local IPSW: $LOCAL_IPSW"
    setup_stage prepare
    fwprep install -local-ipsw -firmware "$FW_DIR" -root "$ROOT_DIR" -ikernel "$IKERNEL" -device "$DEVICE" "${KEEP_FLAG[@]}" < "$LOCAL_IPSW"
  else
    python3 /opt/idroid/docker/fetch-firmware.py --device "$DEVICE" --out "$FW_DIR"
    echo "[idroid] preparing $DEVICE rootfs with fwprep install..."
    setup_stage prepare
    fwprep install -firmware "$FW_DIR" -root "$ROOT_DIR" -ikernel "$IKERNEL" -device "$DEVICE" "${KEEP_FLAG[@]}"
  fi
elif [ -n "$MODEL_EXCLAVE" ] && [ ! -d "$ROOT_DIR/private/preboot/Cryptexes/ExclaveOS/System/ExclaveKit" ]; then
  # Earlier Duo installs omitted the ExclaveOS volume containing SILManager's manifests.
  # Only its generation's firmwares have an Ap,ExclaveOS member in the model table.
  LOCAL_IPSW="$(find "$FW_DIR" -maxdepth 1 -name '*.ipsw' | head -n 1 || true)"
  repair=(fwprep install -exclave-only -firmware "$FW_DIR" -root "$ROOT_DIR" -device "$DEVICE")
  if [ -n "$LOCAL_IPSW" ]; then
    "${repair[@]}" -local-ipsw < "$LOCAL_IPSW"
  else
    if [ ! -f "$FW_DIR/$MODEL_EXCLAVE" ]; then
      python3 /opt/idroid/docker/fetch-firmware.py --device "$DEVICE" --out "$FW_DIR" --member "$MODEL_EXCLAVE"
    fi
    if [ "${IDROID_KEEP_FIRMWARE:-0}" = "1" ]; then repair+=(-keep); fi
    "${repair[@]}"
  fi
fi

# Installs before 0.10.40 had no App cryptex, and Safari's page in Settings was blank: added when there is
# a network to get its 9 MB from, and otherwise at a later start.
if [ "$FIRST_RUN" = false ] && [ -n "$MODEL_APP_CRYPTEX" ] &&
  [ ! -d "$ROOT_DIR/private/preboot/Cryptexes/App/System/Library/PreferenceBundles/MobileSafariSettings.bundle" ]; then
  { [ -f "$FW_DIR/$MODEL_APP_CRYPTEX" ] ||
      timeout 60 python3 /opt/idroid/docker/fetch-firmware.py --device "$DEVICE" --out "$FW_DIR" --member "$MODEL_APP_CRYPTEX"; } &&
    fwprep install -app-cryptex-only -firmware "$FW_DIR" -root "$ROOT_DIR" -device "$DEVICE" ||
    echo "App cryptex not added; Safari's settings stay blank until a later start" >&2
fi

# Refresh existing iOS cryptexes too. Already applied code patches are skipped.
CACHE_DIR="$ROOT_DIR/private/preboot/Cryptexes/OS/System/Library/Caches/com.apple.dyld"
if ! "$NO_IOS_HELPERS" && { [ -f "$CACHE_DIR/dyld_shared_cache_arm64e" ] || [ -f "$CACHE_DIR/dyld_shared_cache_arm64e_x1" ]; }; then
  fwprep cache -patch-only "$CACHE_DIR"
fi

# The IOKit registry of this fwprep: made again when an older one made it (new services,
# such as the motion coprocessor's compass), before the camera's services join it.
# (IDROID_UNIT, vm/init: the Mac app's name for the device, which its serial numbers come from.)
if ! fwprep registry ${IDROID_UNIT:+-unit "$IDROID_UNIT"} ${IDROID_ECID:+-ecid "$IDROID_ECID"} -root "$ROOT_DIR"; then
  # A device with the wrong identity can displace another device on a service.
  if [ -n "${IDROID_ECID:-}" ]; then
    echo "Could not apply the device UDID." >&2
    exit 1
  fi
  echo "fwprep registry failed; booting with the registry as it is" >&2
fi

# WebKit draws pages on the GPU, as the firmware does (an older root may have bitmaps set).
fwprep drawing -root "$ROOT_DIR" -accelerated=true

# These helpers and the HAL driver target iPhoneOS; on the other systems the DNS stand-in and the
# installer (and on tvOS the driver) are their own builds (/opt/idroid/guest/xros, tvos, watchos).
HELPERS=/opt/idroid/guest
if "$VISION"; then HELPERS=/opt/idroid/guest/xros; fi
if "$TV"; then HELPERS=/opt/idroid/guest/tvos; fi
if "$WATCH"; then HELPERS=/opt/idroid/guest/watchos; fi
if [ -f "$HELPERS/idroid-dns" ]; then
  mkdir -p "$ROOT_DIR/usr/libexec"
  cp -f "$HELPERS/idroid-dns" "$ROOT_DIR/usr/libexec/idroid-dns"
  chmod 755 "$ROOT_DIR/usr/libexec/idroid-dns"
fi

if [ -f "$HELPERS/idroid-installd" ]; then
  mkdir -p "$ROOT_DIR/usr/libexec"
  cp -f "$HELPERS/idroid-installd" "$ROOT_DIR/usr/libexec/idroid-installd"
  chmod 755 "$ROOT_DIR/usr/libexec/idroid-installd"
fi

# The packages' two helpers (the client their tools reach idroid-installd with, and libroot,
# which fwprep jb copies into /var/jb/usr/lib), before fwprep jb runs: in iOS only on a boot with
# packages on, so that with them off nothing of theirs is in iOS but what Off keeps on the disk.
case ",${IDROID_PACKAGES:-}," in
*,sileo,*|*,roothide,*) PACKAGES_ON=true ;;
*) PACKAGES_ON=false ;;
esac
for helper in idroid-pkgclient libroot.dylib; do
  if "$MODEL_PACKAGES" && "$PACKAGES_ON" && [ -f "/opt/idroid/guest/$helper" ]; then
    mkdir -p "$ROOT_DIR/usr/libexec"
    cp -f "/opt/idroid/guest/$helper" "$ROOT_DIR/usr/libexec/$helper"
    chmod 755 "$ROOT_DIR/usr/libexec/$helper"
  else
    rm -f "$ROOT_DIR/usr/libexec/$helper"
  fi
done

if { ! "$NO_IOS_HELPERS" || "$TV"; } && [ -f "$HELPERS/iDroidAudio.driver/iDroidAudio" ] && [ -f "$HELPERS/iDroidAudio.driver/Info.plist" ]; then
  HAL_DIR="$ROOT_DIR/Library/Audio/Plug-Ins/HAL/iDroidAudio.driver"
  mkdir -p "$HAL_DIR"
  cp -f "$HELPERS/iDroidAudio.driver/iDroidAudio" "$HAL_DIR/iDroidAudio"
  cp -f "$HELPERS/iDroidAudio.driver/Info.plist" "$HAL_DIR/Info.plist"
  chmod 755 "$HAL_DIR/iDroidAudio"
  chmod 644 "$HAL_DIR/Info.plist"
fi

PROVIDER=/opt/idroid/guest/ISP.mediacapture
if ! "$NO_IOS_HELPERS" && [ -f "$PROVIDER" ]; then
  cat > "$DATA/camera-capabilities.json" <<'JSON'
{
  "Back Camera": {"Width": 1280, "Height": 720, "PixelSize": 1.4, "FocalLength": 5.1, "LensFNumber": 1.6,
                  "HasAutoFocus": false},
  "Front Camera": {"Width": 1280, "Height": 720, "PixelSize": 1.0, "FocalLength": 2.7, "LensFNumber": 1.9,
                   "HasAutoFocus": false}
}
JSON
  if fwprep camera "$ROOT_DIR" "$PROVIDER" "$DATA/camera-capabilities.json"; then
    python3 -I /opt/idroid/docker/camera-relay.py "$DATA/camera.sock" 27046 &
  else
    echo "fwprep camera failed; booting without the camera" >&2
  fi
fi

# The Mac's GPU (vm/init, docs/mac-gpu.md): gpu-host runs on the Mac and the region lives in this
# VM's RAM. Every program gets the device; there is no boot without it.
GPU_DIR=/opt/idroid/guest/gpu
# Older iOS Metal lacks tensor error domains imported by the iOS 27 driver.
if [ "${MODEL_LEGACY_GPU:-false}" = true ]; then GPU_DIR="$GPU_DIR/legacy"; fi
# Adapted from upstream tiann/iDroid 4d6d72d.
if "$WATCH"; then GPU_DIR="$GPU_DIR/watch"; fi
if "$VISION"; then GPU_DIR="$GPU_DIR/vision"; fi
if "$TV"; then GPU_DIR="$GPU_DIR/tv"; fi
BUNDLE="$ROOT_DIR/System/Library/Extensions/reims-graphics.bundle"
if [ -z "${IDROID_GPU_HOST:-}" ] || [ ! -d "$GPU_DIR/reims-graphics.bundle" ]; then
  echo "No GPU host (IDROID_GPU_HOST) or Metal bundle ($GPU_DIR); Carryseed needs the Mac's GPU" >&2
  exit 1
fi
rm -rf "$BUNDLE"
cp -R "$GPU_DIR/reims-graphics.bundle" "$BUNDLE"
# Core Animation blurs with render passes: with its compute kernels fast flings of the Home Screen
# dropped frames.
# And it composites every layer itself: the display here shows one surface, and Core Animation
# would give a Metal layer (the location prompt's map) a plane of its own under a hole in the
# rest. It does so only where it does not know of the virtual machine, as on an iPhone Duo.
GPU_ARGS=(--gpu "$IDROID_GPU_HOST" --guest-env CA_DISABLE_COMPUTE_BLUR=1 --guest-env CA_DISABLE_DETACHED=1)
# A watch's backboardd composites on the CPU and its apps draw on the GPU, as upstream
# tiann/iDroid boots a watch (Gpu.java, Probe.APPS). With backboardd on the GPU, Carousel's
# display-state change to off never completes and its backlight watchdog ends it
# ("BLS CA_DS watchdog ... transitionToCADisplayState:off"): the face never shows.
if "$WATCH"; then GPU_ARGS+=(--gpu-not backboardd); fi

# An Apple TV's PreBoard counts the boots that did not reach the Home Screen and, past a few,
# starts in Recovery Mode, whose Restore and Reset All Settings need a recovery system this
# one does not have. A device here is often stopped before tvOS clears the count (the app's
# Stop, a Mac going to sleep): each boot starts it again.
if "$TV"; then rm -f "$ROOT_DIR/private/var/mobile/Library/Caches/com.apple.PreBoard/BootCount"; fi

# Refresh launchd overrides and re-prune outdated roots even without guest helpers.
AUTH_JOB_ARGS=()
case ",${IDROID_PACKAGES:-}," in
  *,sileo,*|*,roothide,*) AUTH_JOB_ARGS=(-auth) ;;
esac
fwprep job -root "$ROOT_DIR" "${AUTH_JOB_ARGS[@]}" >/dev/null || echo "fwprep job failed; booting with the jobs as they are" >&2

# The guest's time zone: the one the Mac app last reported (POST /api/timezone, saved in
# /data/timezone), else IDROID_TIMEZONE. A fresh Data volume has UTC.
ZONE="$(cat "$DATA/timezone" 2>/dev/null || true)"
ZONE="${ZONE:-${IDROID_TIMEZONE:-}}"
# And Location Services on, unless switched off in Settings: the Mac app gives the phone the Mac's
# position (POST /api/location, docker/web-panel.py). Both in one Python, beside the steps below;
# iOS starts once it is done.
python3 -c 'import importlib.util, pathlib, sys
s = importlib.util.spec_from_file_location("web_panel", "/opt/idroid/docker/web-panel.py")
m = importlib.util.module_from_spec(s); s.loader.exec_module(m)
zone, root = sys.argv[1:]
if zone:
    try:
        m.set_time_zone(zone)
    except Exception as e:
        print(f"time zone {zone} not applied: {e}", file=sys.stderr)
try:
    m.enable_location_services(pathlib.Path(root))
except Exception as e:
    print(f"Location Services not turned on: {e}", file=sys.stderr)' "$ZONE" "$ROOT_DIR" &
GUEST_SETTINGS=$!

# The lock screen, as the phone has it: iOS starts at it, the side button (the Mac app's Lock)
# locks and turns the screen off, and Auto-Lock does after a while. iDroid leaves none
# (fwprep data: SpringBoard's SBDontLockEver as a managed preference); IDROID_LOCKSCREEN=0
# keeps it that way. Removed at every boot, for a Data volume made before.
if ! "$NO_IOS_HELPERS" && [ "${IDROID_LOCKSCREEN:-1}" != 0 ]; then
  rm -f "$ROOT_DIR/private/var/Managed Preferences/mobile/com.apple.springboard.plist"
fi

# iOS's volume, for the Mac app: ikernel's volume link (beside the root) on TCP 27045.
python3 -I /opt/idroid/docker/volume-relay.py "$DATA/volume.sock" 27045 &

# The packages, as the Mac app's Settings has them (IDROID_PACKAGES, vm/init): "sileo" (with
# ",tweaks": injected into SpringBoard and apps) is rootless's, Sileo and the Procursus bootstrap
# in /var/jb (fwprep jb); "roothide" is roothide's, in a jbroot (fwprep jb -roothide), with
# tweaks in the apps picked in Settings (ikernel reads /private/var/idroid/tweak-apps.txt). The
# first boot with one on downloads its archives (pinned SHA-256s), later ones only refresh what
# Carryseed manages there; the two never share a root, and fwprep refuses one while the other
# is installed. Off, what is installed stays as it is and nothing reaches it. "remove"
# (Settings > Packages > Remove, with both off) deletes either and the downloads (fwprep jb
# -remove); idroid-installd then takes the packages' apps off the Home Screen. What happened,
# and which kind is installed, goes to $DATA/packages.json for the Mac app (GET /api/packages).
# Safe mode (ikernel, after SpringBoard crashed twice with tweaks) ends with this boot, so its
# notice of the boot before goes too.
# Only on the models the table gives packages (its capabilities).
PACKAGE_ARGS=()
if "$MODEL_PACKAGES"; then
  rm -f "$ROOT_DIR/private/var/idroid/safe-mode.txt"
  packages_status() {  # sileo tweaks roothide error
    local installed
    installed="$(fwprep jb -status -root "$ROOT_DIR" 2>/dev/null | cut -d' ' -f1)"
    python3 -c 'import json, sys; json.dump(dict(sileo=sys.argv[1] == "1", tweaks=sys.argv[2] == "1", roothide=sys.argv[3] == "1", error=sys.argv[4] or None, installed=bool(sys.argv[5]), scheme=sys.argv[5] or None), open(sys.argv[6] + ".new", "w"))' \
      "$1" "$2" "$3" "$4" "$installed" "$DATA/packages.json" &&
      mv "$DATA/packages.json.new" "$DATA/packages.json"
  }
  case ",${IDROID_PACKAGES:-}," in
  *,roothide,*)
    setup_stage packages
    if JB_ERROR="$(fwprep jb -roothide -root "$ROOT_DIR" -cache "$DATA/cache/packages" 2>&1 >/dev/null)"; then
      JBROOT="$(fwprep jb -status -root "$ROOT_DIR" | sed -n 's/^roothide //p')"
      PACKAGE_ARGS=(--roothide "$JBROOT")
      packages_status 0 0 1 ""
    else
      echo "fwprep jb -roothide failed; booting without packages: $JB_ERROR" >&2
      packages_status 0 0 0 "$JB_ERROR"
    fi
    ;;
  *,sileo,*)
    setup_stage packages
    if JB_ERROR="$(fwprep jb -root "$ROOT_DIR" -cache "$DATA/cache/packages" 2>&1 >/dev/null)"; then
      PACKAGE_ARGS=(--sileo)
      case ",$IDROID_PACKAGES," in *,tweaks,*) PACKAGE_ARGS+=(--tweaks) ;; esac
      packages_status 1 "$([ "${#PACKAGE_ARGS[@]}" = 2 ] && echo 1 || echo 0)" 0 ""
    else
      echo "fwprep jb failed; booting without packages: $JB_ERROR" >&2
      packages_status 0 0 0 "$JB_ERROR"
    fi
    ;;
  *,remove,*)
    setup_stage packages
    if JB_ERROR="$(fwprep jb -remove -root "$ROOT_DIR" -cache "$DATA/cache/packages" 2>&1 >/dev/null)"; then
      packages_status 0 0 0 ""
    else
      echo "fwprep jb -remove failed: $JB_ERROR" >&2
      packages_status 0 0 0 "$JB_ERROR"
    fi
    ;;
  *)
    packages_status 0 0 0 ""
    ;;
  esac
fi

KERNEL_ARGS=(--root "$ROOT_DIR" --panel-port "$PANEL_PORT" --refresh "$REFRESH")
# en0 as iOS sees it: a Wi-Fi interface on a network, which is the Mac's.
[ "${IDROID_WIFI:-1}" = 0 ] || KERNEL_ARGS+=(--wifi)
BOOT_ARGS=("${GPU_ARGS[@]}")
if [ "$WEB_PORT" != "0" ]; then
  KERNEL_ARGS+=(--battery-socket "$DATA/battery.sock")
fi

wait "$GUEST_SETTINGS" || echo "time zone and Location Services not applied" >&2
setup_stage boot

# The Mac's file behind the disk keeps the blocks of files deleted here (the firmware an install
# unpacked, old logs and apps) until they are given back. About a second, beside the boot.
fstrim "$DATA" 2>/dev/null &

if [ "$#" -gt 0 ]; then
  exec "$IKERNEL" "${KERNEL_ARGS[@]}" "$@"
fi

# shellcheck disable=SC2086
# "develop" (the Mac app's Settings > Device > Develop on this device): the panel takes the
# development requests (web-panel.py), and ikernel keeps what SpringBoard and apps print.
# The logs are of one start: the ones of the start before go.
rm -rf "$ROOT_DIR/private/var/idroid/logs" "$ROOT_DIR/private/var/idroid/safe-mode-reset"
# (On a first start nothing has made the folder yet when the Home Screen starts.)
mkdir -p "$ROOT_DIR/private/var/idroid"
case ",${IDROID_PACKAGES:-}," in *,develop,*) PACKAGE_ARGS+=(--develop) ;; esac
exec "$IKERNEL" "${KERNEL_ARGS[@]}" "${BOOT_ARGS[@]}" "${PACKAGE_ARGS[@]}" ${IDROID_ARGS:-} /sbin/launchd
