#!/usr/bin/env python3
import sys
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT / "scripts"))

import verify  # noqa: E402


class VerifyPlannerTests(unittest.TestCase):
    def test_docs_only_runs_whitespace_only(self) -> None:
        checks, notes = verify.plan_checks(["docs/agents/tickets.md", "AGENTS.md"])
        names = [c.name for c in checks]
        self.assertEqual(names, ["diff-whitespace"])
        self.assertEqual(notes, [])

    def test_i18n_and_ui_triggers_i18n_and_switch_note(self) -> None:
        checks, notes = verify.plan_checks(
            ["resources/i18n/ru/pipensx.json", "src/ui/catalog/catalog_view.hpp"]
        )
        names = [c.name for c in checks]
        self.assertIn("source-lists", names)
        self.assertIn("i18n", names)
        self.assertNotIn("switch-build", names)
        self.assertTrue(any("make switch-docker" in n for n in notes))

    def test_switch_flag_includes_docker_build(self) -> None:
        checks, _ = verify.plan_checks(["src/ui/theme.hpp"], include_switch=True)
        names = [c.name for c in checks]
        self.assertIn("switch-build", names)

    def test_app_code_triggers_pc_tests_unless_quick(self) -> None:
        checks, _ = verify.plan_checks(["src/app/download_manager.cpp"])
        self.assertIn("pc-tests", [c.name for c in checks])

        checks_quick, notes_quick = verify.plan_checks(["src/app/download_manager.cpp"], quick=True)
        self.assertNotIn("pc-tests", [c.name for c in checks_quick])
        self.assertTrue(any("--quick" in n for n in notes_quick))

    def test_ticket_script_triggers_ticket_unittest(self) -> None:
        checks, _ = verify.plan_checks(["scripts/ticket.py"])
        self.assertIn("py:ticket-cli", [c.name for c in checks])


if __name__ == "__main__":
    unittest.main()
