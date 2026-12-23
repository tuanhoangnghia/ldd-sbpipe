#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# run_tests.sh - chay toan bo bo test cua sbpipe (can quyen root).
#
#   sudo ./run_tests.sh [-m duong_dan/sbpipe.ko] [-t giay_stress] [-o thu_muc_log]
#
# Ma thoat 0 khi moi test deu DAT. Moi test chay voi gioi han thoi gian; trong khi
# chay, dmesg duoc theo doi: bat ky oops/BUG/WARNING/canh bao debug nao trong
# khoang thoi gian cua mot test deu lam test do KHONG DAT.

set -u
HERE=$(cd "$(dirname "$0")" && pwd)
KO="$HERE/../sbpipe.ko"
STRESS_SECS=60
OUTDIR="$HERE/results"

while getopts "m:t:o:" opt; do
    case $opt in
        m) KO=$OPTARG ;;
        t) STRESS_SECS=$OPTARG ;;
        o) OUTDIR=$OPTARG ;;
        *) echo "dung: $0 [-m sbpipe.ko] [-t giay] [-o thu_muc]"; exit 2 ;;
    esac
done

if [ "$(id -u)" != 0 ]; then
    echo "can chay bang root (sudo)"; exit 2
fi
for b in sbtest sbstress; do
    [ -x "$HERE/$b" ] || make -s -C "$HERE" >/dev/null || exit 2
done

mkdir -p "$OUTDIR"
STAMP=$(date +%Y%m%d-%H%M%S)
LOG="$OUTDIR/test-$STAMP.log"
DMESG_LOG="$OUTDIR/dmesg-$STAMP.log"
exec > >(tee "$LOG") 2>&1

SBTEST="$HERE/sbtest"
SBSTRESS="$HERE/sbstress"
RUN_ID="run-$STAMP"
# mau dong dmesg bi coi la loi
BAD_RE='Oops|BUG:|WARNING:|Call Trace|general protection|KASAN|UBSAN|kernel BUG|circular locking|possible recursive locking|inconsistent lock state|lock held when returning|INFO: task .* blocked|soft lockup|hard LOCKUP|rcu_sched self-detected|RCU stall|scheduling while atomic|sleeping function called from invalid context|DEBUG_LOCKS_WARN_ON|list_add corruption|list_del corruption'

PASS=0; FAIL=0
declare -a RESULTS

kmsg() { echo "sbpipe-test: $*" > /dev/kmsg; }

# cac dong dmesg tu "sbpipe-test: BEGIN <id>" den "sbpipe-test: END <id>" (hoac het)
dmesg_since() {
    dmesg | awk -v b="sbpipe-test: BEGIN $1" -v e="sbpipe-test: END $1" '
        function ends(s, t) { return length(s) >= length(t) && substr(s, length(s) - length(t) + 1) == t }
        ends($0, b) {f = 1} f {print} f && ends($0, e) {exit}'
}

cap_now() { cat /sys/module/sbpipe/parameters/capacity 2>/dev/null || echo 0; }

load() {    # load [tham_so...]
    rmmod sbpipe 2>/dev/null
    insmod "$KO" "$@" || return 1
    udevadm settle 2>/dev/null
    for _ in $(seq 50); do [ -c /dev/sbpipe0 ] && [ -c /dev/sbpipe1 ] && return 0; sleep 0.1; done
    return 1
}

# run_test <ID> <yeu cau dac ta> <mo ta> <timeout giay> lenh...
run_test() {
    local id=$1 req=$2 desc=$3 tmo=$4; shift 4
    local rc bad t0 t1 verdict
    echo
    echo "=== [$id] $desc  ($req)"
    kmsg "BEGIN $RUN_ID/$id"
    t0=$(date +%s.%N)
    if [ "$(type -t "$1")" = function ]; then
        "$@"                                   # test viet bang shell
    else
        timeout -s KILL "$tmo" "$@"            # chuong trinh C, bi kill neu treo
    fi
    rc=$?
    t1=$(date +%s.%N)
    kmsg "END $RUN_ID/$id"
    [ $rc = 137 ] && echo "  FAIL: qua thoi gian ${tmo} s, bi kill (treo)"
    bad=$(dmesg_since "$RUN_ID/$id" | grep -E "$BAD_RE")
    if [ -n "$bad" ]; then
        echo "  FAIL: dmesg co canh bao trong luc chay test:"
        echo "$bad" | head -20 | sed 's/^/    /'
    fi
    if [ $rc = 0 ] && [ -z "$bad" ]; then verdict=DAT; PASS=$((PASS+1)); else verdict="KHONG DAT"; FAIL=$((FAIL+1)); fi
    printf -- "--- [%s] %s (rc=%d, %.1f s)\n" "$id" "$verdict" "$rc" "$(awk -v a="$t0" -v b="$t1" 'BEGIN{print b-a}')"
    RESULTS+=("$(printf '%-4s %-10s %s' "$id" "$verdict" "$desc")")
}

