#!/bin/bash
# Integration test for the shim. Uses a private slot namespace.
# usage: queue_test.sh <path to bosun.exe, or to wsl/slots.py on a machine without Windows>
set -u
export BOSUN_EXE="$1"
SHIM="$(cd "$(dirname "$0")" && pwd)/bosun"
NS="BosunWslTest$$"
WORK="$(mktemp -d)"
fail=0
check() { if [ "$1" = "0" ]; then echo "ok   $2"; else echo "FAIL $2"; fail=$((fail + 1)); fi; }
busy() { "$BOSUN_EXE" status --ns "$NS" --slots "${1:-1}" | tr -d '\r' | head -1; }

job() { "$SHIM" run --ns "$NS" --slots 2 --min-avail-mb 0 --min-guest-mb 0 -- bash -c "echo start \$(date +%s%N) >> $WORK/o.txt; sleep 1; echo end \$(date +%s%N) >> $WORK/o.txt"; }
for _ in 1 2 3 4 5; do job & done
wait
max=$(sort -k2 -n "$WORK/o.txt" | awk '$1=="start"{c++; if(c>m)m=c} $1=="end"{c--} END{print m}')
[ "$max" = "2" ]; check $? "5 jobs on 2 slots overlap by exactly 2 (got $max)"

"$SHIM" run --ns "$NS" --min-avail-mb 0 -- bash -c 'exit 37'
[ $? = 37 ]; check $? "exit code passes through"

"$SHIM" run --ns "$NS" --min-avail-mb 0 -- bash -c 'printf "%s|%s" "$1" "$BOSUN_SLOT" > "$2"' _ 'a b' "$WORK/arg.txt"
[ "$(cat "$WORK/arg.txt")" = "a b|0" ]; check $? "arguments and BOSUN_SLOT reach the command"

# BOSUN_SLOTS reaches bosun.exe, which cannot see Linux variables by itself.
BOSUN_SLOTS=1 "$SHIM" run --ns "$NS" --min-avail-mb 0 -- sleep 3 &
first=$!
sleep 1
BOSUN_SLOTS=1 "$SHIM" run --ns "$NS" --min-avail-mb 0 --max-wait 1 -- bash -c 'printf "%s" "$BOSUN_SLOT" > "$1"' _ "$WORK/slots.txt" 2>/dev/null
[ "$(cat "$WORK/slots.txt")" = "-1" ]; check $? "BOSUN_SLOTS=1 makes a second job wait, and max-wait lets it through"
wait "$first"

# status honours BOSUN_SLOTS too, and a nested shim keeps an explicit BOSUN_EXE.
got="$(BOSUN_SLOTS=3 "$SHIM" status --ns "$NS" | tr -d '\r' | head -1)"
[ "$got" = "slots busy: 0 of 3" ]; check $? "status uses BOSUN_SLOTS (got $got)"

