#!/usr/bin/env python3
"""End-to-end client & verification suite for the opt-in /api/test/* API (FEAT-005, GL #19).

Works both standalone:
    python3 tests/e2e/test_control_api_e2e.py --host 192.168.1.143 --pin 741770 [--screenshot out.jpg]
and under pytest (when PIPENSX_TEST_HOST / PIPENSX_TEST_PIN are set):
    PIPENSX_TEST_HOST=192.168.1.143 PIPENSX_TEST_PIN=741770 pytest tests/e2e/test_control_api_e2e.py
"""
from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys
import urllib.error
import urllib.request
from typing import Any, Optional


class ControlApiClient:
    def __init__(self, host: str, port: int = 8080, pin: str = "", timeout: float = 10.0):
        self.base = f"http://{host}:{port}"
        self.pin = pin
        self.timeout = timeout

    def request(
        self,
        method: str,
        path: str,
        body: Optional[dict[str, Any]] = None,
        *,
        include_pin: bool = True,
        extra_headers: Optional[dict[str, str]] = None,
    ) -> tuple[int, Any]:
        headers: dict[str, str] = {}
        if include_pin and self.pin:
            headers["X-Pipensx-Pin"] = self.pin
        if extra_headers:
            headers.update(extra_headers)
        data: Optional[bytes] = None
        if body is not None:
            data = json.dumps(body).encode("utf-8")
            headers["Content-Type"] = "application/json"
        req = urllib.request.Request(
            f"{self.base}{path}", data=data, headers=headers, method=method
        )
        try:
            with urllib.request.urlopen(req, timeout=self.timeout) as resp:
                raw = resp.read().decode("utf-8", "replace")
                return resp.status, (json.loads(raw) if raw else None)
        except urllib.error.HTTPError as exc:
            raw = exc.read().decode("utf-8", "replace")
            try:
                parsed: Any = json.loads(raw) if raw else None
            except json.JSONDecodeError:
                parsed = raw
            return exc.code, parsed

    def state(self) -> dict[str, Any]:
        code, data = self.request("GET", "/api/test/state")
        assert code == 200, f"GET /api/test/state failed: {code} {data}"
        return data

    def reset(self, *, clear_logs: bool = False) -> dict[str, Any]:
        code, data = self.request("POST", "/api/test/reset", {"clearLogs": clear_logs})
        assert code == 200, f"POST /api/test/reset failed: {code} {data}"
        return data

    def inject_task(self, payload: dict[str, Any]) -> tuple[int, Any]:
        return self.request("POST", "/api/test/tasks/inject", payload)

    def inject_faults(self, **faults: bool) -> tuple[int, Any]:
        return self.request("POST", "/api/test/fault-inject", faults)

    def navigate(
        self, tab: str, *, focus_content: bool = False, pop_modals: bool = True
    ) -> tuple[int, Any]:
        return self.request(
            "POST",
            "/api/test/ui/navigate",
            {"tab": tab, "focusContent": focus_content, "popModals": pop_modals},
        )


