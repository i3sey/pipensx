#!/usr/bin/env python3
"""Local ticket workspace manager for pipensx agents and QA sessions.

Manages folder-based local tickets under tickets/ (ignored by git) with:
- YAML frontmatter metadata in ticket.md
- Optional binding and snapshot sync with GitHub Issues via `gh`
- Dedicated research.md and handoff.md files + assets/ directory
- Auto-generated tickets/INDEX.md for fast context lookup
- Seamless read/index/migrate support for legacy flat tickets/BUG-NNN.md files
"""

from __future__ import annotations

import argparse
import datetime as dt
import json
import re
import shutil
import subprocess
import sys
from pathlib import Path
from typing import Any

TYPE_TO_PREFIX = {
    "bug": "BUG",
    "qa": "BUG",
    "feature": "FEAT",
    "feat": "FEAT",
    "research": "RES",
    "res": "RES",
}

CANONICAL_TYPE = {
    "bug": "bug",
    "qa": "qa",
    "feature": "feature",
    "feat": "feature",
    "research": "research",
    "res": "research",
}

VALID_STATUSES = (
    "open",
    "researching",
    "in_progress",
    "ready_to_verify",
    "verified",
    "reopened",
    "closed",
    "wontfix",
)

ACTIVE_STATUSES = {"open", "researching", "in_progress", "ready_to_verify", "reopened"}

ID_RE = re.compile(r"^([A-Z]+)-(\d+)$")
FRONTMATTER_RE = re.compile(r"\A---\n(.*?)\n---\n?(.*)\Z", re.DOTALL)
LEGACY_TITLE_RE = re.compile(r"^#\s+([A-Z]+-\d+):\s*(.+?)\s*$", re.MULTILINE)
LEGACY_FIELD_RE = re.compile(r"^-\s+\*\*([^*]+)\*\*:\s*(.+?)\s*$", re.MULTILINE)


def now_str() -> str:
    return dt.datetime.now().strftime("%Y-%m-%d %H:%M")


def default_tickets_root() -> Path:
    return Path(__file__).resolve().parent.parent / "tickets"


def repo_root_from_tickets(root: Path) -> Path:
    return Path(__file__).resolve().parent.parent


def switch_autopilot_cli() -> Path:
    return (
        Path(__file__).resolve().parent.parent
        / ".agents"
        / "skills"
        / "switch-autopilot"
        / "scripts"
        / "switch_autopilot.py"
    )


def normalize_id(raw: str) -> str:
    cleaned = raw.strip().upper()
    if not cleaned:
        raise ValueError("Ticket ID cannot be empty")
    return cleaned


def yaml_format_value(value: Any) -> str:
    if value is None:
        return "null"
    if isinstance(value, bool):
        return "true" if value else "false"
    if isinstance(value, int):
        return str(value)
    text = str(value)
    if text == "":
        return '""'
    needs_quote = (
        text.lower() in {"null", "true", "false", "~"}
        or text[0] in "-?:,[]{}#&*!|>'\"%@`"
        or any(ch in text for ch in (": ", " #", "\n", "\r", '"'))
        or text.strip() != text
    )
    if needs_quote:
        return json.dumps(text, ensure_ascii=False)
    return text


def yaml_parse_value(raw: str) -> Any:
    val = raw.strip()
    if val in ("", '""', "''"):
        return ""
    if val in ("null", "~", "None"):
        return None
    if val == "true":
        return True
    if val == "false":
        return False
    if (val.startswith('"') and val.endswith('"')) or (
        val.startswith("'") and val.endswith("'")
    ):
        if val.startswith('"'):
            try:
                return json.loads(val)
            except json.JSONDecodeError:
                return val[1:-1]
        return val[1:-1]
    if re.fullmatch(r"-?\d+", val):
        return int(val)
    return val


def parse_frontmatter(text: str) -> tuple[dict[str, Any], str]:
    match = FRONTMATTER_RE.match(text)
    if not match:
        return {}, text
    meta: dict[str, Any] = {}
    for line in match.group(1).splitlines():
        stripped = line.strip()
        if not stripped or stripped.startswith("#") or ":" not in line:
            continue
        key, raw_val = line.split(":", 1)
        meta[key.strip()] = yaml_parse_value(raw_val)
    return meta, match.group(2)


def render_frontmatter(meta: dict[str, Any]) -> str:
    ordered_keys = [
        "id",
        "title",
        "type",
        "status",
        "github_issue",
        "github_url",
        "area",
        "branch",
        "created",
        "updated",
    ]
    lines = ["---"]
    seen: set[str] = set()
    for key in ordered_keys:
        if key in meta:
            lines.append(f"{key}: {yaml_format_value(meta[key])}")
            seen.add(key)
    for key, val in meta.items():
        if key not in seen:
            lines.append(f"{key}: {yaml_format_value(val)}")
    lines.append("---")
    return "\n".join(lines) + "\n"


