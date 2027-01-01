#!/usr/bin/env python3
"""Smart pre-flight verification runner for pipensx agents.

Inspects changed files in git (or --all) and runs only the relevant checks:
- git diff --check
- scripts/check_source_lists.py
- scripts/check_i18n.py
- scripts/check_web_i18n.py
- relevant Python unit tests (tests/test_*.py)
- make -f Makefile.pc test (when shared C/C++ code or Makefile.pc changed)
- make switch-docker (when --switch is passed and Switch files changed)
"""

from __future__ import annotations

import argparse
import subprocess
import sys
import time
from dataclasses import dataclass
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent

SWITCH_PREFIXES = (
    "src/ui/",
    "src/install/",
    "src/platform/",
    "src/main_switch.cpp",
    "CMakeLists.txt",
    "Makefile.switch",
    "resources/i18n/",
    "resources/web/",
)

PC_CODE_PREFIXES = (
    "src/core/",
    "src/app/",
    "src/install/",
    "src/platform/",
    "src/main_pc.c",
    "Makefile.pc",
)


@dataclass(frozen=True)
class Check:
    name: str
    cmd: tuple[str, ...]
    reason: str


def git_changed_files(repo_root: Path, staged_only: bool = False) -> list[str]:
    files: set[str] = set()
    diff_cmd = ["git", "diff", "--name-only"]
    if staged_only:
        diff_cmd.append("--cached")
    else:
        diff_cmd.append("HEAD")
    proc = subprocess.run(diff_cmd, cwd=repo_root, capture_output=True, text=True, check=False)
    if proc.returncode == 0:
        files.update(line.strip() for line in proc.stdout.splitlines() if line.strip())
    if not staged_only:
        untracked = subprocess.run(
            ["git", "ls-files", "--others", "--exclude-standard"],
            cwd=repo_root,
            capture_output=True,
            text=True,
            check=False,
        )
        if untracked.returncode == 0:
            files.update(line.strip() for line in untracked.stdout.splitlines() if line.strip())
    return sorted(files)


def _any_match(files: list[str], prefixes: tuple[str, ...]) -> bool:
    return any(f == p or f.startswith(p) for f in files for p in prefixes)


