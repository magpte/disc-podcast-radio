#!/bin/bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
APP_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
REPO_ROOT="$(cd "$APP_ROOT/.." && pwd)"
WORKSPACE_ROOT="$(cd "$REPO_ROOT/.." && pwd)"
OUT_TFCARD="$WORKSPACE_ROOT/out/v273_tfcard/apps/dsee_bench"
SDK_ROOT="${SDK_ROOT:-$HOME/snowsky_disc_sdk}"
WORK_DIR="$HOME/dsee_bench_build"

if [ ! -d "$SDK_ROOT/toolchain" ]; then
    echo "ERROR: SDK not found at $SDK_ROOT" >&2
    exit 1
fi

echo "==> Syncing dsee/ and dsee_bench/ into WSL filesystem: $WORK_DIR"
rm -rf "$WORK_DIR"
mkdir -p "$WORK_DIR/dsee" "$WORK_DIR/dsee_bench"
cp -r "$APP_ROOT/dsee/"* "$WORK_DIR/dsee/"
cp -r "$APP_ROOT/dsee_bench/"* "$WORK_DIR/dsee_bench/"
cp -f "$APP_ROOT/fbdev_disc.c" "$APP_ROOT/fbdev_msa.h" "$APP_ROOT/fbdev_msa.c" "$WORK_DIR/"
sed -i 's/\r$//' "$WORK_DIR/dsee_bench/Makefile" "$WORK_DIR/dsee_bench/build_dsee_bench.sh"

echo "==> Validating app.json and icon.png"
python3 -m json.tool "$WORK_DIR/dsee_bench/app.json" >/dev/null
ICON_SIZE=$(stat -c%s "$WORK_DIR/dsee_bench/icon.png")
if [ "$ICON_SIZE" -gt 262144 ]; then
    echo "ERROR: icon.png exceeds 256 KiB ($ICON_SIZE bytes)" >&2
    exit 1
fi
echo "app.json valid; icon.png = $ICON_SIZE bytes"

echo "==> Building and running host ASan/UBSan quick suite"
make -C "$WORK_DIR/dsee_bench" host-san
"$WORK_DIR/dsee_bench/build/dsee_bench_host_san" --cli --quick | tee "$WORK_DIR/host_san_report.txt"

echo "==> Building host -O2 CLI/WAV binary (quick + full)"
make -C "$WORK_DIR/dsee_bench" host
"$WORK_DIR/dsee_bench/build/dsee_bench_host" --cli --quick --out "$WORK_DIR/host_report.txt" >/dev/null
cat "$WORK_DIR/host_report.txt"
"$WORK_DIR/dsee_bench/build/dsee_bench_host" --cli --out "$WORK_DIR/host_full_report.txt" >/dev/null
echo "--- Host full report length ---"
wc -c "$WORK_DIR/host_full_report.txt"
cat "$WORK_DIR/host_full_report.txt"

echo "==> Preparing SDK glibc 2.28 compiler wrapper"
CC_OVERRIDE=()
TOOLCHAIN="$SDK_ROOT/toolchain/bin/mips-linux-gnu-"
if ! "${TOOLCHAIN}gcc" -x c -c -o /dev/null - <<<'int x;' 2>/dev/null; then
    echo "NOTE: Using system mipsel-linux-gnu-gcc with strict SDK glibc 2.28 sysroot (-nostdinc/-nostdlib)."
    SDK_TC="$SDK_ROOT/toolchain"
    SDK_INC="$SDK_TC/usr/mipsel-linux-gnu/include"
    SDK_LIB="$SDK_TC/usr/mipsel-linux-gnu/lib"
    GCCD="$(dirname "$(/usr/bin/mipsel-linux-gnu-gcc -print-libgcc-file-name)")"
    WRAP_DIR="$WORK_DIR/.cc_wrap"
    mkdir -p "$WRAP_DIR"
    cat > "$WRAP_DIR/mips-linux-gnu-gcc" <<EOF
#!/bin/sh
set -e
SDK_INC="$SDK_INC"
SDK_LIB="$SDK_LIB"
GCCD="$GCCD"

is_compile=0
for arg in "\$@"; do
    if [ "\$arg" = "-c" ]; then
        is_compile=1
        break
    fi
done

