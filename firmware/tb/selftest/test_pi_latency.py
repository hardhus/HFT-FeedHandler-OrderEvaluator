"""scripts/pi-latency.sh on a fake Raspberry Pi 5 (audit/25 S8): whatever happens, everything is undone.

The machine is a directory (HFT_PI_ROOT). The commands the script changes things with (tee, mkdir, rmdir, sudo,
setpriv, systemd-run, systemctl) are small stand-ins that do to it what the kernel and systemd would. Nothing here
touches this machine's CPUs or needs root.
"""

import os
import shutil
import signal
import subprocess
import time
from collections.abc import Callable
from pathlib import Path

import pytest

SCRIPT = Path(__file__).parents[3] / "scripts/pi-latency.sh"
POLICY = "sys/devices/system/cpu/cpufreq/policy0"
CGROUP = "sys/fs/cgroup"

FILES = {
    "proc/device-tree/model": "Raspberry Pi 5 Model B Rev 1.0\0",
    "proc/meminfo": "MemTotal: 8255488 kB\nMemAvailable: 7725056 kB\n",
    "sys/devices/system/cpu/online": "0-3\n",
    "sys/devices/system/cpu/cpu3/cpufreq/scaling_cur_freq": "2400000\n",
    f"{POLICY}/affected_cpus": "0 1 2 3\n",
    f"{POLICY}/scaling_governor": "ondemand\n",
    f"{POLICY}/scaling_available_governors": "ondemand performance schedutil \n",
    "sys/class/thermal/thermal_zone0/temp": "48000\n",
    f"{CGROUP}/cgroup.subtree_control": "cpuset cpu io memory pids\n",
    f"{CGROUP}/cpuset.cpus.effective": "0-3\n",
    f"{CGROUP}/cpuset.cpus.isolated": "\n",
}

STUBS = {
    "sudo": 'touch "$FAKE/sudo-used"; exec "$@"',
    # setsid: like the real one's cgroup, it puts the program out of the unit's reach.
    "setpriv": r"""
        while [[ $1 == --* ]]; do case $1 in --reuid | --regid) shift 2 ;; *) shift ;; esac; done
        exec setsid "$@" """,
    # A write into the fake /sys, with the kernel's answer to it.
    "tee": r"""
        value=$(cat); cg=$HFT_PI_ROOT/sys/fs/cgroup
        case $1 in
          */scaling_governor) [[ -e $FAKE/stuck && $value != performance ]] || echo "$value" >"$1" ;;
          */cpuset.cpus.partition)
            if [[ $value == isolated && -e $FAKE/invalid ]]; then echo "isolated invalid (Cpu list not exclusive)" >"$1"
            elif [[ $value == isolated ]]; then
              echo isolated >"$1"; cat "$cg/hft-latency/cpuset.cpus" >"$cg/cpuset.cpus.isolated"
              echo 0-1 >"$cg/cpuset.cpus.effective"
            else echo member >"$1"; echo >"$cg/cpuset.cpus.isolated"; echo 0-3 >"$cg/cpuset.cpus.effective"; fi ;;
          */cgroup.procs) echo "$value" >>"$1"; echo "populated 1" >"${1%procs}events" ;;
          */cgroup.kill)
            for p in $(cat "${1%kill}procs"); do kill -9 "$p" 2>/dev/null; done
            echo "populated 0" >"${1%kill}events" ;;
          *) echo "$value" >"$1" ;;
        esac""",
    "mkdir": r"""
        /bin/mkdir "$@" || exit
        case $1 in */cgroup/hft-latency)
          echo "populated 0" >"$1/cgroup.events"; echo member >"$1/cpuset.cpus.partition"; : >"$1/cgroup.procs" ;;
        esac""",
    "rmdir": r"""
        for p in $(cat "$1/cgroup.procs"); do
          if kill -0 "$p" 2>/dev/null && [[ $(ps -o stat= -p "$p") != Z* ]]; then echo busy >&2; exit 1; fi
        done
        [[ $(cat "$1/cpuset.cpus.partition") == member ]] || { echo "still isolated" >&2; exit 1; }
        /bin/rm -r "$1" """,
    # One unit: its process with the time limit, then ExecStopPost, also if the caller is gone.
    "systemd-run": r"""
        while [[ $1 == -* ]]; do
          case $1 in
            -p) case $2 in RuntimeMaxSec=*) limit=${2#*=} ;; ExecStopPost=*) post=${2#*=} ;; esac; shift 2 ;;
            *) shift ;;
          esac
        done
        [[ -n $limit && -n $post ]] || { echo "no time limit or no undoing" >&2; exit 1; }
        [[ -e $FAKE/limit ]] && limit=$(cat "$FAKE/limit")
        timeout "$limit" "$@" & echo $! >"$FAKE/unit"
        wait $!; status=$?
        [[ -e $FAKE/no-post ]] || eval "$post"
        rm "$FAKE/unit"; exit $status""",
    "systemctl": r"""
        [[ $1 == stop ]] || exit 1
        [[ -e $FAKE/unit ]] || exit 5
        kill "$(cat "$FAKE/unit")" 2>/dev/null
        while [[ -e $FAKE/unit ]]; do sleep 0.05; done""",
    # The program: where it ran, with which governor and arguments; `behave` says how the isolated run ends.
    "prog": r"""
        where=shared
        grep -qsx $$ "$HFT_PI_ROOT/sys/fs/cgroup/hft-latency/cgroup.procs" && where=isolated
        echo "$where $(cat "$HFT_PI_ROOT/sys/devices/system/cpu/cpufreq/policy0/scaling_governor") $*" >>"$FAKE/runs"
        [[ $where == shared && -e $FAKE/fail-shared ]] && exit 1
        if [[ $where == isolated ]]; then
          case $(cat "$FAKE/behave" 2>/dev/null) in fail) exit 1 ;; hang) echo $$ >"$FAKE/hung"; exec sleep 100 ;; esac
        fi""",
}


