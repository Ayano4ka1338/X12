#!/bin/sh
# Run from the repository root. Uses an isolated headless display and i3 session.
set -eu

if [ "${1:-}" = --capture ]; then
    cd "$XDG_RUNTIME_DIR"
    test -f .x12-i3bar-test || exit 1
    trap 'i3-msg exit >/dev/null' EXIT
    # Keep the workspace buttons and tray out of the sampled region.
    width=$(xwininfo -root | awk '/Width:/ {print $2}')
    sleep 1
    for step in 1 2; do
        for attempt in $(seq 1 40); do
            sleep 0.1
            grim -g "$((width - 160)),0 160x20" bar.png
            ink=$(convert bar.png -colorspace gray -threshold 15% -format '%[fx:round(mean*w*h)]' info:)
            if [ "$step" = 1 ] && [ "$ink" -gt 20 ]; then
                first=$ink
                break
            fi
            if [ "$step" = 2 ] && [ "$ink" -gt "$((first + 100))" ]; then
                touch passed
                exit 0
            fi
        done
        test -n "${first:-}" || exit 1
        i3-msg workspace 2 >/dev/null
        touch update
    done
    exit 1
fi

XDG_RUNTIME_DIR=$(mktemp -d)
export XDG_RUNTIME_DIR
touch "$XDG_RUNTIME_DIR/.x12-i3bar-test"
trap 'rm -rf -- "$XDG_RUNTIME_DIR"' EXIT
cat >"$XDG_RUNTIME_DIR/status" <<'STATUS'
echo '{"version":1}'
echo '['
echo '[{"full_text":"XXX"}],'
while [ ! -f "$XDG_RUNTIME_DIR/update" ]; do
    test -f "$XDG_RUNTIME_DIR/.x12-i3bar-test" || exit 1
    sleep 0.1
done
echo '[{"full_text":"XXXXXXXXXXXXXXXX"}],'
sleep 10
STATUS
cat >"$XDG_RUNTIME_DIR/config" <<'CONFIG'
font pango:monospace 8
bar {
    position top
    tray_output none
    status_command sh "$XDG_RUNTIME_DIR/status"
    colors {
        background #000000
        statusline #ffffff
    }
}
exec --no-startup-id sh tools/i3bar-smoke.sh --capture
CONFIG
timeout -k 2 12 ./startx12 --headless -- i3 -c "$XDG_RUNTIME_DIR/config"
test -f "$XDG_RUNTIME_DIR/passed"
echo 'i3bar status text and redraw OK'
