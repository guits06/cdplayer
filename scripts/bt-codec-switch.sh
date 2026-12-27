#!/usr/bin/env bash
set -euo pipefail

OVERRIDE_FILE="/etc/systemd/system/bluealsa.service.d/override.conf"
BA5_BIN="/opt/bluealsa-5/bin/bluealsad"
BA5_CTL="/opt/bluealsa-5/bin/bluealsactl"
BA4_BIN="/usr/bin/bluealsa"
BA4_CTL="/usr/bin/bluealsa-cli"

usage() {
    echo "Uso: $0 {opus|opus-aac|aac|aptx44|sbc|rollback-4.3.1|status}"
    exit 1
}

write_override() {
    local exec_line="$1"
    mkdir -p "$(dirname "$OVERRIDE_FILE")"
    cat > "$OVERRIDE_FILE" <<EOF
[Service]
AmbientCapabilities=CAP_NET_RAW CAP_SYS_NICE
CapabilityBoundingSet=CAP_NET_RAW CAP_SYS_NICE
RestrictRealtime=false
SystemCallFilter=@system-service @resources
CPUAffinity=2 3
Nice=-10
ExecStart=
ExecStart=${exec_line}
EOF
}

show_status() {
    echo "=== override.conf ==="
    if [[ -f "$OVERRIDE_FILE" ]]; then
        grep -E '^ExecStart=' "$OVERRIDE_FILE" || true
    else
        echo "(sin override.conf)"
    fi

    echo "=== Active process ==="
    ps -eo pid,psr,cls,rtprio,ni,%cpu,%mem,comm,args | grep -E 'bluealsa' | grep -v grep || echo "(ninguno)"

    local ctl=""
    if [[ -f "$OVERRIDE_FILE" ]] && grep -q "$BA5_BIN" "$OVERRIDE_FILE" && [[ -x "$BA5_CTL" ]]; then
        ctl="$BA5_CTL"
    elif [[ -x "$BA4_CTL" ]]; then
        ctl="$BA4_CTL"
    fi

    if [[ -n "$ctl" ]]; then
        echo "=== $ctl status ==="
        "$ctl" status 2>/dev/null || true
        "$ctl" list-pcms 2>/dev/null | while read -r pcm; do
            [[ -z "$pcm" ]] && continue
            echo "--- $pcm ---"
            "$ctl" info "$pcm" 2>/dev/null || true
        done
    fi
}

mode="${1:-}"
[[ -z "$mode" ]] && usage

case "$mode" in
    opus)
        [[ -x "$BA5_BIN" ]] || { echo "ERROR: no existe $BA5_BIN" >&2; exit 1; }
        write_override "$BA5_BIN -S --keep-alive=5 --io-rt-priority=50 -p a2dp-sink -p hfp-hf -c -AAC -c -aptX -c -aptX-HD -c Opus -c SBC"
        ;;
    opus-aac)
        [[ -x "$BA5_BIN" ]] || { echo "ERROR: no existe $BA5_BIN" >&2; exit 1; }
        write_override "$BA5_BIN -S --keep-alive=5 --io-rt-priority=50 -p a2dp-sink -p hfp-hf -c -aptX -c -aptX-HD -c Opus -c AAC -c SBC"
        ;;
    aac)
        [[ -x "$BA5_BIN" ]] || { echo "ERROR: no existe $BA5_BIN" >&2; exit 1; }
        write_override "$BA5_BIN -S --keep-alive=5 --io-rt-priority=50 -p a2dp-sink -p hfp-hf -c -Opus -c -aptX -c -aptX-HD -c AAC -c SBC"
        ;;
    aptx44)
        [[ -x "$BA5_BIN" ]] || { echo "ERROR: no existe $BA5_BIN" >&2; exit 1; }
        write_override "$BA5_BIN -S --keep-alive=5 --io-rt-priority=50 --a2dp-force-audio-cd -p a2dp-sink -p hfp-hf -c -Opus -c -AAC -c -aptX-HD -c aptX -c SBC"
        ;;
    sbc)
        [[ -x "$BA5_BIN" ]] || { echo "ERROR: no existe $BA5_BIN" >&2; exit 1; }
        write_override "$BA5_BIN -S --keep-alive=5 --io-rt-priority=50 -p a2dp-sink -p hfp-hf -c -Opus -c -AAC -c -aptX -c -aptX-HD -c SBC"
        ;;
    rollback-4.3.1)
        [[ -x "$BA4_BIN" ]] || { echo "ERROR: no existe $BA4_BIN" >&2; exit 1; }
        write_override "$BA4_BIN -S --keep-alive=5 --io-rt-priority=50 -p a2dp-sink -p hfp-hf -c SBC"
        ;;
    status)
        show_status
        exit 0
        ;;
    *)
        usage
        ;;
esac

echo "[bt-codec-switch] Aplicando modo: $mode"
systemctl daemon-reload
systemctl restart bluealsa.service
systemctl restart cdplayer.service
sleep 2
show_status
