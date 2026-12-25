#!/usr/bin/env python3
"""Publish validated community collections index.json to GitLab Generic Package Registry."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile
import time
import urllib.error
import urllib.request


DEFAULT_SOURCE_URL = "https://pipensx-collections.i3sey.workers.dev/v1/index.json"
PROJECT_PATH = "pipensx-group/pipensx"
PROJECT_ID = "88330126"
PACKAGE_NAME = "community-collections"
PACKAGE_VERSION = "latest"
FILENAME = "index.json"
REGISTRY = f"https://gitlab.com/api/v4/projects/{PROJECT_ID}/packages/generic/{PACKAGE_NAME}"
MAX_BYTES = 4 * 1024 * 1024
TARGET_MAX_BYTES = 3500 * 1024  # ~3.42 MiB safety ceiling, well below 4 MiB client limit

COLLECTION_ID_RE = re.compile(r"^[a-z0-9][a-z0-9_-]{2,63}$")
HEX64_RE = re.compile(r"^[0-9a-f]{64}$")
TITLE_ID_RE = re.compile(r"^[0-9a-f]{16}$")
ZERO_TITLE_ID = "0000000000000000"
FORBIDDEN_PROTOCOL_RE = re.compile(r"(?:https?://|ftp://|magnet:)", re.IGNORECASE)
FORBIDDEN_EXT_RE = re.compile(
    r"\.(?:nsp|xci|nsz|xcz|torrent)(?:$|[\s/\\?#.,;:!?)}\]" + "'" + r"])",
    re.IGNORECASE,
)
CTRL_STRICT_RE = re.compile(r"[\x00-\x1f\x7f]")
CTRL_ALLOW_NEWLINE_RE = re.compile(r"[\x00-\x09\x0b-\x1f\x7f]")


def download(url, limit=MAX_BYTES, missing_ok=False):
    for attempt in range(3):
        try:
            request = urllib.request.Request(
                url,
                headers={
                    "User-Agent": "pipensx-collections-mirror",
                    "Accept": "application/json",
                },
            )
            with urllib.request.urlopen(request, timeout=30) as response:
                if not response.url.startswith("https://"):
                    raise ValueError("HTTPS redirect required")
                data = response.read(limit + 1)
            if not data or len(data) > limit:
                raise ValueError("Empty or oversized response")
            return data
        except urllib.error.HTTPError as error:
            if error.code == 404 and missing_ok:
                return None
            if error.code < 500 or attempt == 2:
                raise
        except (OSError, TimeoutError):
            if attempt == 2:
                raise
        time.sleep(2 ** attempt)


def _check_text(value, field, min_len, max_len, *, allow_newline=False):
    if not isinstance(value, str):
        raise ValueError(f"{field}: must be a string")
    length = len(value)
    if length < min_len or length > max_len:
        raise ValueError(f"{field}: length {length} outside [{min_len}, {max_len}]")
    ctrl_re = CTRL_ALLOW_NEWLINE_RE if allow_newline else CTRL_STRICT_RE
    if ctrl_re.search(value):
        raise ValueError(f"{field}: contains ASCII control characters")
    if FORBIDDEN_PROTOCOL_RE.search(value) or FORBIDDEN_EXT_RE.search(value):
        raise ValueError(f"{field}: contains forbidden link or ROM/torrent extension")


def validate_index(data):
    if not data or len(data) > MAX_BYTES:
        raise ValueError("index.json: empty or oversized payload")
    value = json.loads(data)
    if not isinstance(value, dict) or value.get("schema_version") != 1:
        raise ValueError("index.json: schema_version must be 1")
    if not isinstance(value.get("generated_at"), int) or isinstance(value.get("generated_at"), bool):
        raise ValueError("index.json: generated_at must be an integer")
    collections = value.get("collections")
    if not isinstance(collections, list) or len(collections) > 10000:
        raise ValueError("index.json: collections must be a list")

    seen_ids = set()
    for item in collections:
        if not isinstance(item, dict):
            raise ValueError("collection entry must be an object")
        cid = item.get("id")
        if not isinstance(cid, str) or not COLLECTION_ID_RE.fullmatch(cid):
            raise ValueError(f"invalid collection id: {cid!r}")
        if cid in seen_ids:
            raise ValueError(f"duplicate collection id: {cid}")
        seen_ids.add(cid)

        pubkey = item.get("pubkey")
        if not isinstance(pubkey, str) or not HEX64_RE.fullmatch(pubkey):
            raise ValueError(f"{cid}: invalid pubkey")

        _check_text(item.get("title"), f"{cid}.title", 3, 64)
        _check_text(item.get("description", ""), f"{cid}.description", 0, 280, allow_newline=True)
        _check_text(item.get("author"), f"{cid}.author", 1, 32)

        title_ids = item.get("title_ids")
        if not isinstance(title_ids, list) or not (1 <= len(title_ids) <= 150):
            raise ValueError(f"{cid}: title_ids must have 1..150 entries")
        for tid in title_ids:
            if not isinstance(tid, str) or not TITLE_ID_RE.fullmatch(tid) or tid == ZERO_TITLE_ID:
                raise ValueError(f"{cid}: invalid title_id {tid!r}")
        title_id_set = set(title_ids)

        notes = item.get("notes")
        if notes is not None:
            if not isinstance(notes, dict):
                raise ValueError(f"{cid}: notes must be an object")
            for note_tid, note_val in notes.items():
                if not isinstance(note_tid, str) or not TITLE_ID_RE.fullmatch(note_tid) or note_tid == ZERO_TITLE_ID:
                    raise ValueError(f"{cid}: invalid note title_id {note_tid!r}")
                if note_tid not in title_id_set:
                    raise ValueError(f"{cid}: note title_id {note_tid!r} not in title_ids")
                _check_text(note_val, f"{cid}.notes[{note_tid}]", 1, 120)

        for int_field in ("likes", "created_at", "updated_at"):
            val = item.get(int_field)
            if not isinstance(val, int) or isinstance(val, bool) or val < 0:
                raise ValueError(f"{cid}: {int_field} must be a non-negative integer")
    return value


def _serialize_canonical(parsed):
    return (
        json.dumps(parsed, ensure_ascii=False, sort_keys=True, separators=(",", ":")) + "\n"
    ).encode("utf-8")


def trim_to_byte_budget(parsed, max_bytes=TARGET_MAX_BYTES):
    canonical = _serialize_canonical(parsed)
    if len(canonical) <= max_bytes:
        return parsed, canonical

    collections = list(parsed["collections"])
    empty_obj = {**parsed, "collections": []}
    total = len(_serialize_canonical(empty_obj))
    kept = []
    for item in collections:
        item_bytes = len(
            json.dumps(item, ensure_ascii=False, sort_keys=True, separators=(",", ":")).encode("utf-8")
        )
        sep_bytes = 1 if kept else 0
        if total + sep_bytes + item_bytes > max_bytes:
            break
        kept.append(item)
        total += sep_bytes + item_bytes

    trimmed = {**parsed, "collections": kept}
    canonical = _serialize_canonical(trimmed)
    while len(canonical) > max_bytes and kept:
        kept.pop()
        trimmed = {**parsed, "collections": kept}
        canonical = _serialize_canonical(trimmed)
    return trimmed, canonical


def prepare(output, source_url=DEFAULT_SOURCE_URL):
    raw = download(source_url)
    parsed = validate_index(raw)
    original_count = len(parsed["collections"])
    parsed, canonical = trim_to_byte_budget(parsed, TARGET_MAX_BYTES)
    trimmed_count = original_count - len(parsed["collections"])
    digest = hashlib.sha256(canonical).hexdigest()
    output = Path(output)
    if output.suffix.lower() == ".json":
        output.parent.mkdir(parents=True, exist_ok=True)
        path = output
    else:
        output.mkdir(parents=True, exist_ok=True)
        path = output / FILENAME
    tmp_path = path.with_name(path.name + ".tmp")
    tmp_path.write_bytes(canonical)
    os.replace(tmp_path, path)
    suffix = f" (trimmed {trimmed_count} tail collections)" if trimmed_count else ""
    print(
        f"{path.name}: {len(parsed['collections'])} collections, {len(canonical)} bytes, sha256={digest}{suffix}",
        flush=True,
    )
    return parsed, path


def upload(path):
    token = os.environ.get("CI_JOB_TOKEN")
    if token:
        request = urllib.request.Request(
            f"{REGISTRY}/{PACKAGE_VERSION}/{path.name}",
            data=path.read_bytes(),
            method="PUT",
            headers={
                "JOB-TOKEN": token,
                "Content-Type": "application/json; charset=utf-8",
            },
        )
        with urllib.request.urlopen(request, timeout=60) as response:
            if response.status != 201:
                raise RuntimeError(f"Upload failed: HTTP {response.status}")
    else:
        subprocess.run(
            [
                "glab",
                "packages",
                "upload",
                str(path),
                "--name",
                PACKAGE_NAME,
                "--version",
                PACKAGE_VERSION,
                "--repo",
                PROJECT_PATH,
            ],
            check=True,
        )


def publish(path, parsed, force=False):
    if not force:
        current_raw = download(f"{REGISTRY}/{PACKAGE_VERSION}/{FILENAME}", missing_ok=True)
        if current_raw is not None:
            try:
                current = validate_index(current_raw)
                if current.get("collections") == parsed.get("collections"):
                    print("Mirror already matches upstream collections", flush=True)
                    return False
            except (ValueError, json.JSONDecodeError):
                print("Existing mirror invalid; republishing", flush=True)
    upload(path)
    print(f"Published {REGISTRY}/{PACKAGE_VERSION}/{FILENAME}", flush=True)
    return True


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", default=DEFAULT_SOURCE_URL, help="Worker index.json URL")
    parser.add_argument(
        "--output",
        type=Path,
        help="Optional file path (*.json) or directory to write validated index.json locally",
    )
    parser.add_argument("--publish", action="store_true", help="Upload to GitLab Generic Package Registry")
    parser.add_argument("--force", action="store_true", help="Upload even if collections match existing mirror")
    args = parser.parse_args(argv)

    with tempfile.TemporaryDirectory(prefix="collections-mirror-") as temporary:
        output = args.output or Path(temporary)
        parsed, path = prepare(output, source_url=args.source)
        if args.publish:
            publish(path, parsed, force=args.force)


if __name__ == "__main__":
    main()