# ---------------- cac test o muc shell ----------------

t01_nodes() {
    local major ok=0 n
    [ -e /sys/module/sbpipe ] && { echo "  FAIL: module da nap truoc khi test"; return 1; }
    ls /dev/sbpipe* >/dev/null 2>&1 && { echo "  FAIL: /dev/sbpipe* da co truoc khi nap module"; return 1; }
    echo "  ok:   truoc khi nap: chua co module, chua co /dev/sbpipe*"
    load || { echo "  FAIL: insmod"; return 1; }
    echo "  ok:   insmod thanh cong"
    major=$(awk '$2=="sbpipe"{print $1}' /proc/devices)
    [ -n "$major" ] && echo "  ok:   /proc/devices: sbpipe major=$major (cap phat dong)" || { echo "  FAIL: khong co sbpipe trong /proc/devices"; ok=1; }
    for n in 0 1; do
        if [ -c /dev/sbpipe$n ]; then
            echo "  ok:   $(ls -l /dev/sbpipe$n)"
            [ "$(stat -c %t /dev/sbpipe$n)" = "$(printf %x "$major")" ] && [ "$(stat -c %T /dev/sbpipe$n)" = "$n" ] \
                && echo "  ok:   /dev/sbpipe$n = ($major,$n)" || { echo "  FAIL: so major/minor sai"; ok=1; }
        else
            echo "  FAIL: khong co /dev/sbpipe$n"; ok=1
        fi
        [ -e /sys/class/sbpipe/sbpipe$n ] && echo "  ok:   /sys/class/sbpipe/sbpipe$n: $(cat /sys/class/sbpipe/sbpipe$n/dev)" \
            || { echo "  FAIL: thieu /sys/class/sbpipe/sbpipe$n"; ok=1; }
    done
    return $ok
}

t02_capacity() {
    echo "  -- nap mac dinh (khong tham so)"
    load || { echo "  FAIL: insmod"; return 1; }
    "$SBTEST" -c 4096 capacity || return 1
    echo "  -- nap lai voi capacity=1000"
    load capacity=1000 || { echo "  FAIL: insmod capacity=1000"; return 1; }
    "$SBTEST" -c 1000 capacity || return 1
    echo "  -- capacity=10 (< 64, khong du cho mot lan ghi nguyen tu) phai bi tu choi"
    rmmod sbpipe
    if insmod "$KO" capacity=10 2>/tmp/sbpipe_insmod.err; then
        echo "  FAIL: insmod capacity=10 thanh cong"; rmmod sbpipe; return 1
    fi
    echo "  ok:   insmod capacity=10: $(cat /tmp/sbpipe_insmod.err)"
    dmesg | grep "sbpipe: capacity=10" | tail -1 | sed 's/^/  ok:   dmesg: /'
    load || return 1
    echo "  ok:   nap lai mac dinh, capacity=$(cap_now)"
}

