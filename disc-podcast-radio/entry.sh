#!/bin/sh
unset LD_PRELOAD
set -eu
umask 077
cd "$(dirname "$0")"

# Safe mode immediate bypass: if DISC_MODULES_SAFE_MODE is present on TF card, exit immediately
if [ -f /tmp/sdcard/DISC_MODULES_SAFE_MODE ]; then
  echo "[disc-podcast-radio] DISC_MODULES_SAFE_MODE active; skipping startup." >/tmp/sdcard/disc-podcast-radio-startup.log 2>&1 || true
  exit 0
fi

# Clean up any legacy auto-start flag so runtime.sh never autostarts on boot
rm -f /usr/data/disc-runtime/components/disc-podcast-radio/enabled /usr/data/disc-runtime/components/disc-online-music/enabled 2>/dev/null || true

# If autostarted by runtime.sh during boot without an explicit on-demand trigger, exit immediately
if [ ! -f /tmp/disc-podcast-radio/launch_requested ] && [ -n "${DISC_MODULE_DATA:-}" ]; then
  exit 0
fi

# Clean up any stale/orphan daemon listening on port 8888 (give shutting-down process a brief window first)
old_pids=""
for p in $(pidof disc-podcast-radio 2>/dev/null || true); do
  [ "$p" != "$$" ] && old_pids="$old_pids $p"
done
if [ -n "$old_pids" ]; then
  for p in $old_pids; do
    kill -TERM "$p" 2>/dev/null || true
  done
  w=0
  while [ "$w" -lt 10 ]; do
    still=""
    for p in $old_pids; do
      kill -0 "$p" 2>/dev/null && still=1 && break
    done
    [ -z "$still" ] && break
    usleep 50000 2>/dev/null || sleep 1
    w=$((w + 1))
  done
  for p in $old_pids; do
    kill -9 "$p" 2>/dev/null || true
  done
fi

data_dir=/usr/data/disc-runtime/module-data/disc-podcast-radio
mkdir -p "$data_dir" /tmp/disc-podcast-radio /tmp/disc-online-music 2>/dev/null || true
chmod 777 /tmp/disc-podcast-radio /tmp/disc-online-music 2>/dev/null || true

# Copy persistent UI snapshots from NAND to tmpfs immediately so mq_ui can read them without waiting
if [ -f "$data_dir/episodes.txt" ] && [ ! -s /tmp/disc-podcast-radio/episodes.txt ]; then
  cp -f "$data_dir/episodes.txt" /tmp/disc-podcast-radio/episodes.txt 2>/dev/null || true
fi
if [ -f "$data_dir/radios.txt" ] && [ ! -s /tmp/disc-podcast-radio/radios.txt ]; then
  cp -f "$data_dir/radios.txt" /tmp/disc-podcast-radio/radios.txt 2>/dev/null || true
fi
if [ -f "$data_dir/downloads.txt" ] && [ ! -s /tmp/disc-podcast-radio/downloads.txt ]; then
  cp -f "$data_dir/downloads.txt" /tmp/disc-podcast-radio/downloads.txt 2>/dev/null || true
fi

# Auto-prune old releases if count >= 3 to prevent componentctl.sh 3-version limit lockup
rel_dir="/usr/data/disc-runtime/components/disc-podcast-radio/releases"
if [ -d "$rel_dir" ]; then
  curr_link=$(readlink /usr/data/disc-runtime/components/disc-podcast-radio/current 2>/dev/null || echo "")
  curr_ver="${curr_link##*/}"
  rel_count=$(find "$rel_dir" -mindepth 1 -maxdepth 1 -type d 2>/dev/null | wc -l || echo 0)
  if [ "$rel_count" -ge 3 ]; then
    for old_r in "$rel_dir"/*; do
      if [ -d "$old_r" ]; then
        ver_name="${old_r##*/}"
        if [ "$ver_name" != "$curr_ver" ]; then
          rm -rf "$old_r" 2>/dev/null || true
          rel_count=$((rel_count - 1))
          [ "$rel_count" -lt 2 ] && break
        fi
      fi
    done
  fi
fi

console_log=/tmp/disc-runtime/component-disc-podcast-radio.log
mkdir -p /tmp/disc-runtime 2>/dev/null || true
if ! touch "$console_log" 2>/dev/null; then
  console_log=/tmp/disc-podcast-radio-console.log
  touch "$console_log" 2>/dev/null || true
fi
[ -w "$console_log" ] || console_log=/dev/null

log_file=/dev/null
if [ "${DISC_STARTUP_DIAG:-0}" = "1" ]; then
  # Keep a diagnostic startup log on the TF card only when explicitly requested.
  log_file=/tmp/sdcard/disc-podcast-radio-startup.log
  if ! touch "$log_file" 2>/dev/null; then
    log_file="$data_dir/startup.log"
    touch "$log_file" 2>/dev/null || true
  fi
  [ -w "$log_file" ] || log_file=/dev/null
  : >"$log_file" 2>/dev/null || true
fi

# Helper function: convert semver string "1.2.22" -> comparable integer "100020022"
semver_to_num() {
  echo "$1" | tr -d 'vV' | awk -F. '{ printf("%d%04d%04d\n", $1, $2, $3); }'
}

