---
name: qa-swarm
description: >-
  Run an interactive Switch QA triage and bug-fixing session for pipensx using
  swarm. Use when the user asks to start a QA session ("начинаем qa-сессию",
  "qa-swarm"), dictate bugs while testing pipensx on the Switch, capture
  screenshots/logs into local tickets under tickets/, and dispatch coding
  workers on demand.
---

# pipensx Interactive QA & Triage Swarm

This skill turns the current conversation into a **live QA coordinator** using
the `swarm` tool. Follow the user's swarm token-economy rules: coordinator and
non-coding work run on `gemini-4-hydrogen-medium`; coding workers run on
`gemini-4-neon-medium` and are spawned only on demand.

## 1. Session Startup

1. **Require Switch access approval once per session** (see
   [switch-autopilot](../switch-autopilot/SKILL.md)). If the user has not yet
   approved console access in this conversation, ask once before touching the
   Switch.
2. **Initialize the swarm**: call `swarm(action="title", title="pipensx QA session")`.
   If you are not already running on `gemini-4-hydrogen-medium`, switch
   yourself with `swarm(action="model", model="gemini-4-hydrogen-medium")`
   unless the user explicitly requested another model.
3. **Do NOT spawn any workers at startup** and do NOT edit source code
   yourself. Confirm readiness and wait for the user's first bug report.

## 2. Live Bug Capture (Default Mode)

Each time the user dictates or describes a problem:

1. Create the next ticket folder via `scripts/ticket.py` (which allocates the
   next `BUG-NNN`, creates `tickets/BUG-NNN/{ticket.md,research.md,assets/}`,
   and refreshes `tickets/INDEX.md`; pass `--issue <n>` if tied to an open
   GitHub issue):
   ```sh
   ID=$(python3 scripts/ticket.py next-id --type qa)
   python3 scripts/ticket.py new "<short title>" --type qa --id "$ID"
   ```
2. Capture a Switch screenshot to `tickets/$ID/assets/$ID.jpg`:
   ```sh
   CLI=.agents/skills/switch-autopilot/scripts/switch_autopilot.py
   python3 "$CLI" screenshot "tickets/$ID/assets/$ID.jpg"
   ```
   Open `tickets/$ID/assets/$ID.jpg` with `read_file` to verify what is on
   screen so the ticket reflects the actual visual state.
3. Pull logs / crash info **only when relevant** (errors, freezes, network,
   install/download issues, crashes):
   ```sh
   python3 "$CLI" tail /switch/pipensx/pipensx.log 4096
   python3 "$CLI" crash
   ```
   - Never read the whole `pipensx.log`; save only the relevant excerpt into
     `tickets/$ID/assets/$ID.log` (or inline in `ticket.md`).
   - If Horizon OS returns `404` because `pipensx.log` is held open, **do not**
     terminate `pipensx` without asking — note it in the ticket and tell the
     user.
4. Fill in `tickets/$ID/ticket.md` (keeping its YAML frontmatter intact):
   reported problem, observed on screen (referencing `assets/$ID.jpg`),
   logs/diagnostics, and suspected area. Put deeper investigation notes into
   `tickets/$ID/research.md`.
5. Reply concisely: confirm `$ID` is saved (title + screenshot path) and wait
   for the next bug or dispatch command.

## 3. Dispatching Fixes (On Demand)

Only when the user asks to fix one or more tickets (e.g., *"отдай BUG-030 в работу"*):

1. Update the ticket's status:
   ```sh
   python3 scripts/ticket.py status BUG-030 in_progress
   ```
2. Spawn a coding worker with `swarm(action="add")`:
   - `name`: e.g. `fix-bug-030`
   - `model`: `gemini-4-neon-medium`
   - `workspace`: `"share"` (isolated working copy so multiple fixes do not
     collide with each other or with the main working tree)
   - `brief`: include:
     - Path to `tickets/BUG-NNN/ticket.md`, `tickets/BUG-NNN/research.md`,
       `tickets/BUG-NNN/issue.md` (if linked), and `tickets/BUG-NNN/assets/BUG-NNN.jpg`
       (tell the worker to read them first and record findings in `research.md`
       and final summary in `handoff.md`).
     - Requirement to run `python3 scripts/verify.py` (or `make -f Makefile.pc test`,
       plus i18n/source-list checks when relevant).
     - Requirement to build the Switch NRO via `make switch-docker` when
       Switch/UI code changes.
     - Explicit rule: **do NOT touch the physical Switch** (no upload, launch,
       or input). Report changed files, test results, and the branch/commit or
       patch ready to land.
3. Keep accepting new dictated bugs while workers run in the background.

## 4. Landing, Switch Verification, and Cleanup

Physical Switch access (`192.168.1.143:4150`) is **serialized** — only the
coordinator touches the console, one fix at a time:

1. When a worker finishes, review its report (and `tickets/BUG-NNN/handoff.md`)
   and land its changes into the main working copy (preserve unrelated local
   edits — never reset or stash them).
2. Retire the finished worker promptly with `swarm(action="kill", name=...)`
   **only after** its changes are landed.
3. When the user asks to verify on the Switch (or when authorized to deploy):
   - Follow the deploy & relaunch sequence in
     [switch-autopilot](../switch-autopilot/SKILL.md) (`terminate` → `upload` →
     dismiss error modal → launch `pipensx`).
   - Capture `tickets/BUG-NNN/assets/BUG-NNN-after.jpg`, inspect it, and call
     `detach` on the virtual controller when done.
   - Update status via `python3 scripts/ticket.py status BUG-NNN verified` (or
     `reopened`) and record the verification result + link to
     `assets/BUG-NNN-after.jpg` in `tickets/BUG-NNN/ticket.md`.
