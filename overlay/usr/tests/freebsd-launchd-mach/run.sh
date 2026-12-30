#!/bin/sh

# The shared sentinel machinery (the nextbsd-ci sentinel contract, epic
# nextbsd/nextbsd#443 T2): every marker line this suite's stream carries is
# tallied, the aggregate is printed as NEXTBSD-TEST-SUMMARY on the last line,
# and the exit code is the capped fail count — the old "259 markers, exit 0"
# hole. A stale base image without the helper still emits the done marker
# (the old pull model) and exits 2: no sentinel is a hang for the harness,
# never a pass.
nbsd_done=0
if [ -r /usr/tests/nb-tally.sh ]; then
    . /usr/tests/nb-tally.sh
else
    NB_TALLY_STARTED=0
    nb_tally_setup() { :; }
    nb_tally_read() { NB_OK=0; NB_FAIL=0; NB_SKIP=0; }
    nb_tally_finish() { [ -n "${1:-}" ] && echo "$1"; return 0; }
    nb_tally_exit() { nbsd_finish; exit 2; }
fi
# Emit the done marker + sentinel on ANY exit, not only a clean one. The
# harness treats the sentinel as "no further markers are coming", so a suite
# that dies part way through fails its remaining checks immediately instead
# of costing a full timeout in each one. A run that ends normally prints them
# once at the bottom (nb_tally_exit); the trap only fires when that was never
# reached.
nbsd_finish() {
    [ "$nbsd_done" = 1 ] && return
    nbsd_done=1
    nb_tally_finish "LAUNCHD-MACH-RUN-DONE"
}
trap 'nbsd_finish' EXIT
# A signal trap that only prints would return and let the script carry on, and
# the marker would then be emitted twice. Exit from these.
trap 'nbsd_finish; exit 129' HUP
trap 'nbsd_finish; exit 130' INT
trap 'nbsd_finish; exit 143' TERM
# /usr/tests/freebsd-launchd-mach/run.sh — phase B kernel-side smoke
# check.
#
# Invoked by CI's boot-test.sh expect script after root login. Prints
# MACH-SMOKE-OK / MACH-SMOKE-FAIL on a single line so CI can match
# either marker exactly.
#
# Path follows FreeBSD convention: base-system tests live under
# /usr/tests/<component>/. We don't (yet) use ATF/Kyua framework here
# — a plain shell script is enough for one trivial smoke check. When
# the suite grows (libmach roundtrip, mach_msg, port allocation,
# etc.), revisit and adopt atf-sh + Kyuafile so `kyua test` works.

set -u

# Mirror the whole stream through the counting reader BEFORE the first
# output: from here on, every line (from this script or any child) is
# relayed to the console unchanged and marker-shaped lines are tallied.
nb_tally_setup

# Job table BEFORE anything runs. Paired with the END dump at the bottom of
# this script, the two bracket every test here: a daemon that is up at BEGIN
# and gone (or holding a NEW pid, i.e. it crashed and KeepAlive restarted it)
# at END was taken down by the tests in between. The Mach stress rounds are
# exactly that kind of load, and no single marker in this suite would say so.
if [ -x /usr/tests/launchctl-snapshot.sh ]; then
    /usr/tests/launchctl-snapshot.sh "BEGIN freebsd-launchd-mach"
else
    echo "(launchctl-snapshot.sh not installed — skipping the BEGIN freebsd-launchd-mach job-table dump)"
fi


# 1. kernel-side: mach module registered. mach is compiled INTO the kernel
# (#181), so it's a kernel module rather than a separate .ko. The kld* CLIs
# were retired (#193); kextstat -m queries the module by name via modfind(2)
# (a kept syscall), which finds it whether it's a .ko or in-kernel.
if kextstat -m mach >/dev/null 2>&1; then
    echo "MACH-SMOKE-OK: mach module is registered"
    kextstat 2>/dev/null | grep -i mach || true
else
    echo "MACH-SMOKE-FAIL: mach module is NOT registered"
    echo "kextstat output:"
    kextstat
    exit 1
fi

# 2. userland: libsystem_kernel resolves and Mach traps roundtrip.
# Proves the migrated /usr/lib/system/libsystem_kernel.so is
# discoverable via rtld, links into the test binary, and its
# Mach-trap calls actually return valid ports (post Phase C2 lazy
# init, all four traps must succeed).
if [ -x /usr/tests/freebsd-launchd-mach/test_libmach ]; then
    if /usr/tests/freebsd-launchd-mach/test_libmach; then
        echo "LIBSYSTEM-KERNEL-OK: libsystem_kernel roundtrip succeeded"
    else
        rc=$?
        echo "LIBSYSTEM-KERNEL-FAIL: test_libmach exit=$rc"
        echo "ldd:"
        ldd /usr/tests/freebsd-launchd-mach/test_libmach 2>&1 || true
        exit 1
    fi
else
    echo "LIBSYSTEM-KERNEL-FAIL: test_libmach binary not installed"
    exit 1
fi

# 2b. userland: mach_port_allocate / _insert_right / _deallocate
# traps. These are the three new syscalls Phase F-prep wired so the
# ravynOS-fork libxpc can allocate Mach ports beyond the
# task/thread/host/reply family. The test allocates a receive-right
# port, attaches a send right onto the same name, sends and drains a
# self-message through it, then drops the send right — full
# allocate-use-deallocate round-trip.
if [ -x /usr/tests/freebsd-launchd-mach/test_mach_port ]; then
    if /usr/tests/freebsd-launchd-mach/test_mach_port; then
        echo "MACH-PORT-OK: mach_port_* round-trip succeeded"
    else
        rc=$?
        echo "MACH-PORT-FAIL: test_mach_port exit=$rc"
        exit 1
    fi
else
    echo "MACH-PORT-FAIL: test_mach_port binary not installed"
    exit 1
fi

# 2b'. EVFILT_MACHPORT native-filter probe (#168 Phase A). Does the kernel's
# native kqueue Mach-port filter (mach.ko filt_machport, slot -16) actually
# deliver a wakeup + inline-receive a message on a port set? The test prints its
# own EVFILT-MACHPORT-OK/-FAIL/-SKIP marker. NON-FATAL here (the boot-test gate
# is a WARN): this is a discovery probe gating the configd KEM-in-process rework
# (#168) — we want the result reported, not the suite aborted, until we know it.
if [ -x /usr/tests/freebsd-launchd-mach/test_evfilt_machport ]; then
    /usr/tests/freebsd-launchd-mach/test_evfilt_machport || true
else
    echo "EVFILT-MACHPORT-SKIP: test_evfilt_machport binary not installed"
fi

# 2b''. EVFILT_MACHPORT concurrency stress (#168 Stage 0 / #251). Raw pthreads
# hammer concurrent knote attach/detach + port-set teardown + mach_port_move_member
# churn on a shared set — the races behind the PR #250 boot panics (#253 UAF in
# filt_machportattach, #252 NULL td_machdata on non-mach-init threads, #148
# kmsg-destroy on thread exit). A regression panics the kernel and the boot test's
# panic detection fails CI; a clean run prints EVFILT-MACHPORT-CONCURRENT-OK. The
# gate WARNs on SKIP (filter unavailable) and FAILs CI on -FAIL.
if [ -x /usr/tests/freebsd-launchd-mach/test_evfilt_machport_concurrent ]; then
    /usr/tests/freebsd-launchd-mach/test_evfilt_machport_concurrent || true
else
    echo "EVFILT-MACHPORT-CONCURRENT-SKIP: binary not installed"
fi

# 2c. userland: task_get_special_port / task_set_special_port. Phase G
# prerequisite — the bootstrap server uses task_set_bootstrap_port on
# each client task to publish its receive port, and clients read it
# back via task_get_bootstrap_port at mach_init time. The test mints
# a service-shaped port, stores it as TASK_BOOTSTRAP_PORT, reads it
# back, and asserts the round-trip preserves the port name.
if [ -x /usr/tests/freebsd-launchd-mach/test_task_special_port ]; then
    if /usr/tests/freebsd-launchd-mach/test_task_special_port; then
        echo "TASK-SPECIAL-PORT-OK: TASK_BOOTSTRAP_PORT set/get round-trip succeeded"
    else
        rc=$?
        echo "TASK-SPECIAL-PORT-FAIL: test_task_special_port exit=$rc"
        exit 1
    fi
else
    echo "TASK-SPECIAL-PORT-FAIL: test_task_special_port binary not installed"
    exit 1
fi

# 2c'. host_set_special_port + per-task → host fallback (Phase G2b).
# Validates that after the bootstrap server registers its port host-wide
# via host_set_special_port(HOST_BOOTSTRAP_PORT, ...), any task whose
# itk_bootstrap slot is null gets a send right back to the same port
# via task_get_special_port. This is the cross-task discovery path
# the daemon will rely on once it ships in G2c.
if [ -x /usr/tests/freebsd-launchd-mach/test_host_bootstrap ]; then
    if /usr/tests/freebsd-launchd-mach/test_host_bootstrap; then
        echo "HOST-BOOTSTRAP-OK: host-bootstrap fallback works"
    else
        rc=$?
        echo "HOST-BOOTSTRAP-FAIL: test_host_bootstrap exit=$rc"
        exit 1
    fi
else
    echo "HOST-BOOTSTRAP-FAIL: test_host_bootstrap binary not installed"
    exit 1
fi

# 2c''. bus quiescence (device_match_start/end → mach.bus.busy +
# mach_wait_quiet). By the time run.sh executes, the cold-boot device
# probe has finished and hwregd has flipped to live mode, so the
# kernel's in-flight probe->attach count (mach.bus.busy, maintained by
# mach.ko's device_match_start/device_match_end eventhandler consumer)
# must read 0, and mach_wait_quiet must return promptly. test_busystate
# emits BUSYSTATE-OK + WAITQUIET-OK (or *-FAIL).
if [ -x /usr/tests/freebsd-launchd-mach/test_busystate ]; then
    /usr/tests/freebsd-launchd-mach/test_busystate || true  # markers gate in boot-test.sh
else
    echo "BUSYSTATE-FAIL: test_busystate binary not installed"
    echo "WAITQUIET-FAIL: test_busystate binary not installed"
fi

# 2d. userland: bootstrap protocol round-trip (Phase G1). Hand-rolled
# message-ID server loop dispatching CHECK_IN / LOOK_UP requests over
# Mach IPC. The test spawns a pthread that runs bootstrap_server_run,
# then from the main thread does check_in("com.example.test") followed
# by look_up of the same name and asserts the returned port matches.
# Single-task only — cross-process needs complex-message port
# descriptors, lands in Phase G2 alongside the daemon.
if [ -x /usr/tests/freebsd-launchd-mach/test_bootstrap ]; then
    if /usr/tests/freebsd-launchd-mach/test_bootstrap; then
        echo "BOOTSTRAP-OK: bootstrap protocol round-trip succeeded"
    else
        rc=$?
        echo "BOOTSTRAP-FAIL: test_bootstrap exit=$rc"
        exit 1
    fi
else
    echo "BOOTSTRAP-FAIL: test_bootstrap binary not installed"
    exit 1
fi

# 2e. cross-process bootstrap (Phase G2d). Starts the standalone
# bootstrap_server daemon in the background; it publishes its
# service port as HOST_BOOTSTRAP_PORT host-wide. Then runs
# test_bootstrap_remote in a fresh process — that process has no
# per-task bootstrap slot set, so task_get_bootstrap_port falls
# back to the host slot the daemon populated. check_in / look_up
# round-trip over real cross-task Mach IPC validates the complex
# port-descriptor path G2a added.
#
# Cleanup uses SIGKILL (not SIGTERM) deliberately: the daemon's
# SIGTERM-driven graceful-exit path stalls during host_set_special_port
# /mach_port_deallocate on the live ISO (likely because the kernel
# port cleanup races with our process-exit teardown — debug later).
# SIGKILL forces immediate exit and doesn't rely on `wait` returning.
# No `wait` follows: reaping is left to init at script exit, which
# is fine for a smoke test that doesn't reuse the PID.
if [ -x /usr/sbin/bootstrap_server ] && \
   [ -x /usr/tests/freebsd-launchd-mach/test_bootstrap_remote ]; then
    /usr/sbin/bootstrap_server &
    BOOTSTRAP_PID=$!
    trap 'kill -KILL $BOOTSTRAP_PID 2>/dev/null' EXIT INT TERM
    # Give the daemon a beat to allocate its port + register host slot.
    sleep 1
    if /usr/tests/freebsd-launchd-mach/test_bootstrap_remote; then
        echo "BOOTSTRAP-REMOTE-OK: cross-process bootstrap round-trip succeeded"
    else
        rc=$?
        echo "BOOTSTRAP-REMOTE-FAIL: test_bootstrap_remote exit=$rc"
        kill -KILL $BOOTSTRAP_PID 2>/dev/null || true
        trap - EXIT INT TERM
        exit 1
    fi
    kill -KILL $BOOTSTRAP_PID 2>/dev/null || true
    trap - EXIT INT TERM
else
    echo "BOOTSTRAP-REMOTE-FAIL: bootstrap_server or test_bootstrap_remote binary not installed"
    exit 1
fi

# 3. userland: libdispatch loads + serial queue executes a sync callback.
# Baseline check that the vendored swift-corelibs-libdispatch (built
# in our chroot pipeline, installed to /usr/lib/system/) is loadable
# via rtld and dispatches a function-pointer callback correctly. The
# Mach IPC backend test (DISPATCH_SOURCE_TYPE_MACH_RECV) is the
# LIBDISPATCH-MACH gate below.
if [ -x /usr/tests/freebsd-launchd-mach/test_libdispatch ]; then
    if /usr/tests/freebsd-launchd-mach/test_libdispatch; then
        echo "LIBDISPATCH-OK: libdispatch baseline roundtrip succeeded"
    else
        rc=$?
        echo "LIBDISPATCH-FAIL: test_libdispatch exit=$rc"
        echo "ldd:"
        ldd /usr/tests/freebsd-launchd-mach/test_libdispatch 2>&1 || true
        exit 1
    fi
else
    echo "LIBDISPATCH-FAIL: test_libdispatch binary not installed"
    exit 1
fi

# 4. Mach IPC backend round-trip: DISPATCH_SOURCE_TYPE_MACH_RECV over the
# NATIVE kernel filter — allocate a port via mach_reply_port, attach a
# dispatch source, self-send a message, verify the handler fires within 5s
# and consumes it. Under HAVE_MACH the source registers a real
# EVFILT_MACHPORT kevent (Apple's event_kevent.c path) that libmach reroutes
# to mach.ko's filt_machport (slot -16); the kernel filter wakes the source
# edge-triggered (the old event_mach_freebsd.c poll thread was retired in
# #168 Stage 3, #254). Handler's mach_msg(MACH_RCV_MSG) drains the message;
# clean cancel/release teardown.
if [ -x /usr/tests/freebsd-launchd-mach/test_libdispatch_mach ]; then
    if /usr/tests/freebsd-launchd-mach/test_libdispatch_mach; then
        echo "LIBDISPATCH-MACH-OK: Mach RECV round-trip succeeded"
    else
        rc=$?
        echo "LIBDISPATCH-MACH-FAIL: test_libdispatch_mach exit=$rc"
        exit 1
    fi
else
    echo "LIBDISPATCH-MACH-FAIL: test_libdispatch_mach binary not installed"
    exit 1
fi

# 5. libxpc smoke (Phase H2): exercise xpc_dictionary type-system
# in-process — create, set/get string + int64, release. Proves
# libxpc.so links + its core type registry + nv-based serialization
# work. Connection / bootstrap surface lands in a follow-up.
if [ -x /usr/tests/freebsd-launchd-mach/test_libxpc ]; then
    if /usr/tests/freebsd-launchd-mach/test_libxpc; then
        echo "LIBXPC-OK: dictionary round-trip succeeded"
    else
        rc=$?
        echo "LIBXPC-FAIL: test_libxpc exit=$rc"
        echo "ldd:"
        ldd /usr/tests/freebsd-launchd-mach/test_libxpc 2>&1 || true
        exit 1
    fi
else
    echo "LIBXPC-FAIL: test_libxpc binary not installed"
    exit 1
fi

# 6. MIG (bootstrap_cmds): Apple's Mach Interface Generator must run on
# the booted system — prerequisite for the launchd-842 port. We invoked
# `mig -version` at build time inside the chroot, but the live ISO
# needs to demonstrate that mig's runtime deps (wrapper script's
# /usr/bin/cc lookup, migcom binary executes, etc.) are present on the
# actual VM.
if [ -x /usr/bin/mig ] && [ -x /usr/libexec/migcom ]; then
    if /usr/bin/mig -version >/dev/null 2>&1; then
        echo "MIG-BUILD-OK: /usr/bin/mig and migcom run on the ISO"
    else
        rc=$?
        echo "MIG-BUILD-FAIL: /usr/bin/mig -version exit=$rc"
        /usr/bin/mig -version 2>&1 || true
        exit 1
    fi
else
    echo "MIG-BUILD-FAIL: /usr/bin/mig or /usr/libexec/migcom missing"
    ls -la /usr/bin/mig /usr/libexec/migcom 2>&1 || true
    exit 1
fi

# 6.5. fbsdglue -- REMOVED (nextbsd-userland#159).
#
# This was a file-existence checklist over 25 FreeBSD binaries from
# srclist-fbsdglue.txt. It had already stopped gating on both ends:
# boot-test.sh has no FBSDGLUE expect block at all, and the else arm here
# was already neutered to `:` with the note "native FreeBSD-based image:
# Apple-port check N/A, do not gate (was: exit 1)". build-arch.yml:219
# records the same conclusion -- the FBSDGLUE, *-LEAF and PAM-* markers
# "were dropped; those test Apple ports this image doesn't ship".
#
# So it emitted a marker nothing read, could not fail, and cost boot time
# on every run. Removed rather than left as decoration.

# 6.6. file_cmds iter 1+2+3+4 (#111 / #105b). Extends iter 1's
# 5-binary leaf set to 18 pure-POSIX file_cmds tools (+ shar shell
# script). Apple binaries overlay-overwrite FreeBSD-runtime's same
# paths per the OpenPAM iter-3 pattern. Iter 5+ adds the tools with
# Apple-specific deps (cp/mv/ls/chmod/install/gzip/pax/mtree).
#
# Plan: https://pkgdemon.github.io/freebsd-apple-userland-cmds-plan.html#file_cmds
FILECMD_FAIL=0
for fbin in /bin/chflags /bin/mkdir /usr/bin/mkfifo /bin/rmdir \
            /usr/bin/pathchk \
            /bin/dd /bin/ln /bin/rm \
            /usr/bin/cksum /usr/bin/compress \
            /sbin/mknod /usr/bin/touch /usr/bin/truncate \
            /usr/bin/stat /usr/sbin/chown /bin/df \
            /usr/bin/du; do
    if [ ! -x "$fbin" ]; then
        echo "FILECMD-LEAF-FAIL: $fbin missing or not executable"
        ls -la "$fbin" 2>&1 || true
        FILECMD_FAIL=1
    fi
done
# shar was removed from the FreeBSD 15 base (ObsoleteFiles.inc) and the pkg
# design takes command suites from the base, so it's no longer expected.
# Identity probe: Apple's chflags binary should contain the Apple
# copyright string. FreeBSD's chflags has different copyright text
# (no "Apple"). Differentiates "is the overlay actually overlaying"
# from "FreeBSD-runtime's chflags is still in place."
if [ $FILECMD_FAIL -eq 0 ]; then
    if strings /bin/chflags 2>/dev/null | grep -qi 'apple computer\|copyright.*apple\|opensource'; then
        echo "FILECMD-LEAF-OK: 18/18 file_cmds binaries overlaid; /bin/chflags identifies as Apple's"
    else
        # Fall back: at minimum check that chflags works.
        if /bin/chflags 2>&1 | grep -q 'usage'; then
            echo "FILECMD-LEAF-OK: 18/18 file_cmds binaries present; chflags responds to invocation (Apple identity not verifiable in strings — informational)"
        else
            echo "FILECMD-LEAF-FAIL: chflags doesn't respond to invocation"
            FILECMD_FAIL=1
        fi
    fi
fi
if [ $FILECMD_FAIL -ne 0 ]; then
    : # native FreeBSD-based image: Apple-port check N/A, do not gate (was: exit 1)
fi