if [ "\$is_compile" -eq 1 ]; then
    exec /usr/bin/mipsel-linux-gnu-gcc \\
        -EL -march=mips32r2 -mhard-float -mfp64 \\
        -fno-stack-protector -U_FORTIFY_SOURCE \\
        -nostdinc -isystem "\$GCCD/include" -isystem "\$SDK_INC" \\
        "\$@"
fi

i=0
count=\$#
while [ "\$i" -lt "\$count" ]; do
    a="\$1"
    shift
    i=\$((i + 1))
    case "\$a" in
        -pthread|-lm|-ldl) continue ;;
    esac
    set -- "\$@" "\$a"
done

exec /usr/bin/mipsel-linux-gnu-gcc \\
    -EL -march=mips32r2 -mhard-float -mfp64 \\
    -nostdlib \\
    -Wl,-rpath-link,"\$SDK_LIB" \\
    "\$SDK_LIB/crt1.o" "\$SDK_LIB/crti.o" "\$GCCD/crtbegin.o" \\
    "\$@" \\
    -Wl,--as-needed -Wl,--start-group \\
    "\$SDK_LIB/libpthread.so.0" \\
    "\$SDK_LIB/libm.so.6" \\
    "\$SDK_LIB/libdl.so.2" \\
    "\$SDK_LIB/libc.so.6" \\
    "\$SDK_LIB/libc_nonshared.a" \\
    -L"\$GCCD" -lgcc "\$SDK_LIB/libgcc_s.so.1" \\
    -Wl,--end-group \\
    "\$GCCD/crtend.o" "\$SDK_LIB/crtn.o"
EOF
    chmod +x "$WRAP_DIR/mips-linux-gnu-gcc"
    ln -sf /usr/bin/mipsel-linux-gnu-readelf "$WRAP_DIR/mips-linux-gnu-readelf"
    TOOLCHAIN="$WRAP_DIR/mips-linux-gnu-"
    CC_OVERRIDE=(CROSS_COMPILE="$TOOLCHAIN")
fi

echo "==> Cross-compiling MIPS dsee_bench package"
make -C "$WORK_DIR/dsee_bench" SDK_ROOT="$SDK_ROOT" "${CC_OVERRIDE[@]}" package

ELF="$WORK_DIR/dsee_bench/build/dsee_bench"
echo "==> Verifying ELF binary, ISA/ASE flags & section sizes"
file "$ELF"
mipsel-linux-gnu-size "$ELF" || size "$ELF" || true
"${TOOLCHAIN}readelf" -h "$ELF" | grep Flags
"${TOOLCHAIN}readelf" -A "$ELF" | awk 'NR<=30'
"${TOOLCHAIN}readelf" -l "$ELF" | grep -E 'INTERP' -A1

echo "--- Verifying emitted MSA & madd4 instructions ---"
DIS_TMP="$WORK_DIR/dsee_bench_dis.txt"
mipsel-linux-gnu-objdump -d "$WORK_DIR/dsee_bench/build/msa_probe.o" > "$DIS_TMP"
for ins in 'fmadd\.w' 'fmadd\.d' 'fexupr\.d' 'mul_q\.w' 'shf\.w'; do
    cnt=$(grep -cE "\\b${ins}\\b" "$DIS_TMP" || true)
    echo "  msa_probe.o ${ins}: ${cnt}"
    if [ "$cnt" -eq 0 ]; then
        echo "FATAL: Missing expected MSA instruction ${ins} in msa_probe.o!" >&2
        exit 1
    fi
done
m4_cnt=$(mipsel-linux-gnu-objdump -d "$WORK_DIR/dsee_bench/build/madd4_probe.o" | grep -cE '\bmadd\.d\b' || true)
echo "  madd4_probe.o madd\\.d: ${m4_cnt}"
if [ "$m4_cnt" -eq 0 ]; then
    echo "FATAL: Missing expected madd.d instruction in madd4_probe.o!" >&2
    exit 1