# status --json gives WSL's CPU use (2026-12-19): measured by the shim, a whole percent of the distro's processors, and
# only for the JSON reader; bosun.exe gives Windows' beside it. Neither is ever 0 for unknown: null with why.
cpu="$("$SHIM" status --ns "$NS" --json | tr -d '\r' | python3 -c 'import json,sys; d=json.load(sys.stdin); g=d["guest"]["cpu"]; w=d["cpu"]; print(g["busy_pct"], g["why"], type(w["busy_pct"]).__name__)')"
case "$cpu" in [0-9]" None int"|[0-9][0-9]" None int"|100" None int") check 0 "status --json gives WSL's and Windows' CPU (got $cpu)" ;; *) check 1 "status --json gives WSL's and Windows' CPU (got $cpu)" ;; esac
printf '#!/bin/sh\nprintf "%%s\\n" "$@"\n' > "$WORK/args.sh"; chmod +x "$WORK/args.sh"
BOSUN_EXE="$WORK/args.sh" "$SHIM" status --ns "$NS" | grep -q -- '--guest-cpu-pct'; [ $? = 1 ]; check $? "the text status measures no CPU, so it stays as quick as it was"
got="$(BOSUN_EXE="$WORK/args.sh" "$SHIM" status --ns "$NS" --json | grep -A1 -- '--guest-cpu-pct' | tail -1)"
case "$got" in [0-9]|[0-9][0-9]|100) check 0 "the shim passes its CPU figure as --guest-cpu-pct (got $got)" ;; *) check 1 "the shim passes its CPU figure as --guest-cpu-pct (got $got)" ;; esac
# A bosun.exe older than the CPU figure refuses --guest-cpu-pct with 64 (review of 46b0ac8): the shim asks again without
# it, so the queue is still read; a status that fails otherwise keeps its own code.
printf '%s\n' '#!/bin/sh' 'for a in "$@"; do [ "$a" = --guest-cpu-pct ] && { echo "[bosun] bad options" >&2; exit 64; }; done' 'echo "{\"slots\":[]}"' >"$WORK/old.sh"
chmod +x "$WORK/old.sh"
got="$(BOSUN_EXE="$WORK/old.sh" "$SHIM" status --ns "$NS" --json 2>"$WORK/old.err")"; code=$?
[ "$code" = 0 ] && [ "$got" = '{"slots":[]}' ] && [ ! -s "$WORK/old.err" ]; check $? "status --json still reads the queue from a bosun.exe older than the CPU figure (exit $code, got $got)"
printf '%s\n' '#!/bin/sh' 'echo "[bosun] bad options" >&2' 'exit 64' >"$WORK/refuses.sh"
chmod +x "$WORK/refuses.sh"
BOSUN_EXE="$WORK/refuses.sh" "$SHIM" status --ns "$NS" --json 2>"$WORK/refuses.err" >/dev/null; code=$?
[ "$code" = 64 ] && grep -q 'bad options' "$WORK/refuses.err"; check $? "options refused anyway are refused again and said (exit $code)"
got="$("$SHIM" run --ns "$NS" --min-avail-mb 0 -- bash -c 'printf "%s" "$BOSUN_EXE"')"
[ "$got" = "$BOSUN_EXE" ]; check $? "a child inherits the explicit BOSUN_EXE"

# One deadline covers both waits, so a job that timed out on the slot does not wait again for guest memory.
"$SHIM" run --ns "$NS" --slots 1 --min-avail-mb 0 -- sleep 10 &
first=$!
sleep 1
SECONDS=0  # a second wait would end at 8 s or later; the 3 s of room are for a busy machine
"$SHIM" run --ns "$NS" --slots 1 --min-avail-mb 0 --min-guest-mb 99999999 --max-wait 4 -- true 2>/dev/null
elapsed=$SECONDS
[ "$elapsed" -le 7 ]; check $? "a timed-out job does not wait a second time (took $elapsed s)"
wait "$first"

# --or-skip starts nothing without its place or its memory, and a job in one namespace takes its place in another.
"$SHIM" run --ns "$NS" --slots 1 --min-avail-mb 0 -- sleep 12 &
first=$!
sleep 1
"$SHIM" run --ns "$NS" --slots 1 --min-avail-mb 0 --max-wait 1 --or-skip -- touch "$WORK/skip1" 2>/dev/null
got=$?
[ "$got" = 75 ] && [ ! -e "$WORK/skip1" ]; check $? "--or-skip exits 75 and starts nothing while the place is held (got $got)"
"$SHIM" run --ns "${NS}Outer" --slots 1 --min-avail-mb 0 -- "$SHIM" run --ns "$NS" --slots 1 --min-avail-mb 0 --max-wait 1 --or-skip -- touch "$WORK/cross" 2>/dev/null
got=$?
[ "$got" = 75 ] && [ ! -e "$WORK/cross" ]; check $? "a job inside one namespace waits for its place in another (got $got)"
wait "$first"
"$SHIM" run --ns "$NS" --slots 1 --min-avail-mb 99999999 --max-wait 1 --or-skip -- touch "$WORK/skip2" 2>/dev/null
got=$?
[ "$got" = 75 ] && [ ! -e "$WORK/skip2" ]; check $? "--or-skip holds the memory floor for the first slot too (got $got)"
"$SHIM" run --ns "$NS" --slots 1 --min-avail-mb 0 --max-wait 1 --or-skip -- touch "$WORK/skip3"
[ -e "$WORK/skip3" ]; check $? "--or-skip runs the job when its place is free"
"$SHIM" run --ns "$NS" --slots 1 --min-avail-mb 0 -- "$SHIM" run --ns "$NS" --slots 1 --min-avail-mb 0 --max-wait 1 --or-skip -- touch "$WORK/same"
[ -e "$WORK/same" ]; check $? "a nested job in the same namespace still passes through"