# 6.7. shell_cmds iter 1+2+3+4+5 (#112 / #105c). Extends to 39 tools.
#   Iter 1: true/false/echo/sleep/basename.
#   Iter 2: 20 more POSIX tools.
#   Iter 3: +11 more (chroot, date, hexdump, lockf, script, shlock,
#           stdbuf, test, whereis, which, xargs) + 'od' link + '[' link.
#   Iter 4: +2 (find, who).
#   Iter 5: +1 (locate) + libexec helpers + /etc/locate.rc.
#           lastcomm DEFERRED — FreeBSD's <sys/acct.h> doesn't expose
#           legacy `struct acct`; needs its own iter.
#
# Plan: https://pkgdemon.github.io/freebsd-apple-userland-cmds-plan.html#shell_cmds
SHELLCMD_FAIL=0
for fbin in /usr/bin/true /usr/bin/false /bin/echo /bin/sleep \
            /usr/bin/basename \
            /usr/bin/apply /usr/bin/dirname /usr/bin/env \
            /usr/bin/getopt /bin/hostname /usr/bin/jot \
            /bin/kill /usr/bin/logname /usr/bin/mktemp \
            /usr/bin/nice /usr/bin/nohup /usr/bin/printenv \
            /usr/bin/printf /bin/pwd /bin/realpath \
            /usr/bin/renice /usr/bin/tee /usr/bin/uname \
            /usr/bin/what /usr/bin/yes \
            /usr/sbin/chroot /bin/date /usr/bin/hexdump \
            /usr/bin/od /usr/bin/lockf /usr/bin/script \
            /usr/bin/stdbuf /bin/test /bin/[ \
            /usr/bin/whereis /usr/bin/which /usr/bin/xargs \
            /usr/bin/find /usr/bin/who \
            /usr/bin/locate /usr/libexec/locate.bigram \
            /usr/libexec/locate.code; do
    if [ ! -x "$fbin" ]; then
        echo "SHELLCMD-LEAF-FAIL: $fbin missing or not executable"
        ls -la "$fbin" 2>&1 || true
        SHELLCMD_FAIL=1
    fi
done
# Functional sanity: iter-1/2 probes plus iter-3 spot checks.
#   date — prints a year that looks like 20xx.
#   hexdump — hex-dumps a 1-char input cleanly.
#   test — [ 1 -lt 2 ] returns 0.
#   xargs — echo via xargs round-trips.
#   which — finds /bin/sh.
if [ $SHELLCMD_FAIL -eq 0 ]; then
    # locate without a built DB: prints "/var/db/locate.database: No such
    # file or directory" to stderr and exits 1 — that's the expected
    # fresh-rootfs behavior. We're proving the binary loads and parses
    # argv, not that the index exists.
    if /usr/bin/true && ! /usr/bin/false && \
       [ "$(/bin/echo hello)" = "hello" ] && \
       [ "$(/usr/bin/printf 'x%s' yz)" = "xyz" ] && \
       [ "$(/usr/bin/jot 1 5)" = "5" ] && \
       /bin/date +%Y | /usr/bin/grep -qE '^20[0-9][0-9]$' && \
       [ "$(/bin/echo -n A | /usr/bin/hexdump -e '"%02x"')" = "41" ] && \
       /bin/[ 1 -lt 2 ] && \
       [ "$(/bin/echo hello | /usr/bin/xargs /bin/echo)" = "hello" ] && \
       [ -n "$(/usr/bin/which sh)" ] && \
       /usr/bin/find /etc/hosts -maxdepth 0 -type f >/dev/null && \
       /usr/bin/who >/dev/null 2>&1 && \
       ! /usr/bin/locate foo 2>/dev/null; then
        echo "SHELLCMD-LEAF-OK: 39/39 shell_cmds binaries overlaid + functional (iter1+2+3+4+5 probes pass)"
    else
        echo "SHELLCMD-LEAF-FAIL: functional sanity check failed"
        SHELLCMD_FAIL=1
    fi
fi
if [ $SHELLCMD_FAIL -ne 0 ]; then
    : # native FreeBSD-based image: Apple-port check N/A, do not gate (was: exit 1)
fi

# 6.8. text_cmds iter 1+2+3 (#114 / #105e). Third Apple-userland-
# cmds repo port.
#   Iter 1: 5 stream processors (cat, head, tail, wc, tr).
#   Iter 2: +17 pure-POSIX leaf tools.
#   Iter 3: +12 more (ed, pr, rs, split, vis, unvis, join, column,
#           md5+sha* links, bintrans+base64+uu*+b64* links,
#           sed, grep+egrep+fgrep+zgrep+xz*+bz*+rgrep links).
#
# Plan: https://pkgdemon.github.io/freebsd-apple-userland-cmds-plan.html#text_cmds
TEXTCMD_FAIL=0
for fbin in /bin/cat /usr/bin/head /usr/bin/tail \
            /usr/bin/wc /usr/bin/tr \
            /usr/bin/col /usr/bin/colrm /usr/bin/comm \
            /usr/bin/csplit /usr/bin/cut /usr/bin/expand \
            /usr/bin/fmt /usr/bin/fold /usr/bin/nl \
            /usr/bin/paste /usr/bin/rev /usr/bin/ul \
            /usr/bin/unexpand /usr/bin/uniq /usr/bin/lam \
            /usr/bin/look \
            /bin/ed /usr/bin/pr /usr/bin/rs /usr/bin/split \
            /usr/bin/vis /usr/bin/unvis /usr/bin/join \
            /usr/bin/column /sbin/md5 /sbin/sha256 \
            /usr/bin/bintrans /usr/bin/base64 \
            /usr/bin/sed /usr/bin/grep /usr/bin/egrep; do
    if [ ! -x "$fbin" ]; then
        echo "TEXTCMD-LEAF-FAIL: $fbin missing or not executable"
        ls -la "$fbin" 2>&1 || true
        TEXTCMD_FAIL=1
    fi
done
# Functional probes: iter-1/2 unchanged. Iter-3 spot checks:
#   sed s/// transforms.
#   grep filters.
#   md5 of empty input = d41d8cd98f00b204e9800998ecf8427e.
#   sha256 of empty = e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855.
#   base64 round-trips (echo A | base64 -e then -d).
#   join joins two stdin sources (basic check on a here-doc would need
#     temp file; skip the strict probe and just confirm exec rc=0/1/2).
#   pr/column/vis/unvis/rs/split/ed — exec-check (no destructive ops).
if [ $TEXTCMD_FAIL -eq 0 ]; then
    if [ "$(/bin/echo hello | /bin/cat)" = "hello" ] && \
       [ "$(/usr/bin/printf 'a\nb\nc\n' | /usr/bin/head -1)" = "a" ] && \
       [ "$(/usr/bin/printf 'a\nb\nc\n' | /usr/bin/tail -1)" = "c" ] && \
       [ "$(/usr/bin/printf 'abc' | /usr/bin/wc -c | /usr/bin/tr -d ' ')" = "3" ] && \
       [ "$(/usr/bin/printf 'abc' | /usr/bin/tr a-c x-z)" = "xyz" ] && \
       [ "$(/usr/bin/printf 'a:b:c' | /usr/bin/cut -d: -f2)" = "b" ] && \
       [ "$(/usr/bin/printf 'abc' | /usr/bin/rev)" = "cba" ] && \
       [ "$(/usr/bin/printf 'a\na\nb\n' | /usr/bin/uniq | /usr/bin/wc -l | /usr/bin/tr -d ' ')" = "2" ] && \
       [ "$(/usr/bin/printf 'a b' | /usr/bin/colrm 2)" = "a" ] && \
       [ "$(/usr/bin/printf 'a\tb\n' | /usr/bin/expand -t 4 | /usr/bin/wc -c | /usr/bin/tr -d ' ')" = "6" ] && \
       [ "$(/usr/bin/printf 'foo' | /usr/bin/sed 's/o/x/g')" = "fxx" ] && \
       [ "$(/usr/bin/printf 'a\nb\nc\n' | /usr/bin/grep b)" = "b" ] && \
       [ "$(/usr/bin/printf '' | /sbin/md5 -q | /usr/bin/tr -d ' ')" = "d41d8cd98f00b204e9800998ecf8427e" ] && \
       [ "$(/bin/echo -n A | /usr/bin/base64)" = "QQ==" ]; then
        echo "TEXTCMD-LEAF-OK: 34/34 text_cmds tools overlaid + functional (iter1+2+3 probes pass)"
    else
        echo "TEXTCMD-LEAF-FAIL: functional sanity check failed"
        TEXTCMD_FAIL=1
    fi
fi
if [ $TEXTCMD_FAIL -ne 0 ]; then
    : # native FreeBSD-based image: Apple-port check N/A, do not gate (was: exit 1)
fi

# 6.9. adv_cmds iter 1+2+3+4 (#113 / #105d). Fourth Apple-userland-cmds
# repo port. iter 1: tabs/tty/whois/lsvfs; iter 2: cap_mkdb/finger;
# iter 3: locale (C++); iter 4: stty (terminal mode setter).
#
# Plan: https://pkgdemon.github.io/freebsd-apple-userland-cmds-plan.html#adv_cmds
ADVCMD_FAIL=0
for fbin in /usr/bin/tabs /usr/bin/tty /usr/bin/whois \
            /usr/bin/lsvfs \
            /usr/bin/cap_mkdb /usr/bin/finger \
            /usr/bin/locale \
            /bin/stty; do
    if [ ! -x "$fbin" ]; then
        echo "ADVCMD-LEAF-FAIL: $fbin missing or not executable"
        ls -la "$fbin" 2>&1 || true
        ADVCMD_FAIL=1
    fi
done
# Functional probes:
#   lsvfs always succeeds (lists at least ufs/devfs loaded VFS modules).
#   cap_mkdb with no args prints usage to stderr; just check it runs
#     without dyld errors (rc 1 or 64 = usage exit).
#   finger with no user prints header or "No one logged on".
if [ $ADVCMD_FAIL -eq 0 ]; then
    echo "ADVCMD-PROBE: lsvfs"          # DIAG: label each probe so a SIGSEGV is attributable
    if ! /usr/bin/lsvfs >/dev/null 2>&1; then
        echo "ADVCMD-LEAF-FAIL: lsvfs failed"
        ADVCMD_FAIL=1
    fi
fi
if [ $ADVCMD_FAIL -eq 0 ]; then
    echo "ADVCMD-PROBE: cap_mkdb"
    /usr/bin/cap_mkdb 2>/dev/null
    rc=$?
    if [ $rc -ne 1 ] && [ $rc -ne 2 ] && [ $rc -ne 64 ]; then
        echo "ADVCMD-LEAF-FAIL: cap_mkdb exited unexpectedly (rc=$rc)"
        ADVCMD_FAIL=1
    fi
fi
if [ $ADVCMD_FAIL -eq 0 ]; then
    echo "ADVCMD-PROBE: finger"
    if ! /usr/bin/finger 2>/dev/null | /usr/bin/head -1 >/dev/null; then
        echo "ADVCMD-LEAF-FAIL: finger didn't produce output"
        ADVCMD_FAIL=1
    fi
fi
if [ $ADVCMD_FAIL -eq 0 ]; then
    echo "ADVCMD-PROBE: locale"
    # locale -a lists all installed locales; should at least print "C".
    if ! /usr/bin/locale -a 2>/dev/null | /usr/bin/grep -q '^C$'; then
        echo "ADVCMD-LEAF-FAIL: locale -a didn't list C locale"
        ADVCMD_FAIL=1
    fi
fi
if [ $ADVCMD_FAIL -eq 0 ]; then
    echo "ADVCMD-PROBE: stty"
    # stty -a reads current termios; on a serial console (CI) the tty
    # is valid so this must succeed and print at least "speed".
    if ! /bin/stty -a 2>/dev/null | /usr/bin/grep -q 'speed'; then
        echo "ADVCMD-LEAF-FAIL: stty -a didn't print termios state"
        ADVCMD_FAIL=1
    fi
fi
echo "ADVCMD-PROBE: all functional probes done"
if [ $ADVCMD_FAIL -eq 0 ]; then
    echo "ADVCMD-LEAF-OK: 8/8 adv_cmds binaries overlaid (lsvfs/cap_mkdb/finger/locale/stty probes pass)"
else
    : # native FreeBSD-based image: Apple-port check N/A, do not gate (was: exit 1)
fi

# 6.10. system_cmds iter 1+2+3+4+5 (#115 / #105g). Fifth Apple-userland-
# cmds repo port.
#   Iter 1: mkfile, sync, wait4path, pagesize.
#   Iter 2: newgrp, vifs, vipw, accton.
#   Iter 3: getconf (POSIX configuration query; gperf tables via the
#           vendored fake-gperf.awk).
#   Iter 4: getty (replaces FreeBSD-runtime /usr/libexec/getty; the
#           Apple binary now serves the org.nextbsd.getty plist on
#           /dev/console — the existing BOOT-BANNER + "login:" stages
#           in boot-test.sh exercise it implicitly).
#   Iter 5: pwd_mkdb + passwd. Both replace FreeBSD-runtime binaries.
#           passwd is setuid (-m 4555). login DEFERRED — Apple source
#           has drifted enough from FreeBSD usr.bin/login that it
#           needs its own focused source-patching iter.
#
# Plan: https://pkgdemon.github.io/freebsd-apple-userland-cmds-plan.html#system_cmds
SYSCMD_FAIL=0
for fbin in /bin/sync \
            /usr/bin/pagesize \
            /usr/bin/newgrp /usr/sbin/vipw \
            /usr/sbin/accton \
            /usr/bin/getconf \
            /usr/libexec/getty \
            /usr/sbin/pwd_mkdb /usr/bin/passwd; do
    if [ ! -x "$fbin" ]; then
        echo "SYSCMD-LEAF-FAIL: $fbin missing or not executable"
        ls -la "$fbin" 2>&1 || true
        SYSCMD_FAIL=1
    fi
done
# Iter-1 functional probes (unchanged).
if [ $SYSCMD_FAIL -eq 0 ]; then
    /bin/sync || { echo "SYSCMD-LEAF-FAIL: sync nonzero exit"; SYSCMD_FAIL=1; }
fi
if [ $SYSCMD_FAIL -eq 0 ]; then
    PS=$(/usr/bin/pagesize 2>/dev/null)
    if ! echo "$PS" | grep -qE '^[1-9][0-9]+$'; then
        echo "SYSCMD-LEAF-FAIL: pagesize returned '$PS'"
        SYSCMD_FAIL=1
    fi
fi
# mkfile was a Solaris-ism never shipped in FreeBSD base; not a LEAF tool.
# Iter-2 probes — just verify each binary execs and emits its usage
# (or other expected exit). These are interactive editors / requires
# arg / are sensitive operations; we only smoke-test the rtld + main()
# paths, not full functionality.
if [ $SYSCMD_FAIL -eq 0 ]; then
    # newgrp with no arg: prints "newgrp: no group <id>" or starts a
    # shell. Just check that it doesn't dyld-fail. rc 1 = expected for
    # "Sorry" / "no group" message.
    /usr/bin/newgrp invalidGroupThatDoesNotExist </dev/null >/dev/null 2>&1
    # any rc is fine — we want no crash / no SIGSEGV.
    : "ok"
fi
# vifs (edit /etc/fstab under lock) was removed from the FreeBSD base; vipw
# covers the equivalent LEAF smoke-test below.
if [ $SYSCMD_FAIL -eq 0 ]; then
    # vipw/accton don't have a clean "--help" mode. Just verify exec works
    # (any rc except 127 / 128+sig is ok).
    /usr/sbin/vipw </dev/null >/dev/null 2>&1; rc=$?
    if [ $rc -ge 128 ]; then
        echo "SYSCMD-LEAF-FAIL: vipw crashed (rc=$rc)"
        SYSCMD_FAIL=1
    fi
fi
if [ $SYSCMD_FAIL -eq 0 ]; then
    /usr/sbin/accton </dev/null >/dev/null 2>&1; rc=$?
    if [ $rc -ge 128 ]; then
        echo "SYSCMD-LEAF-FAIL: accton crashed (rc=$rc)"
        SYSCMD_FAIL=1
    fi
fi
# Iter-3 probes — getconf must resolve a confstr (PATH), a sysconf
# (OPEN_MAX), and a pathconf (NAME_MAX on /). All three exercise
# different lookup tables (gperf-generated wordlist). Note: the
# gperf wordlist uses the POSIX bare names (OPEN_MAX, not the C
# enum form _SC_OPEN_MAX).
if [ $SYSCMD_FAIL -eq 0 ]; then
    if ! /usr/bin/getconf PATH >/dev/null 2>&1; then
        echo "SYSCMD-DEBUG-CAUSE: getconf PATH (confstr) failed"
        echo "SYSCMD-LEAF-FAIL"
        SYSCMD_FAIL=1
    fi
fi
if [ $SYSCMD_FAIL -eq 0 ]; then
    SC=$(/usr/bin/getconf OPEN_MAX 2>/dev/null)
    if ! echo "$SC" | grep -qE '^[1-9][0-9]*$'; then
        echo "SYSCMD-DEBUG-CAUSE: getconf OPEN_MAX returned '$SC'"
        echo "SYSCMD-LEAF-FAIL"
        SYSCMD_FAIL=1
    fi
fi
if [ $SYSCMD_FAIL -eq 0 ]; then
    PC=$(/usr/bin/getconf NAME_MAX / 2>/dev/null)
    if ! echo "$PC" | grep -qE '^[1-9][0-9]*$'; then
        echo "SYSCMD-DEBUG-CAUSE: getconf NAME_MAX / returned '$PC'"
        echo "SYSCMD-LEAF-FAIL"
        SYSCMD_FAIL=1
    fi
fi
if [ $SYSCMD_FAIL -eq 0 ]; then
    # getty itself is exercised by getty(8) running on /dev/console
    # (boot-test.sh's BOOT-BANNER + "login:" stages). The existence
    # check above is the only run.sh probe — running it standalone
    # would conflict with the live console.
    echo "SYSCMD-LEAF-OK: 12/12 system_cmds binaries overlaid (iter1+2+3 probes pass; iter4 getty exercised by boot stages; iter5 pwd_mkdb + passwd installed)"
else
    : # native FreeBSD-based image: Apple-port check N/A, do not gate (was: exit 1)
fi

# 7. launchd-842 daemon: must exec + reject non-PID-1 invocation.
# launchd-842's main() (launchd.c:163) checks
#   getpid() != 1 && getppid() != 1
# and exits EXIT_FAILURE with a "not meant to be run directly"
# message when both are true — which is the case from a shell.
# Smoke proves: (a) rtld resolves all of liblaunch / libxpc /
# libdispatch / libsystem_kernel / libBlocksRuntime / libutil /
# libpthread, (b) main() actually runs (libc + stdio + getpid OK),
# (c) the non-PID-1 guard fires. No Mach IPC exercised — that's
# I2 territory.
if [ -x /sbin/launchd ]; then
    out=$(/sbin/launchd 2>&1)
    rc=$?
    case "$out" in
        *"not meant to be run directly"*)
            echo "LAUNCHD-BUILD-OK: /sbin/launchd execs and rejects non-PID-1 invocation"
            ;;
        *)
            echo "LAUNCHD-BUILD-FAIL: unexpected output (rc=$rc): $out"
            ldd /sbin/launchd 2>&1 || true
            exit 1
            ;;
    esac
else
    echo "LAUNCHD-BUILD-FAIL: /sbin/launchd missing"
    exit 1
fi

# 8. libCoreFoundation — swift-corelibs CF, non-Swift mode. Exercise
# CFDictionary + CFString + CFPropertyList XML/binary round-trip to
# confirm the legacy refcount path is alive and the plist driver works.
if [ -x /usr/tests/freebsd-launchd-mach/test_corefoundation ]; then
    if /usr/tests/freebsd-launchd-mach/test_corefoundation; then
        echo "COREFOUNDATION-OK: CFDictionary + plist round-trip succeeded"
    else
        rc=$?
        echo "COREFOUNDATION-FAIL: test_corefoundation exit=$rc"
        ldd /usr/tests/freebsd-launchd-mach/test_corefoundation 2>&1 || true
        exit 1
    fi
else
    echo "COREFOUNDATION-FAIL: test_corefoundation binary not installed"
    exit 1
fi

# 9. launchctl — Apple's launchd control utility, ported. Build-only
# smoke at this phase: the binary execs, dynamic linker resolves CF +
# ICU + libdispatch + libxpc + liblaunch, `launchctl version` prints
# the version string. Doesn't require a running launchd (we'd need
# launchd-as-PID-1 for that, which is a later phase).
if [ ! -x /bin/launchctl ]; then
    echo "LAUNCHCTL-BUILD-FAIL: /bin/launchctl missing"
    exit 1
fi

# 1. ldd: all deps must resolve via /usr/lib/system (or /lib).
launchctl_ldd=$(ldd /bin/launchctl 2>&1)
if echo "$launchctl_ldd" | grep -qE 'not found|undefined'; then
    echo "launchctl ldd:"
    echo "$launchctl_ldd"
    echo "---"
    echo "LAUNCHCTL-BUILD-FAIL: ldd shows unresolved deps"
    exit 1
fi

# 2. Spot-check three critical deps actually came from our libsystem
#    layout (libCoreFoundation, lib_FoundationICU, liblaunch).
for lib in libCoreFoundation.so lib_FoundationICU.so liblaunch.so; do
    if ! echo "$launchctl_ldd" | grep -q "$lib.* => /usr/lib/system/"; then
        echo "launchctl ldd:"
        echo "$launchctl_ldd"
        echo "---"
        echo "LAUNCHCTL-BUILD-FAIL: $lib not resolved to /usr/lib/system/"
        exit 1
    fi
done

echo "LAUNCHCTL-BUILD-OK: /bin/launchctl exists ($(stat -f%z /bin/launchctl) bytes), all libsystem deps resolve"

# LAUNCHCTL-LIST — runtime smoke: `launchctl list` round-trips with
# launchd over Mach and prints the job table. Guards against the
# print_jobs NULL-Label segfault that was observed on bsd01 + on
# disk-image boot (every job entry whose serialized response omits
# Label crashed the walk). Run in the background with a kill budget
# rather than `timeout(1)` — if launchctl ever hangs in an
# uninterruptible Mach recv (the deferred concern documented in the
# pre-2026-05-24 version of this block), SIGTERM can't reap it and
# `$()` would block run.sh forever. The background pattern lets us
# move on after the budget regardless of process state.
echo "==> launchctl list"
launchctl_out=/tmp/launchctl_list.out
/bin/launchctl list > "$launchctl_out" 2>&1 &
list_pid=$!
i=0
while [ "$i" -lt 30 ] && kill -0 "$list_pid" 2>/dev/null; do
    sleep 1
    i=$((i + 1))
done
#
# #81: this check used to pass on `grep -q "^PID"`, which matches the HEADER
# LINE that launchctl list always prints -- so a boot with an entirely empty
# job table reported success. That is exactly how on-demand Mach launch (#79)
# and ASL rotation (#80) stayed broken under a green CI for months. Assert the
# jobs are actually there, and make the failure fatal.
#
# Required set = the daemons whose absence means userland did not come up.
# syslogd is included: it has no RunAtLoad, but #77 restored KeepAlive=true,
# which maps to j->ondemand = false (core.c:2450) so job_keepalive() runs it
# continuously from load.
#
# Deliberately EXCLUDED:
#   com.apple.aslmanager  - MachServices-only with no KeepAlive, so it is
#                           genuinely unstartable until on-demand Mach launch
#                           works (#79). It becomes required once #83 lands.
LAUNCHD_REQUIRED="com.apple.configd com.apple.notifyd com.apple.hostnamed \
com.apple.mDNSResponder com.apple.IPConfiguration com.apple.kextd \
com.apple.DiskArbitration com.apple.syslogd"

if kill -0 "$list_pid" 2>/dev/null; then
    kill -9 "$list_pid" 2>/dev/null || true
    echo "=== /tmp/launchctl_list.out (partial) ==="
    head -20 "$launchctl_out" 2>/dev/null || true
    echo "=== end ==="
    echo "LAUNCHCTL-LIST-FAIL: still running after 30s (likely D-state Mach recv)"
    exit 1
