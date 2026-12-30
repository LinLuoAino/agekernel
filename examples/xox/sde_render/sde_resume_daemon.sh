#!/system/bin/sh
# Triple-locked display wake watcher for SM8750 sde_render (Option A).
# Calls `age_bridge call sde_render 13` (SDE_METHOD_RESUME) ONLY after MDSS
# runtime_status == active, DSI-1 DPMS == On, and panel backlight > 0.

BRIDGE="${SDE_AGE_BRIDGE:-/data/local/tmp/age_bridge}"
PID_FILE="${SDE_RESUME_PID_FILE:-/data/local/tmp/sde_resume_daemon.pid}"
LOG_FILE="${SDE_RESUME_LOG_FILE:-/data/local/tmp/sde_resume_daemon.log}"

MDSS_STATUS="/sys/devices/platform/soc/ae00000.qcom,mdss_mdp/power/runtime_status"
DRM_DPMS="/sys/class/drm/card0-DSI-1/dpms"
BL_BRIGHT="/sys/class/backlight/panel0-backlight/brightness"

log_msg() {
    printf '%s %s\n' "$(date '+%H:%M:%S' 2>/dev/null || echo '00:00:00')" "$1" >> "$LOG_FILE"
}

is_display_ready() {
    if [ ! -r "$MDSS_STATUS" ]; then
        return 1
    fi
    read -r mdss_st < "$MDSS_STATUS" 2>/dev/null || return 1
    [ "$mdss_st" = "active" ] || return 1

    if [ -r "$DRM_DPMS" ]; then
        read -r dpms_st < "$DRM_DPMS" 2>/dev/null || return 1
        [ "$dpms_st" = "On" ] || return 1
    fi

    if [ -r "$BL_BRIGHT" ]; then
        read -r bl_val < "$BL_BRIGHT" 2>/dev/null || return 1
        case "$bl_val" in
            ''|*[!0-9]*) return 1 ;;
        esac
        [ "$bl_val" -gt 0 ] || return 1
    fi
    return 0
}

trigger_resume() {
    tries=0
    sleep 0.2
    while [ "$tries" -lt 12 ]; do
        if ! is_display_ready; then
            log_msg "display turned off during resume settle; aborting"
            return 1
        fi
        out="$("$BRIDGE" call sde_render 13 2>&1)"
        case "$out" in
            *"status=0"*)
                log_msg "resume OK (try=$tries): $(echo "$out" | head -n 1)"
                return 0
                ;;
            *"status=-3"*)
                log_msg "nothing parked (AGE_ENOENT); skip"
                return 0
                ;;
            *"status=-11"*)
                # AGE_ESTATE: timing engine or first Linux commit still settling
                tries=$((tries + 1))
                sleep 0.2
                ;;
            *)
                log_msg "resume error (try=$tries): $(echo "$out" | head -n 1)"
                return 1
                ;;
        esac
    done
    log_msg "resume timed out waiting for display timing"
    return 1
}

if [ "$1" = "stop" ]; then
    if [ -f "$PID_FILE" ]; then
        old_pid="$(cat "$PID_FILE" 2>/dev/null)"
        [ -n "$old_pid" ] && kill "$old_pid" 2>/dev/null
        rm -f "$PID_FILE"
    fi
    exit 0
fi

# Replace any previously running instance cleanly
if [ -f "$PID_FILE" ]; then
    old_pid="$(cat "$PID_FILE" 2>/dev/null)"
    if [ -n "$old_pid" ] && [ "$old_pid" != "$$" ]; then
        kill "$old_pid" 2>/dev/null
    fi
fi
echo "$$" > "$PID_FILE"
trap 'rm -f "$PID_FILE"; exit 0' INT TERM

log_msg "started pid=$$ bridge=$BRIDGE"

if is_display_ready; then
    was_ready=1
else
    was_ready=0
fi

while true; do
    if is_display_ready; then
        if [ "$was_ready" -eq 0 ]; then
            was_ready=1
            log_msg "wake edge detected"
            trigger_resume
        fi
    else
        if [ "$was_ready" -eq 1 ]; then
            was_ready=0
            log_msg "sleep edge detected"
        fi
    fi
    sleep 0.5
done
