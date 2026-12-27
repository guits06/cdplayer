#!/usr/bin/env bash
set -euo pipefail

if [[ $# -lt 2 ]]; then
    echo "Uso: $0 <label> <duration_sec> [interval_sec]" >&2
    exit 1
fi

LABEL="$1"
DURATION="$2"
INTERVAL="${3:-60}"
LOG_FILE="/tmp/bt_bench_${LABEL}.log"
SUMMARY_FILE="/tmp/bt_bench_${LABEL}.summary"
MAIN_LOG="/home/guille/cdplayer/main.log"
OVERRIDE_FILE="/etc/systemd/system/bluealsa.service.d/override.conf"

if [[ -f "$OVERRIDE_FILE" ]] && grep -q "/opt/bluealsa-5/bin/bluealsad" "$OVERRIDE_FILE"; then
    CTL="/opt/bluealsa-5/bin/bluealsactl"
    DAEMON_NAME="bluealsad"
else
    CTL="/usr/bin/bluealsa-cli"
    DAEMON_NAME="bluealsa"
fi

CLK_TCK="$(getconf CLK_TCK 2>/dev/null || echo 100)"

get_a2dp_pcm() {
    "$CTL" list-pcms 2>/dev/null | grep '/a2dpsnk/source$' | head -n 1 || true
}

get_pcm_info() {
    local pcm="$1"
    if [[ -n "$pcm" ]]; then
        "$CTL" info "$pcm" 2>/dev/null || true
    fi
}

parse_ttyama() {
    # Pure RAM (/proc): prints rx tx oe
    awk '/^1:/{
        rx=0; tx=0; oe=0;
        for (i=1;i<=NF;i++) {
            if ($i ~ /^rx:/) { sub("rx:","",$i); rx=$i+0 }
            else if ($i ~ /^tx:/) { sub("tx:","",$i); tx=$i+0 }
            else if ($i ~ /^oe:/) { sub("oe:","",$i); oe=$i+0 }
        }
        print rx, tx, oe
    }' /proc/tty/driver/ttyAMA 2>/dev/null || echo "0 0 0"
}

parse_hci() {
    # Pure ioctl (hciconfig): prints rx_bytes acl errors
    hciconfig -a hci0 2>/dev/null | awk '
        /RX bytes:/ {
            for (i=1;i<=NF;i++) {
                if ($i ~ /^bytes:/) { sub("bytes:","",$i); rx=$i+0 }
                else if ($i ~ /^acl:/) { sub("acl:","",$i); acl=$i+0 }
                else if ($i ~ /^errors:/) { sub("errors:","",$i); err=$i+0 }
            }
        }
        END { print rx+0, acl+0, err+0 }
    ' || echo "0 0 0"
}

get_proc_ticks() {
    local pat="$1"
    local pid
    pid="$(pgrep -x "$pat" | head -n 1 || true)"
    if [[ -n "$pid" && -r "/proc/$pid/stat" ]]; then
        awk '{print $14 + $15}' "/proc/$pid/stat" 2>/dev/null || echo 0
    else
        echo 0
    fi
}

START_EPOCH="$(date +%s)"
START_ISO="$(date --iso-8601=seconds)"
START_JCTL="$(date '+%Y-%m-%d %H:%M:%S')"
START_MAINLOG_LINES=0
if [[ -r "$MAIN_LOG" ]]; then
    START_MAINLOG_LINES="$(wc -l < "$MAIN_LOG" 2>/dev/null || echo 0)"
fi

PCM_PATH="$(get_a2dp_pcm)"
PCM_INFO_START="$(get_pcm_info "$PCM_PATH")"

CODEC="$(printf '%s\n' "$PCM_INFO_START" | awk -F': ' '/^Selected codec:/{print $2; exit}')"
RATE="$(printf '%s\n' "$PCM_INFO_START" | awk -F': ' '/^(Rate|Sampling):/{print $2; exit}')"
CHANS="$(printf '%s\n' "$PCM_INFO_START" | awk -F': ' '/^Channels:/{print $2; exit}')"
FMT="$(printf '%s\n' "$PCM_INFO_START" | awk -F': ' '/^Format:/{print $2; exit}')"
DELAY="$(printf '%s\n' "$PCM_INFO_START" | awk -F': ' '/^Delay:/{print $2; exit}')"
CDELAY="$(printf '%s\n' "$PCM_INFO_START" | awk -F': ' '/^ClientDelay:/{print $2; exit}')"
RUNNING_START="$(printf '%s\n' "$PCM_INFO_START" | awk -F': ' '/^Running:/{print $2; exit}')"

read -r RX0 TX0 OE0 <<< "$(parse_ttyama)"
read -r HRX0 ACL0 HERR0 <<< "$(parse_hci)"
D_TICKS0="$(get_proc_ticks "$DAEMON_NAME")"
A_TICKS0="$(get_proc_ticks "bluealsa-aplay")"
TEMP0="$(vcgencmd measure_temp 2>/dev/null | tr -d '\n' || echo 'n/a')"
THR0="$(vcgencmd get_throttled 2>/dev/null | tr -d '\n' || echo 'n/a')"

{
    echo "=== BT BENCH START: $LABEL ==="
    echo "start_time=$START_ISO start_jctl='$START_JCTL' duration_sec=$DURATION interval_sec=$INTERVAL daemon=$DAEMON_NAME ctl=$CTL"
    echo "pcm=$PCM_PATH codec=${CODEC:-unknown} rate=${RATE:-unknown} channels=${CHANS:-unknown} format=${FMT:-unknown} delay=${DELAY:-unknown} client_delay=${CDELAY:-unknown} running=${RUNNING_START:-unknown}"
    echo "start_ttyama: rx=$RX0 tx=$TX0 oe=$OE0 | start_hci: rx_bytes=$HRX0 acl=$ACL0 errors=$HERR0"
    echo "start_hw: $TEMP0 $THR0"
    echo "--- SAMPLES (pure RAM / D-Bus, zero journal/dmesg/disk reads in loop) ---"
    echo "elapsed_s,running,rx_Bps,wire_kbps,d_oe,d_acl,daemon_cpu_pct,aplay_cpu_pct,temp"
} > "$LOG_FILE"

PREV_EPOCH="$START_EPOCH"
PREV_RX="$RX0"
PREV_OE="$OE0"
PREV_ACL="$ACL0"
PREV_DT="$D_TICKS0"
PREV_AT="$A_TICKS0"
NOT_RUNNING_SAMPLES=0
SAMPLE_COUNT=0

while true; do
    NOW="$(date +%s)"
    ELAPSED=$(( NOW - START_EPOCH ))
    if (( ELAPSED >= DURATION )); then
        break
    fi
    SLEEP_FOR="$INTERVAL"
    if (( ELAPSED + SLEEP_FOR > DURATION )); then
        SLEEP_FOR=$(( DURATION - ELAPSED ))
    fi
    sleep "$SLEEP_FOR"

    NOW="$(date +%s)"
    ELAPSED=$(( NOW - START_EPOCH ))
    DT=$(( NOW - PREV_EPOCH ))
    (( DT <= 0 )) && DT=1

    CUR_PCM="$(get_a2dp_pcm)"
    CUR_RUN="$(get_pcm_info "$CUR_PCM" | awk -F': ' '/^Running:/{print $2; exit}')"
    [[ -z "$CUR_RUN" ]] && CUR_RUN="missing"
    [[ "$CUR_RUN" != "true" ]] && NOT_RUNNING_SAMPLES=$(( NOT_RUNNING_SAMPLES + 1 ))
    SAMPLE_COUNT=$(( SAMPLE_COUNT + 1 ))

    read -r RX TX OE <<< "$(parse_ttyama)"
    read -r HRX ACL HERR <<< "$(parse_hci)"
    DTK="$(get_proc_ticks "$DAEMON_NAME")"
    ATK="$(get_proc_ticks "bluealsa-aplay")"
    TEMP="$(vcgencmd measure_temp 2>/dev/null | cut -d= -f2 || echo 'n/a')"

    D_RX=$(( RX - PREV_RX ))
    D_OE=$(( OE - PREV_OE ))
    D_ACL=$(( ACL - PREV_ACL ))
    RX_BPS=$(( D_RX / DT ))
    WIRE_KBPS=$(( (D_RX * 10) / (DT * 1000) ))

    D_CPU="$(awk -v d=$(( DTK - PREV_DT )) -v t="$DT" -v c="$CLK_TCK" 'BEGIN{ if (d<0) d=0; printf "%.2f", (d / c / t) * 100 }')"
    A_CPU="$(awk -v d=$(( ATK - PREV_AT )) -v t="$DT" -v c="$CLK_TCK" 'BEGIN{ if (d<0) d=0; printf "%.2f", (d / c / t) * 100 }')"

    echo "${ELAPSED},${CUR_RUN},${RX_BPS},${WIRE_KBPS},${D_OE},${D_ACL},${D_CPU},${A_CPU},${TEMP}" >> "$LOG_FILE"

    PREV_EPOCH="$NOW"
    PREV_RX="$RX"
    PREV_OE="$OE"
    PREV_ACL="$ACL"
    PREV_DT="$DTK"
    PREV_AT="$ATK"
done

END_EPOCH="$(date +%s)"
END_ISO="$(date --iso-8601=seconds)"
END_JCTL="$(date '+%Y-%m-%d %H:%M:%S')"
TOT_DT=$(( END_EPOCH - START_EPOCH ))
(( TOT_DT <= 0 )) && TOT_DT=1

PCM_INFO_END="$(get_pcm_info "$(get_a2dp_pcm)")"
RUNNING_END="$(printf '%s\n' "$PCM_INFO_END" | awk -F': ' '/^Running:/{print $2; exit}')"
DELAY_END="$(printf '%s\n' "$PCM_INFO_END" | awk -F': ' '/^Delay:/{print $2; exit}')"
CDELAY_END="$(printf '%s\n' "$PCM_INFO_END" | awk -F': ' '/^ClientDelay:/{print $2; exit}')"

read -r RX1 TX1 OE1 <<< "$(parse_ttyama)"
read -r HRX1 ACL1 HERR1 <<< "$(parse_hci)"
D_TICKS1="$(get_proc_ticks "$DAEMON_NAME")"
A_TICKS1="$(get_proc_ticks "bluealsa-aplay")"
TEMP1="$(vcgencmd measure_temp 2>/dev/null | tr -d '\n' || echo 'n/a')"
THR1="$(vcgencmd get_throttled 2>/dev/null | tr -d '\n' || echo 'n/a')"

# Post-window exact journalctl & main.log queries (run ONLY after measurement finishes!)
REASM_EXACT="$(journalctl -b -k --since "$START_JCTL" --until "$END_JCTL" --no-pager 2>/dev/null | grep -c 'Frame reassembly failed' || true)"
REASM_EXACT="${REASM_EXACT:-0}"
BA_JCTL="$(journalctl -b -u bluealsa --since "$START_JCTL" --until "$END_JCTL" --no-pager 2>/dev/null || true)"
MRTP_EXACT="$(printf '%s\n' "$BA_JCTL" | grep -c 'Missing RTP packets' || true)"
MRTP_EXACT="${MRTP_EXACT:-0}"
DEC_EXACT="$(printf '%s\n' "$BA_JCTL" | grep -Ec 'decoding error|Opus decoding error|SBC decoding error|AAC decode' || true)"
DEC_EXACT="${DEC_EXACT:-0}"
XRUN_JCTL="$(journalctl -b -u cdplayer --since "$START_JCTL" --until "$END_JCTL" --no-pager 2>/dev/null | grep -Eic 'underrun|xrun|broken pipe' || true)"
XRUN_JCTL="${XRUN_JCTL:-0}"
XRUN_MAIN=0
if [[ -r "$MAIN_LOG" ]]; then
    XRUN_MAIN="$(tail -n +"$(( START_MAINLOG_LINES + 1 ))" "$MAIN_LOG" 2>/dev/null | grep -Eic 'underrun|xrun|broken pipe' || true)"
    XRUN_MAIN="${XRUN_MAIN:-0}"
fi
XRUN_EXACT=$(( XRUN_JCTL + XRUN_MAIN ))

AVG_RX_BPS=$(( (RX1 - RX0) / TOT_DT ))
AVG_WIRE_KBPS="$(awk -v drx=$(( RX1 - RX0 )) -v dt="$TOT_DT" 'BEGIN{ printf "%.1f", (drx * 10) / (dt * 1000) }')"
AVG_D_CPU="$(awk -v d=$(( D_TICKS1 - D_TICKS0 )) -v t="$TOT_DT" -v c="$CLK_TCK" 'BEGIN{ if (d<0) d=0; printf "%.2f", (d / c / t) * 100 }')"
AVG_A_CPU="$(awk -v d=$(( A_TICKS1 - A_TICKS0 )) -v t="$TOT_DT" -v c="$CLK_TCK" 'BEGIN{ if (d<0) d=0; printf "%.2f", (d / c / t) * 100 }')"
BAUD_UTIL="$(awk -v drx=$(( RX1 - RX0 )) -v dt="$TOT_DT" 'BEGIN{ printf "%.1f", ((drx * 10) / dt) / 460800 * 100 }')"

{
    echo "=== SUMMARY: $LABEL ==="
    echo "start_time: $START_ISO"
    echo "end_time: $END_ISO"
    echo "window_jctl: '$START_JCTL' .. '$END_JCTL'"
    echo "elapsed_sec: $TOT_DT"
    echo "daemon: $DAEMON_NAME"
    echo "codec: ${CODEC:-unknown}"
    echo "rate: ${RATE:-unknown}"
    echo "channels: ${CHANS:-unknown}"
    echo "format: ${FMT:-unknown}"
    echo "delay_start: ${DELAY:-unknown} | delay_end: ${DELAY_END:-unknown}"
    echo "client_delay_start: ${CDELAY:-unknown} | client_delay_end: ${CDELAY_END:-unknown}"
    echo "running_start: ${RUNNING_START:-unknown}"
    echo "running_end: ${RUNNING_END:-unknown}"
    echo "not_running_samples: ${NOT_RUNNING_SAMPLES}/${SAMPLE_COUNT}"
    echo "uart_rx_bytes_delta: $(( RX1 - RX0 ))"
    echo "uart_tx_bytes_delta: $(( TX1 - TX0 ))"
    echo "avg_rx_bytes_per_sec: $AVG_RX_BPS"
    echo "avg_wire_baud_kbps: $AVG_WIRE_KBPS"
    echo "uart_460800_util_pct: $BAUD_UTIL"
    echo "hci_rx_bytes_delta: $(( HRX1 - HRX0 ))"
    echo "hci_acl_pkts_delta: $(( ACL1 - ACL0 ))"
    echo "hci_errors_delta: $(( HERR1 - HERR0 ))"
    echo "uart_oe_delta: $(( OE1 - OE0 ))"
    echo "hci_reassembly_failed_exact: $REASM_EXACT"
    echo "missing_rtp_exact: $MRTP_EXACT"
    echo "decode_errors_exact: $DEC_EXACT"
    echo "alsa_xruns_exact: $XRUN_EXACT (jctl=$XRUN_JCTL main_log=$XRUN_MAIN)"
    echo "daemon_avg_cpu_pct: $AVG_D_CPU"
    echo "aplay_avg_cpu_pct: $AVG_A_CPU"
    echo "temp_start: $TEMP0 | temp_end: $TEMP1"
    echo "throttled_start: $THR0 | throttled_end: $THR1"
} | tee "$SUMMARY_FILE" >> "$LOG_FILE"