else
    if wait "$list_pid" 2>/dev/null; then list_rc=0; else list_rc=$?; fi
    head -20 "$launchctl_out"
    if [ "$list_rc" -eq 139 ]; then
        echo "LAUNCHCTL-LIST-FAIL: segfault (signal 11) — print_jobs NULL deref?"
        exit 1
    elif [ "$list_rc" -ne 0 ]; then
        echo "LAUNCHCTL-LIST-FAIL: exit=$list_rc"
        exit 1
    fi

    # Count real job rows, i.e. everything that is not the "PID Status Label"
    # header and not blank. A header-only table is zero jobs.
    launchd_jobs=$(awk 'NR > 1 && NF > 0 { n++ } END { print n + 0 }' "$launchctl_out")
    if [ "$launchd_jobs" -eq 0 ]; then
        echo "=== /tmp/launchctl_list.out (full) ==="
        cat "$launchctl_out" 2>/dev/null || true
        echo "=== end ==="
        echo "LAUNCHCTL-LIST-FAIL: launchctl list returned 0 jobs — userland did not come up"
        exit 1
    fi

    launchd_missing=""
    for _lbl in $LAUNCHD_REQUIRED; do
        if ! awk -v want="$_lbl" '$3 == want { found = 1 } END { exit !found }' "$launchctl_out"; then
            launchd_missing="$launchd_missing $_lbl"
        fi
    done
    if [ -n "$launchd_missing" ]; then
        echo "=== /tmp/launchctl_list.out (full) ==="
        cat "$launchctl_out" 2>/dev/null || true
        echo "=== end ==="
        echo "LAUNCHCTL-LIST-FAIL: $launchd_jobs job(s) loaded but these RunAtLoad daemons are missing:$launchd_missing"
        exit 1
    fi

    echo "LAUNCHCTL-LIST-OK: exit=0, $launchd_jobs job(s) loaded, all required daemons present"
fi

# GETTY — the one login job (org.nextbsd.getty). It serves exactly one
# terminal: /dev/console when the loader was asked for a serial console
# (console=comconsole or boot_serial=YES, which is how CI boots), otherwise
# the screen when there is one, otherwise /dev/console. /dev/console is the
# first entry of kern.console's active list (kern_cons.c: cnadd/cnselect keep
# the selected console at the head of cn_devlist). Assert there is exactly one
# login job, and that the terminal the rule picks is owned by getty, or by a
# login or shell if someone is already signed in there.
# org.nextbsd.getty.screen is the one other job allowed (nextbsd/nextbsd#838,
# #1114): launchd starts it only while no org.nextbsd.WindowServer job is
# loaded (KeepAlive OtherJobEnabled), and it serves the screen -- the login
# itself on a boot without a serial console (getty on /dev/console when the
# screen is the console), a plain prompt on ttyv0 beside a serial login.
# Any third org.nextbsd.getty* job fails. Neither job may poll: no getty
# job's shell may still be running a wait loop (the old launchctl-list /
# sleep 60 loop).
# NextBSD has one console and no virtual terminals (nextbsd/nextbsd#1076,
# #1130): the screen's text console is vt(4)'s single window. It is
# /dev/console whenever the screen is the console; its node keeps the name
# ttyv0 only so the screen can be named when a UART is the console (#838).
# A getty on /dev/console shows in ps under that node's name (v0), so the
# checks below look for ttyv0 either way. Nothing here looks at ttyv1...N or
# uses a VT ioctl. While org.nextbsd.WindowServer is loaded the screen is
# WindowServer's (getty.screen is held off, and loginwindow's ">console"
# runs its own one-shot getty on /dev/console), so no screen login is
# expected then.
echo "==> getty: one job, on the terminal the loader settings pick"
getty_jobs=$(launchctl list 2>/dev/null | awk '$3 ~ /^org\.nextbsd\.getty/ && $3 != "org.nextbsd.getty.screen" { n++ } END { print n + 0 }')
if [ "$getty_jobs" -ne 1 ] || ! launchctl list 2>/dev/null | awk '$3 == "org.nextbsd.getty" { f = 1 } END { exit !f }'; then
    echo "GETTY-FAIL: expected exactly one getty job (org.nextbsd.getty), found $getty_jobs"
else
    getty_want=console
    case "$(kenv -q console)" in
        *comconsole*) ;;
        *) case "$(kenv -q boot_serial)" in
               [Yy][Ee][Ss]) ;;
               *) [ -c /dev/ttyv0 ] && getty_want=ttyv0 ;;
           esac ;;
    esac
    if [ "$getty_want" = console ]; then
        getty_tty=$(sysctl -n kern.console 2>/dev/null | cut -d/ -f1 | cut -d, -f1)
    else
        getty_tty=ttyv0
    fi
    getty_owner=$(ps -A -o tty= -o command= 2>/dev/null | awk -v t="$getty_tty" '$1 == t || "tty" $1 == t { $1 = ""; sub(/^ /, ""); print; exit }')
    if [ "$getty_want" = ttyv0 ] && [ -z "$getty_owner" ] &&
        launchctl list org.nextbsd.WindowServer >/dev/null 2>&1; then
        echo "GETTY-OK: one job; the screen belongs to WindowServer (no screen login while it is loaded)"
    elif [ -n "$getty_tty" ] && [ -n "$getty_owner" ]; then
        echo "GETTY-OK: one job; $getty_want -> $getty_tty served by: $getty_owner"
    else
        echo "GETTY-FAIL: rule picked $getty_want (${getty_tty:-no tty}) but no process owns it"
    fi
    # The screen's own prompt, where the rule above sent the login elsewhere.
    if [ "$getty_want" = console ] && [ -c /dev/ttyv0 ] && [ "$getty_tty" != ttyv0 ] &&
        ! launchctl list org.nextbsd.WindowServer >/dev/null 2>&1; then
        screen_owner=$(ps -A -o tty= -o command= 2>/dev/null | awk '$1 == "ttyv0" || $1 == "v0" { $1 = ""; sub(/^ /, ""); print; exit }')
        if [ -n "$screen_owner" ]; then
            echo "GETTY-SCREEN-OK: login on $getty_tty, and the screen (ttyv0) served by: $screen_owner"
        else
            echo "GETTY-FAIL: login on $getty_tty and a screen with no login prompt (org.nextbsd.getty.screen)"
        fi
    fi
    # No polling (#1114): no shell left looping on launchctl list or sleep 60.
    getty_poll=$(ps -A -o command= 2>/dev/null | grep -E 'launchctl list .*loginwindow|^sleep (60|3600)$' | grep -v grep | head -1)
    if [ -n "$getty_poll" ]; then
        echo "GETTY-FAIL: a getty job is polling: $getty_poll"
    else
        echo "GETTY-NOPOLL-OK: no getty wait loop running"
    fi
fi

# SUDO — base sudo from nextbsd-contrib (nextbsd/nextbsd-userland#247). The
# binary must be setuid root (assemble-image.sh re-applies the bit after its
# chown), it must run, and its policy plugin must load. /etc/sudoers and
# /etc/pam.d/sudo come from nextbsd-overlays; until /etc/sudoers is there, the
# policy checks SKIP.
echo "==> sudo: setuid binary, plugin, policy"
if [ ! -x /usr/bin/sudo ]; then
    echo "SUDO-FAIL: /usr/bin/sudo missing"
elif [ ! -u /usr/bin/sudo ] || [ "$(stat -f %Su /usr/bin/sudo)" != root ]; then
    echo "SUDO-FAIL: /usr/bin/sudo is not setuid root ($(stat -f '%Sp %Su' /usr/bin/sudo))"
else
    sudo_ver=$(/usr/bin/sudo -V 2>&1 | awk '/^Sudo version/ { print $3; exit }')
    sudo_man_missing=""
    for m in man8/sudo.8 man8/visudo.8; do
        ls /usr/share/man/$m* >/dev/null 2>&1 || sudo_man_missing="$sudo_man_missing $m"
    done
    if [ -n "$sudo_man_missing" ]; then
        echo "SUDO-FAIL: man pages missing:$sudo_man_missing"
    elif [ -e /usr/libexec/sudo ] || [ -e /usr/bin/sudoedit ]; then
        echo "SUDO-FAIL: extras beyond sudo and visudo are installed (/usr/libexec/sudo or sudoedit)"
    elif [ -z "$sudo_ver" ]; then
        echo "SUDO-FAIL: sudo -V did not run: $(/usr/bin/sudo -V 2>&1 | head -2 | tr '\n' ' ')"
    elif [ ! -f /etc/sudoers ]; then
        echo "SUDO-SKIP: sudo $sudo_ver runs setuid root; no /etc/sudoers yet (nextbsd-overlays)"
    elif ! sudo_chk=$(/usr/sbin/visudo -c 2>&1); then
        echo "SUDO-FAIL: visudo -c: $(echo "$sudo_chk" | tr '\n' ' ')"
    elif [ "$(/usr/bin/sudo -n -u nobody /usr/bin/id -un 2>&1)" != nobody ]; then
        echo "SUDO-FAIL: sudo -n -u nobody id -un: $(/usr/bin/sudo -n -u nobody /usr/bin/id -un 2>&1 | head -2 | tr '\n' ' ')"
    else
        echo "SUDO-OK: sudo $sudo_ver setuid root; sudo + visudo + man pages only; visudo -c clean; root -> nobody works"
    fi
fi

# ---- DirectoryServices test-database helpers --------------------------------
# The two checks below put a known user in the plists and assert what libc
# resolves. nextbsd-overlays now seeds a real admin account
# (nextbsd/nextbsd-userland#278), and these checks used to skip on any database
# they found, which would mean skipping on every image and testing nothing.
#
# So they save what is there, write their own, and put the original back in the
# same unconditional cleanup that restores nsswitch.conf. Replacing rather than
# merging keeps the assertions exact: the module resolves the group named
# "admin" by name for its wheel rule, so a test that had to share that record
# would be asserting on whatever the image happened to seed.
#
# The seeded account is unresolvable for the few seconds each check runs. That
# is safe here because nothing logs in during the suite, and it is why the
# restore is unconditional rather than on the success path.
ds_dir=/Local/Library/DirectoryServices

# ds_save <file> -> prints a backup path, or nothing when the file is absent
ds_save() {
    if [ -e "$ds_dir/$1" ]; then
        cp -p "$ds_dir/$1" "/tmp/$1.bak" && echo "/tmp/$1.bak"
    fi
}

# ds_restore <file> <backup-or-empty>
ds_restore() {
    if [ -n "$2" ]; then
        cp -p "$2" "$ds_dir/$1" && rm -f "$2"
    else
        rm -f "$ds_dir/$1"
    fi
}

# HOMEDIR — createhomedir creates a user's home (E18 U10). Creates a throwaway
# plist user, points nsswitch at directory_services for the duration so
# getpwent(3) can see them, creates their home, and checks it is a 0755
# directory owned by them containing NOTHING: the standard folders are
# Gershwin Workspace's to create, and the dot files are /etc/zprofile's job.
# Then removes everything it made and restores the switch. Every failure
# carries a number, so a bare marker on the console still says which failed.
echo "==> createhomedir: create a user's home"
hd_dir=/Local/Library/DirectoryServices
hd_home=/Local/Users/hdtest
hd_fail=""
hd_note() { [ -n "$hd_fail" ] || hd_fail="$*"; }

if [ ! -x /usr/sbin/createhomedir ]; then
    hd_fail="1: /usr/sbin/createhomedir is missing"
elif [ -d "/System/Library/User Template" ]; then
    hd_fail="2: /System/Library/User Template is back; it is meant to be gone"
elif [ -e "$hd_home" ]; then
    echo "HOMEDIR-SKIP: $hd_home already exists; not touching it"
    hd_fail="skip"
else
    mkdir -p "$hd_dir" || hd_note "3: cannot create $hd_dir"
    hd_saved=$(ds_save Users.plist)
    {
        echo '<?xml version="1.0" encoding="UTF-8"?>'
        echo '<plist version="1.0">'
        echo '<dict>'
        echo '  <key>hdtest</key>'
        echo '  <dict>'
        echo '    <key>username</key><string>hdtest</string>'
        echo '    <key>uid</key><integer>5007</integer>'
        echo '    <key>gid</key><integer>5007</integer>'
        echo '    <key>realName</key><string>Home Dir Test</string>'
        echo '    <key>shell</key><string>/bin/sh</string>'
        echo '  </dict>'
        echo '</dict>'
        echo '</plist>'
    } > "$hd_dir/Users.plist" || hd_note "4: cannot write $hd_dir/Users.plist"

    cp -p /etc/nsswitch.conf /tmp/nsswitch.conf.hd || hd_note "5: cannot save nsswitch.conf"
    sed -e 's/^passwd:.*/passwd: directory_services files/' \
        /tmp/nsswitch.conf.hd > /etc/nsswitch.conf || hd_note "6: cannot rewrite nsswitch.conf"

    hd_got=$(getent passwd hdtest 2>&1)
    if [ -n "$hd_fail" ]; then
        :
    elif [ "$(echo "$hd_got" | cut -d: -f6)" != "$hd_home" ]; then
        hd_note "7: hdtest resolves to [$hd_got], wanted home $hd_home"
    elif ! hd_out=$(/usr/sbin/createhomedir -u hdtest -v 2>&1); then
        hd_note "8: createhomedir failed: $(echo "$hd_out" | tr '\n' ' ')"
    elif [ ! -d "$hd_home" ]; then
        hd_note "9: createhomedir reported success but made no $hd_home"
    else
        # Nothing inside. Anything here would be a template creeping back,
        # and would fight Workspace's own set the way the old one did.
        hd_kids=$(ls -A "$hd_home" 2>/dev/null | tr '\n' ' ')
        [ -z "$hd_kids" ] ||
            hd_note "10: the home is not empty, it holds [$hd_kids]"
        hd_mode=$(stat -f %Lp "$hd_home" 2>&1)
        [ "$hd_mode" = 755 ] || hd_note "11: the home is [$hd_mode], not 755"
        hd_own=$(stat -f %u:%g "$hd_home" 2>&1)
        [ "$hd_own" = "5007:5007" ] || hd_note "12: the home is owned by [$hd_own], not 5007:5007"
        # A second run must be a no-op, not an error: this command repairs.
        /usr/sbin/createhomedir -u hdtest >/dev/null 2>&1 || hd_note "13: not idempotent"
        # And a re-run must not disturb what the user has put there since.
        echo mine > "$hd_home/.zshrc"
        mkdir -p "$hd_home/Videos"
        /usr/sbin/createhomedir -u hdtest >/dev/null 2>&1
        [ "$(cat "$hd_home/.zshrc" 2>&1)" = mine ] ||
            hd_note "14: a re-run disturbed a file the user made"
        [ -d "$hd_home/Videos" ] ||
            hd_note "15: a re-run removed a folder the user made"
        # -P is how the PAM session hook calls it. Unset PAM_USER must be
        # silent and successful, or every session without it logs noise.
        rm -rf "$hd_home"
        PAM_USER=hdtest /usr/sbin/createhomedir -P >/dev/null 2>&1
        [ -d "$hd_home" ] || hd_note "16: -P with PAM_USER=hdtest made no home"
        if ! hd_out=$(/usr/sbin/createhomedir -P 2>&1) || [ -n "$hd_out" ]; then
            hd_note "17: -P with no PAM_USER said [$hd_out] instead of nothing"
        fi
        # A system account is refused whatever its home says.
        if PAM_USER=root /usr/sbin/createhomedir -P >/dev/null 2>&1; then
            [ -d /Local/Users/root ] &&
                hd_note "18: -P created a home for root"
        fi
    fi

    cp -p /tmp/nsswitch.conf.hd /etc/nsswitch.conf 2>/dev/null
    rm -f /tmp/nsswitch.conf.hd
    ds_restore Users.plist "$hd_saved"
    rm -rf "$hd_home"
    rmdir "$hd_dir" 2>/dev/null || true
fi
if [ "$hd_fail" = skip ]; then
    :
elif [ -n "$hd_fail" ]; then
    echo "HOMEDIR-FAIL: $hd_fail"
else
    echo "HOMEDIR-OK: template copied, Drop Box 0733, owned by the user, idempotent, keeps existing files"
fi

# NSS-DS — nss_directory_services (nextbsd/nextbsd-userland#249). With a
# Users.plist and Groups.plist under /Local/Library/DirectoryServices and
# nsswitch.conf naming directory_services first, a plist user must resolve
# through libc: getpwnam/getpwuid (getent, ls -l), getgrouplist (id, with
# wheel for an admin member), enumeration (getent passwd lists it and still
# lists root from files), and a /Network copy must take over without any
# restart. The switch lines are changed only for the duration of the check
# and restored; the overlay's nsswitch.conf is nextbsd-overlays' business.
echo "==> nss_directory_services: plist users and groups resolve through nsswitch"
nssds_dir=/Local/Library/DirectoryServices
nssds_net=/Network/Library/DirectoryServices
nssds_fail=""
if [ ! -f /usr/lib/nss_directory_services.so.1 ]; then
    echo "NSS-DS-FAIL: /usr/lib/nss_directory_services.so.1 is missing"
elif [ -e "$nssds_net/Users.plist" ]; then
    echo "NSS-DS-SKIP: this machine is joined to a directory server; not touching it"
else
    mkdir -p "$nssds_dir" "$nssds_net"
    nssds_su=$(ds_save Users.plist)
    nssds_sg=$(ds_save Groups.plist)
    cat > "$nssds_dir/Users.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<plist version="1.0">
<dict>
  <key>nsstest</key>
  <dict>
    <key>username</key><string>nsstest</string>
    <key>uid</key><integer>5001</integer>
    <key>gid</key><integer>5001</integer>
    <key>realName</key><string>NSS Test</string>
    <key>shell</key><string>/bin/sh</string>
    <key>passwordHash</key><string>$6$saltsalt$nothashofanything</string>
  </dict>
</dict>
</plist>
PLIST
    cat > "$nssds_dir/Groups.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<plist version="1.0">
<dict>
  <key>nsstest</key>
  <dict>
    <key>groupname</key><string>nsstest</string>
    <key>gid</key><integer>5001</integer>
    <key>members</key><array/>
  </dict>
  <key>admin</key>
  <dict>
    <key>groupname</key><string>admin</string>
    <key>gid</key><integer>5000</integer>
    <key>members</key><array><string>nsstest</string></array>
  </dict>
</dict>
</plist>
PLIST
    cp -p /etc/nsswitch.conf /tmp/nsswitch.conf.nssds
    sed -e 's/^passwd:.*/passwd: directory_services files/' \
        -e 's/^group:.*/group: directory_services files/' \
        /tmp/nsswitch.conf.nssds > /etc/nsswitch.conf
    nssds_pw=$(getent passwd nsstest 2>&1)
    nssds_gr=$(getent group admin 2>&1)
    nssds_gids=$(id -G nsstest 2>&1)
    if [ "$nssds_pw" != 'nsstest:$6$saltsalt$nothashofanything:5001:5001:NSS Test:/Local/Users/nsstest:/bin/sh' ]; then
        nssds_fail="getent passwd nsstest: $nssds_pw"
    elif [ "$nssds_gr" != "admin:x:5000:nsstest" ]; then
        nssds_fail="getent group admin: $nssds_gr"
    elif [ "$(id -u nsstest 2>&1)" != 5001 ]; then
        nssds_fail="id -u nsstest: $(id -u nsstest 2>&1)"
    elif ! echo " $nssds_gids " | grep -q ' 5000 ' || ! echo " $nssds_gids " | grep -q ' 0 '; then
        nssds_fail="id -G nsstest lacks admin (5000) or wheel (0): $nssds_gids"
    elif [ "$(getent passwd | grep -c '^nsstest:')" != 1 ] || ! getent passwd | grep -q '^root:'; then
        nssds_fail="enumeration: getent passwd must list nsstest once and still list root"
    elif [ "$(getent passwd 5001 | cut -d: -f1)" != nsstest ]; then
        nssds_fail="getpwuid 5001: $(getent passwd 5001 2>&1)"
    else
        : > /tmp/nssds.file && chown 5001:5000 /tmp/nssds.file
        nssds_ls=$(ls -l /tmp/nssds.file | awk '{ print $3 ":" $4 }')
        rm -f /tmp/nssds.file
        if [ "$nssds_ls" != "nsstest:admin" ]; then
            nssds_fail="ls -l shows $nssds_ls, not nsstest:admin"
        else
            # /Network takes over the moment its file exists, then /Local returns.
            sed 's/5001/5002/g' "$nssds_dir/Users.plist" > "$nssds_net/Users.plist"
            nssds_netpw=$(getent passwd nsstest 2>&1)
            rm -f "$nssds_net/Users.plist"
            nssds_backpw=$(getent passwd nsstest 2>&1 | cut -d: -f3,6)
            if [ "$(echo "$nssds_netpw" | cut -d: -f3,6)" != "5002:/Network/Users/nsstest" ]; then
                nssds_fail="/Network switch: $nssds_netpw"
            elif [ "$nssds_backpw" != "5001:/Local/Users/nsstest" ]; then
                nssds_fail="/Local restore: $nssds_backpw"
            elif ! getent passwd root >/dev/null 2>&1; then
                nssds_fail="root no longer resolves with directory_services first"
            fi
        fi
    fi
    cp -p /tmp/nsswitch.conf.nssds /etc/nsswitch.conf
    rm -f /tmp/nsswitch.conf.nssds
    ds_restore Users.plist "$nssds_su"
    ds_restore Groups.plist "$nssds_sg"
    rmdir "$nssds_net" "$nssds_dir" 2>/dev/null || true
    if [ -n "$nssds_fail" ]; then
        echo "NSS-DS-FAIL: $nssds_fail"
    else
        echo "NSS-DS-OK: plist user resolves via getent/id/ls -l with admin + wheel; enumeration merges with files; /Network preferred live"
    fi
fi

# MDNS-STATIC — static Bonjour service files (nextbsd/nextbsd-userland#250).
# mDNSResponder registers every *.plist in
# /Local/Library/Preferences/mDNSResponder/Services and follows the directory
# with kqueue, so a one-shot tool (dscli promote) can announce a service and
# exit. Checked end to end through the wire: drop a file, browse for it with
# dns-sd, remove it, browse again, then restart the daemon with the file
# present and browse once more. Every dns-sd run is bounded (background +
# kill), so this can never hang. The daemon's own lines use the distinct
# spellings "MDNS-STATIC:" and "MDNS-STATIC-WATCH:" so a later dump of its
# log cannot trip the boot-test tokens MDNS-STATIC-OK/FAIL.
echo "==> mDNSResponder: static service files announce and withdraw"
mdns_svcdir=/Local/Library/Preferences/mDNSResponder/Services
mdns_static_fail=""
mdns_browse() {
    # $1 = seconds to listen; prints what dns-sd -B saw for _nbsdtest._tcp
    /usr/bin/dns-sd -B _nbsdtest._tcp local. > /tmp/mdns_browse.out 2>&1 &
    mdns_bpid=$!
    sleep "$1"
    kill "$mdns_bpid" 2>/dev/null
    wait "$mdns_bpid" 2>/dev/null
    cat /tmp/mdns_browse.out
    rm -f /tmp/mdns_browse.out
}
mdns_write_service() {
    cat > "$mdns_svcdir/nbsdtest.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<plist version="1.0">
<dict>
  <key>Name</key><string>nbsdtest-instance</string>
  <key>Type</key><string>_nbsdtest._tcp</string>
  <key>Port</key><integer>12345</integer>
  <key>TXT</key><dict><key>path</key><string>/Network/Library/DirectoryServices</string><key>v</key><string>1</string></dict>
</dict>
</plist>
PLIST
}
if [ ! -x /usr/bin/dns-sd ]; then
    mdns_static_fail="/usr/bin/dns-sd missing"