class Pi:
    def __init__(self, tmp: Path):
        self.root, self.fake, self.out = tmp / "root", tmp / "fake", tmp / "out"
        for name, text in FILES.items():
            (self.root / name).parent.mkdir(parents=True, exist_ok=True)
            (self.root / name).write_text(text)
        (self.root / "run/systemd/system").mkdir(parents=True)
        self.out.mkdir()
        (self.fake / "bin").mkdir(parents=True)
        for name, text in STUBS.items():
            path = self.fake / "bin" / name
            path.write_text(f"#!/bin/bash\n{text}\n")
            path.chmod(0o755)
        self.env = os.environ | {
            "PATH": f"{self.fake}/bin:{os.environ['PATH']}",
            "FAKE": str(self.fake),
            "HFT_PI_ROOT": str(self.root),
        }
        self.before = self.machine()

    def machine(self) -> dict[str, str | None]:
        return {
            str(p.relative_to(self.root)): p.read_text() if p.is_file() else None for p in sorted(self.root.rglob("*"))
        }

    def fault(self, name: str, text: str = "") -> None:
        (self.fake / name).write_text(text)

    def start(self, *args: str) -> subprocess.Popen[str]:
        return subprocess.Popen(
            ["bash", str(SCRIPT), *args],
            env=self.env,
            text=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
        )

    def run(self, *args: str) -> tuple[int, str]:
        p = self.start(*args)
        out, _ = p.communicate(timeout=60)
        return p.returncode, out

    def measure(self, *args: str) -> tuple[str, ...]:
        return ("measure", str(self.fake / "bin/prog"), str(self.out), *args)

    def runs(self) -> list[str]:
        path = self.fake / "runs"
        return path.read_text().splitlines() if path.exists() else []

    def until(self, what: Callable[[], bool]) -> None:
        end = time.monotonic() + 30
        while not what():
            assert time.monotonic() < end, "waited too long"
            time.sleep(0.02)


@pytest.fixture
def pi(tmp_path: Path) -> Pi:
    return Pi(tmp_path)


def alive(pid: int) -> bool:
    stat = Path(f"/proc/{pid}/stat")
    try:
        return stat.read_text().rsplit(")", 1)[1].split()[0] != "Z"
    except FileNotFoundError:
        return False


def test_plan_changes_nothing_and_needs_no_sudo(pi: Pi):
    code, out = pi.run()
    assert code == 0, out
    assert "cpuset.cpus.partition = isolated" in out and "(now ondemand, CPUs 0 1 2 3)" in out
    assert pi.machine() == pi.before
    assert not (pi.fake / "sudo-used").exists()


@pytest.mark.parametrize(
    ("name", "text", "why"),
    [
        ("proc/device-tree/model", "Raspberry Pi 4 Model B\0", "not a Raspberry Pi 5"),
        ("sys/devices/system/cpu/online", "0-2\n", "not all online"),
        (f"{CGROUP}/cgroup.subtree_control", "cpu io memory pids\n", "without cpuset"),
        (f"{CGROUP}/cpuset.cpus.effective", "0-2\n", "does not have CPUs"),
        (f"{CGROUP}/cpuset.cpus.isolated", "3\n", "isolated already"),
        (f"{CGROUP}/hft-latency/cpuset.cpus", "2-3\n", "an earlier run was not undone"),
        ("run/hft-latency/governors", "x ondemand\n", "an earlier run was not undone"),
        (f"{POLICY}/affected_cpus", "0 1\n", "no frequency policy"),
        (f"{POLICY}/scaling_available_governors", "ondemand\n", "no governor 'performance'"),
        ("sys/class/thermal/thermal_zone0/temp", "70000\n", "the temperature is"),
        ("proc/meminfo", "MemAvailable: 1500000 kB\n", "free memory is"),
    ],
)
def test_another_machine_or_state_is_refused(pi: Pi, name: str, text: str, why: str):
    path = pi.root / name
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text)
    before = pi.machine()
    for args in (("plan",), ("isolate",), pi.measure()):
        code, out = pi.run(*args)
        assert code == 1 and why in out, out
    assert pi.machine() == before and pi.runs() == []