"$SHIM" run --ns "$NS" --slots 1 --min-avail-mb 0 -- sleep 6 &
first=$!
sleep 1
"$SHIM" run --ns "$NS" --slots 1 --min-avail-mb 0 --max-wait 1 -- "$SHIM" run --ns "$NS" --slots 1 --min-avail-mb 0 --max-wait 1 --or-skip -- touch "$WORK/late" 2>/dev/null
got=$?
[ "$got" = 75 ] && [ ! -e "$WORK/late" ]; check $? "a job that started without a place lends none to a job inside it (got $got)"
wait "$first"
"$SHIM" run --ns 'A;B' --slots 1 --min-avail-mb 0 -- true 2>/dev/null
[ $? = 64 ]; check $? "a namespace holding the separator is refused"

# SIGKILL of the shim must end the command and free the slot.
"$SHIM" run --ns "$NS" --slots 1 --min-avail-mb 0 -- bash -c 'echo $$ > "$1"; exec sleep 30' _ "$WORK/child.pid" &
pid=$!
sleep 2
[ "$(busy 1)" = "slots busy: 1 of 1" ]; check $? "a WSL job holds a slot visible on Windows"
child="$(cat "$WORK/child.pid")"
kill -0 "$child" 2>/dev/null; check $? "the job's command is running"
kill -9 "$pid" 2>/dev/null
wait "$pid" 2>/dev/null
sleep 2
if kill -0 "$child" 2>/dev/null; then r=1; kill -9 "$child"; else r=0; fi
check "$r" "killing the shim ends its command"
[ "$(busy 1)" = "slots busy: 0 of 1" ]; check $? "killing the shim frees the slot"

# A nested run passes straight through and really runs the command.
timeout 15 "$SHIM" run --ns "$NS" --slots 1 --min-avail-mb 0 --max-wait 0 -- "$SHIM" run --ns "$NS" --slots 1 --min-avail-mb 0 --max-wait 0 -- touch "$WORK/nested"
r=$?
[ "$r" = 0 ] && [ -f "$WORK/nested" ]; check $? "nested run does not deadlock (exit $r)"

# The nesting marker crosses to Windows too.
if command -v cmd.exe >/dev/null; then
  timeout 15 "$SHIM" run --ns "$NS" --slots 1 --min-avail-mb 0 --max-wait 0 -- "$BOSUN_EXE" run --ns "$NS" --slots 1 --min-avail-mb 0 --max-wait 0 -- cmd.exe /d /c exit 7 </dev/null
  r=$?
  [ "$r" = 7 ]; check $? "a nested run on Windows does not deadlock (exit $r)"
else
  echo "skip a case that needs a Windows program: there is no Windows here"
fi

# A $ in the command reaches it unexpanded: the scope the job runs in must not rewrite it.
got="$("$SHIM" run --ns "$NS" --slots 1 --min-avail-mb 0 -- printf '%s' 'a$HOME$$b')"
[ "$got" = 'a$HOME$$b' ]; check $? "a \$ in the command arrives intact (got $got)"

# Whatever a job leaves running ends with it, even a child that detached itself into its own session.
"$SHIM" run --ns "$NS" --slots 1 --min-avail-mb 0 -- bash -c 'setsid sleep 300 >/dev/null 2>&1 < /dev/null & echo $! > "$1"' _ "$WORK/orphan.pid"
sleep 1
orphan="$(cat "$WORK/orphan.pid")"
if kill -0 "$orphan" 2>/dev/null; then r=1; kill -9 "$orphan"; else r=0; fi
check "$r" "a child the job left behind is stopped when the job ends"

# A child that writes without end is stopped at the write budget while the command itself sits idle.
probe="bosun-probe-$$"
io_ok=$(systemd-run --user --scope --quiet --collect --slice=bosun-jobs.slice --unit="$probe" -p IOAccounting=yes -- bash -c \
  "test -e /sys/fs/cgroup/user.slice/user-$(id -u).slice/user@$(id -u).service/bosun.slice/bosun-jobs.slice/$probe.scope/io.stat && echo yes")