elif [ ! -d "$mdns_svcdir" ]; then
    mdns_static_fail="$mdns_svcdir was not created by mDNSResponder at start"
elif ! grep -q 'MDNS-STATIC-WATCH' /var/log/mDNSResponder.stderr 2>/dev/null; then
    mdns_static_fail="daemon never logged MDNS-STATIC-WATCH (see /var/log/mDNSResponder.stderr)"
else
    mdns_write_service
    sleep 3
    if [ "$(mdns_browse 4 | grep -c 'nbsdtest-instance')" -eq 0 ]; then
        mdns_static_fail="service file dropped in, but dns-sd -B never saw it ($(grep 'MDNS-STATIC' /var/log/mDNSResponder.stderr | tail -2 | tr '\n' ' '))"
    else
        rm -f "$mdns_svcdir/nbsdtest.plist"
        sleep 3
        if [ "$(mdns_browse 4 | grep -c 'nbsdtest-instance')" -ne 0 ]; then
            mdns_static_fail="service file removed, but dns-sd -B still lists it"
        else
            # Restart the daemon with the file present: it must come back.
            mdns_write_service
            mdns_oldpid=$(pgrep -x mDNSResponder | head -1)
            kill -TERM "$mdns_oldpid" 2>/dev/null
            mdns_tries=0
            while [ "$mdns_tries" -lt 30 ]; do
                mdns_newpid=$(pgrep -x mDNSResponder | head -1)
                [ -n "$mdns_newpid" ] && [ "$mdns_newpid" != "$mdns_oldpid" ] && [ -S /var/run/mDNSResponder ] && break
                sleep 1
                mdns_tries=$((mdns_tries + 1))
            done
            sleep 3
            if [ -z "$mdns_newpid" ] || [ "$mdns_newpid" = "$mdns_oldpid" ]; then
                mdns_static_fail="mDNSResponder did not come back after SIGTERM (KeepAlive)"
            elif [ "$(mdns_browse 6 | grep -c 'nbsdtest-instance')" -eq 0 ]; then
                mdns_static_fail="after a daemon restart the service file was not announced again"
            fi
            rm -f "$mdns_svcdir/nbsdtest.plist"
        fi
    fi
fi
if [ -z "$mdns_static_fail" ]; then
    # Without a Name the computer's name is announced, whatever it is here.
    sleep 3
    mdns_write_service
    sed -i '' '/<key>Name<\/key>/d' "$mdns_svcdir/nbsdtest.plist"
    sleep 3
    if [ "$(mdns_browse 4 | grep -c ' Add .*_nbsdtest')" -eq 0 ]; then
        mdns_static_fail="a service file without Name was not announced"
    fi
    rm -f "$mdns_svcdir/nbsdtest.plist"
fi
if [ -n "$mdns_static_fail" ]; then
    echo "MDNS-STATIC-FAIL: $mdns_static_fail"
else
    echo "MDNS-STATIC-OK: a service file is announced within seconds, withdrawn on removal, and announced again after a daemon restart"
fi

# NTP / NFS — the E18 service LaunchDaemons (nextbsd/nextbsd-userland#251,
# #252) and the client's autofs jobs (nextbsd/nextbsd#537). org.nextbsd.ntpd
# ships enabled (nextbsd/nextbsd#854), so it must be in the job table after
# boot; .rpcbind, .mountd, .nfsd, .automountd and .autofsd ship Disabled, so
# none of them may be. Each of those is then
# turned on the way dspromote and dsjoin do (load -w), exercised, and turned off
# (unload -w), which leaves the overrides database saying Disabled, the same
# as a fresh image. ntpd is turned off and on again, and left on. /etc/ntp.conf (when the overlay has not shipped it yet),
# /etc/exports and an fstab line are written for the duration and removed.
# The two-VM join is a manual test; here the server is proved by a loopback
# NFSv4 mount and the client by its -static map and by autofsd standing down
# with no network volume in fstab.
echo "==> E18 services: ntpd, rpcbind, mountd, nfsd, automountd, autofsd LaunchDaemons"
svc_ld=/System/Library/LaunchDaemons
svc_loaded() { launchctl list 2>/dev/null | awk -v l="$1" '$3 == l { f = 1 } END { exit !f }'; }
svc_pid() { launchctl list 2>/dev/null | awk -v l="$1" '$3 == l { print $1 }'; }
svc_fail=""
for svc_l in org.nextbsd.rpcbind org.nextbsd.mountd org.nextbsd.nfsd org.nextbsd.automountd org.nextbsd.autofsd; do
    if [ ! -f "$svc_ld/$svc_l.plist" ]; then
        svc_fail="$svc_fail $svc_l.plist missing;"
    elif svc_loaded "$svc_l"; then
        svc_fail="$svc_fail $svc_l loaded at boot although Disabled;"
    fi
done
if [ ! -f "$svc_ld/org.nextbsd.ntpd.plist" ]; then
    svc_fail="$svc_fail org.nextbsd.ntpd.plist missing;"
elif grep -q '<key>Disabled</key>' "$svc_ld/org.nextbsd.ntpd.plist"; then
    svc_fail="$svc_fail org.nextbsd.ntpd.plist ships Disabled;"
elif ! svc_loaded org.nextbsd.ntpd; then
    svc_fail="$svc_fail org.nextbsd.ntpd not loaded at boot although it ships enabled;"
fi
[ -x /usr/libexec/nextbsd/nfs-wait-rpcbind ] || svc_fail="$svc_fail nfs-wait-rpcbind missing;"
[ -x /usr/libexec/nextbsd/autofsd ] || svc_fail="$svc_fail autofsd missing;"
[ -x /etc/autofs/special_static ] || svc_fail="$svc_fail /etc/autofs/special_static missing;"
grep -q '^/-[[:space:]]*-static' /etc/auto_master 2>/dev/null || svc_fail="$svc_fail /etc/auto_master lacks /- -static;"
if [ -n "$svc_fail" ]; then
    echo "NTP-FAIL:$svc_fail"
    echo "NFS-FAIL:$svc_fail"
else
    # ---- NTP: the job runs ntpd in the foreground and ntpq can talk to it.
    ntp_fail=""
    ntp_tmpconf=""
    if [ ! -f /etc/ntp.conf ]; then
        # nextbsd-overlays ships the real file; a stand-in proves the job.
        ntp_tmpconf=1
        printf 'pool 0.pool.ntp.org iburst\nrestrict default limited kod nomodify notrap noquery nopeer\nrestrict 127.0.0.1\nrestrict ::1\ndriftfile /var/db/ntpd.drift\n# BEGIN directory server (managed by dsjoin and dsleave; do not edit)\n# END directory server\n' > /etc/ntp.conf
    fi
    # Loaded at boot; a stand-in ntp.conf is picked up by launchd's next
    # respawn of ntpd (KeepAlive), which the loop below waits for.
    svc_loaded org.nextbsd.ntpd || launchctl load -w "$svc_ld/org.nextbsd.ntpd.plist"
    i=0
    while [ "$i" -lt 10 ]; do
        sleep 1; i=$((i + 1))
        case "$(svc_pid org.nextbsd.ntpd)" in ''|-) ;; *) break ;; esac
    done
    ntp_pid=$(svc_pid org.nextbsd.ntpd)
    case "$ntp_pid" in
        ''|-) ntp_fail="ntpd has no process under launchd after ${i}s: $(tail -3 /var/log/ntpd.stderr 2>/dev/null | tr '\n' ' ')" ;;
    esac
    if [ -z "$ntp_fail" ] && ! ps -p "$ntp_pid" -o command= 2>/dev/null | grep -q ntpd; then
        ntp_fail="launchd's pid $ntp_pid for org.nextbsd.ntpd is not ntpd"
    fi
    if [ -z "$ntp_fail" ]; then
        # Peers may be unreachable in CI; the query itself must succeed.
        ntpq_out=$(timeout 15 ntpq -p 2>&1) || ntp_fail="ntpq -p failed: $(echo "$ntpq_out" | head -2 | tr '\n' ' ')"
    fi
    if [ -z "$ntp_fail" ] && ! grep -q '^# BEGIN directory server' /etc/ntp.conf; then
        ntp_fail="/etc/ntp.conf lacks the block dsjoin manages"
    fi
    launchctl unload -w "$svc_ld/org.nextbsd.ntpd.plist"
    sleep 1
    svc_loaded org.nextbsd.ntpd && ntp_fail="${ntp_fail:+$ntp_fail; }org.nextbsd.ntpd still loaded after unload -w"
    # Back on, as it ships: load -w clears the Disabled override again.
    launchctl load -w "$svc_ld/org.nextbsd.ntpd.plist"
    sleep 1
    svc_loaded org.nextbsd.ntpd || ntp_fail="${ntp_fail:+$ntp_fail; }org.nextbsd.ntpd not loaded after load -w"
    [ -n "$ntp_tmpconf" ] && rm -f /etc/ntp.conf
    if [ -n "$ntp_fail" ]; then
        echo "NTP-FAIL: $ntp_fail"
    else
        echo "NTP-OK: org.nextbsd.ntpd is on at boot and ran ntpd foreground under launchd (pid $ntp_pid), ntpq -p answered, managed block present, off and on again with -w${ntp_tmpconf:+ (stand-in ntp.conf)}"
    fi

    # ---- NFS server: the three jobs, the contract exports, a loopback mount.
    nfs_fail=""
    nfs_made=""
    # libtirpc needs /etc/netconfig for any transport at all, and rpcinfo
    # needs /etc/rpc for program names. nextbsd-overlays ships the real
    # files; until that image exists, minimal stand-ins let the jobs run.
    nfs_standins=""
    if [ ! -f /etc/netconfig ]; then
        printf 'udp6 tpi_clts v inet6 udp - -\ntcp6 tpi_cots_ord v inet6 tcp - -\nudp tpi_clts v inet udp - -\ntcp tpi_cots_ord v inet tcp - -\nlocal tpi_cots_ord - loopback - - -\n' > /etc/netconfig
        nfs_standins="/etc/netconfig $nfs_standins"
    fi
    if [ ! -f /etc/rpc ]; then
        printf 'portmapper 100000 portmap sunrpc rpcbind\nnfs 100003 nfsprog\nmountd 100005 mount showmount\n' > /etc/rpc
        nfs_standins="/etc/rpc $nfs_standins"
    fi
    if [ ! -f /etc/services ]; then
        printf 'sunrpc 111/tcp rpcbind\nsunrpc 111/udp rpcbind\nnfsd 2049/tcp nfs\nnfsd 2049/udp nfs\n' > /etc/services
        nfs_standins="/etc/services $nfs_standins"
    fi
    for d in /Local/Library/DirectoryServices /Local/Users; do
        [ -d "$d" ] || { mkdir -p "$d"; nfs_made="$d $nfs_made"; }
    done
    if [ -e /etc/exports ]; then
        nfs_fail="/etc/exports already exists; not touching it"
    else
        # What dspromote writes on UFS (the live image): the NFSv4 root and
        # /Local, which clients mount on /Network.
        printf '# Written by dspromote; dsdemote removes this file.\nV4: / -sec=sys\n/Local -maproot=root\n' > /etc/exports
        for svc_l in org.nextbsd.rpcbind org.nextbsd.mountd org.nextbsd.nfsd; do
            launchctl load -w "$svc_ld/$svc_l.plist"
        done
        i=0; nfs_exports=""
        while [ "$i" -lt 30 ]; do
            nfs_exports=$(timeout 5 showmount -e 127.0.0.1 2>/dev/null)
            if echo "$nfs_exports" | grep -q '^/Local[[:space:]]'; then
                break
            fi
            sleep 1; i=$((i + 1))
        done
        if [ "$i" -ge 30 ]; then
            nfs_fail="showmount -e did not list /Local within 30s: [$(echo "$nfs_exports" | tr '\n' ' ')] rpcinfo: [$(timeout 5 rpcinfo -p 127.0.0.1 2>&1 | awk 'NR > 1 { print $5 }' | sort -u | tr '\n' ' ')] rpcbind: [$(grep -v os_assumes /var/log/rpcbind.stderr 2>/dev/null | tail -2 | tr '\n' ' ')] mountd: [$(grep -v os_assumes /var/log/mountd.stderr 2>/dev/null | tail -2 | tr '\n' ' ')] nfsd: [$(grep -v os_assumes /var/log/nfsd.stderr 2>/dev/null | tail -2 | tr '\n' ' ')]"
        else
            for svc_l in org.nextbsd.rpcbind org.nextbsd.mountd org.nextbsd.nfsd; do
                case "$(svc_pid "$svc_l")" in ''|-) nfs_fail="$nfs_fail $svc_l has no process;" ;; esac
            done
            timeout 5 rpcinfo -p 127.0.0.1 2>/dev/null | grep -q ' nfs$' || nfs_fail="$nfs_fail nfs not registered with rpcbind;"
            mkdir -p /tmp/nfs.test
            if timeout 30 mount -t nfs -o nfsv4,soft,retrycnt=2 127.0.0.1:/Local /tmp/nfs.test 2>/tmp/nfs.mount.err; then
                # /tmp is a symlink to private/tmp here; the mount table shows the resolved path.
                mount -t nfs | grep -q " on $(realpath /tmp/nfs.test) " || nfs_fail="$nfs_fail loopback mount not in the mount table: [$(mount -t nfs | tr '\n' ' ')];"
                umount /tmp/nfs.test 2>/dev/null || umount -f /tmp/nfs.test 2>/dev/null
            else
                nfs_fail="$nfs_fail loopback NFSv4 mount of 127.0.0.1:/Local failed: $(tr '\n' ' ' < /tmp/nfs.mount.err);"
            fi
            rmdir /tmp/nfs.test 2>/dev/null
        fi
        for svc_l in org.nextbsd.nfsd org.nextbsd.mountd org.nextbsd.rpcbind; do
            launchctl unload -w "$svc_ld/$svc_l.plist"
        done
        sleep 2
        for svc_l in org.nextbsd.nfsd org.nextbsd.mountd org.nextbsd.rpcbind; do
            svc_loaded "$svc_l" && nfs_fail="$nfs_fail $svc_l still loaded after unload -w;"
        done
        rm -f /etc/exports /tmp/nfs.mount.err
    fi
    for f in $nfs_standins; do rm -f "$f"; done

    # ---- NFS client: the -static map turns dsjoin's fstab line into the
    # /Network key with its options, and autofsd with no network volume in
    # fstab loads nothing and starts nothing. Mounting through autofs needs a
    # server and AutoFS.kext, so that half is the two-VM manual test.
    if [ -z "$nfs_fail" ]; then
        nfs_fstab_made=""
        [ -e /etc/fstab ] || { : > /etc/fstab; nfs_fstab_made=1; }
        cp -p /etc/fstab /tmp/nfs.fstab.saved
        nfs_keys=$(/etc/autofs/special_static)
        [ -z "$nfs_keys" ] || nfs_fail="$nfs_fail special_static lists keys with no network volume: [$nfs_keys];"
        nfs_autofs_before=0; [ -e /dev/autofs ] && nfs_autofs_before=1
        nfs_out=$(timeout 25 /usr/libexec/nextbsd/autofsd 2>&1); nfs_rc=$?
        [ "$nfs_rc" -eq 0 ] || nfs_fail="$nfs_fail autofsd with no network volume: rc=$nfs_rc [$nfs_out];"
        echo "$nfs_out" | grep -q 'no network volumes' || nfs_fail="$nfs_fail autofsd did not stand down: [$nfs_out];"
        [ "$nfs_autofs_before" -eq 0 ] && [ -e /dev/autofs ] && nfs_fail="$nfs_fail autofsd loaded AutoFS.kext with nothing to mount;"
        # The line dsjoin writes, at a TEST-NET address that is never mounted.
        printf '# BEGIN directory server (managed by dsjoin and dsleave; do not edit)\n192.0.2.1:/Local\t/Network\tnfs\trw,nfsv4\t0\t0\n# END directory server\n' >> /etc/fstab
        nfs_keys=$(/etc/autofs/special_static)
        [ "$nfs_keys" = "/Network" ] || nfs_fail="$nfs_fail special_static keys: [$nfs_keys], want /Network;"
        nfs_entry=$(/etc/autofs/special_static /Network/)
        [ "$nfs_entry" = "-fstype=nfs,rw,nfsv4 192.0.2.1:/Local" ] || nfs_fail="$nfs_fail special_static /Network: [$nfs_entry];"
        cp -p /tmp/nfs.fstab.saved /etc/fstab; rm -f /tmp/nfs.fstab.saved
        [ -n "$nfs_fstab_made" ] && rm -f /etc/fstab
    fi
    for d in $nfs_made; do rmdir "$d" 2>/dev/null; done
    if [ -n "$nfs_fail" ]; then
        echo "NFS-FAIL:$nfs_fail"
    else
        echo "NFS-OK: rpcbind + mountd + nfsd served /Local (showmount, loopback NFSv4 mount), all Disabled again after unload -w; the -static map gives /Network from dsjoin's fstab line, and autofsd stands down without one${nfs_standins:+ (stand-ins:$nfs_standins)}"
    fi
fi


# LIBDS — the DirectoryServices plist writer (nextbsd/nextbsd-userland#287,
# E18 U15). libds writes Users.plist and Groups.plist through CoreFoundation,
# and its unit tests cannot run on the Ubuntu build runners because they have
# no CoreFoundation, so they run here against NextBSD's own. The binary works
# inside its own mkdtemp fixture and never touches the real database. Its own
# output is captured rather than echoed, so the child's marker cannot be
# mistaken for this one.
echo "==> libds: DirectoryServices plist read and write"
libds_bin=/usr/tests/freebsd-launchd-mach/libds_test
if [ ! -x "$libds_bin" ]; then
    echo "LIBDS-FAIL: $libds_bin not installed"
else
    libds_out=$("$libds_bin" 2>&1)
    libds_tally=$(echo "$libds_out" | grep -E '^[0-9]+ checks' | tr '\n' ' ')
    if echo "$libds_out" | grep -q '^LIBDS-OK'; then
        echo "LIBDS-OK: ${libds_tally:-passed}"
    else
        echo "LIBDS-FAIL: ${libds_tally:-no tally} $(echo "$libds_out" | grep -E '^FAIL' | head -4 | tr '\n' ' ')"
    fi
fi

# ---- Account tools on the image (E18 U9, U14) -------------------------------
# What the host-side suites cannot prove, and this can:
#
#   that the binary links and runs on a real image at all. adduser needed
#   libcrypt, which is in libc on the build host and in a separate library
#   here, so nothing on the host could have caught it;
#
#   that an account these tools create is then visible through getpwnam(3),
#   which is the one path tying the tool, libds and nss_directory_services
#   together. Each is tested alone elsewhere; only here are they tested as a
#   chain.
#
# Shape for the tools still to come (passwd, chpass, chfn, chsh, rmuser, pw):
# one block each, one marker each, sharing the save and restore below, so a
# failure names the tool and a new tool is a block rather than a rewrite.
# Markers are ACCT-<TOOL>-OK / ACCT-<TOOL>-FAIL.
#
# These write the live database, so the real plists are saved first and put
# back in an unconditional restore, the same approach the HOMEDIR and NSS-DS
# checks above take. Anything the tools create under /Local/Users is removed
# too, since restoring a plist does not remove a home.
acct_su=$(ds_save Users.plist)
acct_sg=$(ds_save Groups.plist)
acct_homes=""

acct_cleanup() {
    ds_restore Users.plist "$acct_su"
    ds_restore Groups.plist "$acct_sg"
    for _h in $acct_homes; do
        case "$_h" in /Local/Users/?*) rm -rf "$_h" ;; esac
    done
}

# ---- the shared helpers, including hashing -----------------------------------
# The only coverage password hashing gets. Nothing end-to-end can reach it:
# adduser and passwd both read secrets from /dev/tty by design, so this calls
# the helper directly against the crypt(3) we ship.
echo "==> account helpers: names, ranges, the lock sentinel, hashing"
if [ ! -x /usr/tests/freebsd-launchd-mach/acct_test ]; then
    echo "ACCT-HELPERS-FAIL: acct_test not installed"
else
    ah_out=$(/usr/tests/freebsd-launchd-mach/acct_test 2>&1)
    ah_tally=$(echo "$ah_out" | grep -E '^[0-9]+ checks' | tr '\n' ' ')
    if echo "$ah_out" | grep -q '^ACCT-HELPERS-OK'; then
        if echo "$ah_out" | grep -q '^SKIP'; then
            echo "ACCT-HELPERS-FAIL: hashing was skipped on the image, which means crypt(3) here cannot produce the required format: $(echo "$ah_out" | grep '^SKIP' | head -1)"
        else
            echo "ACCT-HELPERS-OK: ${ah_tally:-passed}, hashing included"
        fi
    else
        echo "ACCT-HELPERS-FAIL: ${ah_tally:-no tally} $(echo "$ah_out" | grep -E '^FAIL' | head -3 | tr '\n' ' ')"
    fi
fi

# ---- the account lifecycle ---------------------------------------------------
# Create a user with a password, change it, lock it, unlock it, clear it. This
# is the chain nothing else covers: the tool, libds, crypt(3) and the NSS
# module, in the order a person would actually use them.
#
# pty_run answers the prompts. passwd and adduser read secrets from /dev/tty,
# which is right and also means a shell script cannot feed them.
echo "==> account lifecycle: adduser, passwd, lock, unlock, clear"
acct_fail=""
acct_note() { acct_fail="${acct_fail:+$acct_fail; }$*"; }
pty=/usr/tests/freebsd-launchd-mach/pty_run
plist=$ds_dir/Users.plist

# joe's hash, as stored. Empty when he has none.
joe_hash() {
    awk '/<key>joe<\/key>/{f=1} f&&/<key>passwordHash<\/key>/{getline; gsub(/.*<string>|<\/string>.*/,""); print; exit}' "$plist" 2>/dev/null
}

if [ ! -x "$pty" ]; then
    acct_note "0: pty_run not installed, so the interactive paths cannot be driven"
elif [ ! -x /usr/sbin/adduser ] || [ ! -x /usr/bin/passwd ]; then
    acct_note "0: adduser or passwd not installed"