def parse_legacy_ticket(md_path: Path) -> dict[str, Any]:
    text = md_path.read_text(encoding="utf-8", errors="replace")
    ticket_id = md_path.stem.upper()
    title = ticket_id
    m_title = LEGACY_TITLE_RE.search(text)
    if m_title:
        ticket_id = m_title.group(1).upper()
        title = m_title.group(2).strip()
    fields = {m.group(1).strip().lower(): m.group(2).strip() for m in LEGACY_FIELD_RE.finditer(text)}
    status = fields.get("status", "open").strip().lower()
    created = fields.get("captured", "")
    github_issue = None
    if "github issue" in fields:
        m_num = re.search(r"#?(\d+)", fields["github issue"])
        if m_num:
            github_issue = int(m_num.group(1))
    return {
        "id": ticket_id,
        "title": title,
        "type": "qa" if ticket_id.startswith("BUG-") else "bug",
        "status": status,
        "github_issue": github_issue,
        "github_url": "",
        "area": "",
        "branch": "",
        "created": created,
        "updated": created,
        "_layout": "legacy",
        "_path": md_path,
    }


def parse_folder_ticket(ticket_dir: Path) -> dict[str, Any] | None:
    ticket_md = ticket_dir / "ticket.md"
    if not ticket_md.is_file():
        return None
    text = ticket_md.read_text(encoding="utf-8", errors="replace")
    meta, body = parse_frontmatter(text)
    ticket_id = str(meta.get("id") or ticket_dir.name).upper()
    title = str(meta.get("title") or "")
    if not title:
        m_title = LEGACY_TITLE_RE.search(body)
        title = m_title.group(2).strip() if m_title else ticket_id
    record = {
        "id": ticket_id,
        "title": title,
        "type": str(meta.get("type") or "bug"),
        "status": str(meta.get("status") or "open").lower(),
        "github_issue": meta.get("github_issue"),
        "github_url": str(meta.get("github_url") or ""),
        "area": str(meta.get("area") or ""),
        "branch": str(meta.get("branch") or ""),
        "created": str(meta.get("created") or ""),
        "updated": str(meta.get("updated") or meta.get("created") or ""),
        "_layout": "folder",
        "_path": ticket_md,
        "_dir": ticket_dir,
    }
    return record


def discover_tickets(root: Path) -> list[dict[str, Any]]:
    if not root.exists():
        return []
    by_id: dict[str, dict[str, Any]] = {}
    for entry in sorted(root.iterdir()):
        if entry.is_dir():
            rec = parse_folder_ticket(entry)
            if rec:
                by_id[rec["id"]] = rec
    for entry in sorted(root.glob("*.md")):
        if entry.name.upper() == "INDEX.MD":
            continue
        if not ID_RE.match(entry.stem.upper()):
            continue
        rec = parse_legacy_ticket(entry)
        if rec["id"] not in by_id:
            by_id[rec["id"]] = rec
    return sorted(by_id.values(), key=ticket_sort_key)


def ticket_sort_key(rec: dict[str, Any]) -> tuple[str, int, str]:
    tid = rec["id"]
    m = ID_RE.match(tid)
    if m:
        return (m.group(1), int(m.group(2)), tid)
    return ("ZZZ", 0, tid)


def find_ticket(root: Path, ticket_id: str) -> dict[str, Any] | None:
    target = normalize_id(ticket_id)
    for rec in discover_tickets(root):
        if rec["id"] == target:
            return rec
    return None


def compute_next_id(root: Path, ticket_type: str) -> str:
    prefix = TYPE_TO_PREFIX.get(ticket_type.lower())
    if not prefix:
        raise ValueError(f"Unknown ticket type: {ticket_type}")
    max_num = 0
    for rec in discover_tickets(root):
        m = ID_RE.match(rec["id"])
        if m and m.group(1) == prefix:
            max_num = max(max_num, int(m.group(2)))
    return f"{prefix}-{max_num + 1:03d}"


def build_ticket_body(
    ticket_id: str,
    title: str,
    ticket_type: str,
    github_issue: int | None,
) -> str:
    if ticket_type == "qa":
        return (
            f"# {ticket_id}: {title}\n\n"
            "## Reported problem\n"
            "<User's description>\n\n"
            "## Observed on screen\n"
            "<What the screenshot shows>\n\n"
            "## Logs / Diagnostics\n"
            "not needed\n\n"
            "## Notes / Suspected area\n"
            "<Likely file or component>\n\n"
            "## Verification\n"
            "- **After screenshot**: \n"
            "- **Result**: \n"
        )
    issue_line = f"Linked to GitHub issue #{github_issue} (see `issue.md`).\n\n" if github_issue else ""
    return (
        f"# {ticket_id}: {title}\n\n"
        f"{issue_line}"
        "## Context / Problem\n"
        "<Summary of the issue or goal>\n\n"
        "## Acceptance Criteria\n"
        "- [ ] <Expected behavior / verification criterion>\n\n"
        "## Plan / Notes\n"
        "<High-level approach; put deep investigation notes into `research.md`>\n"
    )


def build_research_template(ticket_id: str, title: str) -> str:
    return (
        f"# Research: {ticket_id} — {title}\n\n"
        "Use this file to collect investigation findings, code pointers, log excerpts,\n"
        "hypotheses, and ruled-out ideas so context survives across agent sessions.\n\n"
        "## Findings\n\n"
        "## Hypotheses\n\n"
        "## Ruled Out\n\n"
        "## Code & Links\n"
    )


