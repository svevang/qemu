#!/bin/bash
# Temporary PipeWire nodes for the screamer capture-content test.
#
# Local experiment, not for upstream.
#
#   pw-testnodes.sh up STATEDIR     create the nodes
#   pw-testnodes.sh down STATEDIR   remove them
#   pw-testnodes.sh status          list them and the current defaults
#
# Nodes (all with very low priority so they never become defaults):
#   qemu-scr-feed  Audio/Sink    }  pw-loopback: whatever is played into
#   qemu-scr-src   Audio/Source  }  qemu-scr-feed comes out of qemu-scr-src
#   qemu-scr-sink  Audio/Sink       null sink that swallows QEMU's playback
#                                   so nothing reaches the speakers

set -euo pipefail

LOW='priority.session=1 priority.driver=1'

list_nodes() {
    pw-dump 2>/dev/null | python3 -I -c '
import json, sys
for o in json.load(sys.stdin):
    p = (o.get("info") or {}).get("props") or {}
    n = p.get("node.name", "")
    if o.get("type", "").endswith("Node") and n.startswith("qemu-scr"):
        print(o["id"], n, p.get("media.class"))'
}

node_id() {     # exact node.name -> id (empty if absent)
    list_nodes | awk -v n="$1" '$2 == n { print $1; exit }'
}

defaults() {
    pw-metadata 0 2>/dev/null | grep -E "default\.audio\.(sink|source)'" |
        sed -E "s/.*key:'([^']*)'.*\"name\":\"([^\"]*)\".*/  \1 = \2/"
}

case "${1:-}" in
up)
    state=${2:?state dir}
    mkdir -p "$state"
    if [ -n "$(node_id qemu-scr-feed)" ] || [ -n "$(node_id qemu-scr-src)" ]; then
        echo "qemu-scr-feed/src already exist; run 'down' first" >&2
        exit 1
    fi
    pw-loopback \
        --capture-props="media.class=Audio/Sink node.name=qemu-scr-feed node.description=QEMU-screamer-test-feed audio.position=[FL,FR] $LOW" \
        --playback-props="media.class=Audio/Source node.name=qemu-scr-src node.description=QEMU-screamer-test-source audio.position=[FL,FR] $LOW" \
        > "$state/pw-loopback.log" 2>&1 &
    echo $! > "$state/pw-loopback.pid"
    if [ -z "$(node_id qemu-scr-sink)" ]; then
        pw-cli create-node adapter "{ factory.name=support.null-audio-sink node.name=qemu-scr-sink node.description=QEMU-screamer-test-sink media.class=Audio/Sink object.linger=true audio.position=[FL FR] $LOW }" > /dev/null
    fi
    for _ in $(seq 50); do
        [ -n "$(node_id qemu-scr-src)" ] && [ -n "$(node_id qemu-scr-sink)" ] && break
        sleep 0.1
    done
    list_nodes
    ;;
down)
    state=${2:?state dir}
    if [ -f "$state/pw-loopback.pid" ]; then
        kill "$(cat "$state/pw-loopback.pid")" 2>/dev/null || true
        rm -f "$state/pw-loopback.pid"
    fi
    id=$(node_id qemu-scr-sink)
    [ -n "$id" ] && pw-cli destroy "$id" > /dev/null
    sleep 0.5
    left=$(list_nodes)
    [ -n "$left" ] && { echo "still present:"; echo "$left"; exit 1; }
    echo "test nodes removed"
    ;;
status)
    list_nodes
    echo "defaults:"
    defaults
    ;;
*)
    sed -n '2,15p' "$0"
    exit 1
    ;;
esac
