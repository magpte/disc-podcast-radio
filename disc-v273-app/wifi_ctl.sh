#!/bin/sh

SAVED_CONF="$1"
STOCK_CONF="/usr/data/wpa_supplicant.conf"

emit() {
    printf '%s\t%s\n' "$1" "$2"
}

fail() {
    emit STATUS "$*"
    exit 1
}

stop_child() {
    if [ -n "$1" ]; then
        kill "$1" 2>/dev/null
        _i=0
        while [ "$_i" -lt 12 ]; do
            kill -0 "$1" 2>/dev/null || break
            usleep 50000
            _i=$((_i + 1))
        done
        kill -9 "$1" 2>/dev/null
        wait "$1" 2>/dev/null
    fi
}

wifi() {
    wpa_cli -p "$work_dir" -i wlan0 "$@"
}

wifi_deconfigure() {
    if [ "$dhcp_started" = yes ]; then
        interface=wlan0 /usr/share/udhcpc/default.script deconfig >&2
        ip -4 route flush dev wlan0 >&2
        dhcp_started=
    fi
}

cleanup() {
    trap '' HUP INT TERM
    stop_child "$command_pid"
    if [ "$wifi_started" = yes ]; then
        wl_cmd PM 0 >/dev/null 2>&1 || true
        wifi_deconfigure
        stop_child "$wpa_pid"
        ifconfig wlan0 down 2>/dev/null
    fi
    if [ -n "$work_dir" ]; then
        rm -f "$work_dir"/wlan0 "$work_dir"/wifi.conf "$work_dir"/results
        rmdir "$work_dir" 2>/dev/null
    fi
}

wl_cmd() {
    [ -n "$WL_BIN" ] || return 1
    "$WL_BIN" -i wlan0 "$@" 2>/dev/null
}

wifi_init_radio_tuning() {
    WL_BIN=$(command -v wl 2>/dev/null || true)
    [ -n "$WL_BIN" ] || { emit INFO "wl tool unavailable"; return 0; }
    orig_pm=$(wl_cmd PM | tr -d '\r\n')
    orig_btc=$(wl_cmd btc_mode | tr -d '\r\n')
    wl_cmd btc_mode 1 >/dev/null 2>&1 || true
    if ! wl_cmd PM 2 >/dev/null 2>&1; then
        wl_cmd PM 1 >/dev/null 2>&1 || true
    fi
    cur_pm=$(wl_cmd PM | tr -d '\r\n')
    cur_btc=$(wl_cmd btc_mode | tr -d '\r\n')
    emit INFO "wl init PM:${orig_pm:-?}->${cur_pm:-?} btc_mode:${orig_btc:-?}->${cur_btc:-?}"
}

wifi_set_pm() {
    [ -n "$WL_BIN" ] || return 0
    req="$1"
    if [ "$req" = "2" ]; then
        if ! wl_cmd PM 2 >/dev/null 2>&1; then
            wl_cmd PM 1 >/dev/null 2>&1 || true
        fi
    else
        wl_cmd PM 0 >/dev/null 2>&1 || true
    fi
    cur_pm=$(wl_cmd PM | tr -d '\r\n')
    emit INFO "wl PM req=$req actual=${cur_pm:-?}"
}

extract_networks() {
    src="$1"
    [ -r "$src" ] || return 0
    awk '
        /^[[:space:]]*network[[:space:]]*=[[:space:]]*\{/ { in_net=1; print; next }
        in_net { print; if (/^[[:space:]]*\}/) in_net=0 }
    ' "$src"
}

build_runtime_conf() {
    {
        printf 'ctrl_interface=%s\nupdate_config=0\n' "$work_dir"
        extract_networks "$STOCK_CONF"
        if [ -n "$SAVED_CONF" ] && [ -r "$SAVED_CONF" ]; then
            extract_networks "$SAVED_CONF"
        fi
    } > "$work_dir/wifi.conf"
}

has_saved_networks() {
    grep -q '^[[:space:]]*ssid=' "$work_dir/wifi.conf" 2>/dev/null
}

start_dhcp_and_emit() {
    dhcp_started=yes
    if udhcpc -i wlan0 -f -n -q -t 4 -T 2 >&2 && ifconfig wlan0 > "$work_dir/results" 2>&1; then
        wifi_ip=$(sed -n 's/.*inet addr:\([^ ]*\).*/\1/p' "$work_dir/results" | head -n 1)
        if [ -n "$wifi_ip" ]; then
            wifi status > "$work_dir/results" 2>&1
            bssid=$(sed -n 's/^bssid=//p' "$work_dir/results" | head -n 1)
            cur_ssid=$(sed -n 's/^ssid=//p' "$work_dir/results" | head -n 1)
            emit IP "$wifi_ip"
            emit SSID "$cur_ssid"
            emit LINK "$bssid"
            emit STATUS "IPv4: $wifi_ip"
            wifi_init_radio_tuning
            return 0
        fi
    fi
    wifi_deconfigure
    emit IP ""
    emit LINK ""
    emit STATUS "DHCP failed"
    return 1
}

try_autoconnect() {
    has_saved_networks || { emit STATUS "Select a network"; return 0; }
    emit STATUS "Auto-connecting..."
    wifi reconnect >&2
    attempt=0
    while [ "$attempt" -lt 15 ]; do
        wifi status > "$work_dir/results" 2>&1
        if grep -qx 'wpa_state=COMPLETED' "$work_dir/results"; then
            start_dhcp_and_emit
            return $?
        fi
        attempt=$((attempt + 1))
        sleep 1
    done
    emit STATUS "Select a network"
    return 1
}