def fetch_github_issue(issue_number: int) -> tuple[dict[str, Any] | None, str | None]:
    cmd = [
        "gh",
        "issue",
        "view",
        str(issue_number),
        "--json",
        "number,title,url,state,labels,author,createdAt,updatedAt,body,comments",
    ]
    try:
        proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
    except FileNotFoundError:
        return None, "`gh` CLI is not installed"
    if proc.returncode != 0:
        err = (proc.stderr or proc.stdout).strip() or f"gh exited with {proc.returncode}"
        return None, err
    try:
        return json.loads(proc.stdout), None
    except json.JSONDecodeError as exc:
        return None, f"Failed to parse gh JSON output: {exc}"


def render_issue_snapshot(data: dict[str, Any]) -> str:
    num = data.get("number")
    title = data.get("title") or ""
    url = data.get("url") or ""
    state = data.get("state") or ""
    author = (data.get("author") or {}).get("login") or "unknown"
    created = data.get("createdAt") or ""
    updated = data.get("updatedAt") or ""
    labels = ", ".join(lb.get("name", "") for lb in (data.get("labels") or []) if lb.get("name")) or "none"
    body = (data.get("body") or "").strip() or "_No description provided._"

    lines = [
        f"# GitHub Issue #{num}: {title}",
        "",
        f"- **URL**: {url}",
        f"- **State**: {state}",
        f"- **Author**: @{author}",
        f"- **Labels**: {labels}",
        f"- **Created**: {created}",
        f"- **Updated**: {updated}",
        f"- **Synced**: {now_str()}",
        "",
        "## Description",
        "",
        body,
    ]
    comments = data.get("comments") or []
    lines.append("")
    lines.append(f"## Comments ({len(comments)})")
    if not comments:
        lines.append("")
        lines.append("_No comments._")
    else:
        for idx, comment in enumerate(comments, 1):
            c_author = (comment.get("author") or {}).get("login") or "unknown"
            c_created = comment.get("createdAt") or ""
            c_body = (comment.get("body") or "").strip() or "_Empty comment._"
            lines.extend([
                "",
                f"### #{idx} — @{c_author} ({c_created})",
                "",
                c_body,
            ])
    return "\n".join(lines).rstrip() + "\n"


def save_folder_ticket(ticket_md: Path, meta: dict[str, Any], body: str) -> None:
    clean_meta = {k: v for k, v in meta.items() if not k.startswith("_")}
    content = render_frontmatter(clean_meta) + "\n" + body.lstrip("\n")
    ticket_md.write_text(content, encoding="utf-8")


def migrate_legacy_ticket(root: Path, rec: dict[str, Any]) -> dict[str, Any]:
    if rec["_layout"] == "folder":
        return rec
    ticket_id = rec["id"]
    legacy_md: Path = rec["_path"]
    ticket_dir = root / ticket_id
    assets_dir = ticket_dir / "assets"
    ticket_dir.mkdir(parents=True, exist_ok=True)
    assets_dir.mkdir(exist_ok=True)

    raw_text = legacy_md.read_text(encoding="utf-8", errors="replace")

    moved_assets: list[str] = []
    prefix = f"{ticket_id}"
    for candidate in sorted(root.iterdir()):
        if not candidate.is_file() or candidate == legacy_md:
            continue
        name = candidate.name
        if name.startswith(prefix) and (
            len(name) == len(prefix) or name[len(prefix)] in (".", "-", "_")
        ):
            dest = assets_dir / name
            shutil.move(str(candidate), str(dest))
            moved_assets.append(name)
            raw_text = raw_text.replace(f"tickets/{name}", f"assets/{name}")

    meta = {
        "id": ticket_id,
        "title": rec["title"],
        "type": rec["type"],
        "status": rec["status"],
        "github_issue": rec["github_issue"],
        "github_url": rec["github_url"],
        "area": rec["area"],
        "branch": rec["branch"],
        "created": rec["created"] or now_str(),
        "updated": now_str(),
    }
    save_folder_ticket(ticket_dir / "ticket.md", meta, raw_text)
    research_md = ticket_dir / "research.md"
    if not research_md.exists():
        research_md.write_text(build_research_template(ticket_id, rec["title"]), encoding="utf-8")
    legacy_md.unlink()

    migrated = parse_folder_ticket(ticket_dir)
    assert migrated is not None
    migrated["_moved_assets"] = moved_assets
    return migrated


def regenerate_index(root: Path) -> Path:
    root.mkdir(parents=True, exist_ok=True)
    tickets = discover_tickets(root)
    active = [t for t in tickets if t["status"] in ACTIVE_STATUSES]
    done = [t for t in tickets if t["status"] not in ACTIVE_STATUSES]

    def table_rows(items: list[dict[str, Any]]) -> list[str]:
        if not items:
            return ["_None._"]
        rows = [
            "| ID | Status | Issue | Area | Title | Path |",
            "| --- | --- | --- | --- | --- | --- |",
        ]
        for t in items:
            issue_cell = f"#{t['github_issue']}" if t.get("github_issue") else "-"
            area_cell = t.get("area") or "-"
            rel = t["_path"].relative_to(root).as_posix()
            title_safe = t["title"].replace("|", "\\|")
            rows.append(
                f"| `{t['id']}` | `{t['status']}` | {issue_cell} | {area_cell} | {title_safe} | `{rel}` |"
            )
        return rows

    lines = [
        "# Local Tickets Index",
        "",
        f"Auto-generated by `scripts/ticket.py`. Total: **{len(tickets)}** "
        f"(active: **{len(active)}**, done: **{len(done)}**).",
        "",
        "## Active",
        "",
        *table_rows(active),
        "",
        "## Verified / Closed",
        "",
        *table_rows(done),
        "",
    ]
    index_path = root / "INDEX.md"
    index_path.write_text("\n".join(lines), encoding="utf-8")
    return index_path