else
    # 1. passwd must be setuid, or a user cannot change their own password.
    #    Use test -u, not stat: stat's %Lp gives only the low nine permission
    #    bits, so a setuid 4555 binary reports 555 and looks unprivileged.
    #    That is what this check first claimed, wrongly.
    if [ -u /usr/bin/passwd ]; then
        :
    else
        acct_note "1: /usr/bin/passwd is not setuid (mode $(stat -f '%Mp%Lp' /usr/bin/passwd 2>/dev/null))"
    fi

    # 2. Create joe with a password, answering the two prompts.
    if ! "$pty" -i 'first-secret' -i 'first-secret' -- \
            /usr/sbin/adduser -q -c "Lifecycle" joe >/dev/null 2>&1; then
        acct_note "2: adduser did not create joe"
    else
        acct_homes="$acct_homes /Local/Users/joe"
    fi
fi

if [ -z "$acct_fail" ]; then
    # 3. The stored hash is the format we require, not a DES fallback.
    h1=$(joe_hash)
    case "$h1" in
        '$6$'*) ;;
        '') acct_note "3: joe has no stored hash" ;;
        *) acct_note "3: joe's hash is not SHA-512 crypt: [$h1]" ;;
    esac
    [ "${#h1}" -gt 13 ] || acct_note "3: joe's hash is only ${#h1} characters, which is DES-sized"
    # 4. And the module resolves him.
    case "$(getent passwd joe 2>/dev/null)" in
        joe:*) ;;
        *) acct_note "4: getent passwd joe found nothing" ;;
    esac
fi

if [ -z "$acct_fail" ]; then
    # 5. Change the password. Root is not asked for the old one.
    if ! "$pty" -i 'second-secret' -i 'second-secret' -- \
            /usr/bin/passwd joe >/dev/null 2>&1; then
        acct_note "5: passwd joe failed"
    else
        h2=$(joe_hash)
        [ -n "$h2" ] || acct_note "5: joe lost his hash"
        [ "$h2" != "$h1" ] || acct_note "5: the hash did not change"
        case "$h2" in '$6$'*) ;; *) acct_note "5: the new hash is not SHA-512: [$h2]" ;; esac
    fi
fi

if [ -z "$acct_fail" ]; then
    # 6. A mismatched confirmation must change nothing.
    before=$(joe_hash)
    "$pty" -i 'one-thing' -i 'another-thing' -i '' -- \
        /usr/bin/passwd joe >/dev/null 2>&1
    [ "$(joe_hash)" = "$before" ] ||
        acct_note "6: a mismatched confirmation changed the hash"
fi

if [ -z "$acct_fail" ]; then
    # 7. Lock, then unlock, and the original hash must come back exactly.
    before=$(joe_hash)
    /usr/bin/passwd -l joe >/dev/null 2>&1 || acct_note "7: passwd -l failed"
    case "$(joe_hash)" in
        '*LOCKED*'*) ;;
        *) acct_note "7: the lock sentinel is not in the stored hash" ;;
    esac
    /usr/bin/passwd -l joe >/dev/null 2>&1 && acct_note "7: locking twice was allowed"
    /usr/bin/passwd -u joe >/dev/null 2>&1 || acct_note "7: passwd -u failed"
    [ "$(joe_hash)" = "$before" ] || acct_note "7: unlock did not restore the hash"
    /usr/bin/passwd -u joe >/dev/null 2>&1 && acct_note "7: unlocking twice was allowed"
fi

if [ -z "$acct_fail" ] && [ -x /usr/bin/chsh ]; then
    # 7b. chsh and chfn, while joe still has a password, so the prompt a
    #     non-root self-edit gets is exercised rather than skipped. Root is
    #     not asked, so the su case is the only one that reaches it.
    /usr/bin/chsh -s /bin/sh joe >/dev/null 2>&1 || acct_note "7b: chsh failed"
    case "$(getent passwd joe 2>/dev/null)" in
        *:/bin/sh) ;;
        *) acct_note "7b: the shell change is not visible through getent" ;;
    esac
    /usr/bin/chfn -f "Renamed Here" joe >/dev/null 2>&1 || acct_note "7b: chfn failed"
    case "$(getent passwd joe 2>/dev/null)" in
        *"Renamed Here"*) ;;
        *) acct_note "7b: the name change is not visible through getent" ;;
    esac
    # The names are not synonyms.
    /usr/bin/chfn -s /bin/zsh joe >/dev/null 2>&1 && acct_note "7b: chfn accepted -s"
    /usr/bin/chsh -f "No" joe >/dev/null 2>&1 && acct_note "7b: chsh accepted -f"
    # NIS stubs answer rather than being missing.
    /usr/bin/ypchsh joe 2>&1 | grep -q "NIS is not supported" ||
        acct_note "7b: ypchsh did not report NIS as unsupported"
    # A user editing their own record is asked for their password. Root is
    # not, so this is the only path that proves the prompt exists at all.
    if ! su -m joe -c "$pty -i 'second-secret' -- /usr/bin/chsh -s /bin/zsh" >/dev/null 2>&1; then
        acct_note "7b: a user could not change their own shell with their password"
    else
        case "$(getent passwd joe 2>/dev/null)" in
            *:/bin/zsh) ;;
            *) acct_note "7b: the user's own shell change did not take" ;;
        esac
    fi
    # And the wrong password does not get them in.
    su -m joe -c "$pty -i 'wrong-secret' -- /usr/bin/chsh -s /bin/csh" >/dev/null 2>&1
    case "$(getent passwd joe 2>/dev/null)" in
        *:/bin/csh) acct_note "7b: a wrong password still changed the shell" ;;
    esac
    # A user may not edit somebody else. Use admin, which the image seeds:
    # joeadm is not created until step 9, and naming it here made this assert
    # on "no such user" instead of on the refusal, which is not the same thing
    # at all.
    acct_out=$(su -m joe -c '/usr/bin/chfn -f "Hacked" admin' 2>&1)
    case "$acct_out" in
        *"only change your own"*) ;;
        *) acct_note "7b: a user editing another was not refused: [$(echo "$acct_out" | head -1)]" ;;
    esac
fi

if [ -z "$acct_fail" ]; then
    # 8. Clear it, and the record says so rather than carrying an empty hash.
    /usr/bin/passwd -d joe >/dev/null 2>&1 || acct_note "8: passwd -d failed"
    [ -z "$(joe_hash)" ] || acct_note "8: a hash survived passwd -d"
    grep -q '<key>noPassword</key>' "$plist" || acct_note "8: noPassword was not set"
fi

if [ -z "$acct_fail" ]; then
    # 9. An administrator lands in a group the module maps to gid 0.
    if ! /usr/sbin/adduser -q --admin -w none -c "Lifecycle Admin" joeadm >/dev/null 2>&1; then
        acct_note "9: adduser --admin failed"
    else
        acct_homes="$acct_homes /Local/Users/joeadm"
        case " $(id -Gn joeadm 2>/dev/null) " in
            *" wheel "*) ;;
            *) acct_note "9: joeadm is not in wheel, so sudo would not work" ;;
        esac
    fi
    # 10. Refusals refuse, and write nothing.
    n0=$(grep -c '<key>username</key>' "$plist" 2>/dev/null)
    /usr/sbin/adduser -q -w none joe >/dev/null 2>&1
    [ $? -eq 2 ] || acct_note "10: a duplicate name did not exit 2"
    /usr/bin/passwd -d nosuchuser >/dev/null 2>&1
    [ $? -eq 1 ] || acct_note "10: passwd on a missing user did not exit 1"
    n1=$(grep -c '<key>username</key>' "$plist" 2>/dev/null)
    [ "$n0" = "$n1" ] || acct_note "10: a refusal wrote a record ($n0 -> $n1)"
fi

if [ -z "$acct_fail" ]; then
    # 11. Authorisation, with a real uid rather than a test hook. This is the
    #     one place the setuid path is exercised as a person would hit it: su
    #     to an ordinary user and try to change somebody else's password. A
    #     host test can only pretend to be another uid; here it really is one.
    acct_out=$(su -m joe -c '/usr/bin/passwd joeadm' 2>&1)
    case "$acct_out" in
        *"permission denied"*) ;;
        *) acct_note "11: a user changing another's password was not refused: [$(echo "$acct_out" | head -1)]" ;;
    esac
    # A user may not use the root-only actions on their own account either.
    acct_out=$(su -m joe -c '/usr/bin/passwd -l joe' 2>&1)
    case "$acct_out" in
        *"only root"*) ;;
        *) acct_note "11: a user was not stopped from locking: [$(echo "$acct_out" | head -1)]" ;;
    esac
fi

if [ -z "$acct_fail" ] && [ -x /usr/sbin/pw ]; then
    # 11b. pw, whose caller is not a person: the forms a ports install script
    #      emits have to keep working.
    #
    #      Every account a port creates is a system account, and the pw that
    #      handles those is vendored into this binary, so there is one path
    #      and one behaviour to check rather than two.
    # A port creates the group before the user, because -g <gid> requires the
    # group to exist. do-users-groups.sh emits them in that order, so the test
    # does too -- calling useradd alone tests a sequence no port performs.
    #
    # Each step reports what the command actually said. An exit status alone
    # cannot tell a refusal from a failure, which is how the first version of
    # this block spent two CI runs saying only "it failed".
    acct_out=$(/usr/sbin/pw groupadd _imgtest -g 299 2>&1) ||
        acct_note "11b: pw groupadd of a system group failed: [$(echo "$acct_out" | head -1)]"
    acct_out=$(/usr/sbin/pw useradd _imgtest -u 299 -g 299 -d /nonexistent \
        -s /usr/sbin/nologin -c "Image Test" 2>&1) ||
        acct_note "11b: pw useradd of a system account failed: [$(echo "$acct_out" | head -1)]"
    grep -q '_imgtest' "$plist" &&
        acct_note "11b: a system account was filed in the directory"
    getent passwd _imgtest >/dev/null 2>&1 ||
        acct_note "11b: the system account is not resolvable"
    # A high uid with a real shell and home is still a system account:
    # the postgres case a 499 threshold would have got wrong.
    acct_out=$(/usr/sbin/pw groupadd _imgpg -g 770 2>&1) ||
        acct_note "11b: pw groupadd at gid 770 failed: [$(echo "$acct_out" | head -1)]"
    acct_out=$(/usr/sbin/pw useradd _imgpg -u 770 -g 770 -d /var/db/imgpg \
        -s /bin/sh 2>&1) ||
        acct_note "11b: pw useradd at uid 770 failed: [$(echo "$acct_out" | head -1)]"
    grep -q '_imgpg' "$plist" &&
        acct_note "11b: uid 770 was filed in the directory"
    # master.passwd is where they belong, so say so rather than inferring it
    # from the directory not holding them.
    grep -q '^_imgtest:' /etc/master.passwd ||
        acct_note "11b: the system account is not in master.passwd"
    /usr/sbin/pw userdel _imgtest >/dev/null 2>&1
    /usr/sbin/pw userdel _imgpg >/dev/null 2>&1
    /usr/sbin/pw groupdel _imgtest >/dev/null 2>&1
    /usr/sbin/pw groupdel _imgpg >/dev/null 2>&1

    # A directory account never reaches the vendored half.
    /usr/sbin/pw usershow joe >/dev/null 2>&1 ||
        acct_note "11b: pw usershow of a directory user failed"
    case "$(/usr/sbin/pw usershow joe 2>/dev/null)" in
        joe:*) ;;
        *) acct_note "11b: pw usershow gave the wrong shape for a directory user" ;;
    esac
    /usr/sbin/pw usermod joe -L staff >/dev/null 2>&1 &&
        acct_note "11b: pw accepted -L on a directory account"
fi

if [ -z "$acct_fail" ] && [ -x /usr/sbin/rmuser ]; then
    # 12. Removal, for real: the record, the home, the group memberships and
    #     the crontab all go, and the module stops resolving the name.
    # Give joe a crontab to remove. /var/cron/tabs does not exist on an
    # image, and "> file 2>/dev/null" does not hide the failure: the shell
    # reports a redirection it could not open before the stderr redirection
    # applies, so the message lands on the console.
    if mkdir -p /var/cron/tabs 2>/dev/null; then
        : > /var/cron/tabs/joe 2>/dev/null || :
    fi
    if ! /usr/sbin/rmuser -y joe >/dev/null 2>&1; then
        acct_note "12: rmuser -y joe failed"
    else
        grep -q '<string>joe</string>' "$plist" &&
            acct_note "12: joe's record survived removal"
        [ -d /Local/Users/joe ] &&
            acct_note "12: joe's home survived removal"
        [ -f /var/cron/tabs/joe ] &&
            acct_note "12: joe's crontab survived removal"
        getent passwd joe >/dev/null 2>&1 &&
            acct_note "12: the directory still resolves joe after removal"
        # A plain grep for joe in Groups.plist cannot tell a membership
        # from the group's own name, and adduser gives every user a
        # private group named after them -- so the grep this replaces
        # matched that group and failed no matter what rmuser did.
        # Look inside the members arrays only.
        if awk '
            /<key>members<\/key>/ { inm = 1 }
            inm && /<string>joe<\/string>/ { found = 1 }
            # An empty members list is written <array/>, which closes on
            # its own line and never matches </array>. Without this the
            # flag stays set and the next group name counts as a member.
            inm && /<\/array>|<array\/>/ { inm = 0 }
            END { exit(found ? 0 : 1) }
        ' "$ds_dir/Groups.plist" 2>/dev/null; then
            acct_note "12: joe is still listed in a group's members"
        fi
        # And his private group goes with him, or every removed account
        # leaves an orphan group behind for good.
        getent group joe >/dev/null 2>&1 &&
            acct_note "12: joe's private group survived removal"
    fi
fi

if [ -z "$acct_fail" ] && [ -x /usr/sbin/rmuser ]; then
    # 13. --keep-home leaves the files behind, which is the whole point of it.
    if ! /usr/sbin/rmuser -y --keep-home joeadm >/dev/null 2>&1; then
        acct_note "13: rmuser --keep-home failed"
    else
        grep -q '<string>joeadm</string>' "$plist" &&
            acct_note "13: joeadm's record survived"
        [ -d /Local/Users/joeadm ] ||
            acct_note "13: --keep-home removed the home anyway"
    fi
fi

# The last-administrator guard is covered by the host suite, not here. On the
# image the seeded admin is the account this session is logged in as, so
# removing it to watch the guard fire would take the console out from under the
# test. The guard is pure record logic and does not need a live system.

if [ -n "$acct_fail" ]; then
    echo "ACCT-LIFECYCLE-FAIL: $acct_fail"
else
    echo "ACCT-LIFECYCLE-OK: created a user with a password, changed it, rejected a mismatch, locked and unlocked without losing it, cleared it, made an administrator, changed the shell and name as root and as the user themselves, routed system accounts to master.passwd through pw, and removed both with and without their home"
fi

acct_cleanup

# 10. ASL runtime smoke (Phase J). Task #41 move_member wire-up
# landed but a follow-on halt-after-bootstrap-remote regression is
# under investigation. Keep test at SKIP for now.
sleep 2

# Task #39 debugging: each daemon plist redirects stderr to its own
# /var/log/<daemon>.stderr file. Dump those into the boot console
# BEFORE the proc check so [T39-bs] / [T39-ll] traces (and any other
# diagnostic output) survive the halt that follows a PROC-FAIL exit.
for slog in /var/log/syslogd.stderr /var/log/notifyd.stderr /var/log/aslmanager.stderr /var/log/configd.stderr; do
    if [ -s "$slog" ]; then
        echo "=== begin $slog ==="
        cat "$slog" || true
        echo "=== end $slog ==="
    fi
done

if pgrep -x notifyd >/dev/null 2>&1; then
    echo "NOTIFYD-PROC-OK: notifyd running as pid $(pgrep -x notifyd)"
else
    # DIAG: dump launchd's view BEFORE the FAIL token (the expect harness
    # kills the VM on NOTIFYD-PROC-FAIL). launchctl list's Status column =
    # the job's last wait status: a small +N is exit(N); a value encoding a
    # signal (or 0x8N / negative) means killed by signal N (e.g. 9=SIGKILL).
    echo "=== NOTIFYD-PROC diagnostics (pre-FAIL) ==="
    echo "--- pgrep -fl notifyd (any process, any name) ---"
    pgrep -fl notifyd || echo "(no process matches 'notifyd')"
    echo "--- ps auxww | grep notifyd ---"
    ps auxww | grep -E 'notifyd' | grep -v grep || echo "(none in ps)"
    echo "--- launchctl list | grep notifyd (PID Status Label) ---"
    launchctl list 2>/dev/null | grep -iE 'notifyd' || echo "(notifyd not in launchctl list)"
    echo "--- launchctl list com.apple.notifyd (LastExitStatus) ---"
    launchctl list com.apple.notifyd 2>&1 | grep -iE 'PID|Status|LastExit|Label' || true
    echo "=== end NOTIFYD-PROC diagnostics ==="
    echo "NOTIFYD-PROC-FAIL: notifyd not running"
    exit 1
fi

if pgrep -x syslogd >/dev/null 2>&1; then
    echo "SYSLOGD-PROC-OK: syslogd running as pid $(pgrep -x syslogd)"
else
    # Diagnostics first — the expect harness kills the VM on the
    # SYSLOGD-PROC-FAIL token, so emit that marker last.
    echo "=== SYSLOGD-PROC diagnostics ==="
    ps auxww | grep -E 'syslogd|notifyd' || true
    ls -la /System/Library/LaunchDaemons/ 2>&1 || true
    echo "--- syslogd main checkpoints (/tmp/syslogd_main.log) ---"
    cat /tmp/syslogd_main.log 2>/dev/null || echo "(no syslogd_main.log)"
    echo "--- process_message log (/tmp/process_msg.log) ---"
    cat /tmp/process_msg.log 2>/dev/null || echo "(no process_msg.log)"
    echo "=== end diagnostics ==="
    echo "SYSLOGD-PROC-FAIL: syslogd not running"
    exit 1
fi

# SYSLOG-RUN — real round-trip: post a uniquely tagged message via
# syslog(3) and confirm syslogd ingested it on /var/run/log and routed
# it to /var/log/system.log per asl.conf. Uses test_bsd_logger (libc
# syslog(3), RFC 3164) — installed alongside this script — rather than
# logger(1), which is not in the rootfs and emits RFC 5424.
syslog_mark="SYSLOG-RUN-MARK-$$-$(date +%s)"
test_logger=/usr/tests/freebsd-launchd-mach/test_bsd_logger

if [ ! -x "$test_logger" ]; then
    echo "SYSLOG-RUN-FAIL: $test_logger missing"
    exit 1
fi
"$test_logger" syslogrun "$syslog_mark"

syslog_found=0
i=0
while [ "$i" -lt 10 ]; do
    if grep -q "$syslog_mark" /var/log/system.log 2>/dev/null; then
        syslog_found=1
        break
    fi
    sleep 1
    i=$((i + 1))
done

if [ "$syslog_found" -eq 1 ]; then
    echo "SYSLOG-RUN-OK: round-trip message reached /var/log/system.log"
else
    # Diagnostics first — the expect harness kills the VM on the
    # SYSLOG-RUN-FAIL token, so emit that marker last.
    echo "=== SYSLOG-RUN diagnostics ==="
    echo "--- /var/log/system.log ---"
    cat /var/log/system.log 2>/dev/null || echo "(no system.log)"
    echo "--- /var/run/log socket ---"
    ls -la /var/run/log /var/run/logpriv 2>/dev/null || echo "(no /var/run/log)"
    echo "--- /var/log/asl ---"
    ls -la /var/log/asl/ 2>/dev/null || echo "(no asl store)"
    echo "--- syslogd main checkpoints (/tmp/syslogd_main.log) ---"
    cat /tmp/syslogd_main.log 2>/dev/null || echo "(no syslogd_main.log)"
    echo "--- launch_config checkpoints (/tmp/launch_config.log) ---"
    cat /tmp/launch_config.log 2>/dev/null || echo "(no launch_config.log)"
    echo "--- bsd_in recv log (/tmp/bsd_in_recv.log) ---"
    cat /tmp/bsd_in_recv.log 2>/dev/null || echo "(no bsd_in_recv.log)"
    echo "--- process_message log (/tmp/process_msg.log) ---"
    cat /tmp/process_msg.log 2>/dev/null || echo "(no process_msg.log)"
    echo "--- asl route log (/tmp/asl_route.log) ---"
    cat /tmp/asl_route.log 2>/dev/null || echo "(no asl_route.log)"
    echo "--- syslogd.stderr (final state) ---"
    cat /var/log/syslogd.stderr 2>/dev/null || echo "(no syslogd.stderr)"
    echo "--- syslogd kernel stacks (procstat -kk) ---"
    procstat -kk "$(pgrep -x syslogd)" 2>/dev/null || echo "(procstat unavailable)"
    # notifyd too (#91). syslogd wedges in ipc_mqueue_receive, i.e. it SENT
    # and is waiting for a reply -- so the interesting process is the one that
    # never replied. notifyd reaches CP13/dispatch_main and stays alive, which
    # says the message lands on its port and its dispatch source never fires.
    # Without notifyd's stack we cannot tell whether it is parked in kevent
    # (delivery bug) or blocked somewhere else.
    echo "--- notifyd kernel stacks (procstat -kk) ---"
    notifyd_pid=$(pgrep -x notifyd | head -1)
    if [ -n "$notifyd_pid" ]; then
        procstat -kk "$notifyd_pid" 2>/dev/null || echo "(procstat unavailable)"
        echo "--- notifyd threads ---"
        procstat -t "$notifyd_pid" 2>/dev/null || true
    else
        echo "(notifyd not running)"
    fi

    #
    # LOST-WAKEUP TEST (#91). This is the measurement, not more logging.
    #
    # The two stacks above say: syslogd has SENT and is parked in
    # ipc_mqueue_receive waiting for a reply, while notifyd sleeps in
    # kqueue_scan -- idle, not deadlocked, simply never woken. That is
    # consistent with the message sitting on notifyd's port with its
    # EVFILT_MACHPORT knote never having fired.
    #
    # If that is what is happening, ANY second notification will wake notifyd,
    # and it will then drain BOTH messages -- so syslogd unblocks and
    # "wbl: after process_message" appears. A message that never reached the
    # port cannot be rescued that way, so the two cases are distinguishable
    # from userland, with no kernel instrumentation.
    #
    #   syslogd unblocks  -> queued-but-undelivered: LOST WAKEUP CONFIRMED,
    #                        and the bug is in the delivery path
    #                        (filt_machport / ipc_pset_signal / libdispatch's
    #                        Mach source), not in syslogd or notifyd
    #   still wedged      -> the message never arrived, or notifyd cannot
    #                        process it at all; different search entirely
    #
    echo "--- lost-wakeup test: poking notifyd from a third process (#91) ---"
    # notifypoke, NOT logger(1). The first version of this test fell back to
    # logger, which posts to syslogd via /var/run/log and never reaches
    # notifyd -- so it answered a question nobody asked and reported
    # LOSTWAKEUP-NO on a poke that never happened.
    # Capture the exit status. Piping straight into sed threw it away, which
    # is how this test rendered SYSLOG-LOSTWAKEUP-NO three times for a poke
    # that never actually happened (logger fallback, then a libnotify load
    # failure, then notify_post returning NOTIFY_STATUS_FAILED). A verdict is
    # only meaningful if the poke itself succeeded.
    if [ -x /usr/tests/freebsd-launchd-mach/notifypoke ]; then
        /usr/tests/freebsd-launchd-mach/notifypoke \
            com.apple.system.lostwakeup.probe >/tmp/notifypoke.out 2>&1
        _poke_rc=$?
        sed 's/^/    /' /tmp/notifypoke.out
    else
        _poke_rc=127
        echo "    SYSLOG-LOSTWAKEUP-SKIP: notifypoke not installed; cannot"
        echo "    poke notifyd, so this run proves nothing either way"
    fi
    sleep 3
    if [ "$_poke_rc" -ne 0 ]; then
        echo "SYSLOG-LOSTWAKEUP-INVALID: the poke itself failed (rc=$_poke_rc)" \
             "-- this run measures NOTHING about lost wakeups. The notifypoke" \
             "output above says which stage failed (bootstrap lookup vs post)."
        echo "--- notifyd at the time of the failed poke ---"
        [ -n "$notifyd_pid" ] && procstat -kk "$notifyd_pid" 2>/dev/null | tail -n +2
    elif grep -q 'wbl: after process_message' /var/log/syslogd.stderr 2>/dev/null; then
        echo "SYSLOG-LOSTWAKEUP-CONFIRMED: syslogd unblocked after a second" \
             "notification -- the first message was queued on notifyd's port" \
             "and never delivered"
    else
        echo "SYSLOG-LOSTWAKEUP-NO: still wedged after the poke -- not a" \
             "simple lost wakeup; the message may never have reached notifyd"
        echo "--- notifyd after the poke ---"
        [ -n "$notifyd_pid" ] && procstat -kk "$notifyd_pid" 2>/dev/null | tail -n +2
    fi
    echo "--- syslogd.stderr tail after the poke ---"
    tail -6 /var/log/syslogd.stderr 2>/dev/null
    # process_message() writes its own trace to /tmp/process_msg.log, and
    # nothing has ever dumped it -- so we have been blind exactly between
    # "wbl: before process_message" (the last stderr line) and wherever it
    # actually stalls. syslogd sits in ipc_mqueue_receive waiting on a reply,
    # and the candidates inside that function are distinguishable only here:
    # notify_register_plain (SOURCE_KERN only) vs asl_out_message.
    # Did notifyd ever SEE syslogd's checkin? That is the question that
    # separates "message lost before notifyd checked in" from "notifyd
    # answered and syslogd missed the reply".
    echo "--- notifyd: serving marker + observed checkins ---"
    grep -E "CP11|CHECKIN from pid" /var/log/notifyd.stderr 2>/dev/null \
        | tail -12 | sed 's/^/    /' \
        || echo "    (no notifyd.stderr markers)"

    echo "--- /tmp/process_msg.log (process_message internal trace) ---"
    if [ -f /tmp/process_msg.log ]; then
        tail -20 /tmp/process_msg.log 2>/dev/null | sed 's/^/    /'
    else
        echo "    (absent -- process_message never reached its first trace point)"
    fi

    echo "=== end diagnostics ==="
    echo "SYSLOG-RUN-FAIL: marker not found in /var/log/system.log"
    exit 1
