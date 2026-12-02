# Local tickets workspace (`tickets/`)

`tickets/` is a git-ignored local workspace for tracking bugs, features, QA captures,
and deep research — optionally bound to an open GitHub issue.

## Layout

```text
tickets/
  INDEX.md               # Auto-generated summary table (active vs verified/closed)
  BUG-030/               # Prefix by type: BUG-NNN (bug/qa), FEAT-NNN, RES-NNN
    ticket.md            # YAML frontmatter + problem statement & acceptance criteria
    research.md          # Investigation notes, hypotheses, ruled-out paths, code links
    issue.md             # Optional snapshot of linked GitHub issue + comments (`gh`)
    handoff.md           # Optional worker handoff (changed files, checks, Switch verify)
    assets/              # Screenshots, log excerpts, crash dumps
```

Legacy flat files (`tickets/BUG-001.md`..`tickets/BUG-029.md`) remain readable by
`scripts/ticket.py` and can be migrated on demand with `migrate`.

## CLI (`scripts/ticket.py`)

```sh
# Create a ticket (optionally bound to an open GitHub issue; fetches issue.md via gh)
python3 scripts/ticket.py new "Short title" --type bug --area ui
python3 scripts/ticket.py new --issue 142 --type bug --area app

# Link an existing local ticket to an open GitHub issue (migrates legacy flat tickets)
python3 scripts/ticket.py link BUG-024 142

# Refresh issue.md from GitHub (read-only; never writes to GitHub automatically)
python3 scripts/ticket.py sync BUG-024
python3 scripts/ticket.py sync --all

# Record research findings so context survives across sessions/workers
python3 scripts/ticket.py note BUG-030 "Root cause in src/app/..." --section findings
python3 scripts/ticket.py note BUG-030 --section hypotheses --file - <<'EOF'
Detailed hypothesis or log analysis...
EOF

# Write a handoff summary when retiring a coding worker
python3 scripts/ticket.py handoff BUG-030 \
  --summary "Fixed focus highlight padding" \
  --files src/ui/retro/retro_download_view.cpp \
  --tests "make -f Makefile.pc test: PASS" \
  --verify "Check My Games -> Retro on Switch"

# Update status and inspect
python3 scripts/ticket.py status BUG-030 in_progress --branch fix/bug-030
python3 scripts/ticket.py list --active
python3 scripts/ticket.py show BUG-030
python3 scripts/ticket.py index
python3 scripts/ticket.py migrate --all

# Isolate a ticket in its own git worktree (from main) and clean up later
python3 scripts/ticket.py worktree BUG-030
python3 scripts/ticket.py worktree BUG-030 --remove

# Capture Switch screenshot / log tail / crash dump into tickets/<ID>/assets/
python3 scripts/ticket.py capture BUG-030 --log --crash
python3 scripts/ticket.py capture BUG-030 --label after
```

## Rules for agents

- Start from `tickets/INDEX.md` or `python3 scripts/ticket.py list --active` instead of
  scanning every file in `tickets/`.
- Put investigation notes, ruled-out hypotheses, and log excerpts into
  `tickets/<ID>/research.md` rather than polluting `docs/`.
- Syncing from GitHub (`new --issue`, `link`, `sync`) is read-only. Posting comments or
  closing issues on GitHub still follows [issue-tracker.md](issue-tracker.md) and
  requires explicit user authorization.
