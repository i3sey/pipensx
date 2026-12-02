#!/usr/bin/env python3
import io
import json
import os
import subprocess
import sys
import tempfile
import unittest
from contextlib import redirect_stdout
from pathlib import Path
from unittest import mock

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT / "scripts"))

import ticket  # noqa: E402


SAMPLE_GH_ISSUE = {
    "number": 142,
    "title": "Crash when resuming stalled download",
    "url": "https://github.com/example/pipensx/issues/142",
    "state": "OPEN",
    "labels": [{"name": "bug"}, {"name": "ready-for-agent"}],
    "author": {"login": "reporter"},
    "createdAt": "2026-11-28T10:00:00Z",
    "updatedAt": "2026-11-29T12:00:00Z",
    "body": "Steps to reproduce:\n1. Start download\n2. Sleep Switch",
    "comments": [
        {
            "author": {"login": "maintainer"},
            "createdAt": "2026-11-29T11:00:00Z",
            "body": "Looks related to download_manager resume path.",
        }
    ],
}


class TicketCLITests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def run_cli(self, *argv: str) -> tuple[int, str]:
        buf = io.StringIO()
        with redirect_stdout(buf):
            rc = ticket.main(["--root", str(self.root), *argv])
        return rc, buf.getvalue()

    def test_new_ticket_and_index(self) -> None:
        rc, out = self.run_cli("new", "Fix catalog badge overlap", "--type", "bug", "--area", "ui")
        self.assertEqual(rc, 0)
        self.assertIn("BUG-001", out)

        tdir = self.root / "BUG-001"
        self.assertTrue((tdir / "ticket.md").is_file())
        self.assertTrue((tdir / "research.md").is_file())
        self.assertTrue((tdir / "assets").is_dir())
        self.assertTrue((self.root / "INDEX.md").is_file())

        index_text = (self.root / "INDEX.md").read_text(encoding="utf-8")
        self.assertIn("BUG-001", index_text)
        self.assertIn("Fix catalog badge overlap", index_text)

    def test_new_with_github_issue_fetch_and_sync(self) -> None:
        with mock.patch.object(ticket, "fetch_github_issue", return_value=(SAMPLE_GH_ISSUE, None)):
            rc, _ = self.run_cli("new", "--issue", "142", "--type", "bug", "--area", "app")
        self.assertEqual(rc, 0)

        tdir = self.root / "BUG-001"
        issue_md = (tdir / "issue.md").read_text(encoding="utf-8")
        self.assertIn("# GitHub Issue #142: Crash when resuming stalled download", issue_md)
        self.assertIn("@maintainer", issue_md)

        rc, out = self.run_cli("show", "BUG-001", "--json")
        self.assertEqual(rc, 0)
        data = json.loads(out)
        self.assertEqual(data["github_issue"], 142)
        self.assertEqual(data["title"], "Crash when resuming stalled download")
        self.assertIn("issue.md", data["files"])

        updated_issue = dict(SAMPLE_GH_ISSUE, state="CLOSED")
        with mock.patch.object(ticket, "fetch_github_issue", return_value=(updated_issue, None)):
            rc, _ = self.run_cli("sync", "BUG-001")
        self.assertEqual(rc, 0)
        self.assertIn("CLOSED", (tdir / "issue.md").read_text(encoding="utf-8"))

    def test_note_and_handoff_and_status(self) -> None:
        self.run_cli("new", "Investigate memory spike", "--type", "research")
        rc, _ = self.run_cli("note", "RES-001", "Peak RSS happens in catalog_service.cpp:412", "--section", "findings")
        self.assertEqual(rc, 0)
        rc, _ = self.run_cli("note", "RES-001", "Not caused by zstd buffer", "--section", "ruled-out")
        self.assertEqual(rc, 0)

        research = (self.root / "RES-001" / "research.md").read_text(encoding="utf-8")
        self.assertIn("catalog_service.cpp:412", research)
        self.assertIn("Not caused by zstd buffer", research)
        self.assertLess(research.index("catalog_service.cpp:412"), research.index("## Ruled Out"))

        rc, _ = self.run_cli(
            "handoff",
            "RES-001",
            "--summary",
            "Reduced allocation size",
            "--files",
            "src/app/catalog_service.cpp",
            "--tests",
            "make -f Makefile.pc test: PASS",
            "--verify",
            "Open Catalog on Switch and scroll 10 pages",
        )
        self.assertEqual(rc, 0)
        handoff = (self.root / "RES-001" / "handoff.md").read_text(encoding="utf-8")
        self.assertIn("src/app/catalog_service.cpp", handoff)
        self.assertIn("make -f Makefile.pc test: PASS", handoff)

        rc, _ = self.run_cli("status", "RES-001", "verified", "--branch", "fix/mem-spike")
        self.assertEqual(rc, 0)
        rc, out = self.run_cli("list", "--status", "verified", "--json")
        self.assertEqual(rc, 0)
        listed = json.loads(out)
        self.assertEqual(len(listed), 1)
        self.assertEqual(listed[0]["branch"], "fix/mem-spike")

    def test_legacy_flat_ticket_discovery_next_id_and_migrate(self) -> None:
        (self.root / "BUG-029.md").write_text(
            "# BUG-029: Legacy bug title\n\n"
            "- **Status**: open\n"
            "- **Captured**: 2026-11-29 14:20\n"
            "- **Screenshot**: `tickets/BUG-029.jpg`\n\n"
            "## Reported problem\nSomething broke.\n",
            encoding="utf-8",
        )
        (self.root / "BUG-029.jpg").write_bytes(b"fakejpg")
        (self.root / "BUG-029-after.jpg").write_bytes(b"fakeafter")

        rc, out = self.run_cli("next-id", "--type", "bug")
        self.assertEqual(rc, 0)
        self.assertEqual(out.strip(), "BUG-030")

        with mock.patch.object(ticket, "fetch_github_issue", return_value=(SAMPLE_GH_ISSUE, None)):
            rc, _ = self.run_cli("link", "BUG-029", "142")
        self.assertEqual(rc, 0)

        self.assertFalse((self.root / "BUG-029.md").exists())
        self.assertTrue((self.root / "BUG-029" / "ticket.md").is_file())
        self.assertTrue((self.root / "BUG-029" / "issue.md").is_file())
        self.assertTrue((self.root / "BUG-029" / "research.md").is_file())
        self.assertTrue((self.root / "BUG-029" / "assets" / "BUG-029.jpg").is_file())
        self.assertTrue((self.root / "BUG-029" / "assets" / "BUG-029-after.jpg").is_file())

        migrated_md = (self.root / "BUG-029" / "ticket.md").read_text(encoding="utf-8")
        self.assertIn("github_issue: 142", migrated_md)
        self.assertIn("`assets/BUG-029.jpg`", migrated_md)

    def test_worktree_create_and_remove(self) -> None:
        clean_env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
        with mock.patch.dict(os.environ, clean_env, clear=True), tempfile.TemporaryDirectory() as git_tmp:
            repo = Path(git_tmp) / "repo"
            repo.mkdir()
            subprocess.run(["git", "init", "-b", "main"], cwd=repo, check=True, capture_output=True)
            subprocess.run(["git", "config", "user.email", "test@example.com"], cwd=repo, check=True)
            subprocess.run(["git", "config", "user.name", "Test"], cwd=repo, check=True)
            (repo / "README.md").write_text("hi\n", encoding="utf-8")
            subprocess.run(["git", "add", "README.md"], cwd=repo, check=True)
            subprocess.run(["git", "commit", "-m", "init"], cwd=repo, check=True, capture_output=True)

            self.run_cli("new", "Worktree test", "--type", "bug")
            wt_dir = Path(git_tmp) / "wt-bug-001"
            rc, _ = self.run_cli(
                "worktree", "BUG-001", "--repo", str(repo), "--dir", str(wt_dir), "--base", "main"
            )
            self.assertEqual(rc, 0)
            self.assertTrue((wt_dir / "README.md").is_file())

            rc, out = self.run_cli("show", "BUG-001", "--json")
            self.assertEqual(rc, 0)
            self.assertEqual(json.loads(out)["branch"], "ticket/bug-001")

            rc, _ = self.run_cli("worktree", "BUG-001", "--repo", str(repo), "--dir", str(wt_dir), "--remove")
            self.assertEqual(rc, 0)
            self.assertFalse(wt_dir.exists())

    def test_capture_screenshot_log_and_crash(self) -> None:
        self.run_cli("new", "Capture test", "--type", "qa")

        def fake_switch(cli_args: list[str]) -> subprocess.CompletedProcess[str]:
            if cli_args[0] == "screenshot":
                Path(cli_args[1]).write_bytes(b"\xff\xd8fake")
                return subprocess.CompletedProcess(cli_args, 0, stdout="", stderr="")
            if cli_args[0] == "tail":
                return subprocess.CompletedProcess(cli_args, 0, stdout="line1\nline2\n", stderr="")
            if cli_args[0] == "crash":
                return subprocess.CompletedProcess(cli_args, 0, stdout='{"crash": null}\n', stderr="")
            return subprocess.CompletedProcess(cli_args, 1, stdout="", stderr="unexpected")

        with mock.patch.object(ticket, "run_switch_cli", side_effect=fake_switch):
            rc, _ = self.run_cli("capture", "BUG-001", "--label", "after", "--log", "--crash")
        self.assertEqual(rc, 0)

        assets = self.root / "BUG-001" / "assets"
        self.assertTrue((assets / "BUG-001-after.jpg").is_file())
        self.assertEqual((assets / "BUG-001-after.log").read_text(encoding="utf-8"), "line1\nline2\n")
        self.assertIn("crash", (assets / "BUG-001-after-crash.json").read_text(encoding="utf-8"))


if __name__ == "__main__":
    unittest.main()
