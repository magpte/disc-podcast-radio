#!/bin/sh

emit() {
    printf '%s\t%s\n' "$1" "$2"
}

fail() {
    emit STATUS "$*"
    exit 1
}

run() {
    "$@" <> "${command_input:-/dev/null}" &
    command_pid=$!
    wait "$command_pid"
    status=$?
    command_pid=
    return "$status"
}

stop_child() {
    if [ -n "$1" ]; then
        kill "$1" 2>/dev/null
        _i=0
        while [ "$_i" -lt 6 ]; do
            kill -0 "$1" 2>/dev/null || break
            usleep 50000
            _i=$((_i + 1))
        done
        kill -9 "$1" 2>/dev/null
        wait "$1" 2>/dev/null
    fi
}

cleanup() {
    trap '' HUP INT TERM
    stop_child "$command_pid"
    if [ -n "$bt_power" ]; then
        stop_child "$audio_pid"
        stop_child "$bluez_pid"
        killall -9 bluetoothctl bluealsa bluetoothd 2>/dev/null
        hciconfig hci0 down 2>/dev/null
        usleep 100000
        stop_child "$radio_pid"
        killall -9 brcm_patchram_plus hciattach 2>/dev/null
        usleep 150000
        printf '0\n' > "$bt_power"
        usleep 100000
    fi
    if [ -n "$work_dir" ]; then
        rm -f "$work_dir"/results "$work_dir"/bt-input "$work_dir"/paired "$work_dir"/candidates
        rmdir "$work_dir" 2>/dev/null
    fi
}

bt() {
    run bluetoothctl --timeout 3 "$@"
}

bluetooth_start() {
    bt_patch=/lib/firmware/bt_bcm/BCM4343A1_001.002.009.1026.1055.hcd
    [ -r "$bt_patch" ] || fail "Bluetooth firmware missing"
    if pidof bluetoothd bluealsa brcm_patchram_plus hciattach >/dev/null 2>&1; then
        killall bluealsa bluetoothd brcm_patchram_plus hciattach 2>/dev/null
        usleep 200000
        killall -9 bluealsa bluetoothd brcm_patchram_plus hciattach 2>/dev/null
        hciconfig hci0 down 2>/dev/null
        usleep 100000
    fi
    mkfifo "$work_dir/bt-input" || fail "Cannot create BT fifo"
    for device in /sys/class/rfkill/rfkill*; do
        [ -r "$device/type" ] && [ -r "$device/name" ] || continue
        [ "$(cat "$device/type")" = bluetooth ] || continue
        case "$(cat "$device/name")" in hci[0-9]*) continue ;; esac
        bt_power=$device/state
        break
    done
    [ -n "$bt_power" ] || fail "Bluetooth power control missing"
    printf '0\n' > "$bt_power" || fail "Cannot reset BT power"
    usleep 200000
    printf '1\n' > "$bt_power" || fail "Cannot power on BT"
    usleep 300000
    brcm_patchram_plus --enable_hci --no2bytes --tosleep 200000 --baudrate 3000000 \
        --patchram "$bt_patch" /dev/ttyS0 </dev/null >&2 &
    radio_pid=$!

    attempt=0
    while [ "$attempt" -lt 40 ]; do
        kill -0 "$radio_pid" 2>/dev/null || fail "BT firmware loader exited"
        if run hciconfig hci0 up 2>/dev/null && run hciconfig hci0 version >/dev/null 2>&1; then
            break
        fi
        attempt=$((attempt + 1))
        usleep 250000
    done
    [ "$attempt" -lt 40 ] || fail "BT controller did not start"
    command_input=$work_dir/bt-input
    /usr/project/bluetoothd -n --noplugin=sap --plugin=a2dp,avrcp --mode=source </dev/null >&2 &
    bluez_pid=$!
    attempt=0
    while [ "$attempt" -lt 24 ]; do
        if bt show > "$result_file" && grep -q '^Controller ' "$result_file"; then
            bt power on >&2 || fail "Cannot enable BT adapter"
            if [ "$bt_codec" = "aac" ]; then
                bluealsa -S --device=hci0 --profile=a2dp-source --codec=aac --codec=sbc --aac-afterburner --initial-volume=100 --keep-alive=5 </dev/null >&2 &
            else
                bluealsa -S --device=hci0 --profile=a2dp-source --codec=sbc --initial-volume=100 --keep-alive=5 </dev/null >&2 &
            fi
            audio_pid=$!
            return
        fi
        kill -0 "$bluez_pid" 2>/dev/null || fail "bluetoothd failed to start"
        attempt=$((attempt + 1))
        usleep 250000
    done
    fail "BT adapter not found"
}