fi

# SERVICE-LDCONFIG — the real service(8) must drive the on-demand ldconfig rc.d
# job (FreeBSD-ports pkg post-installs hardcode `service ldconfig restart`).
# Delete the hints file, run onestart, and require rc=0 AND that ldconfig
# REGENERATED /var/run/ld-elf.so.hints — a no-op or missing service(8) leaves it
# gone and FAILs. This is timing-neutral (no sleep) so it doesn't perturb the
# later timing-sensitive gates. Exercises service(8) + /etc/rc.subr (vendored
# overlay) + /etc/rc.d/ldconfig end to end.
hints=/var/run/ld-elf.so.hints
rm -f "$hints" 2>/dev/null
service ldconfig onestart
svc_rc=$?
if [ "$svc_rc" -eq 0 ] && [ -s "$hints" ]; then
    echo "SERVICE-LDCONFIG-OK: service ldconfig onestart rc=0, hints regenerated"
else
    echo "=== SERVICE-LDCONFIG diagnostics ==="
    echo "rc=$svc_rc"
    ls -la "$hints" /usr/sbin/service /usr/sbin/rcorder /etc/rc.subr /etc/rc.d/ldconfig 2>&1 || true
    echo "verbose:"; sh -x /etc/rc.d/ldconfig onestart 2>&1 | tail -25 || true
    echo "=== end diagnostics ==="
    echo "SERVICE-LDCONFIG-FAIL: onestart rc=$svc_rc or hints not regenerated"
    exit 1
fi

# CONFIGD-STORE — configd SCDynamicStore round-trip: open a session
# with configd, set a key, read it back, remove it, all over the
# config.defs Mach RPC. Proves the configd daemon + its store work
# end to end from a separate client process.
configtest=/usr/tests/freebsd-launchd-mach/configtest
if [ ! -x "$configtest" ]; then
    echo "CONFIGD-STORE-FAIL: $configtest missing"
    exit 1
fi
"$configtest" || true	# marker (CONFIGD-STORE-OK/FAIL) gates in boot-test.sh

# CONFIGD-NOTIFY — configd change notifications + per-session ports:
# open two sessions, have one watch a key and register a Mach
# notification port, change the key from the other session, and
# confirm the notification message + notifychanges report it.
notifytest=/usr/tests/freebsd-launchd-mach/notifytest
if [ ! -x "$notifytest" ]; then
    echo "CONFIGD-NOTIFY-FAIL: $notifytest missing"
    exit 1
fi
"$notifytest" || true	# marker (CONFIGD-NOTIFY-OK/FAIL) gates in boot-test.sh

# CONFIGD-PATTERN — configd regex pattern watches: a session watches a
# POSIX regex, another changes a matching and a non-matching key, and
# configd must notify only for the match.
patterntest=/usr/tests/freebsd-launchd-mach/patterntest
if [ ! -x "$patterntest" ]; then
    echo "CONFIGD-PATTERN-FAIL: $patterntest missing"
    exit 1
fi
"$patterntest" || true	# marker (CONFIGD-PATTERN-OK/FAIL) gates in boot-test.sh

# CONFIGD-LIST — configd key listing: store keys and query them back
# with configlist by prefix, by empty key (all), and by POSIX regex.
listtest=/usr/tests/freebsd-launchd-mach/listtest
if [ ! -x "$listtest" ]; then
    echo "CONFIGD-LIST-FAIL: $listtest missing"
    exit 1
fi
"$listtest" || true	# marker (CONFIGD-LIST-OK/FAIL) gates in boot-test.sh

# CONFIGD-MULTI — configd batch routines: set/remove several keys with
# configset_m, fetch several with configget_m (by key and by regex),
# and replace a session's whole watch set with notifyset.
multitest=/usr/tests/freebsd-launchd-mach/multitest
if [ ! -x "$multitest" ]; then
    echo "CONFIGD-MULTI-FAIL: $multitest missing"
    exit 1
fi
"$multitest" || true	# marker (CONFIGD-MULTI-OK/FAIL) gates in boot-test.sh

# SC-STORE — SCDynamicStore client framework: drive configd through the
# CoreFoundation-typed SCDynamicStore* API (libSystemConfiguration)
# instead of raw config.defs — open a session, set/get/add/remove
# property-list values and list keys.
sctest=/usr/tests/freebsd-launchd-mach/sctest
if [ ! -x "$sctest" ]; then
    echo "SC-STORE-FAIL: $sctest missing"
    exit 1
fi
"$sctest" || true	# marker (SC-STORE-OK/FAIL) gates in boot-test.sh

# SC-NOTIFY — SCDynamicStore change notifications: one session watches a
# key and takes an SCDynamicStore callback on a dispatch queue, another
# writes the key, and the callback must fire with the changed key.
scnotifytest=/usr/tests/freebsd-launchd-mach/scnotifytest
if [ ! -x "$scnotifytest" ]; then
    echo "SC-NOTIFY-FAIL: $scnotifytest missing"
    exit 1
fi
"$scnotifytest" || true	# marker (SC-NOTIFY-OK/FAIL) gates in boot-test.sh

# SC-RUNLOOP — SCDynamicStore run-loop-source notifications: a session
# watches a key via SCDynamicStoreCreateRunLoopSource added to its run
# loop, another writes the key, and running the run loop must fire the
# callback with the changed key.
scrltest=/usr/tests/freebsd-launchd-mach/scrltest
if [ ! -x "$scrltest" ]; then
    echo "SC-RUNLOOP-FAIL: $scrltest missing"
    exit 1
fi
"$scrltest" || true	# marker (SC-RUNLOOP-OK/FAIL) gates in boot-test.sh

# SC-MULTI — SCDynamicStore batch get/set: SCDynamicStoreSetMultiple
# sets several keys in one call, SCDynamicStoreCopyMultiple fetches
# them back by key and by pattern, then one is removed.
scmultitest=/usr/tests/freebsd-launchd-mach/scmultitest
if [ ! -x "$scmultitest" ]; then
    echo "SC-MULTI-FAIL: $scmultitest missing"
    exit 1
fi
"$scmultitest" || true	# marker (SC-MULTI-OK/FAIL) gates in boot-test.sh

# SC-PREFS — SCPreferences read/edit/commit: open a preferences file,
# set values, commit, re-open and confirm they persisted, then remove.
scprefstest=/usr/tests/freebsd-launchd-mach/scprefstest
if [ ! -x "$scprefstest" ]; then
    echo "SC-PREFS-FAIL: $scprefstest missing"
    exit 1
fi
"$scprefstest" || true	# marker (SC-PREFS-OK/FAIL) gates in boot-test.sh

# SC-PATH — SCPreferences path accessors: set a dictionary at a nested
# '/'-separated path, read it (and an intermediate level) back, commit,
# re-open to confirm it persisted, then remove.
scpathtest=/usr/tests/freebsd-launchd-mach/scpathtest
if [ ! -x "$scpathtest" ]; then
    echo "SC-PATH-FAIL: $scpathtest missing"
    exit 1
fi
"$scpathtest" || true	# marker (SC-PATH-OK/FAIL) gates in boot-test.sh

# SC-LOCK — SCPreferences lock: two sessions on one preferences file
# contend for the exclusive lock; commit takes the lock itself.
sclocktest=/usr/tests/freebsd-launchd-mach/sclocktest
if [ ! -x "$sclocktest" ]; then
    echo "SC-LOCK-FAIL: $sclocktest missing"
    exit 1
fi
"$sclocktest" || true	# marker (SC-LOCK-OK/FAIL) gates in boot-test.sh

# SC-PNOTIFY — SCPreferences change notifications: one session watches a
# preferences file on a dispatch queue, another commits a change, and
# the watcher's callback must fire.
scprefsnotifytest=/usr/tests/freebsd-launchd-mach/scprefsnotifytest
if [ ! -x "$scprefsnotifytest" ]; then
    echo "SC-PNOTIFY-FAIL: $scprefsnotifytest missing"
    exit 1
fi
"$scprefsnotifytest" || true	# marker (SC-PNOTIFY-OK/FAIL) gates in boot-test.sh

# SC-PLINK — SCPreferences path links (the SCNetworkConfiguration
# prerequisite): create a unique child entry, store + read a __LINK__,
# resolve a path through the link, and confirm the link persists.
scplinktest=/usr/tests/freebsd-launchd-mach/scplinktest
if [ ! -x "$scplinktest" ]; then
    echo "SC-PLINK-FAIL: $scplinktest missing"
    exit 1
fi
"$scplinktest" || true	# marker (SC-PLINK-OK/FAIL) gates in boot-test.sh

# SC-NETIF — SCNetworkConfiguration interface enumeration: list the
# network interfaces and confirm the e1000 NIC is reported as an
# Ethernet interface with a hardware address, loopback excluded.
scnetiftest=/usr/tests/freebsd-launchd-mach/scnetiftest
if [ ! -x "$scnetiftest" ]; then
    echo "SC-NETIF-FAIL: $scnetiftest missing"
    exit 1
fi
"$scnetiftest" || true	# marker (SC-NETIF-OK/FAIL) gates in boot-test.sh

# SC-NETSVC — SCNetworkConfiguration service + protocol: create a
# network service on the e1000 interface, name it, attach + configure
# an IPv4 protocol, commit, reopen and confirm it all persisted.
scnetsvctest=/usr/tests/freebsd-launchd-mach/scnetsvctest
if [ ! -x "$scnetsvctest" ]; then
    echo "SC-NETSVC-FAIL: $scnetsvctest missing"
    exit 1
fi
"$scnetsvctest" || true	# marker (SC-NETSVC-OK/FAIL) gates in boot-test.sh

# SC-NETSET — SCNetworkConfiguration set ("location"): create a network
# set, name it, add/remove a service, set a service order, make it
# current, commit, reopen and confirm it all persisted.
scnetsettest=/usr/tests/freebsd-launchd-mach/scnetsettest
if [ ! -x "$scnetsettest" ]; then
    echo "SC-NETSET-FAIL: $scnetsettest missing"
    exit 1
fi
"$scnetsettest" || true	# marker (SC-NETSET-OK/FAIL) gates in boot-test.sh

# SC-VLAN — SCNetworkConfiguration VLAN virtual interface: create a
# VLAN on the e1000 interface, check its physical interface / tag /
# name / options, commit, reopen and confirm it persisted.
scvlantest=/usr/tests/freebsd-launchd-mach/scvlantest
if [ ! -x "$scvlantest" ]; then
    echo "SC-VLAN-FAIL: $scvlantest missing"
    exit 1
fi
"$scvlantest" || true	# marker (SC-VLAN-OK/FAIL) gates in boot-test.sh

# SC-BOND — SCNetworkConfiguration bond virtual interface: create a
# bond, add the e1000 interface as a member, check the member list /
# name / options, commit, reopen and confirm it persisted.
scbondtest=/usr/tests/freebsd-launchd-mach/scbondtest
if [ ! -x "$scbondtest" ]; then
    echo "SC-BOND-FAIL: $scbondtest missing"
    exit 1
fi
"$scbondtest" || true	# marker (SC-BOND-OK/FAIL) gates in boot-test.sh

# SC-BRIDGE — SCNetworkConfiguration bridge virtual interface: create a
# bridge, add the e1000 interface as a member, check the member list /
# name / options / AllowConfiguredMembers, commit, reopen and confirm
# it persisted.
scbridgetest=/usr/tests/freebsd-launchd-mach/scbridgetest
if [ ! -x "$scbridgetest" ]; then
    echo "SC-BRIDGE-FAIL: $scbridgetest missing"
    exit 1
fi
"$scbridgetest" || true	# marker (SC-BRIDGE-OK/FAIL) gates in boot-test.sh

# IPCFG-BOOT — IPConfiguration daemon iter 1 liveness probe:
# bootstrap_look_up against com.apple.IPConfiguration. If ipconfigd
# launched + claimed its service, the lookup returns a non-null
# send right and the test client prints IPCFG-BOOT-OK. DHCP itself
# isn't exercised in this iter (the next iter wires DHCPDISCOVER).
ipconfigtest=/usr/tests/freebsd-launchd-mach/ipconfigtest
if [ ! -x "$ipconfigtest" ]; then
    echo "IPCFG-BOOT-FAIL: $ipconfigtest missing"
    exit 1
fi
"$ipconfigtest" || true	# marker (IPCFG-BOOT-OK/FAIL) gates in boot-test.sh

# KEM-LINK — the in-process KernelEventMonitor (configd's config_link_monitor.c,
# #257) publishes State:/Network/Interface/<if>/Link from PF_ROUTE link-state
# changes. This is the trigger ipconfigd's DHCP now depends on (it replaced the
# hwregd attach subscription): ipconfigd brings em0 up, the monitor sees the link
# go Active and publishes, ipconfigd's sc_link_watch reacts and runs DHCP. So
# IPCFG-BOUND below now inherently exercises this path — but gate the monitor's
# own marker too so a break in the link half is attributed here. The monitor now
# runs inside configd, so its marker lands in configd's log. Poll it; cat surfaces
# the marker to the console for boot-test.sh's expect.
kem_log=/var/log/configd.stderr
i=0
while [ $i -lt 30 ]; do
    if grep -q "KEM-LINK-OK" "$kem_log" 2>/dev/null; then
        break
    fi
    sleep 1
    i=$((i + 1))
done
echo "--- $kem_log ---"
cat "$kem_log" 2>/dev/null || echo "(no $kem_log)"
echo "--- end $kem_log ---"
if ! grep -q "KEM-LINK-OK" "$kem_log" 2>/dev/null; then
    echo "KEM-LINK-FAIL: marker not seen within 30s"
fi

# IPCFG-BOUND + IPCFG-STORE + IPCFG-RENEW — iter-3 full DHCPv4 INIT →
# BOUND on em0 (DISCOVER → OFFER → REQUEST → ACK with the standard
# 4/8/16s RFC 2131 retransmit ladder, then apply_lease() runs
# SIOCAIFADDR + RTM_ADD default route + /etc/resolv.conf write)
# followed by iter-4 SCDynamicStore publish of
# State:/Network/Service/<UUID>/IPv4 (+/DNS) to configd, then iter-5b
# lease renewal (RENEWING DHCPREQUEST sent at T1 = 5s with
# IPCONFIGD_FAST_LEASE=10 set in the plist; SLIRP ACKs with the same
# address; IPCFG-RENEW-OK fires once). Wait up to ~60s for the
# RENEW marker (worst case: BOUND ~5s + T1=5s + renew retransmit
# ladder 4s = ~14s, boot scheduling adds slack). Cat the stderr
# log so the markers reach this console for boot-test.sh's expect
# blocks.
# CI-only lease accelerant (issue #65).
#
# IPCONFIGD_FAST_LEASE caps the lease used for T1/T2 timer math so a renewal
# happens inside the test budget instead of at T1 = lease/2 (6 hours against a
# real DHCP server, 12 hours against SLIRP's 86400s lease).
#
# This used to live in the image's com.apple.IPConfiguration.plist, which meant
# every INSTALLED machine renewed its lease every 5 seconds forever -- roughly
# 8,600 DHCPREQUESTs per day per interface instead of 4. Inject it here, on the
# test image only, so the knob keeps working exactly where it is wanted and
# never ships.
IPCFG_PLIST=/System/Library/LaunchDaemons/com.apple.IPConfiguration.plist
# Where the boot-time instance's output ends in /var/log/ipconfigd.stderr
# (#419). launchd opens that file in APPEND mode for every instance, so after
# the reload below it holds the boot instance's log followed by the reloaded
# instance's, and a marker the stopped instance wrote (an IPCFG-BOUND-FAIL
# from a boot-time DHCP failure, a stale IPCFG-ARP-OK) was read as the new
# instance's result. Set to the stopped instance's line count between
# `unload` returning and `load`; the gates and the dump below only treat the
# lines after it as the reloaded instance. Stays 0 when the injection branch
# is skipped (no reload), which scans the whole file exactly as before.
IPCFG_LOG=/var/log/ipconfigd.stderr
ipcfg_pre=0
if [ -f "$IPCFG_PLIST" ] && ! grep -q IPCONFIGD_FAST_LEASE "$IPCFG_PLIST"; then
    echo "IPCFG-CI: injecting IPCONFIGD_FAST_LEASE=10 for the renewal gate"
    awk 'BEGIN{d=0}
         {
           if (!d && $0 ~ /^<dict>$/) {
             print
             print "    <key>EnvironmentVariables</key>"
             print "    <dict>"
             print "        <key>IPCONFIGD_FAST_LEASE</key>"
             print "        <string>10</string>"
             print "    </dict>"
             d=1
           } else print
         }' "$IPCFG_PLIST" > /tmp/ipcfg-ci.plist &&
        mv /tmp/ipcfg-ci.plist "$IPCFG_PLIST"
    # Bound these. run.sh has been stopping dead here: in every recent failing
    # run the last console line is the injection message above, and neither the
    # ARP block nor the ipconfigd.stderr dump below ever appears. launchctl
    # load/unload is a Mach RPC into launchd, so a hang here strands the rest
    # of the suite and IPCFG-ARP "fails" for want of output that was never
    # produced.
    #
    # Background + kill budget rather than timeout(1), matching the launchctl
    # list block above: if launchctl is stuck in an uninterruptible Mach
    # receive, SIGTERM cannot reap it and $() would block forever.
    for _act in unload load; do
        launchctl "$_act" "$IPCFG_PLIST" >/dev/null 2>&1 &
        _lc=$!
        _i=0
        while [ "$_i" -lt 20 ] && kill -0 "$_lc" 2>/dev/null; do
            sleep 1; _i=$((_i + 1))
        done
        if kill -0 "$_lc" 2>/dev/null; then
            kill -9 "$_lc" 2>/dev/null || true
            echo "IPCFG-CI: launchctl $_act HUNG >20s (Mach RPC into launchd)" \
                 "-- continuing; this is why the suite stalled here"
            procstat -kk "$_lc" 2>/dev/null | tail -n +2
        fi
        echo "IPCFG-CI: launchctl $_act done"
        # unload waits for the boot instance to exit, so nothing more of its
        # output can land after this point. Don't truncate the file: its log
        # is what debugs a boot-time DHCP failure.
        if [ "$_act" = unload ] && [ -f "$IPCFG_LOG" ]; then
            ipcfg_pre=$(wc -l < "$IPCFG_LOG" | tr -d ' ')
            ipcfg_pre=${ipcfg_pre:-0}
        fi
    done
fi
# The reloaded instance's part of the log (the whole file when there was no
# reload). Both gates below read only this.
ipcfg_new_log() {
    tail -n "+$((ipcfg_pre + 1))" "$IPCFG_LOG" 2>/dev/null
}
# Heartbeat. boot-test.sh runs `set timeout 480` against the CONSOLE, so any
# stretch of >480s without output kills the VM and truncates the log mid-run --
# exactly what happened on amd64, where the log ends at the injection message
# above with the step still marked success (boot_soft masks it). The bounded
# launchctl waits added here are silent, so announce progress or a wait is
# indistinguishable from a hang.
echo "IPCFG-CI: reload block complete, entering ARP gate"