t20_rmmod() {
    local ok=0 out leaks
    exec 7<>/dev/sbpipe0                       # giu mot file dang mo
    echo "  ok:   mo /dev/sbpipe0 (fd 7), refcnt=$(cat /sys/module/sbpipe/refcnt)"
    if out=$(rmmod sbpipe 2>&1); then
        echo "  FAIL: rmmod thanh cong trong khi file con mo"; ok=1
    else
        echo "  ok:   rmmod bi tu choi: $out"
    fi
    lsmod | grep -q '^sbpipe' && echo "  ok:   module van con trong lsmod" || ok=1
    exec 7>&-
    echo "  ok:   dong fd 7, refcnt=$(cat /sys/module/sbpipe/refcnt)"
    if out=$(rmmod sbpipe 2>&1); then echo "  ok:   rmmod thanh cong"; else echo "  FAIL: rmmod: $out"; ok=1; fi
    sleep 0.5
    lsmod | grep -q '^sbpipe' && { echo "  FAIL: con trong lsmod"; ok=1; } || echo "  ok:   khong con trong lsmod"
    [ -e /sys/module/sbpipe ] && { echo "  FAIL: con /sys/module/sbpipe"; ok=1; } || echo "  ok:   khong con /sys/module/sbpipe"
    ls /dev/sbpipe* >/dev/null 2>&1 && { echo "  FAIL: con /dev/sbpipe*"; ok=1; } || echo "  ok:   khong con /dev/sbpipe0, /dev/sbpipe1"
    [ -e /sys/class/sbpipe ] && { echo "  FAIL: con /sys/class/sbpipe"; ok=1; } || echo "  ok:   khong con /sys/class/sbpipe"
    grep -qw sbpipe /proc/devices && { echo "  FAIL: con trong /proc/devices"; ok=1; } || echo "  ok:   major da duoc tra lai (khong con trong /proc/devices)"
    if [ -w /sys/kernel/debug/kmemleak ]; then
        echo scan > /sys/kernel/debug/kmemleak; sleep 6; echo scan > /sys/kernel/debug/kmemleak
        # Module da go nen kernel khong con in ten [sbpipe] trong backtrace, chi in dia chi
        # tho 0xffffffffc0...: vung nho nao co dong nhu vay la do module da go cap phat.
        # (kmemleak da duoc clear o dau lan chay)
        leaks=$(grep -cE '^ +0x[0-9a-f]+$|\[sbpipe\]' /sys/kernel/debug/kmemleak)
        if [ "$leaks" -ne 0 ]; then
            echo "  FAIL: kmemleak bao ro ri bo nho tu sbpipe:"; head -40 /sys/kernel/debug/kmemleak; ok=1
        else
            echo "  ok:   kmemleak: khong co vung nho nao cua sbpipe bi ro ri"
        fi
    fi
    return $ok
}

t21_dmesg() {
    local bad taint
    bad=$(dmesg_since "$RUN_ID" | grep -E "$BAD_RE")
    if [ -n "$bad" ]; then echo "  FAIL: dmesg trong ca lan chay co canh bao:"; echo "$bad" | head -30; return 1; fi
    echo "  ok:   dmesg tu dau lan chay ($RUN_ID) khong co Oops/BUG/WARNING/lockdep/KASAN/hung task"
    taint=$(cat /proc/sys/kernel/tainted)
    # bit 4096 (O) = module ngoai cay nguon, la binh thuong; cac bit con lai phai bang 0
    if [ $((taint & ~4096)) -ne 0 ]; then echo "  FAIL: kernel tainted=$taint"; return 1; fi
    echo "  ok:   /proc/sys/kernel/tainted=$taint (chi co co O: module ngoai cay nguon)"
    local dl
    dl=$(awk '/debug_locks:/{print $2}' /proc/lockdep_stats 2>/dev/null)
    if [ -n "$dl" ]; then
        [ "$dl" = 1 ] || { echo "  FAIL: debug_locks=$dl: lockdep da phat hien loi va tu tat"; return 1; }
        echo "  ok:   /proc/lockdep_stats: debug_locks=1 (lockdep van bat, khong phat hien loi khoa)"
    fi
}

# ---------------- chay ----------------

echo "sbpipe test suite - $(date '+%Y-%m-%d %H:%M:%S')"
echo "kernel : $(uname -r) ($(uname -m)), CPU: $(nproc)"
echo "module : $KO"
echo "         sha256 $(sha256sum "$KO" | cut -c1-16), $(modinfo -F description "$KO")"
echo "debug  : $(zcat /proc/config.gz 2>/dev/null | grep -E '^CONFIG_(PROVE_LOCKING|DEBUG_ATOMIC_SLEEP|KASAN|DEBUG_KMEMLEAK)=y' | tr '\n' ' ')"

if [ -w /sys/kernel/debug/kmemleak ]; then
    echo scan > /sys/kernel/debug/kmemleak; echo clear > /sys/kernel/debug/kmemleak
