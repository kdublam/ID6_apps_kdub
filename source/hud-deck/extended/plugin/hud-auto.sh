#!/bin/sh
D=/var/opt/hmi/data/ID5/Plugins/HUDDeck
export LD_LIBRARY_PATH=/opt/hmi/lib:/opt/hmi/otf:/boot/lib:/lib:/usr/lib:/opt/sys/lib
export DSI_IP_ADDRESS=160.48.199.254 DSI_APS_PARTITION_NAME=interaction SL_DIR="$D"

# Both factory bitmap renderers read the style configuration while running.
# Detect the cluster when the HUD is enabled, then keep its renderer for each style.
probe_log=/dev/shmem/huddeck-probe.$$
child=
stop_child() {
    if [ -n "$child" ]; then
        kill -TERM "$child" 2>/dev/null
        wait "$child"
    fi
    rm -f "$probe_log"
    exit 0
}
trap stop_child TERM INT HUP
SL_MODE=profile-probe LD_PRELOAD="$D/hud-f15.so" /bin/cat </dev/null >"$probe_log" 2>&1 &
child=$!
wait "$child"
child=
profile=$(cat "$probe_log")
rm -f "$probe_log"
case "$profile" in
    *"HUD Plus profile: F15"*)
        export SL_MODE=service LD_PRELOAD="$D/hud-f15.so"
        exec /bin/cat
        ;;
    *"HUD Plus profile: F30"*)
        ;;
    *)
        # An unknown bitmap profile may expose the older sequential HUD surfaces.
        "$D/hud-sportbar-qnx" --probe-sizes 31-32 --most-inst 2 >"$probe_log" 2>&1 &
        child=$!
        wait "$child"
        child=
        probe=$(cat "$probe_log")
        rm -f "$probe_log"
        if echo "$probe" | grep -Eq 'rx C04 op [CD] len [67]: 00 1f (01 )?00 78 00 48' &&
           echo "$probe" | grep -Eq 'rx C04 op [CD] len [67]: 00 20 (01 )?00 78 00 48'; then
            exec "$@"
        fi
        ;;
esac

export SL_MODE=service LD_PRELOAD="$D/hud-f30.so"
exec /bin/cat