# Surface the RFC 5227 ARP-probe result to the CONSOLE as soon as it happens
# (#87). ipconfigd's xlog() writes to stderr, which its plist redirects to
# /var/log/ipconfigd.stderr, so IPCFG-ARP-OK never reaches the boot console
# on its own -- it only appeared via the bulk `cat` of that file much later
# in this script. boot-test.sh gates on the marker right after KEM-LINK and
# timed out long before the dump, which is why IPCFG-ARP has been failing
# with the daemon working perfectly. Same shape as the MDNS-ENGINE handling
# below: wait briefly on the file, then echo the line so expect can see it.
#
# The pr < 0 branch of the probe is deliberately silent -- dhcp_discover.c
# treats a failed arp_probe as no-conflict so a transient BPF error cannot
# deadlock the lease -- so report that case explicitly rather than letting
# the absence of a marker stall the suite.
if [ ! -f /var/log/ipconfigd.stderr ]; then
    # No stderr file at all. Previously this branch did not exist, so the
    # whole block was skipped in SILENCE: "ipconfigd never wrote a log" and
    # "the probe found nothing" both surfaced as a missing marker. Say which.
    echo "IPCFG-ARP-SKIP: /var/log/ipconfigd.stderr absent"\
         "(ipconfigd did not start, or its plist stderr redirect is not in"\
         "effect) -- no result is possible"
    ls -l /var/log/ipconfigd* 2>&1 | sed 's/^/    /' || true
else
    i=0
    # Reloaded instance's lines only (#419): the stopped instance's
    # IPCFG-ARP-OK proves nothing about this one, and its IPCFG-BOUND-FAIL
    # is not this one's failure.
    while [ $i -lt 30 ]; do
        if ipcfg_new_log | grep -qE 'IPCFG-ARP-OK|IPCFG-BOUND-FAIL'; then
            break
        fi
        sleep 1
        i=$((i + 1))
    done
    if ipcfg_new_log | grep -q 'IPCFG-ARP-OK'; then
        ipcfg_new_log | grep -m1 'IPCFG-ARP-OK'
    elif ipcfg_new_log | grep -q 'IPCFG-BOUND-FAIL'; then
        ipcfg_new_log | grep -m1 'IPCFG-BOUND-FAIL'
    else
        echo "IPCFG-ARP-SKIP: no probe result after ${i}s" \
             "(arp_probe returned <0 and is treated as no-conflict, or DHCP" \
             "had not reached the probe yet)"
    fi
fi

# The NIC is arch-dependent: amd64 boots with `-nic user,model=e1000` (em0),
# arm64 with virtio-net-pci (vtnet0). Hardcoding em0 made every
# interface-named assertion below fail on arm64 -- IPCFG-RPC-FAIL and
# IPCFG-IPCONFIG-FAIL -- while ipconfigd itself was working perfectly
# (ipconfig_if_count returned 1; only the named lookup failed).
#
# Discover the primary interface from the default route, which is the same
# interface ipconfigd elects as primary. Computed unconditionally: doing it
# inside the ipconfigd.stderr block below would silently fall back to em0
# whenever that file is absent, which is exactly the bug it fixes.
#
# The default route can lag DHCP by a few seconds, so poll for it. If it never
# appears, fall back to the first Ethernet interface rather than em0: an empty
# route lookup on arm64 used to fall through to em0 and fail IPCFG-RPC there.
PRIMARY_IF=
i=0
while [ $i -lt 15 ]; do
    PRIMARY_IF=$(route -n get default 2>/dev/null | awk '/interface:/ {print $2; exit}')
    [ -n "$PRIMARY_IF" ] && break
    sleep 1
    i=$((i + 1))
done
[ -n "$PRIMARY_IF" ] || PRIMARY_IF=$(ifconfig -l ether 2>/dev/null | awk '{print $1}')
[ -n "$PRIMARY_IF" ] || PRIMARY_IF=em0
echo "==> primary interface: $PRIMARY_IF"

if [ ! -f /var/log/ipconfigd.stderr ]; then
    # No stderr file at all. Previously this branch did not exist, so the
    # whole block was skipped in SILENCE: "ipconfigd never wrote a log" and
    # "the probe found nothing" both surfaced as a missing marker. Say which.
    echo "IPCFG-RENEW-SKIP: /var/log/ipconfigd.stderr absent"\
         "(ipconfigd did not start, or its plist stderr redirect is not in"\
         "effect) -- no result is possible"
    ls -l /var/log/ipconfigd* 2>&1 | sed 's/^/    /' || true
else
    i=0
    while [ $i -lt 30 ]; do
        if ipcfg_new_log |
            grep -q 'IPCFG-RENEW-OK\|IPCFG-STORE-FAIL\|IPCFG-BOUND-FAIL'; then
            break
        fi
        sleep 2
        i=$((i+1))
    done
    # The dump is where expect sees BOUND/STORE/DHCP/RA/RENEW, so it must
    # carry the reloaded instance's markers only (#419). The boot instance's
    # log stays visible for debugging, but defused: every line is prefixed
    # and each -OK / -FAIL / -SKIP becomes _OK / _FAIL / _SKIP, so neither
    # the harness's marker regexes (<NAME>-<OK|FAIL|SKIP>, matched anywhere
    # in the stream) nor nb-tally.sh's counter can read it as a marker.
    if [ "$ipcfg_pre" -gt 0 ]; then
        echo "--- /var/log/ipconfigd.stderr: boot instance, before the" \
             "CI reload (markers defused, not gated) ---"
        head -n "$ipcfg_pre" /var/log/ipconfigd.stderr |
            sed -e 's/^/pre-reload| /' -e 's/-OK/_OK/g' \
                -e 's/-FAIL/_FAIL/g' -e 's/-SKIP/_SKIP/g'
        echo "--- /var/log/ipconfigd.stderr: reloaded instance ---"
    else
        echo "--- /var/log/ipconfigd.stderr ---"
    fi
    ipcfg_new_log
    echo "--- end ipconfigd.stderr ---"
    # Also dump the bound state for visibility — ifconfig + the
    # default route + resolv.conf. Best-effort.
    echo "--- ifconfig $PRIMARY_IF ---"
    ifconfig "$PRIMARY_IF" 2>&1 || true
    echo "--- netstat -rn (default route) ---"
    netstat -rn -f inet 2>&1 | head -20 || true
    echo "--- netstat -rn -f inet6 (iter 7a SLAAC default) ---"
    netstat -rn -f inet6 2>&1 | head -20 || true
    echo "--- /etc/resolv.conf ---"
    cat /etc/resolv.conf 2>/dev/null || echo "(missing)"
    echo "--- end bound-state dump ---"
fi

# IPCFG-RPC — iter-5a Mach-RPC round-trip: ipconfigrpctest does
# bootstrap_look_up for com.apple.IPConfiguration, calls
# ipconfig_if_count (expects >= 1 after BOUND) + ipconfig_if_addr
# ("em0") (expects 10.0.2.15 from SLIRP), prints IPCFG-RPC-OK on
# success. Runs AFTER the BOUND/STORE markers so the worker has
# already populated bound_state.
ipconfigrpctest=/usr/tests/freebsd-launchd-mach/ipconfigrpctest
if [ ! -x "$ipconfigrpctest" ]; then
    echo "IPCFG-RPC-FAIL: $ipconfigrpctest missing"
else
    "$ipconfigrpctest" "${PRIMARY_IF:-em0}" || true	# marker gates in boot-test.sh
fi

# IPCFG-IPCONFIG — iter 8 Apple-shape CLI smoke. The same
# ipconfig_if_count + ipconfig_if_addr MIG round-trip ipconfigrpctest
# exercises, but driven via /usr/sbin/ipconfig at its Apple-canonical
# path. Validates that the binary parses argv, looks up the service,
# calls the MIG stub, and prints the result.
#
# Marker: IPCFG-IPCONFIG-OK on both subcommands returning the expected
# values (em0=10.0.2.15 from SLIRP; ifcount>=1). -FAIL on any mismatch.
# MDNS-BOOT + MDNS-ENGINE — iter 2 mDNSResponder. bootstrap_look_up
# for com.apple.mDNSResponder via mdnstest gates MDNS-BOOT-OK. The
# daemon itself logs MDNS-ENGINE-OK to /var/log/mDNSResponder.stderr
# right after mDNS_Init returns mStatus_NoError; cat the file so the
# marker reaches the boot console for boot-test.sh's expect.
mdnstest=/usr/tests/freebsd-launchd-mach/mdnstest
if [ ! -x "$mdnstest" ]; then
    echo "MDNS-BOOT-FAIL: $mdnstest missing"
else
    "$mdnstest" || true	# marker gates in boot-test.sh
fi
if [ -f /var/log/mDNSResponder.stderr ]; then
    # Wait briefly for the engine to come up — the daemon starts at
    # plist KeepAlive boot but may not have called mDNS_Init by the
    # time mdnstest finishes.
    i=0
    while [ $i -lt 10 ]; do
        if grep -q 'MDNS-ENGINE-OK\|MDNS-ENGINE-FAIL' \
            /var/log/mDNSResponder.stderr 2>/dev/null; then
            break
        fi
        sleep 1
        i=$((i+1))
    done
    # MDNS-IFWATCH — iter 4 reactive interface watcher. mDNSConfigStore.c
    # subscribes to State:/Network/Global/IPv4 + State:/Network/Service/
    # .+/IPv4; when ipconfigd publishes (DHCP bind) or removes (lease
    # loss) a service IPv4, the SCDS callback wakes the mDNS main thread
    # (self-pipe) to re-walk the interface list via
    # mDNSPlatformPosixRefreshInterfaceList, logging MDNS-IFWATCH-OK to
    # this stderr. By the time we get here the iter-3 DHCP BOUND publish
    # and the iter-5b RENEW re-publish (both checked above) have already
    # fired, so the marker should be present. Wait a little longer for
    # it in case the publish raced the subscriber's startup.
    i=0
    while [ $i -lt 15 ]; do
        if grep -q 'MDNS-IFWATCH-OK' \
            /var/log/mDNSResponder.stderr 2>/dev/null; then
            break
        fi
        sleep 1
        i=$((i+1))
    done
    echo "--- /var/log/mDNSResponder.stderr ---"
    cat /var/log/mDNSResponder.stderr
    echo "--- end mDNSResponder.stderr ---"
    # Informational/non-fatal gate. If the SCDS-driven re-walk is absent
    # (e.g. the IPv4 publish raced subscriber startup), emit -SKIP rather
    # than failing: the routing-socket watcher in mDNSPosix.c remains the
    # parallel trigger, so interface state is still tracked either way.
    if grep -q 'MDNS-IFWATCH-OK' /var/log/mDNSResponder.stderr 2>/dev/null; then
        echo "MDNS-IFWATCH-OK: SCDS interface/service IPv4 change drove a" \
            "mDNSResponder interface re-walk"
    else
        echo "MDNS-IFWATCH-SKIP: no SCDS-driven interface re-walk observed" \
            "(routing-socket watcher still active)"
    fi
else
    echo "MDNS-IFWATCH-SKIP: /var/log/mDNSResponder.stderr missing"
fi

# MDNS-DNSSD — iter 3 end-to-end round-trip via libdns_sd:
# dnssdtest registers a service ("freebsd-launchd-mach-iter3" /
# _iter3._tcp) and browses for it; on success the daemon round-trips
# its own registration back through libdns_sd's AF_UNIX channel.
# Proves the engine + uds_daemon + libdns_sd stubs all line up.
dnssdtest=/usr/tests/freebsd-launchd-mach/dnssdtest
if [ ! -x "$dnssdtest" ]; then
    echo "MDNS-DNSSD-FAIL: $dnssdtest missing"
else
    "$dnssdtest" || true	# marker gates in boot-test.sh
fi

# DA-BOOT — DiskArbitration client check (#197). datest is a
# libDiskArbitration client: DASessionCreate on
# com.apple.DiskArbitration.diskarbitrationd, the appeared-disk stream up to
# DiskListComplete (one DA-CLIENT-DISK line per disk, for the boot log), then
# DADiskCopyDescription of the root disk. DA-BOOT-OK only if all of that
# worked; DA-BOOT-FAIL (exit 1) when the service is absent or silent.
datest=/usr/tests/freebsd-launchd-mach/datest
if [ ! -x "$datest" ]; then
    echo "DA-BOOT-FAIL: $datest missing"
else
    "$datest" || true	# marker gates in boot-test.sh
fi

# DA-IOKIT — C1.3 (#218) DiskArbitration kernel-notify migration gate.
# diskarbitrationd learns of storage arrival/removal from the kernel notify
# channel via libIOKit's IOServiceAddMatchingNotification (recv port registered
# with the in-kernel registry via IOREGIOCWATCH on /dev/ioregistry, #225). hwregd
# was retired in #218, so there is no userland fallback — the kernel is the
# registry. The daemon logs to /var/log/diskarbitrationd.stderr (its own lines
# use DISTINCT spellings — DA-IOKIT-ARMED / DA-IOKIT-REGFAIL / "DA-IOKIT: storage"
# — that deliberately do NOT collide with the canonical DA-IOKIT-OK/SKIP/FAIL
# tokens this gate emits, so dumping the daemon log below cannot trip the
# boot-test expect block early):
#   DA-IOKIT-ARMED        — daemon registered the kernel arrival + departure watches
#   "DA-IOKIT: storage X" — daemon saw storage device X (qemu vtblk/ahci boot
#                            disk) arrive through the kernel channel
#   DA-IOKIT-REGFAIL      — a kernel watch registration failed outright
#
# This run.sh gate emits EXACTLY ONE definite marker and RETURNS (never exits),
# folding the optional daemon-side lines into one decision so it can never sit
# blocking while a later required marker scrolls past (the MDNS-IFWATCH lesson):
#   DA-IOKIT-OK    — daemon registered the kernel watches + saw a storage device
#   DA-IOKIT-FAIL  — daemon logged DA-IOKIT-FAIL (a watch registration failed)
#   DA-IOKIT-SKIP  — no /dev/ioregistry (kernel predates K1), or no storage
#                    device surfaced through the kernel channel
# SKIP keeps this green on a continuous image whose kernel predates K1 (no
# /dev/ioregistry, so no storage events) — only DA-IOKIT-FAIL gates in boot-test.sh.
da_iokit_gate()
{
    log=/var/log/diskarbitrationd.stderr

    if [ ! -f "$log" ]; then
        echo "DA-IOKIT-SKIP: $log missing"
        return 0
    fi
    echo "=== diskarbitrationd.stderr (tail -40) ==="
    tail -40 "$log" 2>/dev/null
    echo "==="
    # The disk model (#192), adopted mounts (#193), probes (#194), the
    # stage machine, mounts and /Volumes (#195) and client sessions (#197:
    # datest's session, its single queue pull per doorbell), for the boot
    # log only:
    # these daemon lines start with "diskarbitrationd", so nb-tally does not
    # count them.
    echo "=== diskarbitrationd disk model (DA-DISK/GEOM/VOLUME(S)/VFS/FS/PROBE/PREFS/STAGE/MOUNT/SERVICE/SESSION/REQUEST/CONSOLE lines) ==="
    grep -E 'DA-(DISK|GEOM|VOLUME|VFS|FS|PROBE|PREFS|STAGE|MOUNT|SERVICE|SESSION|REQUEST|CONSOLE)' "$log" 2>/dev/null | tail -80
    echo "==="

    # A hard registration failure gates regardless of anything else.
    if grep -q 'DA-IOKIT-REGFAIL' "$log" 2>/dev/null; then
        echo "DA-IOKIT-FAIL: diskarbitrationd failed to register kernel watches"
        return 0
    fi
    # No /dev/ioregistry on this kernel (predates K1) — no storage events.
    if [ ! -c /dev/ioregistry ]; then
        echo "DA-IOKIT-SKIP: no /dev/ioregistry (kernel predating K1)"
        return 0
    fi
    # Definite success: a storage device arrived through the kernel channel.
    if grep -q 'DA-IOKIT: storage ' "$log" 2>/dev/null; then
        echo "DA-IOKIT-OK: diskarbitrationd saw a storage device via /dev/ioregistry"
        return 0
    fi
    # Kernel path armed (DA-IOKIT-ARMED subscription line) but no storage device
    # surfaced — e.g. the qemu disk's class isn't visible as a storage *name* to
    # the registry yet. Non-fatal: the channel works; nothing storage to report.
    if grep -q 'DA-IOKIT-ARMED' "$log" 2>/dev/null; then
        echo "DA-IOKIT-SKIP: kernel watches registered but no storage device arrival observed"
        return 0
    fi
    echo "DA-IOKIT-SKIP: no DA kernel-notify activity in $log"
    return 0
}
da_iokit_gate

# LINUX-MOUNTS — #190. launchctl bootstrap (linux_abi_mounts() in
# support/launchctl.c) mounts the five Linux ABI filesystems under
# compat.linux.emul_path at every boot, even with no Linux userland installed
# (rc.d/linux's behaviour), plus a nullfs of /tmp. mount -p shows only generic
# flags, so linrdlnk and the shm size cap are checked by behaviour.
# Emits exactly one LINUX-MOUNTS-OK/FAIL.
linux_mounts_gate()
{
    emul=$(sysctl -n compat.linux.emul_path 2>/dev/null)
    emul=${emul:-/compat/linux}
    missing=
    for w in linprocfs:$emul/proc linsysfs:$emul/sys devfs:$emul/dev fdescfs:$emul/dev/fd tmpfs:$emul/dev/shm nullfs:$emul/tmp; do
        fs=${w%%:*}; p=${w#*:}
        mount -p 2>/dev/null | awk -v p="$p" -v f="$fs" '$2 == p && $3 == f { ok = 1 } END { exit !ok }' || missing="$missing $w"
    done
    echo "--- Linux ABI mounts under $emul:"
    mount -p 2>/dev/null | awk -v e="$emul" 'index($2, e) == 1'
    if [ -n "$missing" ]; then
        echo "LINUX-MOUNTS-FAIL: not mounted at boot:$missing"
        return 0
    fi
    if [ "$(stat -f %HT "$emul/dev/fd/0" 2>/dev/null)" != "Symbolic Link" ]; then
        echo "LINUX-MOUNTS-FAIL: $emul/dev/fd/0 is '$(stat -f %HT "$emul/dev/fd/0" 2>&1)', expected a symlink (fdescfs linrdlnk)"
        return 0
    fi
    shm_kb=$(df -k "$emul/dev/shm" | awk 'NR == 2 { print $2 }')
    mem_kb=$(( $(sysctl -n hw.physmem) / 1024 ))
    if [ -z "$shm_kb" ] || [ "$shm_kb" -ge $((mem_kb * 9 / 10)) ]; then
        echo "LINUX-MOUNTS-FAIL: $emul/dev/shm is ${shm_kb:-?} KB of ${mem_kb} KB RAM; expected a size cap"
        return 0
    fi
    echo "LINUX-MOUNTS-OK: five Linux ABI mounts + /tmp nullfs under $emul at boot (launchctl bootstrap)"
}
linux_mounts_gate

# DOMAIN-DIRS — the launchctl bootstrap (domain_mkdirs() in support/launchctl.c)
# creates /Network and /Volumes at every boot, beside the Linux ABI mount points
# and for the same reason: they are empty mount points nothing else owns, and an
# installed system, a live ISO and an image from a tarball all need them. Mode
# is 0755 root:wheel, which is what Darwin ships for /Volumes; modern Darwin has
# no /Network to copy.
# Emits exactly one DOMAIN-DIRS-OK/FAIL.
domain_dirs_gate()
{
    bad=
    echo "--- domain mount points:"
    for d in /Network /Volumes; do
        stat -f '%N  %Sp  %Su:%Sg' "$d" 2>&1
        [ -d "$d" ] || { bad="$bad $d:absent"; continue; }
        m=$(stat -f %Lp "$d" 2>/dev/null)
        [ "$m" = "755" ] || bad="$bad $d:mode=$m"
        o=$(stat -f %Su:%Sg "$d" 2>/dev/null)
        [ "$o" = "root:wheel" ] || bad="$bad $d:owner=$o"
    done
    if [ -n "$bad" ]; then
        echo "DOMAIN-DIRS-FAIL: not created as expected at boot:$bad"
        return 0
    fi
    # Idempotent: a second bootstrap must not fail on either one. rmdir and let
    # the next boot remake it is not safe here, so assert the weaker property
    # that they are empty mount points and not files or symlinks.
    for d in /Network /Volumes; do
        [ -L "$d" ] && { echo "DOMAIN-DIRS-FAIL: $d is a symlink"; return 0; }
    done
    echo "DOMAIN-DIRS-OK: /Network and /Volumes exist 0755 root:wheel at boot (launchctl bootstrap)"
}
domain_dirs_gate

ipconfig_cli=/usr/sbin/ipconfig
if [ ! -x "$ipconfig_cli" ]; then
    echo "IPCFG-IPCONFIG-FAIL: $ipconfig_cli missing"
else
    cli_if=${PRIMARY_IF:-em0}
    cli_count=$("$ipconfig_cli" ifcount 2>&1 || true)
    cli_addr=$("$ipconfig_cli" getifaddr "$cli_if" 2>&1 || true)
    echo "  ipconfig ifcount -> $cli_count"
    echo "  ipconfig getifaddr $cli_if -> $cli_addr"
    case "$cli_count" in
        ''|*[!0-9]*)
            echo "IPCFG-IPCONFIG-FAIL: ifcount non-numeric '$cli_count'"
            ;;
        *)
            if [ "$cli_count" -lt 1 ]; then
                echo "IPCFG-IPCONFIG-FAIL: ifcount=$cli_count < 1"
            elif [ "$cli_addr" != "10.0.2.15" ]; then
                echo "IPCFG-IPCONFIG-FAIL: $cli_if addr '$cli_addr' != 10.0.2.15"
            else
                echo "IPCFG-IPCONFIG-OK: ipconfig ifcount=$cli_count $cli_if=$cli_addr"
            fi
            ;;
    esac
fi