fi
DM_DIS="$WORK_DIR/dsee_msa_dis.txt"
mipsel-linux-gnu-objdump -d "$WORK_DIR/dsee_bench/build/dsee/kern/common/dsee_msa.o" > "$DM_DIS"
for ins in 'fmul\.d' 'fadd\.d' 'fsub\.d' 'fexupr\.d' 'fexupl\.d' 'fexdo\.w' 'bclri\.d' 'fclt\.d' 'bseli\.b' 'insert\.w' 'copy_[su]\.w' 'ffint_s\.d' 'pckev\.w' 'ilvl\.w' 'shf\.w'; do
    cnt=$(grep -cE "\\b${ins}\\b" "$DM_DIS" || true)
    echo "  dsee_msa.o ${ins}: ${cnt}"
    if [ "$cnt" -eq 0 ]; then
        echo "FATAL: Missing expected MSA instruction ${ins} in dsee_msa.o!" >&2
        exit 1
    fi
done
for bad_ins in 'fmadd\.w' 'fmadd\.d'; do
    bcnt=$(grep -cE "\\b${bad_ins}\\b" "$DM_DIS" || true)
    echo "  dsee_msa.o ${bad_ins} (must be 0): ${bcnt}"
    if [ "$bcnt" -ne 0 ]; then
        echo "FATAL: Unexpected ${bad_ins} in pure 0-LSB dsee_msa.o!" >&2
        exit 1
    fi
done
fb_cnt=$(mipsel-linux-gnu-objdump -d "$WORK_DIR/dsee_bench/build/fbdev_msa.o" | grep -cE '\bshf\.w\b' || true)
echo "  fbdev_msa.o shf\\.w: ${fb_cnt}"
if [ "$fb_cnt" -eq 0 ]; then
    echo "FATAL: Missing expected shf.w instruction in fbdev_msa.o!" >&2
    exit 1
fi

echo "--- GLIBC versions ---"
"${TOOLCHAIN}readelf" -V "$ELF" | grep -oE 'GLIBC_[0-9]+\.[0-9]+' | sort -Vu
BAD_GLIBC=$("${TOOLCHAIN}readelf" -V "$ELF" | grep -oE 'GLIBC_[0-9]+\.[0-9]+' | awk -F_ '{split($2,a,"."); if (a[1] > 2 || (a[1] == 2 && a[2] > 29)) print $0}' | sort -u)
if [ -n "$BAD_GLIBC" ]; then
    echo "FATAL: Unsupported GLIBC version required: $BAD_GLIBC (firmware is GLIBC 2.29)" >&2
    exit 1
fi
echo "GLIBC Gate PASS (strictly <= 2.29)!"

echo "--- NEEDED & RPATH ---"
"${TOOLCHAIN}readelf" -d "$ELF" | grep -E 'NEEDED|RPATH|RUNPATH'
BAD_NEEDED=$("${TOOLCHAIN}readelf" -d "$ELF" | grep '(NEEDED)' | sed -n 's/.*\[\(.*\)\].*/\1/p' | grep -vxE 'libdisc_hw\.so\.1|libtinyalsa\.so\.1|libpthread\.so\.0|libm\.so\.6|libdl\.so\.2|libc\.so\.6' || true)
if [ -n "$BAD_NEEDED" ]; then
    echo "FATAL: Unsupported DT_NEEDED library: $BAD_NEEDED" >&2
    exit 1
fi
echo "DT_NEEDED Gate PASS!"

echo "==> Smoke-running MSA kernels standalone (-mnan=2008) under qemu-mipsel-static -cpu P5600"
P5600_BIN="$WORK_DIR/msa_p5600_selftest"
mipsel-linux-gnu-gcc -EL -march=mips32r5 -mmsa -mhard-float -mfp64 -mnan=2008 -O2 -fno-tree-vectorize -ffp-contract=off \
    -mno-abicalls -fno-pic -no-pie -nostdlib -fno-builtin -Wl,-e,_start \
    -DMSA_P5600_SELFTEST -Wall -Wextra -Werror \
    -I"$WORK_DIR/dsee_bench" -I"$WORK_DIR/dsee/kern/common" \
    "$WORK_DIR/dsee_bench/msa_probe.c" -o "$P5600_BIN"
qemu-mipsel-static -cpu P5600 "$P5600_BIN"
echo "MSA P5600 selftest: PASS (int, fmadd.w, fmadd.d 0-ULP, mac8_f64_muladd 0-ULP, biquad_v2f64 0-ULP+NaN+flush, fb_copy, fb_rot180)!"

