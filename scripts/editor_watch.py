"""Notices an Unreal Editor that crashed but did not exit, and keeps what explains it (DEV-1129). Python stdlib only.

A crashed editor can stay alive: on macOS one hung after `LogExit: Executing StaticShutdownAfterError`, so its exit
code never came and the suite waited its whole 30 min timeout. The log is the only sign then.
"""
from __future__ import annotations

from pathlib import Path
import re
import subprocess
import sys
import time

# F<Platform>ErrorOutputDevice::HandleError logs this header on every desktop OS (UE 5.5 to 5.9), as category LogWindows
# (with verbosity Error), LogMac or LogCore (Linux); LogHAL is the ANSI fallback device. Anchored to the start of the log
# line with its category: the same words inside a test name or another category's message are not a crash.
CRITICAL_ERROR = re.compile(r"^\ufeff?(?:\[[^\]\r\n]*\]\[[^\]\r\n]*\])?Log(?:Windows|Mac|Core|HAL): (?:Error: )?=== Critical error: ===", re.MULTILINE)
CRASH_GRACE = 20  # seconds a crashed editor gets, from that line on, to write its crash output and to exit by itself
SAMPLE = Path("/usr/bin/sample")  # macOS only
SAMPLE_TIMEOUT = 30  # symbolicating an editor's several hundred modules takes longer than the 1 s sample


class CrashWatch:
    """Follows the log of one running editor, reading only what was added since the last look."""

    def __init__(self, pid: int, log: Path, stacks: Path) -> None:
        self.pid, self.log, self.stacks = pid, log, stacks
        self._crashed_at: float | None = None  # time.monotonic() of the look that found the critical error
        self._offset = 0
        self._sampled = False

    @property
    def crash_seen(self) -> bool:
        return self._crashed_at is not None

    def take_stacks(self) -> None:
        """Sample the editor, only once: a sample that failed or timed out is not worth its time again."""
        if not self._sampled:
            self._sampled = True
            sample_stacks(self.pid, self.stacks)

    def crashed(self) -> bool:
        """Whether the editor logged a critical error CRASH_GRACE seconds ago. Its stacks are taken when that is first
        seen: the crash may still be on them, and the process may end during the grace."""
        if self._crashed_at is None and self._new_critical_error():
            self._crashed_at = time.monotonic()
            print(f"Editor PID {self.pid} logged a critical error; it has {CRASH_GRACE} s to exit", flush=True)
            self.take_stacks()
        return self._crashed_at is not None and time.monotonic() - self._crashed_at >= CRASH_GRACE

    def _new_critical_error(self) -> bool:
        try:
            with self.log.open("rb") as stream:
                stream.seek(self._offset)
                added = stream.read()
        except OSError:  # not created yet, or locked for a moment (Windows)
            return False
        # The last line may still be half written: leave it for the next look.
        complete = added[:added.rfind(b"\n") + 1]
        self._offset += len(complete)
        return CRITICAL_ERROR.search(complete.decode("utf-8", errors="replace")) is not None


def sample_stacks(pid: int, output: Path) -> None:
    """macOS: write every thread's stack of the live process `pid` to `output`. Bounded in time; never raises."""
    if sys.platform != "darwin":
        return
    try:
        done = subprocess.run([str(SAMPLE), str(pid), "1", "-file", str(output)], stdin=subprocess.DEVNULL,
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=SAMPLE_TIMEOUT)
    except (OSError, subprocess.SubprocessError) as error:
        print(f"No stacks of editor PID {pid}: {error}", flush=True)
        return
    if output.is_file():
        print(f"Stacks of editor PID {pid}: {output}", flush=True)
    else:
        print(f"No stacks of editor PID {pid}: sample exited {done.returncode}: "
              f"{done.stdout.decode('utf-8', errors='replace')[-500:]}", flush=True)