if [ "$io_ok" = yes ]; then
  SECONDS=0
  "$SHIM" run --ns "$NS" --slots 1 --min-avail-mb 0 --max-write-gb 1 -- bash -c \
    '(dd if=/dev/zero bs=1M count=4096 oflag=direct status=none > "$1"; sleep 120) & sleep 120' _ "$WORK/flood.bin" 2>/dev/null
  r=$?
  size=$(stat -c %s "$WORK/flood.bin")
  [ "$r" = 74 ] && [ "$SECONDS" -lt 60 ]; check $? "a job over its write budget is stopped with 74 (exit $r after $SECONDS s)"
  [ "$size" -lt $((3 * 1073741824)) ]; check $? "the runaway was stopped near the budget ($size bytes)"
  rm -f "$WORK/flood.bin"
else
  echo "skip the WSL write budget: user jobs have no io controller (sudo ~/.local/share/bosun/enable-write-budget.sh turns it on)"
fi

# A nested run and one without a slot are contained too: a slot is about memory, containment about the work.
BOSUN_SLOT=0 "$SHIM" run --ns "$NS" -- bash -c 'setsid sleep 300 >/dev/null 2>&1 < /dev/null & echo $! > "$1"' _ "$WORK/nested.pid"
BOSUN_EXE=/bin/false "$SHIM" run --ns "$NS" -- bash -c 'setsid sleep 300 >/dev/null 2>&1 < /dev/null & echo $! > "$1"' _ "$WORK/noslot.pid" 2>/dev/null
sleep 1
for f in nested noslot; do
  p="$(cat "$WORK/$f.pid")"
  if kill -0 "$p" 2>/dev/null; then r=1; kill -9 "$p"; else r=0; fi
  check "$r" "a $f run stops what its command left behind"
done

# A nested run stays inside the outer job's scope, so the outer job still counts and stops all of it.
got="$("$SHIM" run --ns "$NS" --slots 1 --min-avail-mb 0 -- "$SHIM" run --ns "$NS" -- cat /proc/self/cgroup)"
case "$got" in */bosun-job-*.scope) r=0 ;; *) r=1 ;; esac
outer=$("$SHIM" run --ns "$NS" --slots 1 --min-avail-mb 0 -- bash -c 'cat /proc/self/cgroup; "$1" run --ns "$2" -- cat /proc/self/cgroup' _ "$SHIM" "$NS" | sort -u | wc -l)
[ "$r" = 0 ] && [ "$outer" = 1 ]; check $? "a nested run stays in the outer job's scope"