def cmd_new(args: argparse.Namespace) -> int:
    root = Path(args.root)
    root.mkdir(parents=True, exist_ok=True)
    ticket_type = CANONICAL_TYPE[args.type]
    ticket_id = normalize_id(args.id) if args.id else compute_next_id(root, ticket_type)

    if find_ticket(root, ticket_id):
        print(f"Error: ticket {ticket_id} already exists", file=sys.stderr)
        return 1

    issue_data = None
    issue_err = None
    if args.issue is not None and not args.no_fetch:
        issue_data, issue_err = fetch_github_issue(args.issue)
        if issue_err:
            print(f"Warning: could not fetch GitHub issue #{args.issue}: {issue_err}", file=sys.stderr)

    title = args.title
    if not title and issue_data and issue_data.get("title"):
        title = str(issue_data["title"]).strip()
    if not title:
        print("Error: title is required (or pass --issue with accessible gh CLI)", file=sys.stderr)
        return 1

    ticket_dir = root / ticket_id
    assets_dir = ticket_dir / "assets"
    ticket_dir.mkdir(parents=True, exist_ok=True)
    assets_dir.mkdir(exist_ok=True)

    ts = now_str()
    meta = {
        "id": ticket_id,
        "title": title,
        "type": ticket_type,
        "status": "open",
        "github_issue": args.issue,
        "github_url": (issue_data or {}).get("url", ""),
        "area": args.area or "",
        "branch": args.branch or "",
        "created": ts,
        "updated": ts,
    }
    body = build_ticket_body(ticket_id, title, ticket_type, args.issue)
    save_folder_ticket(ticket_dir / "ticket.md", meta, body)
    (ticket_dir / "research.md").write_text(build_research_template(ticket_id, title), encoding="utf-8")

    if issue_data:
        (ticket_dir / "issue.md").write_text(render_issue_snapshot(issue_data), encoding="utf-8")

    regenerate_index(root)
    print(f"Created {ticket_id}: {ticket_dir}")
    if issue_data:
        print(f"Linked GitHub issue #{args.issue} -> {ticket_dir / 'issue.md'}")
    elif args.issue is not None:
        print(f"Linked GitHub issue #{args.issue} (metadata only; run `ticket.py sync {ticket_id}` when online)")
    return 0


def cmd_link(args: argparse.Namespace) -> int:
    root = Path(args.root)
    rec = find_ticket(root, args.id)
    if not rec:
        print(f"Error: ticket {args.id} not found", file=sys.stderr)
        return 1
    if rec["_layout"] == "legacy":
        rec = migrate_legacy_ticket(root, rec)
        print(f"Migrated legacy ticket {rec['id']} to folder format: {rec['_dir']}")

    ticket_md: Path = rec["_path"]
    ticket_dir: Path = rec["_dir"]
    meta, body = parse_frontmatter(ticket_md.read_text(encoding="utf-8", errors="replace"))
    meta["github_issue"] = args.issue
    meta["updated"] = now_str()

    issue_data = None
    if not args.no_fetch:
        issue_data, err = fetch_github_issue(args.issue)
        if err:
            print(f"Warning: could not fetch GitHub issue #{args.issue}: {err}", file=sys.stderr)
        elif issue_data:
            meta["github_url"] = issue_data.get("url", "")
            (ticket_dir / "issue.md").write_text(render_issue_snapshot(issue_data), encoding="utf-8")

    save_folder_ticket(ticket_md, meta, body)
    regenerate_index(root)
    print(f"Linked {rec['id']} <-> GitHub issue #{args.issue}")
    return 0


def cmd_sync(args: argparse.Namespace) -> int:
    root = Path(args.root)
    targets: list[dict[str, Any]] = []
    if args.all:
        targets = [t for t in discover_tickets(root) if t.get("github_issue")]
    else:
        if not args.id:
            print("Error: pass a ticket ID or --all", file=sys.stderr)
            return 1
        rec = find_ticket(root, args.id)
        if not rec:
            print(f"Error: ticket {args.id} not found", file=sys.stderr)
            return 1
        if not rec.get("github_issue"):
            print(f"Error: ticket {rec['id']} is not linked to a GitHub issue", file=sys.stderr)
            return 1
        targets = [rec]

    if not targets:
        print("No linked tickets to sync.")
        return 0

    rc = 0
    for rec in targets:
        if rec["_layout"] == "legacy":
            rec = migrate_legacy_ticket(root, rec)
        issue_num = int(rec["github_issue"])
        issue_data, err = fetch_github_issue(issue_num)
        if err or not issue_data:
            print(f"Error syncing {rec['id']} (#{issue_num}): {err}", file=sys.stderr)
            rc = 1
            continue
        ticket_dir: Path = rec["_dir"]
        ticket_md: Path = rec["_path"]
        (ticket_dir / "issue.md").write_text(render_issue_snapshot(issue_data), encoding="utf-8")
        meta, body = parse_frontmatter(ticket_md.read_text(encoding="utf-8", errors="replace"))
        meta["github_url"] = issue_data.get("url", meta.get("github_url", ""))
        meta["updated"] = now_str()
        save_folder_ticket(ticket_md, meta, body)
        print(f"Synced {rec['id']} <- GitHub issue #{issue_num}")

    regenerate_index(root)
    return rc


