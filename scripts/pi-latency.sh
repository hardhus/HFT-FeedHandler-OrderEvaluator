#!/usr/bin/env bash
# The latency program on two isolated CPUs of a Raspberry Pi 5 (audit/25 S8). `just pi-latency` runs it.
#
#   pi-latency.sh plan                      look and say what would be done; changes nothing, needs no sudo
#   pi-latency.sh isolate                   isolate CPUs 2-3 for 10 seconds with nothing on them; systemd ends it
#   pi-latency.sh measure PROG OUT [ARG..]  PROG as the machine is, then on the isolated CPUs; JSON files into OUT
#   pi-latency.sh restore                   undo what an interrupted run left
#
# The Pi has no screen, only SSH, so it must stay reachable whatever happens here:
#  - Every change is in memory (a cgroup, the frequency governor): a reboot undoes it. Nothing under /etc or /boot,
#    no network or interrupt setting, no real-time priority, no CPU offline.
#  - CPUs 0-1 always stay with the system (the device interrupts are on CPU 0).
#  - The changes are made inside a systemd unit with a time limit, and systemd itself runs the undoing when the unit
#    ends, however it ends: also if this script is killed or the SSH connection is lost.
#  - The undoing is checked, and the run fails if anything is left.
#
# HFT_PI_ROOT: a fake machine's directory (firmware/tb/selftest/test_pi_latency.py), never needed on the Pi.
set -uo pipefail

readonly CPUS=2-3 SYSTEM_CPUS=0-1 ALL_CPUS=0-3 WRITER_CPU=2 HOT_CPU=3
readonly HOLD_S=10 MEASURE_S=300                         # the unit's time limits
readonly LOCK_LIMIT=1G                                   # what the program may lock in memory (mlockall)
readonly MAX_TEMP=70000 MIN_FREE_KB=1500000              # start only below 70 degrees and with 1.5 GB free
readonly UNIT=hft-latency.service

say() { printf 'pi-latency: %s\n' "$*"; }
die() { say "$*"; exit 1; }

# Where things are, below the machine's root directory $1 (empty: the real one).
set_paths() {
  sys=$1
  cgroot=$sys/sys/fs/cgroup
  group=$cgroot/hft-latency
  state=$sys/run/hft-latency
  freq=$sys/sys/devices/system/cpu/cpufreq
}

get() { cat "$1" 2>/dev/null; }
put() { printf '%s\n' "$2" | tee "$1" >/dev/null; }      # put FILE VALUE

# The frequency policies of the isolated CPUs. On the Pi 5 one policy has all four CPUs.
policies() {
  local p cpu
  for p in "$freq"/policy*; do
    for cpu in $(get "$p/affected_cpus"); do
      if [[ $cpu == "$WRITER_CPU" || $cpu == "$HOT_CPU" ]]; then echo "$p"; break; fi
    done
  done
}

# ---- before: is this the machine we know, and in the state we expect? Reads only. ----

preflight() {
  local bad=0 p model temp free
  no() { say "  NO: $*"; bad=1; }
  model=$(get "$sys/proc/device-tree/model" | tr -d '\0')
  [[ $model == "Raspberry Pi 5"* ]] || no "this is not a Raspberry Pi 5 (${model:-no model name})"
  [[ $(get "$sys/sys/devices/system/cpu/online") == "$ALL_CPUS" ]] || no "CPUs $ALL_CPUS are not all online"
  [[ -d $sys/run/systemd/system ]] || no "systemd does not run here"
  for p in systemd-run systemctl setpriv tee; do command -v "$p" >/dev/null || no "$p is missing"; done
  [[ " $(get "$cgroot/cgroup.subtree_control") " == *" cpuset "* ]] || no "cgroup v2 without cpuset for its groups"
  [[ $(get "$cgroot/cpuset.cpus.effective") == "$ALL_CPUS" ]] || no "the system does not have CPUs $ALL_CPUS"
  [[ -r $cgroot/cpuset.cpus.isolated && -z $(get "$cgroot/cpuset.cpus.isolated") ]] ||
    no "some CPUs are isolated already, or the kernel does not say"
  [[ ! -e $group ]] || no "$group exists: an earlier run was not undone (just pi-latency restore)"
  [[ ! -e $state || -e $state/restored ]] || no "$state exists: an earlier run was not undone (just pi-latency restore)"
  [[ -n $(policies) ]] || no "no frequency policy for CPUs $CPUS"
  for p in $(policies); do
    [[ " $(get "$p/scaling_available_governors") " == *" performance "* ]] || no "$p has no governor 'performance'"
  done
  temp=$(get "$sys/sys/class/thermal/thermal_zone0/temp")
  [[ $temp =~ ^[0-9]+$ ]] && ((temp < MAX_TEMP)) || no "the temperature is ${temp:-unknown} (at most $MAX_TEMP)"
  free=$(awk '/^MemAvailable:/ {print $2}' "$sys/proc/meminfo")
  [[ $free =~ ^[0-9]+$ ]] && ((free > MIN_FREE_KB)) || no "free memory is ${free:-unknown} kB (at least $MIN_FREE_KB)"
  ((bad == 0)) || return 1
  say "  all as expected: $model, $((temp / 1000)) degrees, $((free / 1024)) MB free"
}