# Queued jobs run in bosun-jobs.slice and nothing else does, so the pressure monitor throttles only them (D05 T02 §5).
if systemctl --user show-environment >/dev/null 2>&1; then
  job_cg="$("$SHIM" run --ns "$NS" --slots 1 --min-avail-mb 0 -- cat /proc/self/cgroup)"
  case "$job_cg" in */bosun-jobs.slice/bosun-job-*.scope) r=0 ;; *) r=1 ;; esac
  check "$r" "a job's scope is under bosun-jobs.slice (got $job_cg)"
  sibling_cg="$(systemd-run --user --scope --quiet --collect -- cat /proc/self/cgroup)"
  case "$sibling_cg" in */app.slice/*.scope) r=0 ;; *) r=1 ;; esac
  case "$sibling_cg" in *bosun-jobs.slice*) r=1 ;; esac
  check "$r" "a sibling scope stays in app.slice, outside bosun-jobs.slice (got $sibling_cg)"
else
  echo "skip the bosun-jobs.slice check: no systemd user session"
fi

# A budget with a leading zero is read as decimal.
"$SHIM" run --ns "$NS" --slots 1 --min-avail-mb 0 --max-write-gb 08 -- true
[ $? = 0 ]; check $? "--max-write-gb 08 is accepted as eight"

# A broken slot service runs the job with a warning rather than failing it.
BOSUN_EXE=/bin/false "$SHIM" run --ns "$NS" -- bash -c 'exit 5' 2>/dev/null
[ $? = 5 ]; check $? "job still runs if the slot service is unavailable"

# An acquire whose answer never comes must not hold its job for good (2026-12-20: the Windows half ended after the wait,
# its WSL relay lived on and never passed the reply). Past the wait and the grace the job runs without a slot, --or-skip
# starts nothing, and the mute acquire is stopped either way; so it is when the shim is cancelled while it waits. Each
# mute acquire writes its own pid, so a second copy of this suite is neither counted nor stopped.
printf '%s\n' '#!/bin/bash' '[ "${1:-}" = acquire ] && echo $$ >"$MUTE_PID" && exec sleep 3171' 'exit 1' >"$WORK/mute.sh"
chmod +x "$WORK/mute.sh"
gone() {  # within 10 s, for a busy machine; one left running would sleep for 3171 s
  local p; p="$(cat "$1" 2>/dev/null)" && [ -n "$p" ] || return 1
  for _ in $(seq 1 50); do kill -0 "$p" 2>/dev/null || return 0; sleep 0.2; done
  return 1
}
stop() { local p; p="$(cat "$1" 2>/dev/null)" && [ -n "$p" ] && kill "$p" 2>/dev/null; }
t0=$(date +%s)
MUTE_PID="$WORK/mute1.pid" BOSUN_EXE="$WORK/mute.sh" BOSUN_REPLY_GRACE_S=1 timeout 30 "$SHIM" run --ns "$NS" --max-wait 1 --min-guest-mb 0 -- bash -c 'exit 6' 2>/dev/null
code=$?; took=$(( $(date +%s) - t0 ))
[ "$code" = 6 ] && [ "$took" -lt 20 ]; check $? "a reply that never comes runs the job without a slot after the wait (exit $code in ${took}s)"
gone "$WORK/mute1.pid"; check $? "the mute acquire is stopped after the wait"
MUTE_PID="$WORK/mute2.pid" BOSUN_EXE="$WORK/mute.sh" BOSUN_REPLY_GRACE_S=1 timeout 30 "$SHIM" run --or-skip --ns "$NS" --max-wait 1 --min-guest-mb 0 -- touch "$WORK/ran" 2>/dev/null
code=$?
[ "$code" = 75 ] && [ ! -e "$WORK/ran" ]; check $? "with --or-skip a reply that never comes starts nothing (exit $code)"
gone "$WORK/mute2.pid"; check $? "the mute acquire is stopped after an --or-skip wait"
MUTE_PID="$WORK/mute3.pid" BOSUN_EXE="$WORK/mute.sh" "$SHIM" run --ns "$NS" --max-wait 600 --min-guest-mb 0 -- touch "$WORK/ran" 2>/dev/null &
shim=$!
for _ in $(seq 1 50); do [ -s "$WORK/mute3.pid" ] && break; sleep 0.1; done
kill -TERM "$shim" 2>/dev/null
wait "$shim"; code=$?
[ "$code" = 143 ] && [ ! -e "$WORK/ran" ]; check $? "a shim cancelled while it waits starts nothing (exit $code)"
gone "$WORK/mute3.pid"; check $? "a shim cancelled while it waits stops the mute acquire"
# Killed outright with its whole process group while it waits (2026-12-23: a test helper's timeout does this, and each such
# job kept its place in line for up to the 12 hour wait), it cannot stop the acquire itself, so something else must.
TMOUT=1 MUTE_PID="$WORK/mute4.pid" BOSUN_EXE="$WORK/mute.sh" setsid env SHELLOPTS=monitor "$SHIM" run --ns "$NS" --max-wait 600 --min-guest-mb 0 -- touch "$WORK/ran" 2>/dev/null &
shim=$!
for _ in $(seq 1 50); do [ -s "$WORK/mute4.pid" ] && break; sleep 0.1; done
sleep 3  # past the TMOUT, which must not make the guard stop an acquire whose shim still waits
p="$(cat "$WORK/mute4.pid")"
kill -0 "$shim" 2>/dev/null && kill -0 "$p" 2>/dev/null && [ "$(ps -o pgid= -p "$p" | tr -d ' ')" != "$shim" ]
check $? "a waiting acquire lives on beside its shim, in a process group of its own"
kill -KILL -- "-$shim" 2>/dev/null; check $? "the waiting shim's process group is there to kill"
wait "$shim" 2>/dev/null
gone "$WORK/mute4.pid" && [ ! -e "$WORK/ran" ]; check $? "a shim killed outright while it waits leaves no acquire in line"
# A descriptor the caller hands down reaches the job, and none of the wait's own pipes does.
got="$("$SHIM" run --ns "$NS" --min-avail-mb 0 --min-guest-mb 0 -- bash -c 'cat <&5; ls -l /proc/self/fd | grep -c "pipes\|life\|tmp\."' 5< <(echo mine) 2>/dev/null | tr '\n' ' ')"
[ "$got" = "mine 0 " ]; check $? "the caller's descriptor 5 reaches the job and the wait's pipes do not (got $got)"
for f in "$WORK"/mute*.pid; do stop "$f"; done

# A job that does nothing gives its slot up and still ends as itself; a busy one keeps it; one past the longest run stops.
BOSUN_IDLE_S=2 "$SHIM" run --ns "$NS" --slots 1 --min-avail-mb 0 -- bash -c 'sleep 9; exit 5' 2>"$WORK/idle.err" &
first=$!
sleep 1
got="$("$SHIM" run --ns "$NS" --slots 1 --min-avail-mb 0 --max-wait 30 -- bash -c 'printf "%s" "$BOSUN_SLOT"' 2>/dev/null)"
[ "$got" = 0 ] && kill -0 "$first" 2>/dev/null; check $? "an idle job gives its slot up while it still runs (the next one got slot $got)"
wait "$first"; code=$?
[ "$code" = 5 ] && grep -q 'is it stuck' "$WORK/idle.err"; check $? "and it goes on to its own end, saying so (exit $code)"
# The busy one runs under the same short limit, so only its work keeps the slot from the job behind it.
BOSUN_IDLE_S=2 "$SHIM" run --ns "$NS" --slots 1 --min-avail-mb 0 -- bash -c 'e=$((SECONDS + 9)); while [ $SECONDS -lt $e ]; do :; done; exit 6' 2>"$WORK/busy.err" &
first=$!
sleep 1
got="$("$SHIM" run --ns "$NS" --slots 1 --min-avail-mb 0 --max-wait 4 -- bash -c 'printf "%s" "$BOSUN_SLOT"' 2>/dev/null)"
wait "$first"; code=$?
[ "$code" = 6 ] && [ "$got" = -1 ] && ! grep -q 'is it stuck' "$WORK/busy.err"; check $? "a busy job keeps its slot (exit $code, the next one got slot $got)"
# Work in a Windows program isn't counted on this side, so a job that waits for one is never called idle.
if command -v cmd.exe >/dev/null; then
  BOSUN_IDLE_S=2 "$SHIM" run --ns "$NS" --slots 1 --min-avail-mb 0 -- cmd.exe /c 'ping -n 8 127.0.0.1 >nul' 2>"$WORK/across.err" </dev/null
  [ $? = 0 ] && ! grep -q 'is it stuck' "$WORK/across.err"; check $? "a job waiting for a Windows program keeps its slot"
else
  echo "skip a case that needs a Windows program: there is no Windows here"
fi
# A shim killed outright leaves nothing that keeps the slot.
"$SHIM" run --ns "$NS" --slots 1 --min-avail-mb 0 -- sleep 60 2>/dev/null &
first=$!
sleep 4
kill -9 "$first"; wait "$first" 2>/dev/null
got="$("$SHIM" run --ns "$NS" --slots 1 --min-avail-mb 0 --max-wait 15 -- bash -c 'printf "%s" "$BOSUN_SLOT"' 2>/dev/null)"
[ "$got" = 0 ]; check $? "a killed shim frees its slot (the next one got slot $got)"
t0=$(date +%s)
BOSUN_MAX_RUN_S=2 "$SHIM" run --ns "$NS" --slots 1 --min-avail-mb 0 -- sleep 40 2>"$WORK/late.err"
code=$?; took=$(( $(date +%s) - t0 ))
[ "$code" = 124 ] && [ "$took" -lt 20 ] && grep -q BOSUN_MAX_RUN_S "$WORK/late.err"; check $? "a job past the longest run is stopped (exit $code in ${took}s)"

rm -rf "$WORK"
[ "$fail" = 0 ] && echo "all passed" || { echo "$fail failed"; exit 1; }