def cmd_status(args: argparse.Namespace) -> int:
    root = Path(args.root)
    rec = find_ticket(root, args.id)
    if not rec:
        print(f"Error: ticket {args.id} not found", file=sys.stderr)
        return 1

    new_status = args.status.lower()
    if rec["_layout"] == "legacy":
        md_path: Path = rec["_path"]
        text = md_path.read_text(encoding="utf-8", errors="replace")
        updated, count = re.subn(
            r"^(-\s+\*\*Status\*\*:\s*).*$",
            rf"\g<1>{new_status}",
            text,
            count=1,
            flags=re.MULTILINE,
        )
        if count == 0:
            print(f"Error: could not find Status line in {md_path}", file=sys.stderr)
            return 1
        md_path.write_text(updated, encoding="utf-8")
    else:
        ticket_md: Path = rec["_path"]
        meta, body = parse_frontmatter(ticket_md.read_text(encoding="utf-8", errors="replace"))
        meta["status"] = new_status
        if args.branch is not None:
            meta["branch"] = args.branch
        if args.area is not None:
            meta["area"] = args.area
        meta["updated"] = now_str()
        save_folder_ticket(ticket_md, meta, body)

    regenerate_index(root)
    print(f"Updated {rec['id']} status -> {new_status}")
    return 0


def cmd_note(args: argparse.Namespace) -> int:
    root = Path(args.root)
    rec = find_ticket(root, args.id)
    if not rec:
        print(f"Error: ticket {args.id} not found", file=sys.stderr)
        return 1
    if rec["_layout"] == "legacy":
        rec = migrate_legacy_ticket(root, rec)
        print(f"Migrated legacy ticket {rec['id']} to folder format: {rec['_dir']}")

    if args.file:
        text = sys.stdin.read() if args.file == "-" else Path(args.file).read_text(encoding="utf-8")
    elif args.text:
        text = args.text
    else:
        print("Error: provide note text or --file", file=sys.stderr)
        return 1

    text = text.strip()
    if not text:
        print("Error: note text is empty", file=sys.stderr)
        return 1

    section_map = {
        "findings": "## Findings",
        "hypotheses": "## Hypotheses",
        "ruled-out": "## Ruled Out",
        "links": "## Code & Links",
    }
    heading = section_map[args.section]
    research_md: Path = rec["_dir"] / "research.md"
    if not research_md.exists():
        research_md.write_text(build_research_template(rec["id"], rec["title"]), encoding="utf-8")

    content = research_md.read_text(encoding="utf-8", errors="replace")
    entry = f"- [{now_str()}] {text}\n" if "\n" not in text else f"### {now_str()}\n\n{text}\n"

    pattern = re.compile(rf"(^{re.escape(heading)}\s*$)", re.MULTILINE)
    match = pattern.search(content)
    if match:
        insert_pos = match.end()
        next_heading = re.search(r"^##\s+", content[insert_pos:], re.MULTILINE)
        if next_heading:
            target_pos = insert_pos + next_heading.start()
            prefix = content[:target_pos].rstrip("\n")
            suffix = content[target_pos:]
            new_content = f"{prefix}\n\n{entry}\n{suffix}"
        else:
            new_content = f"{content.rstrip()}\n\n{entry}"
    else:
        new_content = f"{content.rstrip()}\n\n{heading}\n\n{entry}"

    research_md.write_text(new_content, encoding="utf-8")

    ticket_md: Path = rec["_path"]
    meta, body = parse_frontmatter(ticket_md.read_text(encoding="utf-8", errors="replace"))
    meta["updated"] = now_str()
    save_folder_ticket(ticket_md, meta, body)
    print(f"Added note to {research_md} ({heading})")
    return 0


def cmd_handoff(args: argparse.Namespace) -> int:
    root = Path(args.root)
    rec = find_ticket(root, args.id)
    if not rec:
        print(f"Error: ticket {args.id} not found", file=sys.stderr)
        return 1
    if rec["_layout"] == "legacy":
        rec = migrate_legacy_ticket(root, rec)

    handoff_md: Path = rec["_dir"] / "handoff.md"
    lines = [
        f"# Handoff: {rec['id']} — {rec['title']}",
        "",
        f"- **Updated**: {now_str()}",
        f"- **Status**: {rec['status']}",
        f"- **Branch**: {rec.get('branch') or '<current>'}",
        "",
        "## Summary",
        args.summary or "<What changed and why>",
        "",
        "## Changed Files",
    ]
    if args.files:
        lines.extend(f"- `{f}`" for f in args.files)
    else:
        lines.append("- <List modified files>")
    lines.extend(["", "## Checks Run"])
    if args.tests:
        lines.extend(f"- {t}" for t in args.tests)
    else:
        lines.append("- <Commands and results>")
    lines.extend([
        "",
        "## Next Steps / Verification",
        args.verify or "<What remains to verify on Switch or review>",
        "",
    ])
    handoff_md.write_text("\n".join(lines), encoding="utf-8")
    print(f"Wrote {handoff_md}")
    return 0


