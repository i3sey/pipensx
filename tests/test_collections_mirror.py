#!/usr/bin/env python3
import importlib.util
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch


spec = importlib.util.spec_from_file_location(
    "mirror_collections", Path(__file__).resolve().parents[1] / "scripts/mirror_collections.py"
)
mirror = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mirror)


SAMPLE_COLLECTION = {
    "id": "cozy-coop-1a2b3c4d",
    "title": "Cozy Co-op",
    "description": "Local multiplayer picks",
    "author": "Alice",
    "pubkey": "a" * 64,
    "title_ids": ["0100000000010000"],
    "likes": 3,
    "created_at": 1766000000,
    "updated_at": 1766000100,
}


class CollectionsMirrorTests(unittest.TestCase):
    def test_accepts_valid_index(self):
        payload = json.dumps({
            "schema_version": 1,
            "generated_at": 1766000200,
            "collections": [SAMPLE_COLLECTION],
        }).encode()
        parsed = mirror.validate_index(payload)
        self.assertEqual(len(parsed["collections"]), 1)

    def test_accepts_empty_index(self):
        payload = json.dumps({
            "schema_version": 1,
            "generated_at": 1766000200,
            "collections": [],
        }).encode()
        parsed = mirror.validate_index(payload)
        self.assertEqual(parsed["collections"], [])

    def test_accepts_valid_notes(self):
        col_with_notes = {
            **SAMPLE_COLLECTION,
            "notes": {"0100000000010000": "Признана лучшей — эталон 3D-платформера"},
        }
        payload = json.dumps({
            "schema_version": 1,
            "generated_at": 1766000200,
            "collections": [col_with_notes],
        }).encode()
        parsed = mirror.validate_index(payload)
        self.assertEqual(parsed["collections"][0]["notes"], col_with_notes["notes"])

    def test_rejects_invalid_notes(self):
        bad_notes_cases = [
            "not-a-dict",
            {"01006a800016e000": "Unknown title id"},
            {"010000000001000A": "Uppercase key"},
            {"0100000000010000": ""},
            {"0100000000010000": "Я" * 121},
            {"0100000000010000": "https://example.com"},
            {"0100000000010000": "magnet:?xt=urn:btih:1234"},
            {"0100000000010000": "game.nsp"},
            {"0100000000010000": "line1\nline2"},
            {"0100000000010000": 42},
        ]
        for bad_notes in bad_notes_cases:
            raw = json.dumps({
                "schema_version": 1,
                "generated_at": 1,
                "collections": [{**SAMPLE_COLLECTION, "notes": bad_notes}],
            }).encode()
            with self.assertRaises(ValueError, msg=f"expected ValueError for {bad_notes!r}"):
                mirror.validate_index(raw)

    def test_rejects_bad_schema_and_forbidden_content(self):
        bad_cases = [
            b"{}",
            json.dumps({"schema_version": 2, "generated_at": 1, "collections": []}).encode(),
            json.dumps({
                "schema_version": 1,
                "generated_at": 1,
                "collections": [{**SAMPLE_COLLECTION, "description": "https://example.com"}],
            }).encode(),
            json.dumps({
                "schema_version": 1,
                "generated_at": 1,
                "collections": [{**SAMPLE_COLLECTION, "title": "game.nsp dump"}],
            }).encode(),
            json.dumps({
                "schema_version": 1,
                "generated_at": 1,
                "collections": [{**SAMPLE_COLLECTION, "title_ids": ["010000000001000A"]}],
            }).encode(),
            json.dumps({
                "schema_version": 1,
                "generated_at": 1,
                "collections": [{**SAMPLE_COLLECTION, "title_ids": ["0000000000000000"]}],
            }).encode(),
            json.dumps({
                "schema_version": 1,
                "generated_at": 1,
                "collections": [{**SAMPLE_COLLECTION, "title": "Bad\nTitle"}],
            }).encode(),
            json.dumps({
                "schema_version": 1,
                "generated_at": 1,
                "collections": [{**SAMPLE_COLLECTION, "author": "Bad\x00Author"}],
            }).encode(),
            json.dumps({
                "schema_version": 1,
                "generated_at": 1,
                "collections": [{**SAMPLE_COLLECTION, "description": "Bad\x07Desc"}],
            }).encode(),
            json.dumps({
                "schema_version": 1,
                "generated_at": 1,
                "collections": [SAMPLE_COLLECTION, SAMPLE_COLLECTION],
            }).encode(),
        ]
        for raw in bad_cases:
            with self.assertRaises(ValueError):
                mirror.validate_index(raw)

    def test_skips_upload_when_collections_unchanged(self):
        remote = json.dumps({
            "schema_version": 1,
            "generated_at": 100,
            "collections": [SAMPLE_COLLECTION],
        }).encode()
        local = {
            "schema_version": 1,
            "generated_at": 200,
            "collections": [SAMPLE_COLLECTION],
        }
        with patch.object(mirror, "download", return_value=remote), \
             patch.object(mirror, "upload") as upload:
            changed = mirror.publish(Path("unused/index.json"), local)
            self.assertFalse(changed)
            upload.assert_not_called()

    def test_uploads_when_collections_changed(self):
        remote = json.dumps({
            "schema_version": 1,
            "generated_at": 100,
            "collections": [],
        }).encode()
        local = {
            "schema_version": 1,
            "generated_at": 200,
            "collections": [SAMPLE_COLLECTION],
        }
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "index.json"
            path.write_text(json.dumps(local))
            with patch.object(mirror, "download", return_value=remote), \
                 patch.object(mirror, "upload") as upload:
                changed = mirror.publish(path, local)
                self.assertTrue(changed)
                upload.assert_called_once_with(path)

    def test_output_writes_validated_index_to_file_and_dir_without_uploading(self):
        upstream = json.dumps({
            "schema_version": 1,
            "generated_at": 1766000300,
            "collections": [SAMPLE_COLLECTION],
        }).encode()
        with tempfile.TemporaryDirectory() as directory:
            out_file = Path(directory) / "nested" / "index.json"
            with patch.object(mirror, "download", return_value=upstream), \
                 patch.object(mirror, "upload") as upload:
                mirror.main(["--output", str(out_file)])
                upload.assert_not_called()
            self.assertTrue(out_file.is_file())
            loaded = json.loads(out_file.read_text(encoding="utf-8"))
            self.assertEqual(loaded["schema_version"], 1)
            self.assertEqual(len(loaded["collections"]), 1)
            self.assertEqual(loaded["collections"][0]["id"], SAMPLE_COLLECTION["id"])

            out_dir = Path(directory) / "dir_out"
            with patch.object(mirror, "download", return_value=upstream), \
                 patch.object(mirror, "upload") as upload:
                mirror.main(["--output", str(out_dir)])
                upload.assert_not_called()
            dir_file = out_dir / "index.json"
            self.assertTrue(dir_file.is_file())
            self.assertEqual(
                dir_file.read_bytes(),
                out_file.read_bytes(),
            )


if __name__ == "__main__":
    unittest.main()