fi
kmsg "BEGIN $RUN_ID"
rmmod sbpipe 2>/dev/null                   # T01 bat dau khi module chua nap

run_test T01 "Cau truc 1,2"       "nap module, tu tao /dev/sbpipe0 va /dev/sbpipe1"   20  t01_nodes
run_test T02 "Cau truc 3"         "capacity: mac dinh 4096, tham so, gia tri sai"     60  t02_capacity
CAP=$(cap_now)
run_test T03 "Cau truc 3"         "hai thiet bi khong dung chung trang thai"          20  "$SBTEST" -c "$CAP" independent
run_test T04 "Cau truc 4"         "stream_open: lseek/pread/pwrite -> ESPIPE"         20  "$SBTEST" -c "$CAP" espipe
run_test T05 "Hanh vi 1"          "read() co du lieu: toi da n byte, cu truoc, xoa"   20  "$SBTEST" -c "$CAP" read_fifo
run_test T06 "Hanh vi 1,4,6,10"   "so sanh voi mo hinh ring buffer (200000 thao tac)" 120 "$SBTEST" -c "$CAP" ring_model
run_test T07 "Hanh vi 2"          "read() ngu khi rong va con writer"                 20  "$SBTEST" -c "$CAP" read_block
run_test T08 "Hanh vi 3"          "read() tra ve 0 khi rong va het writer"            20  "$SBTEST" -c "$CAP" read_eof
run_test T09 "Hanh vi 4"          "write() luu nhieu nhat co the, tra ve so byte"     20  "$SBTEST" -c "$CAP" write_partial
run_test T10 "Hanh vi 5"          "write() ngu khi day den khi co cho"                20  "$SBTEST" -c "$CAP" write_block
run_test T11 "Hanh vi 6"          "write() <= 64 byte luu tron mot lan"               20  "$SBTEST" -c "$CAP" atomic64
run_test T12 "Hanh vi 7"          "O_NONBLOCK -> EAGAIN"                              20  "$SBTEST" -c "$CAP" nonblock
run_test T13 "Hanh vi 8"          "tin hieu khi dang ngu -> -ERESTARTSYS"             20  "$SBTEST" -c "$CAP" signal
run_test T14 "Hanh vi 9"          "con tro user sai -> EFAULT, buffer khong doi"      20  "$SBTEST" -c "$CAP" efault
run_test T15 "Hanh vi 10"         "poll(): POLLIN/POLLOUT dung trang thai, danh thuc" 20  "$SBTEST" -c "$CAP" poll
run_test T16 "Dung dan 2"         "nha lock truoc khi ngu (phia danh thuc vao duoc)"  20  "$SBTEST" -c "$CAP" nolockhold
run_test T17 "Dung dan 1; HV 6"   "stress 4 luong ghi + 4 luong doc, ${STRESS_SECS} s" $((STRESS_SECS + 60)) \
         "$SBSTRESS" -d /dev/sbpipe0 -w 4 -r 4 -t "$STRESS_SECS" -s 60
run_test T18 "Dung dan 1"         "stress 4 tien trinh ghi + 4 tien trinh doc, 20 s"  80  \
         "$SBSTRESS" -d /dev/sbpipe1 -w 4 -r 4 -t 20 -s 52 -p
run_test T19 "Hanh vi 6; DD 1"    "stress ghi 16..64 byte xen ke, kiem tra khong tron" 80 \
         "$SBSTRESS" -d /dev/sbpipe0 -w 4 -r 1 -t 20 -m var
run_test T20 "Hanh vi 11"         "rmmod khi con file mo; go sach sau khi dong"       60  t20_rmmod
run_test T21 "Dung dan 2,3"       "dmesg/taint ca lan chay: khong oops/BUG/WARNING"   20  t21_dmesg

kmsg "END $RUN_ID"
dmesg_since "$RUN_ID" > "$DMESG_LOG"

echo
echo "================ TONG KET ================"
for r in "${RESULTS[@]}"; do echo "$r"; done
echo "------------------------------------------"
echo "DAT: $PASS / $((PASS + FAIL))   KHONG DAT: $FAIL"
echo "log  : $LOG"
echo "dmesg: $DMESG_LOG"
[ $FAIL -eq 0 ]