def cmd_show(args: argparse.Namespace) -> int:
    root = Path(args.root)
    rec = find_ticket(root, args.id)
    if not rec:
        print(f"Error: ticket {args.id} not found", file=sys.stderr)
        return 1
    payload = {k: v for k, v in rec.items() if not k.startswith("_")}
    payload["layout"] = rec["_layout"]
    payload["path"] = str(rec["_path"])
    if rec["_layout"] == "folder":
        tdir: Path = rec["_dir"]
        payload["files"] = sorted(p.relative_to(tdir).as_posix() for p in tdir.rglob("*") if p.is_file())
    if args.json:
        print(json.dumps(payload, ensure_ascii=False, indent=2))
        return 0
    print(f"{rec['id']}: {rec['title']}")
    print(f"  Status : {rec['status']}")
    print(f"  Type   : {rec['type']}")
    print(f"  Issue  : #{rec['github_issue']}" if rec.get("github_issue") else "  Issue  : none")
    if rec.get("github_url"):
        print(f"  URL    : {rec['github_url']}")
    if rec.get("area"):
        print(f"  Area   : {rec['area']}")
    if rec.get("branch"):
        print(f"  Branch : {rec['branch']}")
    print(f"  Layout : {rec['_layout']}")
    print(f"  Path   : {rec['_path']}")
    if "files" in payload:
        print("  Files  :")
        for rel in payload["files"]:
            print(f"    - {rel}")
    return 0


def cmd_list(args: argparse.Namespace) -> int:
    root = Path(args.root)
    items = discover_tickets(root)
    if args.status:
        wanted = {s.lower() for s in args.status}
        items = [t for t in items if t["status"] in wanted]
    if args.active:
        items = [t for t in items if t["status"] in ACTIVE_STATUSES]
    if args.type:
        wanted_t = CANONICAL_TYPE[args.type]
        items = [t for t in items if t["type"] == wanted_t]
    if args.area:
        items = [t for t in items if t.get("area", "").lower() == args.area.lower()]
    if args.linked:
        items = [t for t in items if t.get("github_issue")]
    if args.unlinked:
        items = [t for t in items if not t.get("github_issue")]
    if args.issue is not None:
        items = [t for t in items if t.get("github_issue") == args.issue]

    if args.json:
        cleaned = [
            {**{k: v for k, v in t.items() if not k.startswith("_")}, "path": str(t["_path"])}
            for t in items
        ]
        print(json.dumps(cleaned, ensure_ascii=False, indent=2))
        return 0

    if not items:
        print("No tickets matched.")
        return 0

    print("| ID | Status | Issue | Area | Title |")
    print("| --- | --- | --- | --- | --- |")
    for t in items:
        issue = f"#{t['github_issue']}" if t.get("github_issue") else "-"
        area = t.get("area") or "-"
        title = t["title"].replace("|", "\\|")
        print(f"| {t['id']} | {t['status']} | {issue} | {area} | {title} |")
    return 0


def cmd_index(args: argparse.Namespace) -> int:
    root = Path(args.root)
    path = regenerate_index(root)
    print(f"Updated {path}")
    return 0


def cmd_migrate(args: argparse.Namespace) -> int:
    root = Path(args.root)
    if args.all:
        targets = [t for t in discover_tickets(root) if t["_layout"] == "legacy"]
    else:
        if not args.id:
            print("Error: pass a ticket ID or --all", file=sys.stderr)
            return 1
        rec = find_ticket(root, args.id)
        if not rec:
            print(f"Error: ticket {args.id} not found", file=sys.stderr)
            return 1
        if rec["_layout"] == "folder":
            print(f"{rec['id']} is already in folder format.")
            return 0
        targets = [rec]

    if not targets:
        print("No legacy flat tickets to migrate.")
        return 0

    for rec in targets:
        migrated = migrate_legacy_ticket(root, rec)
        moved = migrated.get("_moved_assets") or []
        print(f"Migrated {migrated['id']} -> {migrated['_dir']} ({len(moved)} assets moved)")
    regenerate_index(root)
    return 0


def cmd_next_id(args: argparse.Namespace) -> int:
    root = Path(args.root)
    print(compute_next_id(root, args.type))
    return 0