# Check for updated binary on TF card to auto-execute and hot-upgrade
target_bin="./disc-podcast-radio"
tf_bin=""
for cand in /tmp/sdcard/DISC_MODULES/disc-podcast-radio/*/disc-podcast-radio /tmp/sdcard/disc-podcast-radio; do
  if [ -f "$cand" ] && [ -x "$cand" ]; then
    tf_bin="$cand"
  fi
done

if [ -n "$tf_bin" ]; then
  # Determine local firmware version
  cur_ver=$("$target_bin" -version 2>/dev/null | grep -oE '[0-9]+\.[0-9]+\.[0-9]+' | head -n1 || echo "")
  [ -n "$cur_ver" ] || cur_ver=$(cat MODULE_VERSION 2>/dev/null || echo "")

  # Determine TF card binary version
  tf_ver=$("$tf_bin" -version 2>/dev/null | grep -oE '[0-9]+\.[0-9]+\.[0-9]+' | head -n1 || echo "")
  if [ -z "$tf_ver" ]; then
    cand_dir=$(basename "$(dirname "$tf_bin")")
    if echo "$cand_dir" | grep -qE '^[0-9]+\.[0-9]+'; then
      tf_ver="$cand_dir"
    fi
  fi

  cur_num=$(semver_to_num "$cur_ver")
  tf_num=$(semver_to_num "$tf_ver")

  if [ -n "$cur_num" ] && [ -n "$tf_num" ] && [ "$tf_num" -le "$cur_num" ]; then
    echo "Preserving local firmware binary (local $cur_ver >= TF card $tf_ver). Ignoring TF card binary." >>"$log_file" 2>&1 || true
    # Prune stale/older TF card binary to prevent downgrades or accidental executions
    rm -f "$tf_bin" 2>/dev/null || true
    tf_bin=""
  elif [ -n "$cur_num" ] && [ -z "$tf_num" ]; then
    echo "TF card binary has unknown version. Preserving local firmware binary ($cur_ver)." >>"$log_file" 2>&1 || true
    tf_bin=""
  elif [ -n "$tf_bin" ]; then
    tf_hash=$(sha256sum "$tf_bin" 2>/dev/null | awk '{print $1}' || echo "tf")
    cur_hash=$(sha256sum "$target_bin" 2>/dev/null | awk '{print $1}' || echo "cur")
    tf_size=$(wc -c < "$tf_bin" 2>/dev/null || echo 0)
    cur_size=$(wc -c < "$target_bin" 2>/dev/null || echo 0)
    if [ "$tf_size" -gt 0 ] && { [ "$tf_hash" != "$cur_hash" ] || [ "$tf_size" -ne "$cur_size" ]; }; then
      echo "Found newer binary on TF card ($tf_bin, ver=$tf_ver vs local=$cur_ver, size=$tf_size vs $cur_size)" >>"$log_file" 2>&1 || true
      # Attempt in-place update if local binary directory is writable
      if cp -f "$tf_bin" "./disc-podcast-radio.new" 2>/dev/null && chmod 755 "./disc-podcast-radio.new" 2>/dev/null; then
        mv -f "./disc-podcast-radio.new" "./disc-podcast-radio" 2>/dev/null || true
        echo "Local binary successfully updated from TF card." >>"$log_file" 2>&1 || true
      else
        target_bin="$tf_bin"
        echo "Local binary directory not writable, directly executing from TF card: $target_bin" >>"$log_file" 2>&1 || true
      fi
    fi
  fi
fi


mod_ver=$(tr -d '\r\n' < MODULE_VERSION 2>/dev/null || echo unknown)
if [ "${DISC_STARTUP_DIAG:-0}" = "1" ]; then
  {
    printf '\n=== %s disc-podcast-radio startup ===\n' "$(date '+%Y-%m-%d %H:%M:%S' 2>/dev/null || echo unknown)"
    printf 'pwd=%s\n' "$(pwd 2>/dev/null || echo unknown)"
    printf 'module_version=%s\n' "$mod_ver"
    printf 'executing_binary=%s\n' "$target_bin"
    printf 'binary_version=%s\n' "$("$target_bin" -version 2>/dev/null || echo unknown)"
    uname -a 2>/dev/null || true
    ls -l "$target_bin" 2>/dev/null || true
    if sha256sum -c SHA256SUMS >/dev/null 2>&1; then
      echo "checksum: OK"
    else
      echo "checksum: FAILED or MISMATCH"
      sha256sum -c SHA256SUMS 2>&1 || true
    fi
    echo "--- network interfaces ---"
    ifconfig -a 2>/dev/null || ip addr 2>/dev/null || true
    echo "--- mounts ---"
    cat /proc/mounts 2>/dev/null || true
    echo "--- running processes ---"
    ps 2>/dev/null || true
  } >>"$log_file" 2>&1 || true
else
  sha_stamp="$data_dir/.sha_ok_${mod_ver}"
  if [ "$target_bin" = "./disc-podcast-radio" ] && [ -f SHA256SUMS ] && [ ! -f "$sha_stamp" ]; then
    if sha256sum -c SHA256SUMS >/dev/null 2>&1; then
      : >"$sha_stamp" 2>/dev/null || true
    else
      printf '=== %s checksum mismatch (ver=%s) ===\n' "$(date '+%Y-%m-%d %H:%M:%S' 2>/dev/null || echo unknown)" "$mod_ver" >>"$console_log" 2>&1 || true
    fi
  fi
fi

# Ensure executable bit on target binary
chmod 755 "$target_bin" 2>/dev/null || true

# --- Start daemon ---
printf '=== %s starting %s (ver=%s) ===\n' "$(date '+%Y-%m-%d %H:%M:%S' 2>/dev/null || echo unknown)" "$target_bin" "$mod_ver" >>"$console_log" 2>&1 || true
echo "starting: $target_bin -port 8888 -data $data_dir" >>"$log_file" 2>&1 || true

# The daemon already mirrors its own log to /tmp/sdcard/disc-podcast-radio.log
# through a batched background writer. Tee-ing stderr to that same file here
# wrote every line twice and doubled the slow exFAT writes, so stderr now only
# goes to the tmpfs console log.
exec "$target_bin" -port 8888 -data "$data_dir" >>"$console_log" 2>&1