wifi_start() {
    [ -x /usr/share/udhcpc/default.script ] || fail "DHCP script missing"
    if pidof wpa_supplicant udhcpc >/dev/null 2>&1; then
        killall -9 udhcpc wpa_supplicant 2>/dev/null
        usleep 200000
    fi
    wifi_started=yes
    rfkill unblock wifi >&2 || fail "Cannot unblock Wi-Fi"
    ifconfig wlan0 up >&2 || fail "Cannot bring wlan0 up"
    build_runtime_conf
    wpa_supplicant -i wlan0 -c "$work_dir/wifi.conf" </dev/null >&2 &
    wpa_pid=$!

    attempt=0
    while [ "$attempt" -lt 10 ]; do
        kill -0 "$wpa_pid" 2>/dev/null || fail "wpa_supplicant exited"
        wifi ping > "$work_dir/results" 2>/dev/null && grep -qx PONG "$work_dir/results" && return 0
        attempt=$((attempt + 1))
        sleep 1
    done
    fail "Wi-Fi control unavailable"
}

wifi_scan() {
    wifi scan > "$work_dir/results" 2>&1
    if ! grep -Eq '^(OK|FAIL-BUSY)$' "$work_dir/results"; then
        emit STATUS "Wi-Fi scan failed"
        return
    fi
    sleep 4
    if ! wifi scan_results > "$work_dir/results" 2>&1 || ! grep -q '^bssid' "$work_dir/results"; then
        emit STATUS "No scan results"
        return
    fi
    awk -F '\t' 'NR > 1 && NF == 5 && length($1) == 17 && length($5) {
        print "ROW\t" $1 "\t" $4 "\t" $5
        if (++count == 32) exit
    }' "$work_dir/results"
    emit STATUS "Select a network"
}

save_connected_network() {
    [ -n "$SAVED_CONF" ] || return 0
    saved_dir=$(dirname "$SAVED_CONF")
    mkdir -p "$saved_dir" 2>/dev/null || return 0
    {
        if [ -r "$SAVED_CONF" ]; then
            awk -v target="ssid=$ssid" '
                /^[[:space:]]*network[[:space:]]*=[[:space:]]*\{/ { buf=$0 "\n"; in_net=1; skip=0; next }
                in_net {
                    buf=buf $0 "\n"
                    if (index($0, target) > 0) skip=1
                    if (/^[[:space:]]*\}/) {
                        if (!skip) printf "%s", buf
                        in_net=0
                    }
                }
            ' "$SAVED_CONF"
        fi
        printf 'network={\nssid=%s\n' "$ssid"
        if [ -z "$saved_pw" ]; then
            printf 'key_mgmt=NONE\n'
        elif [ "${#saved_pw}" -eq 64 ]; then
            printf 'key_mgmt=WPA-PSK\npsk=%s\n' "$saved_pw"
        else
            printf 'key_mgmt=WPA-PSK\npsk="%s"\n' "$saved_pw"
        fi
        printf '}\n'
    } > "$SAVED_CONF.tmp" && mv -f "$SAVED_CONF.tmp" "$SAVED_CONF"
}

wifi_connect() {
    case "$ssid" in ''|*[!0-9a-f]*) emit STATUS "Invalid network"; return ;; esac
    wifi_deconfigure
    emit IP ""
    emit LINK ""
    saved_pw="$password"
    {
        printf 'ctrl_interface=%s\nupdate_config=0\n' "$work_dir"
        printf 'network={\nssid=%s\nbssid=%s\n' "$ssid" "$address"
        if [ -z "$password" ]; then
            printf 'key_mgmt=NONE\n'
        elif [ "${#password}" -eq 64 ]; then
            printf 'key_mgmt=WPA-PSK\npsk=%s\n' "$password"
        else
            printf 'key_mgmt=WPA-PSK\npsk="%s"\n' "$password"
        fi
        printf '}\n'
    } > "$work_dir/wifi.conf"
    password=
    if wifi reconfigure > "$work_dir/results" 2>&1 && grep -qx OK "$work_dir/results"; then
        wifi reconnect >&2
        attempt=0
        while [ "$attempt" -lt 20 ]; do
            wifi status > "$work_dir/results" 2>&1
            if grep -qx 'wpa_state=COMPLETED' "$work_dir/results" &&
               grep -Fixq "bssid=$address" "$work_dir/results"; then
                if start_dhcp_and_emit; then
                    save_connected_network
                    saved_pw=
                    return
                fi
                saved_pw=
                wifi_disconnect
                return
            fi
            attempt=$((attempt + 1))
            sleep 1
        done
    fi
    saved_pw=
    wifi_disconnect
    emit STATUS "Connection failed"
}

wifi_disconnect() {
    wifi disconnect >&2
    wifi_deconfigure
    emit IP ""
    emit SSID ""
    emit LINK ""
    emit STATUS "Disconnected"
}

export LC_ALL=C
umask 077
trap 'cleanup >&2' EXIT
trap 'exit 1' HUP INT TERM
work_dir=$(mktemp -d /tmp/disc-pr-wifi.XXXXXX) || fail "mktemp failed"
separator=$(printf '\t')

wifi_start
emit READY ""
try_autoconnect

while IFS="$separator" read -r op address ssid password; do
    case "$op" in
        scan) wifi_scan ;;
        connect) wifi_connect ;;
        disconnect) wifi_disconnect ;;
        pm)
            wifi_set_pm "$address"
            continue
            ;;
        autoconnect)
            build_runtime_conf
            wifi reconfigure >&2
            try_autoconnect
            ;;
    esac
    emit DONE ""
done