def test_measure_runs_both_ways_and_undoes_it(pi: Pi):
    code, out = pi.run(*pi.measure("--entries", "50000", "--cpu", "0"))
    assert code == 0 and "undone and checked" in out, out
    # The script's CPUs come last: the program takes the last one given.
    fixed = f"--repeat 10 --platform-ms 10000 --entries 50000 --cpu 0 --lock --cpu 3 --writer-cpu 2 --json {pi.out}"
    assert pi.runs() == [f"shared ondemand {fixed}/shared.json", f"isolated performance {fixed}/isolated.json"]
    assert pi.machine() == pi.before


def test_isolation_the_kernel_refuses(pi: Pi):
    pi.fault("invalid")
    code, out = pi.run(*pi.measure())
    assert code == 1 and "Cpu list not exclusive" in out, out
    assert len(pi.runs()) == 1 and pi.machine() == pi.before


def test_program_fails(pi: Pi):
    pi.fault("behave", "fail")
    code, out = pi.run(*pi.measure())
    assert code == 1 and "the measurement failed" in out, out
    assert pi.machine() == pi.before


def test_first_run_fails(pi: Pi):
    """A busy machine can fail the program's own check: the isolated run still follows, the whole fails."""
    pi.fault("fail-shared")
    code, out = pi.run(*pi.measure())
    assert code == 1 and "the measurement failed" in out, out
    assert len(pi.runs()) == 2 and pi.machine() == pi.before


def test_program_hangs(pi: Pi):
    pi.fault("behave", "hang")
    pi.fault("limit", "3")
    code, out = pi.run(*pi.measure())
    assert code == 1 and "undone and checked" in out, out
    assert not alive(int((pi.fake / "hung").read_text()))
    assert pi.machine() == pi.before


@pytest.mark.parametrize("sig", [signal.SIGINT, signal.SIGTERM, signal.SIGHUP])
def test_interrupted(pi: Pi, sig: signal.Signals):
    pi.fault("behave", "hang")
    p = pi.start(*pi.measure())
    hung = pi.fake / "hung"
    pi.until(lambda: hung.exists() and hung.read_text() != "")
    p.send_signal(sig)
    out, _ = p.communicate(timeout=60)
    assert p.returncode == 130 and "undone and checked" in out, out
    assert not alive(int(hung.read_text())) and pi.machine() == pi.before


def test_script_killed_or_connection_lost(pi: Pi):
    """Nobody is left but systemd: its time limit ends the unit, and the unit undoes its changes."""
    pi.fault("behave", "hang")
    pi.fault("limit", "3")
    p = pi.start(*pi.measure())
    hung = pi.fake / "hung"
    pi.until(lambda: hung.exists() and hung.read_text() != "")
    p.kill()
    assert p.stdout is not None
    p.stdout.close()
    p.wait()
    assert pi.machine() != pi.before
    pi.until(lambda: not (pi.fake / "unit").exists())
    assert not alive(int(hung.read_text()))
    left = {k: v for k, v in pi.machine().items() if not k.startswith("run/hft-latency")}
    assert left == pi.before
    # Its notes are left, marked as done with: the next run goes ahead.
    (pi.fake / "behave").unlink()
    code, out = pi.run(*pi.measure())
    assert code == 0, out
    assert pi.machine() == pi.before


def test_what_cannot_be_undone_is_said_and_restore_undoes_it(pi: Pi):
    pi.fault("stuck")
    code, out = pi.run(*pi.measure())
    assert code == 1 and "scaling_governor is performance, it was ondemand" in out and "NOT EVERYTHING" in out, out
    code, out = pi.run("isolate")
    assert code == 1 and "an earlier run was not undone" in out, out
    (pi.fake / "stuck").unlink()
    code, out = pi.run("restore")
    assert code == 0, out
    assert pi.machine() == pi.before


def test_isolate_is_ended_by_the_time_limit(pi: Pi):
    code, out = pi.run("isolate")
    assert code == 0 and "OK: isolated for 10 s" in out, out
    assert pi.runs() == [] and pi.machine() == pi.before


def test_isolate_fails_if_systemd_did_not_undo(pi: Pi):
    pi.fault("no-post")
    pi.fault("limit", "2")
    code, out = pi.run("isolate")
    assert code == 1 and "do not go on to 'measure'" in out, out
    assert pi.machine() == pi.before


def test_isolate_fails_if_it_was_too_short(pi: Pi):
    pi.fault("limit", "2")
    code, out = pi.run("isolate")
    assert code == 1 and "not 10" in out, out
    assert pi.machine() == pi.before


def test_undoing_does_not_need_the_repository(pi: Pi, tmp_path: Path):
    """The unit runs its own copy: the script's file may be gone by then."""
    script = tmp_path / "copy.sh"
    shutil.copy(SCRIPT, script)
    pi.fault("behave", "hang")
    pi.fault("limit", "3")
    p = subprocess.Popen(["bash", str(script), *pi.measure()], env=pi.env, stdout=subprocess.DEVNULL)
    hung = pi.fake / "hung"
    pi.until(lambda: hung.exists() and hung.read_text() != "")
    p.kill()
    p.wait()
    script.unlink()
    pi.until(lambda: not (pi.fake / "unit").exists())
    assert (pi.root / "run/hft-latency/restored").exists()