def cmd_worktree(args: argparse.Namespace) -> int:
    root = Path(args.root)
    rec = find_ticket(root, args.id)
    if not rec:
        print(f"Error: ticket {args.id} not found", file=sys.stderr)
        return 1
    if rec["_layout"] == "legacy":
        rec = migrate_legacy_ticket(root, rec)

    repo = Path(args.repo).resolve() if args.repo else repo_root_from_tickets(root)
    wt_dir = Path(args.dir).resolve() if args.dir else (repo.parent / f"{repo.name}-wt" / rec["id"])
    branch = args.branch or rec.get("branch") or f"ticket/{rec['id'].lower()}"

    if args.remove:
        proc = subprocess.run(
            ["git", "worktree", "remove", str(wt_dir)],
            cwd=repo,
            capture_output=True,
            text=True,
            check=False,
        )
        if proc.returncode != 0:
            err = (proc.stderr or proc.stdout).strip()
            print(f"Error removing worktree {wt_dir}: {err}", file=sys.stderr)
            return 1
        print(f"Removed worktree: {wt_dir}")
        return 0

    wt_dir.parent.mkdir(parents=True, exist_ok=True)
    branch_exists = (
        subprocess.run(
            ["git", "show-ref", "--verify", "--quiet", f"refs/heads/{branch}"],
            cwd=repo,
            check=False,
        ).returncode
        == 0
    )
    if branch_exists:
        cmd = ["git", "worktree", "add", str(wt_dir), branch]
    else:
        cmd = ["git", "worktree", "add", "-b", branch, str(wt_dir), args.base]

    proc = subprocess.run(cmd, cwd=repo, capture_output=True, text=True, check=False)
    if proc.returncode != 0:
        err = (proc.stderr or proc.stdout).strip()
        print(f"Error creating worktree: {err}", file=sys.stderr)
        return 1

    ticket_md: Path = rec["_path"]
    meta, body = parse_frontmatter(ticket_md.read_text(encoding="utf-8", errors="replace"))
    meta["branch"] = branch
    meta["updated"] = now_str()
    save_folder_ticket(ticket_md, meta, body)
    regenerate_index(root)
    print(f"Created worktree for {rec['id']}: {wt_dir} (branch: {branch})")
    return 0


def run_switch_cli(cli_args: list[str]) -> subprocess.CompletedProcess[str]:
    cli = switch_autopilot_cli()
    return subprocess.run(
        [sys.executable, str(cli), *cli_args],
        capture_output=True,
        text=True,
        check=False,
    )


