#!/bin/sh
# Install the EntryNav2 CarPlayDeck bridge and native settings menu together.
set -eu
BR=/opt/hud-port
APP=/opt/hmi/data/ro/Plugins/CarPlayHudApp
SYS=/etc/systemd/system
SERVICE=$SYS/hud-bridge.service
ENABLE=$SYS/multi-user.target.wants/hud-bridge.service
SHIM=$SYS/CARPLAY.service.d/hud-shim.conf
OEM=$SYS/apnl6.service.d/hud-oem-obs.conf
say() { echo "CarPlayDeck: $*"; }
die() { say "$*"; exit 1; }
owned() { test -f "$BR/.idrivedeck"; }
ro() { sync; mount -o remount,ro /; }
check() {
    test -x /usr/local/bin/CARPLAY && test -d /opt/hmi/lib && test -d "$SYS" ||
        die "This EntryNav2 firmware does not have the supported CarPlay service layout."
    test -x /lib/ld-linux-armhf.so.3 || die "ARM hard-float loader missing."
    if ! owned; then
        for p in "$BR" "$APP" "$SERVICE" "$ENABLE" "$SHIM" "$OEM"; do
            test ! -e "$p" && test ! -L "$p" || die "Existing HUD integration at $p."
        done
    fi
    chmod 755 hud_bridge hud_probe app/libCarPlayHudApp.so
    for f in hud_bridge app/libCarPlayHudApp.so carplay-shim.so apnl6-hud-shim.so; do
        output=$(LD_TRACE_LOADED_OBJECTS=1 LD_WARN=yes LD_BIND_NOW=yes LD_LIBRARY_PATH=/usr/local/lib:/opt/hmi/lib:/usr/lib:/lib /lib/ld-linux-armhf.so.3 "$PWD/$f" 2>&1) ||
            die "Loader check failed for $f: $output"
        if printf '%s\n' "$output" | grep -E 'not found|undefined symbol' >/dev/null; then
            die "Missing dependencies for $f: $output"
        fi
    done
    say "EntryNav2 CarPlay service and native menu dependencies verified."
}
case "${1:-}" in
 check) check; exit 0 ;;
 uninstall)
    if ! owned; then say "Not installed."; exit 0; fi
    mount -o remount,rw / || die "Cannot remount root."
    trap 'ro' EXIT
    systemctl stop hud-bridge.service >/dev/null 2>&1 || :
    rm -f "$ENABLE" "$SERVICE" "$SHIM" "$OEM"
    rm -rf "$APP" "$BR"
    ro; trap - EXIT
    say "Removed. Restart iDrive to restore factory CarPlay."
    ;;
 install)
    check
    backup=/var/local/data/CarPlayDeck/backup-$(date +%Y%m%d%H%M%S)-$$
    mkdir -p "$backup"
    mount -o remount,rw / || die "Cannot remount root."
    trap 'ro' EXIT
    if owned; then
        cp -R "$BR" "$backup/bridge"
        cp -R "$APP" "$backup/app"
        for p in "$SERVICE" "$SHIM" "$OEM"; do
            if test -f "$p"; then cp "$p" "$backup/$(basename "$p")"; fi
        done
    fi
    mkdir -p "$BR" "$APP" "$SYS/CARPLAY.service.d" "$SYS/multi-user.target.wants"
    for f in hud_bridge hud_probe carplay-shim.so apnl6-hud-shim.so; do
        cp "$f" "$BR/$f.new"; chmod 755 "$BR/$f.new"; mv -f "$BR/$f.new" "$BR/$f"; cmp "$f" "$BR/$f"
    done
    for f in app/*; do
        name=$(basename "$f")
        cp "$f" "$APP/$name.new"; mv -f "$APP/$name.new" "$APP/$name"; cmp "$f" "$APP/$name"
    done
    chmod 755 "$APP/libCarPlayHudApp.so"
    cp systemd/hud-bridge-persist.service "$SERVICE"
    ln -sf "$SERVICE" "$ENABLE"
    cp systemd/CARPLAY.service.d/hud-shim-persist.conf "$SHIM"
    if test -x /opt/navi/asia_navi/apnl6; then
        mkdir -p "$SYS/apnl6.service.d"
        cp systemd/apnl6.service.d/hud-oem-obs-persist.conf "$OEM"
    fi
    touch "$BR/.idrivedeck"
    ro; trap - EXIT
    say "Installed. Restart iDrive and open CarPlayDeck in the smartphone apps menu."
    ;;
 *) die "Unknown operation." ;;
esac
