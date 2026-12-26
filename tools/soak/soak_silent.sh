#!/usr/bin/env bash
# Runs soak.py without a sound card: a private PipeWire with a silent output, so the
# ring buffer and the audio callback do their real work and nobody hears it.
#
#     dbus-run-session -- tools/soak/soak_silent.sh BUILD_FOLDER [soak.py's options]
#     dbus-run-session -- tools/soak/soak_silent.sh build/linux-release --hours 1
#
# The daemon plays the test tone while amctl connects and sends commands about once a
# second, so a leak in the IPC shows up too. Exits as soak.py does, and 1 if a command
# failed or a line had no sound. Needs pipewire, wireplumber and pipewire-bin (pw-cli).
set -euo pipefail

if [ $# -eq 0 ] || [[ $1 = -* ]]; then
    sed -n '2,11s/^# \{0,1\}//p' "$0"
    exit 2
fi
build=$(realpath "$1")
shift
here=$(dirname "$(realpath "$0")")

dir=$(mktemp -d /tmp/soak-XXXXXX)
export XDG_RUNTIME_DIR=$dir XDG_STATE_HOME=$dir XDG_CONFIG_HOME=$dir
name=soak_silent$$
trap 'exit 143' TERM INT
# soak.py stops its daemon when it's told to stop, so wait for it.
trap 'kill $(jobs -p) 2>/dev/null || true; wait 2>/dev/null || true; rm -rf "$dir"' EXIT

# No real sound card or headset: WirePlumber 0.4 reads the first two files, 0.5 the third.
mkdir -p "$dir"/wireplumber/{main.lua.d,bluetooth.lua.d,wireplumber.conf.d}
echo 'alsa_monitor.enabled = false' > "$dir/wireplumber/main.lua.d/51-silent.lua"
echo 'bluez_monitor.enabled = false' > "$dir/wireplumber/bluetooth.lua.d/51-silent.lua"
echo 'wireplumber.profiles = { main = { hardware.audio = disabled, hardware.bluetooth = disabled } }' \
    > "$dir/wireplumber/wireplumber.conf.d/51-silent.conf"

pipewire > "$dir/pipewire.log" 2>&1 &
sleep 1
wireplumber > "$dir/wireplumber.log" 2>&1 &
wireplumber=$!
pw-cli create-node adapter '{ factory.name=support.null-audio-sink node.name=silent-output
    media.class=Audio/Sink object.linger=true audio.position=[FL FR] priority.session=100000 }'
sleep 2
# Without it no stream is ever connected, and the run would only say the sound stopped.
if ! kill -0 "$wireplumber" 2>/dev/null; then
    echo "wireplumber quit:"
    cat "$dir/wireplumber.log"
    exit 1
fi

python3 -I "$here/soak.py" --build "$build" --name "$name" --must-play "$@" -- --tone &
soak=$!

amctl() {
    "$build/amctl" --name "$name" "$@" > "$dir/last" 2>&1 || { echo "amctl $*: $(cat "$dir/last")"; false; }
}
rounds=0
failed=0
error=
while sleep 1 && kill -0 "$soak" 2>/dev/null; do
    if error=$(amctl ping && amctl status --json && amctl equalizer on && amctl volume 40 &&
        amctl queue add tone && amctl queue remove 2 && amctl equalizer off); then
        rounds=$((rounds + 1))
    # A command can meet the daemon starting or stopping. Anywhere else it's a failure.
    elif [ "$rounds" -gt 0 ] && sleep 2 && kill -0 "$soak" 2>/dev/null; then
        failed=$((failed + 1))
        echo "$error"
    fi
done

status=0
wait "$soak" || status=$?
echo "$rounds rounds of amctl commands went through, $failed failed"
if [ "$rounds" -eq 0 ]; then echo "the last error: $error"; fi
if [ "$rounds" -eq 0 ] || [ "$failed" -gt 0 ]; then status=1; fi
if [ "$status" -ne 0 ]; then
    for log in pipewire wireplumber; do
        echo "--- $log.log"
        tail -n 50 "$dir/$log.log"
    done
fi
exit "$status"