def cmd_capture(args: argparse.Namespace) -> int:
    root = Path(args.root)
    rec = find_ticket(root, args.id)
    if not rec:
        print(f"Error: ticket {args.id} not found", file=sys.stderr)
        return 1
    if rec["_layout"] == "legacy":
        rec = migrate_legacy_ticket(root, rec)

    assets_dir: Path = rec["_dir"] / "assets"
    assets_dir.mkdir(exist_ok=True)
    stem = f"{rec['id']}-{args.label}" if args.label else rec["id"]
    captured: list[Path] = []
    rc = 0

    if not args.no_screenshot:
        shot_path = assets_dir / f"{stem}.jpg"
        proc = run_switch_cli(["screenshot", str(shot_path)])
        if proc.returncode == 0:
            captured.append(shot_path)
            print(f"Screenshot saved: {shot_path}")
        else:
            err = (proc.stderr or proc.stdout).strip()
            print(f"Warning: screenshot failed: {err}", file=sys.stderr)
            rc = 1

    if args.log:
        log_path = assets_dir / f"{stem}.log"
        proc = run_switch_cli(["tail", "/switch/pipensx/pipensx.log", str(args.log_bytes)])
        if proc.returncode == 0:
            log_path.write_text(proc.stdout, encoding="utf-8")
            captured.append(log_path)
            print(f"Log excerpt saved: {log_path}")
        else:
            err = (proc.stderr or proc.stdout).strip()
            print(f"Warning: log tail failed (may be held open by running pipensx): {err}", file=sys.stderr)

    if args.crash:
        crash_path = assets_dir / f"{stem}-crash.json"
        proc = run_switch_cli(["crash"])
        if proc.returncode == 0:
            crash_path.write_text(proc.stdout, encoding="utf-8")
            captured.append(crash_path)
            print(f"Crash diagnostics saved: {crash_path}")
        else:
            err = (proc.stderr or proc.stdout).strip()
            print(f"Warning: crash fetch failed: {err}", file=sys.stderr)

    if captured:
        ticket_md: Path = rec["_path"]
        meta, body = parse_frontmatter(ticket_md.read_text(encoding="utf-8", errors="replace"))
        meta["updated"] = now_str()
        save_folder_ticket(ticket_md, meta, body)

    return rc


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="ticket.py",
        description="Manage local pipensx agent/QA tickets under tickets/",
    )
    parser.add_argument(
        "--root",
        default=str(default_tickets_root()),
        help="Tickets directory (default: <repo>/tickets)",
    )
    sub = parser.add_subparsers(dest="command", required=True)

    p_new = sub.add_parser("new", help="Create a new folder-based ticket")
    p_new.add_argument("title", nargs="?", default="", help="Short ticket title (optional if --issue is set)")
    p_new.add_argument("--type", choices=sorted(TYPE_TO_PREFIX.keys()), default="bug")
    p_new.add_argument("--issue", type=int, default=None, help="GitHub issue number to link and snapshot")
    p_new.add_argument("--area", default="", help="Subsystem area (ui, core, app, install, debrid, etc.)")
    p_new.add_argument("--branch", default="", help="Associated git branch")
    p_new.add_argument("--id", default="", help="Explicit ticket ID (default: auto next ID)")
    p_new.add_argument("--no-fetch", action="store_true", help="Do not call `gh` when linking --issue")
    p_new.set_defaults(func=cmd_new)

    p_link = sub.add_parser("link", help="Link an existing ticket to a GitHub issue")
    p_link.add_argument("id", help="Ticket ID (e.g. BUG-024)")
    p_link.add_argument("issue", type=int, help="GitHub issue number")
    p_link.add_argument("--no-fetch", action="store_true", help="Do not call `gh` to snapshot issue.md")
    p_link.set_defaults(func=cmd_link)

    p_sync = sub.add_parser("sync", help="Refresh issue.md snapshot from GitHub via `gh`")
    p_sync.add_argument("id", nargs="?", help="Ticket ID")
    p_sync.add_argument("--all", action="store_true", help="Sync all linked tickets")
    p_sync.set_defaults(func=cmd_sync)

    p_status = sub.add_parser("status", help="Update ticket status (and optional branch/area)")
    p_status.add_argument("id", help="Ticket ID")
    p_status.add_argument("status", choices=VALID_STATUSES)
    p_status.add_argument("--branch", default=None)
    p_status.add_argument("--area", default=None)
    p_status.set_defaults(func=cmd_status)

    p_note = sub.add_parser("note", help="Append a timestamped research note to tickets/<ID>/research.md")
    p_note.add_argument("id", help="Ticket ID")
    p_note.add_argument("text", nargs="?", default="", help="Note text (or use --file)")
    p_note.add_argument(
        "--section",
        choices=("findings", "hypotheses", "ruled-out", "links"),
        default="findings",
    )
    p_note.add_argument("--file", default="", help="Read note body from file path (or '-' for stdin)")
    p_note.set_defaults(func=cmd_note)

    p_handoff = sub.add_parser("handoff", help="Write tickets/<ID>/handoff.md for agent handoff")
    p_handoff.add_argument("id", help="Ticket ID")
    p_handoff.add_argument("--summary", default="")
    p_handoff.add_argument("--files", nargs="*", default=[])
    p_handoff.add_argument("--tests", nargs="*", default=[])
    p_handoff.add_argument("--verify", default="")
    p_handoff.set_defaults(func=cmd_handoff)

    p_show = sub.add_parser("show", help="Show ticket metadata and files")
    p_show.add_argument("id", help="Ticket ID")
    p_show.add_argument("--json", action="store_true")
    p_show.set_defaults(func=cmd_show)

    p_list = sub.add_parser("list", help="List tickets")
    p_list.add_argument("--status", action="append", choices=VALID_STATUSES)
    p_list.add_argument("--active", action="store_true", help="Show only non-closed/non-verified tickets")
    p_list.add_argument("--type", choices=sorted(TYPE_TO_PREFIX.keys()))
    p_list.add_argument("--area", default="")
    p_list.add_argument("--linked", action="store_true", help="Only tickets linked to a GitHub issue")
    p_list.add_argument("--unlinked", action="store_true", help="Only tickets without a GitHub issue")
    p_list.add_argument("--issue", type=int, default=None, help="Filter by GitHub issue number")
    p_list.add_argument("--json", action="store_true")
    p_list.set_defaults(func=cmd_list)

    p_index = sub.add_parser("index", help="Regenerate tickets/INDEX.md")
    p_index.set_defaults(func=cmd_index)

    p_migrate = sub.add_parser("migrate", help="Migrate legacy flat tickets/BUG-NNN.md into folder format")
    p_migrate.add_argument("id", nargs="?", help="Ticket ID")
    p_migrate.add_argument("--all", action="store_true", help="Migrate all legacy flat tickets")
    p_migrate.set_defaults(func=cmd_migrate)

    p_next = sub.add_parser("next-id", help="Print next available ticket ID for a type")
    p_next.add_argument("--type", choices=sorted(TYPE_TO_PREFIX.keys()), default="bug")
    p_next.set_defaults(func=cmd_next_id)

    p_wt = sub.add_parser("worktree", help="Create or remove an isolated git worktree for a ticket")
    p_wt.add_argument("id", help="Ticket ID")
    p_wt.add_argument("--base", default="main", help="Base ref for new branch (default: main)")
    p_wt.add_argument("--branch", default="", help="Branch name (default: ticket/<id>)")
    p_wt.add_argument("--dir", default="", help="Worktree path (default: ../<repo>-wt/<ID>)")
    p_wt.add_argument("--repo", default="", help="Git repository root (default: current repo)")
    p_wt.add_argument("--remove", action="store_true", help="Remove the ticket worktree")
    p_wt.set_defaults(func=cmd_worktree)

    p_cap = sub.add_parser("capture", help="Capture Switch screenshot/log/crash into tickets/<ID>/assets/")
    p_cap.add_argument("id", help="Ticket ID")
    p_cap.add_argument("--label", default="", help="Optional suffix (e.g. 'after' -> BUG-030-after.jpg)")
    p_cap.add_argument("--log", action="store_true", help="Also tail /switch/pipensx/pipensx.log")
    p_cap.add_argument("--log-bytes", type=int, default=4096, help="Tail size in bytes (default: 4096)")
    p_cap.add_argument("--crash", action="store_true", help="Also fetch latest Atmosphere crash report")
    p_cap.add_argument("--no-screenshot", action="store_true", help="Skip screenshot capture")
    p_cap.set_defaults(func=cmd_capture)

    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    return int(args.func(args))


if __name__ == "__main__":
    sys.exit(main())
