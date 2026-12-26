#!/usr/bin/env bash
# Runs soak.py on a machine with no sound card: a private PipeWire with a silent
# output, so the ring buffer and the audio callback do their real work.
#
#     dbus-run-session -- tools/soak/soak_silent.sh --build build/linux-release --hours 1
#
# Takes soak.py's options and exits as it does. The daemon plays the test tone
# while amctl connects and sends commands about once a second, so a leak in the
# IPC shows up too. Needs pipewire, wireplumber and pipewire-bin (pw-cli).
set -euo pipefail

cd "$(dirname "$0")/../.."
build=build/linux-release
args=("$@")
while [ $# -gt 0 ]; do
    if [ "$1" = --build ]; then build=$2; fi
    shift
done

dir=$(mktemp -d /tmp/soak-XXXXXX)
export XDG_RUNTIME_DIR=$dir XDG_STATE_HOME=$dir
trap 'kill $(jobs -p) 2>/dev/null || true; wait 2>/dev/null || true; rm -rf "$dir"' EXIT

pipewire > "$dir/pipewire.log" 2>&1 &
sleep 1
wireplumber > "$dir/wireplumber.log" 2>&1 &
wireplumber=$!
pw-cli create-node adapter '{ factory.name=support.null-audio-sink node.name=silent-output
    media.class=Audio/Sink object.linger=true audio.position=[FL FR] }'
sleep 2
# Without it no stream is ever connected, and the run would only say the sound stopped.
if ! kill -0 "$wireplumber" 2>/dev/null; then
    echo "wireplumber quit:"
    cat "$dir/wireplumber.log"
    exit 1
fi

amctl() { "$build/amctl" --name soak_silent "$@" > /dev/null 2>&1; }
(
    while sleep 1; do
        amctl ping && amctl status --json && amctl equalizer on && amctl volume 40 &&
            amctl queue add tone && amctl queue remove 2 && amctl equalizer off &&
            echo ok >> "$dir/rounds" || true
    done
) &

status=0
python3 -I tools/soak/soak.py --name soak_silent "${args[@]}" -- --tone || status=$?
rounds=$(wc -l < "$dir/rounds" || echo 0)
echo "$rounds rounds of amctl commands went through"
if [ "$rounds" -eq 0 ]; then status=1; fi
exit "$status"