def plan_checks(
    changed_files: list[str],
    *,
    run_all: bool = False,
    quick: bool = False,
    include_switch: bool = False,
) -> tuple[list[Check], list[str]]:
    checks: list[Check] = []
    notes: list[str] = []

    checks.append(Check("diff-whitespace", ("git", "diff", "--check"), "always"))

    if run_all or _any_match(changed_files, ("CMakeLists.txt", "Makefile.pc", "src/", "tests/")):
        checks.append(
            Check(
                "source-lists",
                (sys.executable, "scripts/check_source_lists.py"),
                "CMakeLists.txt / Makefile.pc / src / tests changed",
            )
        )

    if run_all or _any_match(changed_files, ("resources/i18n/", "scripts/check_i18n.py")):
        checks.append(
            Check(
                "i18n",
                (sys.executable, "scripts/check_i18n.py"),
                "resources/i18n/ changed",
            )
        )

    if run_all or _any_match(changed_files, ("resources/web/", "scripts/check_web_i18n.py")):
        checks.append(
            Check(
                "web-i18n",
                (sys.executable, "scripts/check_web_i18n.py"),
                "resources/web/ changed",
            )
        )

    py_tests = [
        ("ticket-cli", ("scripts/ticket.py", "tests/test_ticket.py"), (sys.executable, "-m", "unittest", "-v", "tests/test_ticket.py")),
        ("verify-cli", ("scripts/verify.py", "tests/test_verify.py"), (sys.executable, "-m", "unittest", "-v", "tests/test_verify.py")),
        (
            "bug-report-decode",
            ("scripts/decode_report.py", "tests/test_bug_report_decode.py"),
            (sys.executable, "tests/test_bug_report_decode.py"),
        ),
        ("build-version", ("scripts/version.py", "VERSION", "tests/test_build_version.py"), (sys.executable, "-m", "unittest", "-v", "tests/test_build_version.py")),
    ]
    for name, triggers, cmd in py_tests:
        if run_all or _any_match(changed_files, triggers):
            checks.append(
                Check(
                    f"py:{name}",
                    cmd,
                    f"{triggers[-1]} triggered",
                )
            )

    pc_triggered = run_all or _any_match(changed_files, PC_CODE_PREFIXES) or any(
        f.startswith("tests/test_") and (f.endswith(".c") or f.endswith(".cpp")) for f in changed_files
    )
    if pc_triggered:
        if quick:
            notes.append("Skipped `make -f Makefile.pc test` (--quick); run it before final handoff.")
        else:
            checks.append(
                Check(
                    "pc-tests",
                    ("make", "-f", "Makefile.pc", "test"),
                    "shared C/C++ code or native tests changed",
                )
            )

    switch_triggered = run_all or _any_match(changed_files, SWITCH_PREFIXES)
    if switch_triggered:
        if include_switch:
            checks.append(
                Check(
                    "switch-build",
                    ("make", "switch-docker"),
                    "Switch UI/platform/install files changed",
                )
            )
        else:
            notes.append(
                "Switch-facing files changed; pass `--switch` (or run `make switch-docker`) to verify Switch NRO build."
            )

    return checks, notes


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Run relevant verification checks for pipensx.")
    parser.add_argument("--all", action="store_true", help="Run all checks regardless of git diff")
    parser.add_argument("--staged", action="store_true", help="Inspect only staged files")
    parser.add_argument("--quick", action="store_true", help="Skip full `make -f Makefile.pc test`")
    parser.add_argument("--switch", action="store_true", help="Also run `make switch-docker` when Switch files changed")
    parser.add_argument("-v", "--verbose", action="store_true", help="Stream full command output even on passing checks")
    parser.add_argument("--dry-run", action="store_true", help="Print planned checks without running them")
    args = parser.parse_args(argv)

    changed = [] if args.all else git_changed_files(REPO_ROOT, staged_only=args.staged)
    checks, notes = plan_checks(
        changed,
        run_all=args.all,
        quick=args.quick,
        include_switch=args.switch,
    )

    scope = "all checks" if args.all else f"{len(changed)} changed file(s)"
    print(f"verify.py: {scope} -> {len(checks)} check(s) planned")
    for chk in checks:
        print(f"  - {chk.name}: {' '.join(chk.cmd)}  ({chk.reason})")
    for note in notes:
        print(f"  [note] {note}")

    if args.dry_run:
        return 0

    results: list[tuple[str, str, float]] = []
    failed = False
    for chk in checks:
        t0 = time.monotonic()
        if args.verbose:
            print(f"\n==> [{chk.name}] {' '.join(chk.cmd)}", flush=True)
            proc = subprocess.run(chk.cmd, cwd=REPO_ROOT, check=False)
            out_text = ""
        else:
            proc = subprocess.run(
                chk.cmd,
                cwd=REPO_ROOT,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
                errors="replace",
                check=False,
            )
            out_text = proc.stdout or ""
        elapsed = time.monotonic() - t0
        if proc.returncode == 0:
            lines_cnt = len(out_text.splitlines())
            suffix = f" ({lines_cnt} log lines suppressed)" if not args.verbose and lines_cnt else ""
            print(f"==> [{chk.name}] PASS in {elapsed:.2f}s{suffix}", flush=True)
            status = "PASS"
        else:
            status = f"FAIL (rc={proc.returncode})"
            print(f"\n==> [{chk.name}] {status} in {elapsed:.2f}s: {' '.join(chk.cmd)}", flush=True)
            if not args.verbose and out_text:
                lines = out_text.splitlines()
                if len(lines) > 120:
                    err_lines = [
                        ln for ln in lines[:-120]
                        if any(k in ln.lower() for k in ("error:", "undefined reference", "fail", "assertion"))
                    ][:40]
                    if err_lines:
                        print("--- earlier diagnostics ---")
                        print("\n".join(err_lines))
                    print(f"--- last 120 of {len(lines)} lines ---")
                    print("\n".join(lines[-120:]))
                else:
                    print(out_text, end="" if out_text.endswith("\n") else "\n")
            failed = True
        results.append((chk.name, status, elapsed))

    print("\n=== Verification Summary ===")
    for name, status, elapsed in results:
        print(f"  {name:<20} {status:<15} {elapsed:5.2f}s")
    for note in notes:
        print(f"  [note] {note}")

    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