plan() {
  local p
  say "looking, nothing is changed:"
  preflight || die "nothing would be done on this machine"
  say "'isolate' and 'measure' would, in a systemd unit ($UNIT) of at most $HOLD_S and $MEASURE_S seconds:"
  say "  mkdir $group"
  say "  $group/cpuset.cpus = $CPUS"
  say "  $group/cpuset.cpus.partition = isolated (the system keeps CPUs $SYSTEM_CPUS)"
  for p in $(policies); do
    say "  $p/scaling_governor = performance (now $(get "$p/scaling_governor"), CPUs $(get "$p/affected_cpus"))"
  done
  say "and then undo it: the group removed, the governor as it is now. The notes for that are in $state."
}

# ---- the changes, only inside the systemd unit ----

apply() {
  local p
  mkdir "$group" || die "cannot make $group"
  put "$group/cpuset.cpus" "$CPUS" || die "cannot give the group CPUs $CPUS"
  put "$group/cpuset.cpus.partition" isolated || die "cannot isolate CPUs $CPUS"
  [[ $(get "$group/cpuset.cpus.partition") == isolated ]] ||
    die "CPUs $CPUS are not isolated: $(get "$group/cpuset.cpus.partition")"
  [[ $(get "$cgroot/cpuset.cpus.isolated") == "$CPUS" ]] || die "the kernel does not list CPUs $CPUS as isolated"
  [[ $(get "$cgroot/cpuset.cpus.effective") == "$SYSTEM_CPUS" ]] || die "the system does not have CPUs $SYSTEM_CPUS"
  while read -r p _; do
    put "$p/scaling_governor" performance || die "cannot set $p/scaling_governor"
    [[ $(get "$p/scaling_governor") == performance ]] || die "$p/scaling_governor did not change"
  done <"$state/governors"
  say "CPUs $CPUS isolated, governor performance; the system has CPUs $(get "$cgroot/cpuset.cpus.effective")"
}

# Undoes everything it can, and fails if something is left. Safe to call twice, and with nothing to undo.
undo() {
  local p governor left=0 i
  trap '' PIPE HUP INT   # a lost terminal does not stop it
  if [[ -d $group ]]; then
    put "$group/cgroup.kill" 1
    for ((i = 0; i < 50; ++i)); do
      grep -qx 'populated 0' "$group/cgroup.events" && break
      sleep 0.1
    done
    put "$group/cpuset.cpus.partition" member
    rmdir "$group"
  fi
  if [[ -r $state/governors ]]; then
    while read -r p governor; do put "$p/scaling_governor" "$governor"; done <"$state/governors"
  fi
  # What is there now, not what the writes said.
  if [[ -e $group ]]; then say "LEFT: $group"; left=1; fi
  if [[ -n $(get "$cgroot/cpuset.cpus.isolated") ]]; then
    say "LEFT: isolated CPUs $(get "$cgroot/cpuset.cpus.isolated")"; left=1
  fi
  if [[ $(get "$cgroot/cpuset.cpus.effective") != "$ALL_CPUS" ]]; then
    say "LEFT: the system has only CPUs $(get "$cgroot/cpuset.cpus.effective")"; left=1
  fi
  if [[ -r $state/governors ]]; then
    while read -r p governor; do
      if [[ $(get "$p/scaling_governor") != "$governor" ]]; then
        say "LEFT: $p/scaling_governor is $(get "$p/scaling_governor"), it was $governor"; left=1
      fi
    done <"$state/governors"
  fi
  if ((left == 0)) && [[ -d $state ]]; then touch "$state/restored"; fi
  return "$left"
}

# The program as the user, not as root: run_as UID GID COMMAND..
run_as() {
  local uid=$1 gid=$2
  shift 2
  exec setpriv --reuid "$uid" --regid "$gid" --init-groups --inh-caps=-all --no-new-privs "$@"
}

# The unit's main process: unit MODE UID GID [PROG OUT ARG..]
unit() {
  local mode=$1 uid=$2 gid=$3 i
  shift 3
  if [[ $mode == isolate ]]; then
    apply
    # No end of its own: systemd's time limit is what has to work.
    for ((i = 1; ; ++i)); do
      sleep 1
      say "second $i of $HOLD_S"
      echo "$i" >"$state/held"
    done
  fi
  local prog=$1 out=$2 failed=0
  shift 2
  # Many runs: one in ten thousand has to be more than a handful. The user's arguments after that, and last what is
  # not theirs to change.
  set -- --repeat 10 --platform-ms 10000 "$@"
  local fixed=(--lock --cpu "$HOT_CPU" --writer-cpu "$WRITER_CPU")
  say "== as the machine is (governor $(cut -d' ' -f2 "$state/governors" | sort -u | xargs)), threads on CPUs $CPUS"
  (run_as "$uid" "$gid" "$prog" "$@" "${fixed[@]}" --json "$out/shared.json") || {
    say "the first run failed; the isolated one still follows"
    failed=1
  }
  apply
  say "== on the isolated CPUs"
  (
    put "$group/cgroup.procs" "$BASHPID" || die "cannot enter $group"
    run_as "$uid" "$gid" "$prog" "$@" "${fixed[@]}" --json "$out/isolated.json"
  ) || die "the run on the isolated CPUs failed"
  say "$(($(get "$sys/sys/class/thermal/thermal_zone0/temp") / 1000)) degrees," \
    "CPU $HOT_CPU at $(get "$sys/sys/devices/system/cpu/cpu$HOT_CPU/cpufreq/scaling_cur_freq") kHz"
  return "$failed"
}

