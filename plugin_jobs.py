"""Jobs and events of the MonkeyTester Device Plugin API (PLUGIN_API.md).

`JobManager` starts an action as a job thread (one job per device), enforces
its timeout with a watchdog, answers long-poll waits and cancels; `EventBus`
is the ring buffer behind `GET /events`. Split out of plugin_server.py, which
re-exports every name here.

Standard library only.
"""

from __future__ import annotations

import sys
import threading
import time
import traceback
import uuid
from collections import deque
from dataclasses import dataclass, field

import security
from plugin_actions import (Action, ActionError, ActionFailed, HttpError, JobCancelled,
                            JobTimeout, validate_params)

TERMINAL_STATES = {"passed", "failed", "timeout", "error", "cancelled"}
JOB_RETENTION_S = 15 * 60
JOB_LOG_LINES = 500
MAX_WAIT_S = 60
MAX_TIMEOUT_MS = 60 * 60 * 1000


def now_ms() -> int:
    return int(time.time() * 1000)


# ───────────────────────────── events ─────────────────────────────


class EventBus:
    """Ring buffer of events with a monotonically increasing seq."""

    def __init__(self, size: int = 2000):
        self._buf: deque = deque(maxlen=size)
        self._seq = 0
        self._cond = threading.Condition()

    def publish(self, device: str | None, type_: str, data) -> None:
        with self._cond:
            self._seq += 1
            self._buf.append({"seq": self._seq, "ts_ms": now_ms(),
                              "device": device, "type": type_, "data": data})
            self._cond.notify_all()

    def since(self, seq: int, device: str | None = None, timeout: float = 0.0) -> list:
        with self._cond:
            def pick():
                return [e for e in self._buf if e["seq"] > seq
                        and (device is None or e["device"] == device)]
            items = pick()
            if not items and timeout > 0:
                self._cond.wait(timeout)
                items = pick()
            return items

    @property
    def last_seq(self) -> int:
        with self._cond:
            return self._seq


# ───────────────────────────── jobs ─────────────────────────────


class JobContext:
    """Handed to an action. Gives it logging, the deadline and cancellation."""

    def __init__(self, job: "Job", manager: "JobManager"):
        self._job = job
        self._manager = manager
        self.device = job.device_obj
        self.deadline = time.monotonic() + job.timeout_ms / 1000.0
        self.cancel_event = threading.Event()
        self.started_monotonic = time.monotonic()

    @property
    def job_id(self) -> str:
        return self._job.id

    def log(self, line: str) -> None:
        self._manager.append_log(self._job, line)

    def remaining(self) -> float:
        return self.deadline - time.monotonic()

    def check(self) -> None:
        """Raise if the job was cancelled or ran out of time."""
        if self.cancel_event.is_set():
            raise JobCancelled()
        if self.remaining() <= 0:
            raise JobTimeout()

    def sleep(self, seconds: float) -> None:
        end = time.monotonic() + seconds
        while True:
            self.check()
            left = min(end - time.monotonic(), self.remaining())
            if left <= 0:
                self.check()
                return
            self.cancel_event.wait(min(left, 0.2))


@dataclass
class Job:
    id: str
    device: str | None
    device_obj: object
    action: str
    params: dict
    timeout_ms: int
    state: str = "queued"
    started_ms: int | None = None
    finished_ms: int | None = None
    result: object = None
    error: dict | None = None
    log: deque = field(default_factory=lambda: deque(maxlen=JOB_LOG_LINES))
    ctx: JobContext | None = None
    created_monotonic: float = field(default_factory=time.monotonic)
    finished_monotonic: float | None = None  # retention counts from here
    secret: tuple = ()

    def to_json(self):
        params = {k: ("***" if k in self.secret and v is not None else v)
                  for k, v in self.params.items()}
        return {
            "id": self.id,
            "device": self.device,
            "action": self.action,
            "params": params,
            "state": self.state,
            "started_ms": self.started_ms,
            "finished_ms": self.finished_ms,
            "result": self.result,
            "error": self.error,
            "log": list(self.log),
        }