emit_paired_devices() {
    bt paired-devices > "$work_dir/paired" 2>&1
    awk '/^Device [[:xdigit:]:]+ / {
        address = $2
        sub(/^Device [^ ]+ /, "")
        gsub(/[[:cntrl:]]/, " ")
        print "ROW\t" address "\tpaired\t" $0
        fflush()
    }' "$work_dir/paired"
}

save_last_bt() {
    if [ -z "$dev_name" ] && [ -r "$result_file" ]; then
        dev_name=$(awk -F': ' '/^[[:space:]]*(Alias|Name): / { print $2; exit }' "$result_file" | tr -d '\r\n\t')
    fi
    bt trust "$address" >/dev/null 2>&1
    if [ -n "$bt_last_file" ]; then
        last_dir=$(dirname "$bt_last_file")
        mkdir -p "$last_dir" 2>/dev/null
        printf '%s\t%s\n' "$address" "$dev_name" > "$bt_last_file"
    fi
    emit NAME "$dev_name"
}

emit_active_codec() {
    command -v bluealsa-cli >/dev/null 2>&1 || return 0
    _info=$(
        pcm_path=$(bluealsa-cli list-pcms 2>/dev/null | head -n 1)
        if [ -n "$pcm_path" ]; then
            sel=$(bluealsa-cli info "$pcm_path" 2>/dev/null | sed -n 's/^Selected codec:[[:space:]]*//p' | head -n 1 | tr -d '\r\n\t')
            avail=$(bluealsa-cli info "$pcm_path" 2>/dev/null | sed -n 's/^Available codecs:[[:space:]]*//p' | head -n 1 | tr -d '\r\n\t')
            [ -n "$sel" ] && printf 'codec=%s avail=%s\n' "$sel" "${avail:-?}"
        fi
    )
    [ -n "$_info" ] && emit INFO "$_info (req=$bt_codec)"
    return 0
}

bluetooth_connect() {
    if [ -n "$bt_link" ] && [ "$bt_link" != "$address" ]; then
        next_address=$address
        next_name=$dev_name
        address=$bt_link
        bluetooth_disconnect || return
        address=$next_address
        dev_name=$next_name
    fi

    bt info "$address" > "$result_file" 2>&1
    if grep -q 'Connected: yes' "$result_file"; then
        bt_link=$address
        save_last_bt
        emit LINK "$address"
        emit STATUS "已连接 ${dev_name:-$address}"
        emit_active_codec
        return
    fi

    run bluetoothctl --timeout 15 connect "$address" >&2
    bt info "$address" > "$result_file" 2>&1
    if grep -q 'Connected: yes' "$result_file"; then
        bt_link=$address
        save_last_bt
        emit LINK "$address"
        emit STATUS "已连接 ${dev_name:-$address}"
        emit_active_codec
    else
        emit STATUS "连接失败，请确认耳机已开机且已在系统设置配对"
    fi
}

bluetooth_auto_connect() {
    cand_file=$work_dir/candidates
    : > "$cand_file"
    last_mac=
    if [ -n "$bt_last_file" ] && [ -r "$bt_last_file" ]; then
        IFS="$separator" read -r lm ln < "$bt_last_file"
        case "$lm" in
            ??:??:??:??:??:??)
                case "$lm" in
                    *[!0-9a-fA-F:]*) ;;
                    *)
                        last_mac=$lm
                        printf '%s\t%s\n' "$lm" "$ln" >> "$cand_file"
                        ;;
                esac
                ;;
        esac
    fi

    if [ -r "$work_dir/paired" ]; then
        awk -v skip="$last_mac" '/^Device [[:xdigit:]:]+ / {
            addr = $2
            sub(/^Device [^ ]+ /, "")
            gsub(/[[:cntrl:]]/, " ")
            if (tolower(addr) != tolower(skip)) {
                print addr "\t" $0
            }
        }' "$work_dir/paired" >> "$cand_file"
    fi

    if [ ! -s "$cand_file" ]; then
        rm -f "$cand_file"
        emit STATUS "无已配对设备，请先在系统设置配对"
        return 0
    fi

    while IFS="$separator" read -r cand_mac cand_name; do
        [ -n "$cand_mac" ] || continue
        emit BUSY "1"
        emit STATUS "正在连接 ${cand_name:-$cand_mac}..."
        bt info "$cand_mac" > "$result_file" 2>&1
        if ! grep -q 'Connected: yes' "$result_file"; then
            run bluetoothctl --timeout 8 connect "$cand_mac" >&2
            bt info "$cand_mac" > "$result_file" 2>&1
        fi
        if grep -q 'Connected: yes' "$result_file"; then
            bt_link=$cand_mac
            address=$cand_mac
            dev_name=$cand_name
            save_last_bt
            emit LINK "$cand_mac"
            emit STATUS "已连接 ${dev_name:-$cand_mac}"
            emit_active_codec
            emit DONE ""
            rm -f "$cand_file"
            return 0
        fi
    done < "$cand_file"

    rm -f "$cand_file"
    emit STATUS "未连接到已配对耳机，请确认已开机"
    emit DONE ""
}