# ---- as root, outside the unit ----

finish() {
  trap '' PIPE HUP INT TERM
  systemctl stop "$UNIT" 2>/dev/null                     # waits for the unit's own undoing
  if [[ ! -e $state/restored ]]; then
    ((expect_restored == 0)) || say "the unit did not undo its changes; doing it here"
    late=1
  fi
  if ! undo; then
    say "NOT EVERYTHING IS UNDONE. Try: just pi-latency restore. A reboot also undoes it all."
    exit 1
  fi
  rm -rf "$state"
  say "undone and checked: no isolated CPU, the system has CPUs $(get "$cgroot/cpuset.cpus.effective")," \
    "governor $(for p in $(policies); do get "$p/scaling_governor"; done | xargs)"
}

# supervise MODE UID GID [PROG OUT ARG..]
supervise() {
  trap '' PIPE                                         # a lost terminal must not end it before finish()
  local mode=$1 limit=$MEASURE_S p status held
  [[ $mode == isolate ]] && limit=$HOLD_S
  preflight || die "nothing was changed"
  rm -rf "$state"                                        # a finished run's notes (preflight looked)
  mkdir "$state" && cp "$self" "$state/pi-latency.sh" || die "cannot write $state; nothing was changed"
  for p in $(policies); do echo "$p $(get "$p/scaling_governor")"; done >"$state/governors"
  [[ -s $state/governors ]] || die "cannot write $state/governors; nothing was changed"

  late=0 expect_restored=0
  trap 'say "interrupted"; finish; exit 130' INT TERM HUP
  # The unit runs the copy: undoing must not need the repository.
  systemd-run --unit="$UNIT" --collect --wait --pipe --quiet \
    -p RuntimeMaxSec="$limit" -p TimeoutStopSec=30 -p LimitMEMLOCK="$LOCK_LIMIT" \
    -p ExecStopPost="$BASH $state/pi-latency.sh --undo \"$sys\"" \
    ${sys:+--setenv=PATH="$PATH"} \
    "$BASH" "$state/pi-latency.sh" --unit "$sys" "$@" </dev/null &
  wait $!
  status=$?
  expect_restored=1
  held=$(get "$state/held")
  finish
  trap - INT TERM HUP
  ((late == 0)) || die "the settings are back, but systemd did not undo them: do not go on to 'measure'"
  if [[ $mode == isolate ]]; then
    ((${held:-0} >= HOLD_S - 2)) || die "the CPUs were isolated for ${held:-0} s, not $HOLD_S"
    say "OK: isolated for $HOLD_S s, ended and undone by systemd's time limit"
    return 0
  fi
  ((status == 0)) || die "the measurement failed (status $status)"
  say "OK"
}

as_root() {
  # exec: a signal to this script has to reach the one that undoes. sudo cleans PATH; the fake machine needs its own.
  exec sudo ${sys:+env PATH="$PATH"} "$BASH" "$self" "$@"
}

self=$(realpath "$0")
command=${1:-plan}
shift || true
case $command in
  plan | isolate | measure | restore)
    set_paths "${HFT_PI_ROOT:-}"
    [[ $(id -u) != 0 || -n $sys ]] || die "run it as a normal user: it asks for sudo itself"
    ;;&
  plan) plan ;;
  isolate) as_root --supervise "$sys" isolate "$(id -u)" "$(id -g)" ;;
  measure)
    (($# >= 2)) || die "measure PROG OUT [ARG..]"
    prog=$(realpath "$1") && out=$(realpath "$2") && [[ -x $prog && -d $out ]] || die "no program $1 or directory $2"
    shift 2
    preflight || die "nothing was changed"
    as_root --supervise "$sys" measure "$(id -u)" "$(id -g)" "$prog" "$out" "$@"
    ;;
  restore) as_root --restore "$sys" ;;
  --supervise) set_paths "$1"; shift; supervise "$@" ;;
  --unit) set_paths "$1"; shift; unit "$@" ;;
  --undo) set_paths "$1"; undo ;;
  --restore) set_paths "$1"; expect_restored=0; finish ;;
  *) die "plan, isolate, measure or restore, not '$command'" ;;
esac