echo "==> Smoke-running Stage 2A+3 dsee_msa + fbdev_msa selftest under qemu-mipsel-static -cpu P5600"
DSEE_P5600_BIN="$WORK_DIR/dsee_msa_p5600_selftest"
mipsel-linux-gnu-gcc -EL -march=mips32r5 -mmsa -mhard-float -mfp64 -mnan=2008 -O2 -fno-tree-vectorize -ffp-contract=off \
    -mno-abicalls -fno-pic -no-pie -nostdlib -fno-builtin -Wl,-e,_start \
    -DDSEE_MSA_SELFTEST -Wall -Wextra -Werror \
    -I"$WORK_DIR" -I"$WORK_DIR/dsee/kern/common" \
    "$WORK_DIR/dsee_bench/dsee_msa_selftest.c" \
    "$WORK_DIR/dsee/kern/common/dsee_msa.c" \
    "$WORK_DIR/fbdev_msa.c" -o "$DSEE_P5600_BIN"
qemu-mipsel-static -cpu P5600 "$DSEE_P5600_BIN"
echo "Stage 2A+3 P5600 selftest: PASS (biquad secs=1..5 0-ULP+NaN, HEQ 44k/192k/wrap/alias 0-LSB+state, envelope_ms 0-ULP, cvt 0-LSB, fbdev_msa copy+rot180)!"

echo "==> Smoke-running MIPS CLI binary under qemu-mipsel-static -cpu XBurstR2 (--cli --quick)"
echo "    NOTE: QEMU 8.2.2 XBurstR2 silently NOPs 0x78xxxxxx MSA opcodes; MSA kernels verified above on P5600."
make -C "$WORK_DIR/dsee_bench" SDK_ROOT="$SDK_ROOT" "${CC_OVERRIDE[@]}" mips-cli
MIPS_CLI="$WORK_DIR/dsee_bench/build/dsee_bench_mips_cli"
QEMU_SYSROOT="$SDK_ROOT/toolchain/usr/mipsel-linux-gnu"
QEMU_LD="$QEMU_SYSROOT/lib/ld-2.28.so"
if [ ! -e "$QEMU_LD" ]; then
    QEMU_LD="$QEMU_SYSROOT/lib/ld.so.1"
fi
qemu-mipsel-static -cpu XBurstR2 "$QEMU_LD" --library-path "$QEMU_SYSROOT/lib" \
    "$MIPS_CLI" --cli --quick --out "$WORK_DIR/mips_report.txt" >/dev/null || true
if [ -s "$WORK_DIR/mips_report.txt" ]; then
    cat "$WORK_DIR/mips_report.txt"
    echo "--- Checking MADD4 probe under QEMU XBurstR2 ---"
    grep -q "MADD4 Probe: PASS" "$WORK_DIR/mips_report.txt" || { echo "FATAL: MADD4 Probe did not PASS under QEMU XBurstR2!" >&2; exit 1; }
    echo "MADD4 Probe: PASS"
    echo "--- Checksum & Delay comparison (host vs MIPS qemu) ---"
    grep -oE "CHK : .*|chk=[0-9a-f]+|peak=.*" "$WORK_DIR/host_report.txt" > "$WORK_DIR/cmp_host.txt"
    grep -oE "CHK : .*|chk=[0-9a-f]+|peak=.*" "$WORK_DIR/mips_report.txt" > "$WORK_DIR/cmp_mips.txt"
    diff -u "$WORK_DIR/cmp_host.txt" "$WORK_DIR/cmp_mips.txt" && echo "MIPS vs x86_64 CHECKSUM & DELAY: IDENTICAL!"
else
    echo "WARN: qemu-mipsel-static did not produce mips_report.txt" >&2
    exit 1
fi

echo "==> Copying package to $OUT_TFCARD"
rm -rf "$OUT_TFCARD"
mkdir -p "$OUT_TFCARD"
cp -a "$WORK_DIR/dsee_bench/build/tfcard/apps/dsee_bench/"* "$OUT_TFCARD/"
chmod 0755 "$OUT_TFCARD/dsee_bench" "$OUT_TFCARD/libdisc_hw.so.1"

echo "==> Done: $OUT_TFCARD"
ls -lh "$OUT_TFCARD"