bluetooth_disconnect() {
    bt disconnect "$address" >&2
    if bt info "$address" > "$result_file" 2>&1 && grep -q 'Connected: no' "$result_file"; then
        bt_link=
        emit LINK ""
        emit STATUS "蓝牙已断开，已切换有线输出"
    else
        emit STATUS "Disconnect failed"
        return 1
    fi
}

bluetooth_check_link() {
    if [ -n "$bt_link" ]; then
        con_out=$(hcitool con 2>/dev/null)
        if [ $? -eq 0 ]; then
            case "$con_out" in
                *Connections:*)
                    if ! printf '%s\n' "$con_out" | grep -iq "$bt_link"; then
                        bt_link=
                        emit LINK ""
                        emit STATUS "蓝牙已断开，已切换有线输出"
                    fi
                    ;;
            esac
        fi
    elif command -v bluealsa-cli >/dev/null 2>&1; then
        pcm_path=$(bluealsa-cli list-pcms 2>/dev/null | grep '/a2dpsrc/sink$' | head -n 1)
        mac_u=$(printf '%s\n' "$pcm_path" | sed -n 's|.*/dev_\([0-9A-Fa-f_]*\)/a2dpsrc/sink$|\1|p' | tr '_' ':')
        case "$mac_u" in
            ??:??:??:??:??:??)
                case "$mac_u" in
                    *[!0-9a-fA-F:]*) ;;
                    *)
                        bt_link=$mac_u
                        address=$mac_u
                        dev_name=
                        if [ -r "$work_dir/paired" ]; then
                            dev_name=$(awk -v m="$mac_u" '/^Device [[:xdigit:]:]+ / && tolower($2) == tolower(m) {
                                sub(/^Device [^ ]+ /, "")
                                gsub(/[[:cntrl:]]/, " ")
                                print
                                exit
                            }' "$work_dir/paired")
                        fi
                        emit NAME "$dev_name"
                        emit LINK "$mac_u"
                        emit STATUS "已连接 ${dev_name:-$mac_u}"
                        emit_active_codec
                        ;;
                esac
                ;;
        esac
    fi
    emit CHECK_OK ""
}

if ps w | awk '/[m]q_player/ && !/--app/ { found = 1 } END { exit !found }'; then
    fail "Launch from DISC app menu"
fi

export LC_ALL=C
umask 077
trap 'cleanup >&2' EXIT
trap 'exit 1' HUP INT TERM
work_dir=$(mktemp -d /tmp/disc-pr-bt.XXXXXX) || fail "mktemp failed"
result_file=$work_dir/results
separator=$(printf '\t')

bt_last_file=$1
bt_codec=${2:-sbc}
bluetooth_start
emit READY ""
emit_paired_devices
bluetooth_auto_connect
while IFS="$separator" read -r op address dev_name _rest; do
    case "$address" in ''|??:??:??:??:??:??) ;; *) continue ;; esac
    case "$address" in *[!0-9a-fA-F:]*) continue ;; esac
    case "$op" in
        scan) emit_paired_devices ;;
        connect) bluetooth_connect ;;
        disconnect) bluetooth_disconnect ;;
        check)
            bluetooth_check_link
            continue
            ;;
        autoconnect)
            emit_paired_devices
            bluetooth_auto_connect
            ;;
    esac
    emit DONE ""
done