def run_suite(
    client: ControlApiClient,
    *,
    screenshot_path: Optional[str] = None,
    switch_host: Optional[str] = None,
) -> dict[str, Any]:
    # 1. Auth & origin guards
    code, _ = client.request("GET", "/api/test/state", include_pin=False)
    assert code == 401, f"expected 401 without PIN, got {code}"
    code, _ = client.request(
        "GET", "/api/test/state", extra_headers={"Origin": "http://evil.example"}
    )
    assert code == 403, f"expected 403 cross-origin, got {code}"

    # 2. Baseline state snapshot & reset
    client.reset(clear_logs=False)
    base_state = client.state()
    for key in ("version", "instanceId", "queueGeneration", "tasks", "system", "faults", "ui"):
        assert key in base_state, f"missing key in /api/test/state: {key}"
    assert base_state["tasks"] == []
    assert base_state["faults"] == {
        "network_drop": False,
        "disk_full": False,
        "debrid_rate_limit": False,
    }
    fsync_before = base_state["system"]["persistenceFsyncCount"]

    # 3. Synthetic task injection + validation
    code, _ = client.inject_task({"id": "bad-fp", "fetchProgress": 1.5})
    assert code == 400, f"expected 400 invalid fetchProgress, got {code}"
    code, _ = client.inject_task({"id": "bad-status", "status": "bogus"})
    assert code == 400, f"expected 400 invalid status, got {code}"

    task_id = "e2e-runner-synth-1"
    code, injected = client.inject_task(
        {
            "id": task_id,
            "name": "E2E Runner Game [NSZ]",
            "source": "debrid",
            "mode": "install",
            "status": "downloading",
            "totalBytes": 209715200,
            "completedBytes": 104857600,
            "wantedTotalBytes": 209715200,
            "wantedCompletedBytes": 104857600,
            "speedBps": 12582912,
            "fetchProgress": 0.5,
        }
    )
    assert code == 200 and injected["synthetic"] is True, f"inject failed: {code} {injected}"
    code, _ = client.inject_task({"id": task_id})
    assert code == 409, f"expected 409 duplicate id, got {code}"

    # 4. Fault injection + disk_full reflection
    code, _ = client.inject_faults(disk_full="yes")  # type: ignore[arg-type]
    assert code == 400, f"expected 400 non-bool fault, got {code}"
    code, faults = client.inject_faults(
        network_drop=True, disk_full=True, debrid_rate_limit=True
    )
    assert code == 200 and faults["disk_full"] is True
    mid = client.state()
    assert mid["faults"]["network_drop"] is True
    assert mid["faults"]["disk_full"] is True
    assert mid["faults"]["debrid_rate_limit"] is True
    assert mid["system"]["storage"]["freeBytes"] == 0
    assert len(mid["tasks"]) == 1 and mid["tasks"][0]["id"] == task_id

    # 5. UI introspection & navigation (when running on Switch UI)
    ui_checked = False
    if mid["ui"] is not None:
        ui_checked = True
        assert "activeTab" in mid["ui"] and "visibleTabs" in mid["ui"]
        assert "activityStackDepth" in mid["ui"] and "modalOpen" in mid["ui"]
        code, _ = client.navigate("no_such_tab")
        assert code == 400, f"expected 400 unknown tab, got {code}"
        code, nav = client.navigate("downloads")
        assert code == 200 and nav["tab"] == "downloads", f"navigate failed: {code} {nav}"
        nav_state = client.state()
        assert nav_state["ui"]["activeTab"] == "downloads"

    # Optional single visual verification screenshot while synthetic task is shown
    if screenshot_path and switch_host:
        cli = os.path.join(
            os.path.dirname(__file__),
            "..",
            "..",
            ".agents",
            "skills",
            "switch-autopilot",
            "scripts",
            "switch_autopilot.py",
        )
        subprocess.check_call(
            [sys.executable, cli, "--host", switch_host, "screenshot", screenshot_path]
        )

    # 6. Clean reset restores empty queue and clears faults without fsync churn
    reset_res = client.reset(clear_logs=False)
    assert reset_res["ok"] is True and reset_res["clearedTasks"] == 1
    end = client.state()
    assert end["tasks"] == []
    assert end["faults"] == {
        "network_drop": False,
        "disk_full": False,
        "debrid_rate_limit": False,
    }
    assert end["system"]["persistenceFsyncCount"] == fsync_before
    assert end["system"]["storage"]["freeBytes"] > 0

    return {
        "uiChecked": ui_checked,
        "heapDetected": end["system"]["memory"]["heapDetected"],
        "freeBytes": end["system"]["storage"]["freeBytes"],
        "fsyncCount": end["system"]["persistenceFsyncCount"],
    }


def test_control_api_e2e() -> None:
    host = os.environ.get("PIPENSX_TEST_HOST")
    pin = os.environ.get("PIPENSX_TEST_PIN", "")
    port = int(os.environ.get("PIPENSX_TEST_PORT", "8080"))
    if not host:
        import pytest  # type: ignore

        pytest.skip("Set PIPENSX_TEST_HOST and PIPENSX_TEST_PIN to run live E2E test")
    client = ControlApiClient(host=host, port=port, pin=pin)
    run_suite(
        client,
        screenshot_path=os.environ.get("PIPENSX_TEST_SCREENSHOT"),
        switch_host=host,
    )


def main() -> int:
    parser = argparse.ArgumentParser(description="Run pipensx Test & Control API E2E suite")
    parser.add_argument("--host", required=True, help="Console or PC host IP")
    parser.add_argument("--port", type=int, default=8080, help="Web server port")
    parser.add_argument("--pin", required=True, help="Web companion PIN")
    parser.add_argument("--screenshot", default=None, help="Optional final Switch screenshot path")
    args = parser.parse_args()

    client = ControlApiClient(host=args.host, port=args.port, pin=args.pin)
    summary = run_suite(client, screenshot_path=args.screenshot, switch_host=args.host)
    print(json.dumps({"ok": True, **summary}, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