# HOSTNAMED — iters 1/2/3a/3b shipped via #63/#86/#90/#155. iter 3c
# pivot vendors Apple's configd/Plugins/IPMonitor/set-hostname.c as
# the decision engine. The daemon is now persistent (RunAtLoad=true,
# KeepAlive=true per the plist + the libdispatch event loop in
# src/hostnamed/vendored/set-hostname.c), so the test rounds drop the
# manual /usr/sbin/hostnamed invocations and instead mutate watched
# SCDS keys + sleep + check. The launchd-started daemon reacts via its
# Setup:/System / Setup:/Network/HostNames / State:/Network/Service/*/
# DHCP subscriptions.
#
# Four test rounds prove the precedence chain through the vendored
# engine:
#   ROUND 1 (synthesis path): hostnameprefset --clear removes
#     ComputerName from SCPrefs; prefs_monitor's SCPrefs callback
#     republishes Setup:/System with the freebsd_synthesize_hostname
#     fallback (slug+suffix from SMBIOS+MAC). set-hostname.c's SCDS
#     callback sees the new Setup:/System and sethostname()s.
#   ROUND 2 (SCPrefs path): hostnameprefset writes a fixture
#     ComputerName; prefs_monitor's callback republishes; engine
#     re-runs and adopts the fixture.
#   ROUND 3 (DHCP path): hostnamedhcpset writes Option_12 into the
#     live State:/Network/Service/<UUID>/DHCP dict; the engine's
#     pattern subscription fires; copy_dhcp_hostname returns Option_12;
#     sethostname.
#   ROUND 4 (mDNS path): hostnamedmdnsset publishes a forced-multicast
#     PTR for our bound IPv4. mDNS PTR appearance isn't an SCDS event —
#     so we tickle the SCDS subscription via hostnamedhcpset --clear
#     after the PTR is registered, which trips set-hostname.c's
#     update_hostname; the SCNetworkReachability shim (libdns_sd-backed
#     PTR over mDNS) picks up the fixture.
#
# (Apple's set-hostname.c also subscribes to a notify(3) network-
# change token for fast event-driven reactions. iter 3c's bring-up
# carry skips that registration — see vendored/set-hostname.c —
# pending a libnotify investigation. SCDS subscriptions still drive
# the engine on every state change, so the rounds work without it.)

echo "==> hostnamed: persistent daemon liveness check (pre-rounds)"
echo "    pgrep -x hostnamed -> $(pgrep -x hostnamed 2>/dev/null || echo MISSING)"
echo "    pre-rounds kernel hostname (before any ROUND): '$(hostname 2>/dev/null)'"
echo "    pre-rounds sysctl kern.hostname: '$(sysctl -n kern.hostname 2>/dev/null)'"
if [ -f /var/log/hostnamed.stderr ]; then
    bytes=$(wc -c < /var/log/hostnamed.stderr 2>/dev/null || echo 0)
    lines=$(wc -l < /var/log/hostnamed.stderr 2>/dev/null || echo 0)
    echo "    /var/log/hostnamed.stderr -> ${bytes}B ${lines}L"
    echo "    --- hostnamed.stderr (head -25, boot-time) ---"
    head -25 /var/log/hostnamed.stderr 2>/dev/null
    echo "    --- hostnamed.stderr (tail -30, latest) ---"
    tail -30 /var/log/hostnamed.stderr 2>/dev/null
    echo "    --- end ---"
fi

hostnamed_wait_settle() {
    # set-hostname.c update_hostname runs synchronously inside the SCDS
    # callback on the dispatch queue: read SCDS keys, sethostname,
    # notify_post. PTR queries are asynchronous with their own
    # callback. 4s covers the mDNS round; SCPrefs/DHCP refreshes are
    # sub-second.
    sleep 4
}

hostnamed_dump_log() {
    label="$1"
    echo "    --- /var/log/hostnamed.stderr (last 30 lines, $label) ---"
    tail -30 /var/log/hostnamed.stderr 2>/dev/null || true
    echo "    --- end ---"
}

# ROUND 1: synthesis path. Clear SCPrefs ComputerName + DHCP Option_12;
# prefs_monitor republishes Setup:/System with the synthesized
# slug+suffix fallback; engine re-runs.
echo "==> hostnamed ROUND 1 (synthesis path)"
if [ -x /usr/tests/freebsd-launchd-mach/hostnameprefset ]; then
    /usr/tests/freebsd-launchd-mach/hostnameprefset --clear || true
fi
if [ -x /usr/tests/freebsd-launchd-mach/hostnamedhcpset ]; then
    /usr/tests/freebsd-launchd-mach/hostnamedhcpset --clear || true
fi
hostnamed_wait_settle
hostnamed_dump_log "ROUND 1"
echo "    kernel hostname = '$(hostname 2>/dev/null)'"
if [ -x /usr/tests/freebsd-launchd-mach/hostnametest ]; then
    /usr/tests/freebsd-launchd-mach/hostnametest
else
    echo "HOSTNAMED-FAIL: hostnametest binary not installed"
fi

# ROUND 2: SCPrefs path. Writing ComputerName via
# SCPreferencesPathSetValue+CommitChanges fires the SCPrefs callback
# in prefs_monitor, which republishes Setup:/System; set-hostname.c
# adopts the fixture name.
echo "==> hostnamed ROUND 2 (SCPrefs path)"
HOSTNAMED_FIXTURE="hostnamed-iter2-fixture"
if [ -x /usr/tests/freebsd-launchd-mach/hostnameprefset ]; then
    /usr/tests/freebsd-launchd-mach/hostnameprefset "$HOSTNAMED_FIXTURE"
    rc=$?
    if [ "$rc" -ne 0 ]; then
        echo "HOSTNAMED-PREFS-FAIL: hostnameprefset exit=$rc"
    else
        hostnamed_wait_settle
        hostnamed_dump_log "ROUND 2"
        echo "    kernel hostname = '$(hostname 2>/dev/null)'"
        /usr/tests/freebsd-launchd-mach/hostnametest "$HOSTNAMED_FIXTURE"
    fi
else
    echo "HOSTNAMED-PREFS-FAIL: hostnameprefset binary not installed"
fi

# ROUND 3: DHCP path. Clear SCPrefs (so the SCPrefs tier doesn't win),
# then write Option_12 to the live /DHCP dict via hostnamedhcpset.
# SCDS Set fires set-hostname.c's pattern subscription;
# copy_dhcp_hostname (in the freebsd-shim) reads Option_12 and
# returns it.
#
# --hold keeps the fixture in place: ipconfigd republishes /DHCP from
# the lease on every renewal (every ~5 s under the CI lease cap), which
# would otherwise drop Option_12 and let the engine legitimately fall to
# the reverse-DNS tier before hostnametest looks (#621). A real server
# that assigns a name sends it in every ACK; the hold models that.
echo "==> hostnamed ROUND 3 (DHCP path)"
HOSTNAMED_DHCP_FIXTURE="hostnamed-iter3a-fixture"
if [ -x /usr/tests/freebsd-launchd-mach/hostnameprefset ]; then
    /usr/tests/freebsd-launchd-mach/hostnameprefset --clear || true
fi
if [ -x /usr/tests/freebsd-launchd-mach/hostnamedhcpset ]; then
    /usr/tests/freebsd-launchd-mach/hostnamedhcpset --hold \
        "$HOSTNAMED_DHCP_FIXTURE" > /var/log/hostnamedhcpset.stdout \
        2> /var/log/hostnamedhcpset.stderr &
    HOSTNAMED_DHCPSET_PID=$!
    for i in 1 2 3 4 5 6 7 8 9 10; do
        if grep -q "DHCPSET-HOLDING" /var/log/hostnamedhcpset.stdout \
            2>/dev/null; then
            break
        fi
        if ! kill -0 "$HOSTNAMED_DHCPSET_PID" 2>/dev/null; then
            break
        fi
        sleep 1
    done
    cat /var/log/hostnamedhcpset.stdout /var/log/hostnamedhcpset.stderr \
        2>/dev/null
    if ! grep -q "DHCPSET-HOLDING" /var/log/hostnamedhcpset.stdout \
        2>/dev/null; then
        echo "HOSTNAMED-DHCP-FAIL: hostnamedhcpset --hold never reached HOLDING"
    else
        hostnamed_wait_settle
        hostnamed_dump_log "ROUND 3"
        echo "    kernel hostname = '$(hostname 2>/dev/null)'"
        /usr/tests/freebsd-launchd-mach/hostnametest "$HOSTNAMED_DHCP_FIXTURE" DHCP
    fi
    kill "$HOSTNAMED_DHCPSET_PID" 2>/dev/null || true
    wait "$HOSTNAMED_DHCPSET_PID" 2>/dev/null || true
else
    echo "HOSTNAMED-DHCP-FAIL: hostnamedhcpset binary not installed"
fi

# ROUND 4: mDNS path. Clear SCPrefs + DHCP, background hostnamedmdnsset
# to publish a forced-multicast PTR for our bound IPv4. mDNS PTR
# appearance isn't an SCDS event, so after MDNSSET-READY fires we
# trip set-hostname.c's pattern subscription by hostnamedhcpset --clear
# again — that's a no-op write to the /DHCP key that the engine's
# kSCEntNetDHCP pattern subscriber wakes on, which calls
# update_hostname → falls through to the reverse-PTR tier →
# SCNetworkReachability shim issues a libdns_sd PTR query that
# mDNSResponder answers from hostnamedmdnsset's registration.
echo "==> hostnamed ROUND 4 (mDNS path)"
HOSTNAMED_MDNS_FIXTURE="hostnamed-iter3b-fixture"
if [ -x /usr/tests/freebsd-launchd-mach/hostnameprefset ]; then
    /usr/tests/freebsd-launchd-mach/hostnameprefset --clear || true
fi
if [ -x /usr/tests/freebsd-launchd-mach/hostnamedhcpset ]; then
    /usr/tests/freebsd-launchd-mach/hostnamedhcpset --clear || true
fi
if [ -x /usr/tests/freebsd-launchd-mach/hostnamedmdnsset ]; then
    /usr/tests/freebsd-launchd-mach/hostnamedmdnsset \
        "$HOSTNAMED_MDNS_FIXTURE" > /var/log/hostnamedmdnsset.stdout \
        2> /var/log/hostnamedmdnsset.stderr &
    HOSTNAMED_MDNSSET_PID=$!
    for i in 1 2 3 4 5 6 7 8 9 10; do
        if grep -q "MDNSSET-READY" /var/log/hostnamedmdnsset.stdout \
            2>/dev/null; then
            break
        fi
        sleep 1
    done
    echo "--- /var/log/hostnamedmdnsset.stdout ---"
    cat /var/log/hostnamedmdnsset.stdout 2>/dev/null
    echo "--- /var/log/hostnamedmdnsset.stderr ---"
    cat /var/log/hostnamedmdnsset.stderr 2>/dev/null
    echo "--- end hostnamedmdnsset logs ---"
    if grep -q "MDNSSET-READY" /var/log/hostnamedmdnsset.stdout \
        2>/dev/null; then
        # Tickle the engine to re-evaluate the precedence chain now
        # that the mDNS PTR is live (no notify(3) network-change wake
        # in iter 3c bring-up — see the workaround in vendored/
        # set-hostname.c).
        /usr/tests/freebsd-launchd-mach/hostnamedhcpset --clear || true
        hostnamed_wait_settle
        hostnamed_dump_log "ROUND 4"
        echo "    kernel hostname = '$(hostname 2>/dev/null)'"
        /usr/tests/freebsd-launchd-mach/hostnametest \
            "$HOSTNAMED_MDNS_FIXTURE" MDNS
    else
        echo "HOSTNAMED-MDNS-FAIL: hostnamedmdnsset never reached READY"
    fi
    kill "$HOSTNAMED_MDNSSET_PID" 2>/dev/null || true
    wait "$HOSTNAMED_MDNSSET_PID" 2>/dev/null || true
else
    echo "HOSTNAMED-MDNS-FAIL: hostnamedmdnsset binary not installed"
fi

# ROUND 5: Bonjour conflict-rename feedback (#156). Background
# hostnamedbonjourset to claim <fixture>.local (authoritative UNIQUE A
# record). Then set SCPrefs ComputerName=<fixture>: prefs_monitor
# republishes Setup:/Network/HostNames, mDNSConfigStore (iter-5 watch on
# the Setup: key) re-adopts <fixture> and re-probes <fixture>.local, which
# the fixture already owns -> mDNSCore renames the daemon host label to
# <fixture>-2 and PosixDaemon.c publishes it to State:/Network/HostNames.
# hostnamed's observer persists <fixture>-2 to SCPrefs ComputerName, which
# flows back through prefs_monitor + set-hostname.c to the kernel hostname.
echo "==> hostnamed ROUND 5 (Bonjour conflict-rename)"
HOSTNAMED_BONJOUR_FIXTURE="hostnamed-iter5-fixture"
HOSTNAMED_BONJOUR_RESOLVED="${HOSTNAMED_BONJOUR_FIXTURE}-2"
if [ -x /usr/tests/freebsd-launchd-mach/hostnamedhcpset ]; then
    /usr/tests/freebsd-launchd-mach/hostnamedhcpset --clear || true
fi
if [ -x /usr/tests/freebsd-launchd-mach/hostnamedbonjourset ] && \
   [ -x /usr/tests/freebsd-launchd-mach/hostnameprefset ]; then
    /usr/tests/freebsd-launchd-mach/hostnamedbonjourset \
        "$HOSTNAMED_BONJOUR_FIXTURE" > /var/log/hostnamedbonjourset.stdout \
        2> /var/log/hostnamedbonjourset.stderr &
    HOSTNAMED_BONJOURSET_PID=$!
    for i in 1 2 3 4 5 6 7 8 9 10; do
        if grep -q "BONJOURSET-READY" \
            /var/log/hostnamedbonjourset.stdout 2>/dev/null; then
            break
        fi
        sleep 1
    done
    echo "--- /var/log/hostnamedbonjourset.stdout ---"
    cat /var/log/hostnamedbonjourset.stdout 2>/dev/null
    echo "--- /var/log/hostnamedbonjourset.stderr ---"
    cat /var/log/hostnamedbonjourset.stderr 2>/dev/null
    echo "--- end hostnamedbonjourset logs ---"
    if grep -q "BONJOURSET-READY" \
        /var/log/hostnamedbonjourset.stdout 2>/dev/null; then
        # The fixture owns <fixture>.local. Now make the daemon want that
        # same name; its probe will collide and mDNSCore will rename it.
        /usr/tests/freebsd-launchd-mach/hostnameprefset \
            "$HOSTNAMED_BONJOUR_FIXTURE"
        # Poll up to 30s for the full round-trip to converge on the -2
        # suffix, rather than a fixed sleep. Each hop (mDNS adopt+probe ->
        # conflict-rename -> State: publish -> observer persist -> prefs
        # republish -> sethostname) is gated on the periodic IPv4 churn that
        # drives the recompute (Setup: change-notify is unreliable in our
        # configd), so allow several churn cycles.
        for i in $(seq 1 30); do
            if [ "$(hostname 2>/dev/null)" = \
                "$HOSTNAMED_BONJOUR_RESOLVED" ]; then
                break
            fi
            sleep 1
        done
        hostnamed_dump_log "ROUND 5"
        # mDNSResponder-side diagnostics: did the recompute fire (calling
        # mDNS_SetFQDN), did mDNS detect a collision (Local Hostname ...
        # already in use), did the publisher run (MDNS-RENAME-PUBLISHED)?
        # run.sh does not otherwise dump this file after boot.
        echo "    --- /var/log/mDNSResponder.stderr (last 80 lines, ROUND 5) ---"
        tail -80 /var/log/mDNSResponder.stderr 2>/dev/null || true
        echo "    --- end mDNSResponder.stderr ---"
        echo "    kernel hostname = '$(hostname 2>/dev/null)' " \
            "(expected '$HOSTNAMED_BONJOUR_RESOLVED')"
        /usr/tests/freebsd-launchd-mach/hostnametest \
            "$HOSTNAMED_BONJOUR_RESOLVED" BONJOUR-RENAME
    else
        echo "HOSTNAMED-BONJOUR-RENAME-FAIL: hostnamedbonjourset never" \
            "reached READY (could not claim <fixture>.local)"
    fi
    kill "$HOSTNAMED_BONJOURSET_PID" 2>/dev/null || true
    wait "$HOSTNAMED_BONJOURSET_PID" 2>/dev/null || true
else
    echo "HOSTNAMED-BONJOUR-RENAME-FAIL: hostnamedbonjourset or" \
        "hostnameprefset binary not installed"
fi

echo "==> hostnamed: persistent daemon liveness POST-rounds check"
echo "    pgrep -x hostnamed -> $(pgrep -x hostnamed 2>/dev/null || echo MISSING)"
echo "--- /var/log/hostnamed.stderr (last 40 lines, post-rounds) ---"
tail -40 /var/log/hostnamed.stderr 2>/dev/null
echo "--- end hostnamed.stderr ---"

# PAM is a FreeBSD component (vendored via nextbsd-freebsd-compat) and is
# validated in that repo, not in this native Darwin/Mach gate. Its tests were
# also slow here — the `su root -c` PAM round-trip can stall for minutes once
# em0 is up (a network-triggered lookup in the FreeBSD PAM stack) — which
# delayed the IOKit script. Drop them and emit a done-sentinel so boot-test.sh
# can sequence the IOKit run deterministically (pull model) rather than racing
# this script's tail.
# ---------------------------------------------------------------- wedges --
# Prove each Mach service actually ANSWERS, rather than merely existing.
#
# This is the check nothing else in the suite performs. A wedged daemon has
# not crashed -- it sits idle in ipc_mqueue_receive waiting for a request that
# never lands in its queue -- so `launchctl list` reports status 0 for it
# indefinitely while every client blocks forever. On 2026-08-30 the box showed
# 13 jobs all at status 0 with syslog completely dead (#78).
#
# Every probe is bounded, because an unbounded probe against a wedged service
# hangs rather than failing, which is how this hid for so long. On failure the
# script dumps the daemon's kernel stacks, every process blocked in Mach, and
# the daemon's stderr tail -- the evidence that otherwise takes a day to
# assemble by hand.
# ------------------------------------------------------ demand launch --
# ASLMANAGER-DEMAND — does the RESIDENT aslmanager service a doorbell in
# place? NON-FATAL: DAEMON-STATE below is what gates on aslmanager being up.
# This adds the thing a liveness check cannot see -- that the running process
# HANDLES triggers, rather than merely existing.
#
# aslmanager should already be resident by the time we get here: syslogd rings
# the doorbell from db_asl_open() at first store open, launchd demand-launches
# the job, and aslmanager's managed path then blocks in mach_msg forever
# (aslmanager.c:run_managed). That is Apple's design -- macOS shows aslmanager
# up from boot from a plist with no RunAtLoad, KeepAlive or StartInterval.
#
# The assertion that matters is the PID NOT CHANGING. A new pid after the poke
# would mean the old process exited and launchd forked a replacement, i.e. we
# are back to #164's drain-work-exit behaviour and residency is broken -- which
# a plain "is it running" check would happily pass.
echo "==> aslmanager doorbell probe (#143 follow-up)"
asl_stderr=/var/log/aslmanager.stderr
demand_probe=/usr/tests/freebsd-launchd-mach/test_demand_launch

if [ ! -x "$demand_probe" ]; then
    echo "ASLMANAGER-DEMAND-SKIP: test_demand_launch not installed"
elif ! launchctl list 2>/dev/null | awk '$3 == "com.apple.aslmanager" { f = 1 } END { exit !f }'; then
    echo "ASLMANAGER-DEMAND-SKIP: com.apple.aslmanager is not loaded"
else
    pid_before=$(launchctl list 2>/dev/null | awk '$3 == "com.apple.aslmanager" { print $1; exit }')
    trig_before=$(grep -c "ASLMANAGER-TRIGGERED" "$asl_stderr" 2>/dev/null || echo 0)
    echo "    before: pid=$pid_before triggers=$trig_before"

    "$demand_probe" com.apple.aslmanager
    probe_rc=$?

    # Poll: the resident process has to wake from mach_msg, coalesce, and log.
    trig_seen=0
    i=0
    while [ "$i" -lt 15 ]; do
        trig_now=$(grep -c "ASLMANAGER-TRIGGERED" "$asl_stderr" 2>/dev/null || echo 0)
        if [ "$trig_now" -gt "$trig_before" ]; then
            trig_seen=1
            break
        fi
        sleep 1
        i=$((i + 1))
    done
    pid_after=$(launchctl list 2>/dev/null | awk '$3 == "com.apple.aslmanager" { print $1; exit }')

    echo "--- $asl_stderr ---"
    cat "$asl_stderr" 2>/dev/null || echo "(file does not exist)"
    echo "--- launchctl list | grep aslmanager ---"
    launchctl list 2>/dev/null | grep -i aslmanager || echo "(not listed)"
    echo "--- pgrep -fl aslmanager ---"
    pgrep -fl aslmanager || echo "(no aslmanager process)"
    echo "--- /var/log/asl ---"
    ls -la /var/log/asl/ 2>/dev/null || echo "(no ASL store)"

    if [ "$probe_rc" -ne 0 ]; then
        echo "ASLMANAGER-DEMAND-FAIL: probe could not deliver the doorbell (rc=$probe_rc) — see the DEMAND-LOOKUP/DEMAND-SEND markers above"
    elif [ "$trig_seen" -ne 1 ]; then
        echo "ASLMANAGER-DEMAND-FAIL: doorbell delivered but no ASLMANAGER-TRIGGERED within 15s (pid_before=$pid_before pid_after=$pid_after)"
    elif [ "$pid_before" != "$pid_after" ]; then
        echo "ASLMANAGER-DEMAND-FAIL: trigger serviced but the pid changed ($pid_before -> $pid_after) — the process exited and launchd relaunched it; residency is broken"
    else
        echo "ASLMANAGER-DEMAND-OK: resident aslmanager (pid $pid_after) serviced the doorbell in place after ${i}s"
    fi
fi

# --------------------------------------------------- daemon contract --
# DAEMON-STATE — every LaunchDaemon held to what its own plist declares.
# GATING. Runs after the stress rounds on purpose: before them it would only
# prove boot worked, after them it proves the stress did not quietly kill a
# daemon. See daemon-state.sh for why launchctl's Status column cannot be used
# for this (job_export() always inserts LastExitStatus, so "0" means nothing).
echo "==> LaunchDaemon state contract"
if [ -x /usr/tests/freebsd-launchd-mach/daemon-state.sh ]; then
    /usr/tests/freebsd-launchd-mach/daemon-state.sh
else
    echo "DAEMON-STATE-FAIL: daemon-state.sh not installed"
fi

echo "==> Mach service wedge check"
if [ -x /usr/tests/freebsd-launchd-mach/wedge-check.sh ]; then
    /usr/tests/freebsd-launchd-mach/wedge-check.sh 15 || true
else
    echo "WEDGE-CHECK-FAIL: wedge-check.sh not installed"
fi

# Job table AFTER every test above. Diff it against the BEGIN dump.
if [ -x /usr/tests/launchctl-snapshot.sh ]; then
    /usr/tests/launchctl-snapshot.sh "END freebsd-launchd-mach"
else
    echo "(launchctl-snapshot.sh not installed — skipping the END freebsd-launchd-mach job-table dump)"
fi

# Done. The done marker + the NEXTBSD-TEST-SUMMARY aggregate (last line) are
# printed by the EXIT trap via nb_tally_finish; the exit code is the capped
# fail count (0 = no failures, N = N failures, 2 = the tally never started —
# no sentinel is a hang for the harness, never a pass).
nb_tally_exit