class JobManager:
    def __init__(self, plugin, events: EventBus):
        self.plugin = plugin
        self.events = events
        self._jobs: dict[str, Job] = {}
        self._busy: dict[str, str] = {}  # device id -> job id
        self._cond = threading.Condition()

    # -- bookkeeping ----------------------------------------------------
    def append_log(self, job: Job, line: str) -> None:
        with self._cond:
            job.log.append(line)

    def _set_state(self, job: Job, state: str, **changes) -> None:
        with self._cond:
            if job.state in TERMINAL_STATES:
                return
            job.state = state
            for k, v in changes.items():
                setattr(job, k, v)
            if state in TERMINAL_STATES:
                job.finished_ms = now_ms()
                job.finished_monotonic = time.monotonic()
                if job.device and self._busy.get(job.device) == job.id:
                    del self._busy[job.device]
            self._cond.notify_all()
            snapshot = job.to_json()
        self.events.publish(job.device, "job", snapshot)

    def _prune(self) -> None:
        # Kept JOB_RETENTION_S after they *finished* (PLUGIN_API.md keeps
        # finished jobs at least 10 minutes), however long they ran.
        cutoff = time.monotonic() - JOB_RETENTION_S
        for jid in [j.id for j in self._jobs.values()
                    if j.state in TERMINAL_STATES
                    and (j.finished_monotonic or j.created_monotonic) < cutoff]:
            del self._jobs[jid]

    def is_busy(self, device_id: str) -> bool:
        with self._cond:
            return device_id in self._busy

    # -- API ------------------------------------------------------------
    def start(self, body: dict) -> Job:
        if not isinstance(body, dict):
            raise HttpError(400, "bad_request", "body must be a JSON object")
        name = body.get("action")
        if not isinstance(name, str):
            raise HttpError(400, "bad_request", "missing 'action'")
        action = self.plugin.actions().get(name)
        if action is None:
            raise HttpError(404, "unknown_action", f"unknown action {name!r}")
        params = validate_params(action, body.get("params") or {}, self.plugin.resolve_path)

        timeout_ms = body.get("timeout_ms")
        if timeout_ms is None:
            timeout_ms = action.default_timeout_ms
        if isinstance(timeout_ms, bool) or not isinstance(timeout_ms, int) or timeout_ms <= 0:
            raise HttpError(400, "bad_request", "timeout_ms must be a positive integer")
        if timeout_ms > MAX_TIMEOUT_MS:
            raise HttpError(400, "bad_request", f"timeout_ms must be at most {MAX_TIMEOUT_MS}")

        device_id, device_obj = None, None
        if action.needs_device:
            device_id, device_obj = self.plugin.resolve_device(body.get("device"))

        job = Job(id="j-" + uuid.uuid4().hex[:12], device=device_id, device_obj=device_obj,
                  action=name, params=params, timeout_ms=timeout_ms,
                  secret=tuple(action.secret))
        # The context exists before the job is visible: a cancel or the
        # watchdog racing this start must never see a job without one.
        job.ctx = JobContext(job, self)
        with self._cond:
            self._prune()
            if device_id is not None:
                if device_id in self._busy:
                    raise HttpError(409, "device_busy",
                                    f"device {device_id} is running job {self._busy[device_id]}")
                self._busy[device_id] = job.id
            self._jobs[job.id] = job
        threading.Thread(target=self._run, args=(job, action), daemon=True,
                         name=f"job-{job.id}").start()
        threading.Thread(target=self._watchdog, args=(job,), daemon=True).start()
        return job

    def _watchdog(self, job: Job) -> None:
        # Ends the job on time even if the action is stuck in a blocking call.
        while job.state not in TERMINAL_STATES:
            left = job.ctx.remaining()
            if left <= 0:
                job.ctx.cancel_event.set()
                self.append_log(job, f"timeout after {job.timeout_ms} ms")
                self._set_state(job, "timeout", error={
                    "code": "timeout", "message": f"no response within {job.timeout_ms} ms"})
                return
            with self._cond:
                self._cond.wait(min(left, 1.0))

    def _run(self, job: Job, action: Action) -> None:
        self._set_state(job, "running", started_ms=now_ms())
        try:
            result = action.run(job.ctx, dict(job.params))
            self._set_state(job, "passed", result=result if result is not None else {})
        except ActionFailed as e:
            self.append_log(job, f"FAILED: {e}")
            self._set_state(job, "failed", result=e.result,
                            error={"code": e.code, "message": str(e)})
        except ActionError as e:
            self.append_log(job, f"ERROR: {e}")
            self._set_state(job, "error", result=e.result,
                            error={"code": e.code, "message": str(e)})
        except JobTimeout:
            self._set_state(job, "timeout", error={
                "code": "timeout", "message": f"no response within {job.timeout_ms} ms"})
        except JobCancelled:
            self._set_state(job, "cancelled", error={"code": "cancelled", "message": "cancelled"})
        except Exception as e:  # noqa: BLE001 - plugin bug, report not crash
            # The traceback goes to the plugin's own log, never to API clients.
            print(f"job {job.id} ({job.action}) crashed:", file=sys.stderr, flush=True)
            traceback.print_exc()
            self.append_log(job, "internal plugin error (details in the plugin's log)")
            self._set_state(job, "error", error={
                "code": "internal",
                "message": f"internal plugin error ({type(e).__name__}); see the plugin's log"})

    def get(self, job_id: str, wait_s: float = 0.0) -> Job:
        if not security.is_job_id(job_id):
            raise HttpError(404, "not_found", "unknown job (ids look like j-<12 hex>)")
        end = time.monotonic() + max(0.0, min(wait_s, MAX_WAIT_S))
        with self._cond:
            job = self._jobs.get(job_id)
            if job is None:
                raise HttpError(404, "not_found", f"unknown job {job_id!r}")
            while job.state not in TERMINAL_STATES:
                left = end - time.monotonic()
                if left <= 0:
                    break
                self._cond.wait(left)
            return job

    def cancel(self, job_id: str) -> Job:
        if not security.is_job_id(job_id):
            raise HttpError(404, "not_found", "unknown job (ids look like j-<12 hex>)")
        with self._cond:
            job = self._jobs.get(job_id)
            if job is None:
                raise HttpError(404, "not_found", f"unknown job {job_id!r}")
        if job.state not in TERMINAL_STATES:
            job.ctx.cancel_event.set()
            self.append_log(job, "cancel requested")
            if job.state == "queued":
                self._set_state(job, "cancelled",
                                error={"code": "cancelled", "message": "cancelled"})
            # A running action notices the event at its next ctx.check(); give it a
            # moment, then end the job regardless so callers aren't left waiting.
            self.get(job_id, 2.0)
            self._set_state(job, "cancelled", error={"code": "cancelled", "message": "cancelled"})
        return job
