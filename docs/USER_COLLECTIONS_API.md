# User Collections API & Schema Contract (FEAT-004)

Locked contract for pipensx community collections: local persistence schemas,
anonymous Ed25519 signing, Cloudflare Worker + D1 REST API, and static mirror
snapshot format.

- **Worker Base URL:** `https://pipensx-collections.i3sey.workers.dev`
- **GitLab Static Mirror:** `https://gitlab.com/api/v4/projects/88330126/packages/generic/community-collections/latest/index.json`
- **Cost / Infra:** 100% free tier (Cloudflare Workers Free + D1 Free). No GitHub tokens, auto-commits, or Actions for user collections/likes.
- **Content policy:** Metadata only (`id`, `title`, `description`, `author`, `pubkey`, `title_ids[]`, `notes{}`, `likes`, timestamps). Links (`http://`, `https://`, `magnet:`, `ftp://`) and ROM/torrent extensions (`.nsp`, `.xci`, `.nsz`, `.xcz`, `.torrent`) are rejected.

---

## 1. Local File Schemas

Stored next to `favorites.json` (e.g. `/switch/pipensx/` on Switch). Neither file
lives inside `AppSettingsData`, so `AppSettings::reset()` never erases them.

### 1.1 `identity.json`

Anonymous console identity generated once locally via CSPRNG. Never derive keys
from or transmit Switch serial numbers, MAC addresses, or Device IDs.

```json
{
  "schema_version": 1,
  "pubkey": "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
  "seed": "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210",
  "author": "Player",
  "created_at": "2026-12-19T00:00:00Z"
}
```

| Field | Type | Description |
| --- | --- | --- |
| `schema_version` | integer | Always `1`. |
| `pubkey` | string | 64 lowercase hex chars (32-byte raw Ed25519 public key). |
| `seed` | string | 64 lowercase hex chars (32-byte raw Ed25519 private seed). **Local only — never send or export.** |
| `author` | string | Optional default display name (1..32 UTF-8 chars when publishing). |
| `created_at` | string | ISO-8601 UTC timestamp string. |

### 1.2 `user_collections.json`

Local user-authored collections, remote publish state, and liked collection IDs.

```json
{
  "schema_version": 1,
  "liked_ids": [
    "cozy-couch-coop-1a2b3c4d"
  ],
  "collections": [
    {
      "id": "cozy-couch-coop-1a2b3c4d",
      "title": "Cozy Couch Co-op",
      "description": "Best local multiplayer games on one screen.",
      "author": "Player",
      "title_ids": [
        "0100000000010000",
        "01006a800016e000"
      ],
      "notes": {
        "0100000000010000": "Essential 3D platformer for Switch"
      },
      "created_at": 1766123456,
      "updated_at": 1766123456,
      "published": false,
      "remote_id": "",
      "remote_updated_at": 0,
      "remote_likes": 0
    }
  ]
}
```

| Field | Type | Description |
| --- | --- | --- |
| `schema_version` | integer | Always `1`. |
| `liked_ids` | string[] | Community collection IDs liked by this console's `pubkey`. |
| `collections` | object[] | Local collections owned by the user. |
| `collections[].id` | string | Collection ID (`^[a-z0-9][a-z0-9_-]{2,63}$`). |
| `collections[].title` | string | Display title (3..64 UTF-8 chars when publishing). |
| `collections[].description` | string | Short summary (0..280 UTF-8 chars). |
| `collections[].author` | string | Display author name (1..32 UTF-8 chars when publishing). |
| `collections[].title_ids` | string[] | Deduplicated lowercase 16-hex Title IDs (`^[0-9a-f]{16}$`). 0..150 locally; 1..150 required to publish. |
| `collections[].notes` | object | Optional map of lowercase 16-hex `title_id` (must exist in `title_ids`) → trimmed UTF-8 note (1..120 code points, no ASCII control chars). Empty strings are omitted. |
| `collections[].created_at` | integer | Unix epoch seconds. |
| `collections[].updated_at` | integer | Unix epoch seconds. |
| `collections[].published` | boolean | Whether this collection is currently published to the Worker. |
| `collections[].remote_id` | string | Server-assigned/confirmed collection ID (empty if unpublished). |
| `collections[].remote_updated_at` | integer | Last confirmed server `updated_at` (0 if unpublished). |
| `collections[].remote_likes` | integer | Last known server like count. |

For single-collection JSON export/import (QR / file / Web Companion), clients
emit `{ "schema_version": 1, "id", "title", "description", "author", "title_ids", "notes" }`.

### 1.3 `index.json` (Community Snapshot)

Served verbatim by `GET /v1/index.json` and mirrored to the GitLab Generic
Package Registry at `community-collections/latest/index.json`. Sorted by
`likes DESC, updated_at DESC, id ASC`.

```json
{
  "schema_version": 1,
  "generated_at": 1766123456,
  "collections": [
    {
      "id": "cozy-couch-coop-1a2b3c4d",
      "title": "Cozy Couch Co-op",
      "description": "Best local multiplayer games on one screen.",
      "author": "Player",
      "pubkey": "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
      "title_ids": [
        "0100000000010000",
        "01006a800016e000"
      ],
      "notes": {
        "0100000000010000": "Essential 3D platformer for Switch"
      },
      "likes": 42,
      "created_at": 1766120000,
      "updated_at": 1766123456
    }
  ]
}
```

---

## 2. Ed25519 Request Signing

Required on all mutating endpoints (`POST`, `PUT`, `DELETE`).

### 2.1 Headers

| Header | Format | Description |
| --- | --- | --- |
| `X-PubKey` | 64 lowercase hex chars | Raw 32-byte Ed25519 public key. |
| `X-Timestamp` | ASCII unsigned integer | Unix epoch seconds (digits only, e.g. `1766123456`). |
| `X-Signature` | 128 lowercase hex chars | Raw 64-byte Ed25519 signature. |

### 2.2 Canonical String to Sign

Encode as UTF-8 bytes and sign with Ed25519 (pure EdDSA / RFC 8032):

```text
METHOD + "\n" + PATH + "\n" + TIMESTAMP + "\n" + SHA256_HEX_LOWER(RAW_BODY)
```

- `METHOD`: uppercase HTTP verb (`POST`, `PUT`, `DELETE`).
- `PATH`: exact URL pathname without scheme, host, or query string (e.g. `/v1/collections`, `/v1/collections/cozy-couch-coop-1a2b3c4d`, `/v1/collections/cozy-couch-coop-1a2b3c4d/like`).
- `TIMESTAMP`: exact string placed in `X-Timestamp`.
- `SHA256_HEX_LOWER(RAW_BODY)`: lowercase hex SHA-256 of the exact raw request body bytes sent on the wire. For empty bodies (e.g. `DELETE`), this is `e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855`.

### 2.3 Clock Skew Recovery

The Worker accepts timestamps within **±900 seconds (±15 minutes)** of server time.
If `|server_time - client_timestamp| > 900`, the Worker rejects the request with
HTTP `401`:

```json
{
  "error": "clock_skew",
  "server_time": 1766123456
}
```

Clients (especially Switch consoles with drifted clocks) should compute
`offset = server_time - local_now`, re-sign using `local_now + offset`, and
retry the request once.

---

## 3. REST API Endpoints

All responses use `Content-Type: application/json; charset=utf-8` and CORS
headers (`Access-Control-Allow-Origin: *`, allowing `GET, POST, PUT, DELETE, OPTIONS`,
request headers `Content-Type, X-PubKey, X-Timestamp, X-Signature, If-None-Match`,
exposing `ETag`).

### 3.1 `GET /v1/health`

Health check and clock reference.

Response `200 OK`:
```json
{
  "ok": true,
  "service": "pipensx-collections",
  "version": 1,
  "server_time": 1766123456
}
```

### 3.2 `GET /v1/index.json`

Returns the full `index.json` snapshot.

- Cached at the edge via `caches.default` (short TTL: 60s) and invalidated on writes.
- Response headers: `ETag: "<sha256-prefix>"`, `Cache-Control: public, max-age=60, s-maxage=120`.
- Supports `If-None-Match`: returns `304 Not Modified` with empty body when matched.

### 3.3 `GET /v1/collections/:id`

Returns a single published collection object.

- `200 OK`: collection object (same shape as an entry in `index.json.collections`).
- `400 Bad Request`: `{ "error": "invalid_id", "message": "..." }`
- `404 Not Found`: `{ "error": "not_found" }`

### 3.4 `POST /v1/collections` (Signed)

Create or upsert a collection owned by `X-PubKey`.

Request body (JSON, max 32 KiB):
```json
{
  "id": "cozy-couch-coop-1a2b3c4d",
  "title": "Cozy Couch Co-op",
  "description": "Best local multiplayer games on one screen.",
  "author": "Player",
  "title_ids": ["0100000000010000", "01006a800016e000"],
  "notes": {
    "0100000000010000": "Essential 3D platformer for Switch"
  }
}
```

- `id` is optional. If omitted, the server generates a slug from `title` plus an 8-hex random suffix.
- `notes` is optional; keys must exist in `title_ids`. Empty values are omitted.
- If `title_ids` is omitted, clients may send `"items": [{ "title_id": "...", "note": "..." }]`, normalized server-side into `title_ids` + `notes`.
- If `id` already exists and belongs to `X-PubKey`, updates the record in place (`200 OK`, preserving `created_at` and `likes`).
- If `id` already exists and belongs to a different `pubkey`, returns `403 { "error": "forbidden" }`.
- If creating a new record and `X-PubKey` already owns 20 collections, returns `403 { "error": "limit_exceeded", "message": "..." }`.
- Returns `201 Created` on new collection with the full collection object.

### 3.5 `PUT /v1/collections/:id` (Signed, Owner-only)

Update an existing collection owned by `X-PubKey`.

Request body (JSON, max 32 KiB):
```json
{
  "title": "Cozy Couch Co-op (Updated)",
  "description": "Updated description.",
  "author": "Player",
  "title_ids": ["0100000000010000", "01006a800016e000"],
  "notes": {
    "0100000000010000": "Essential 3D platformer for Switch"
  }
}
```

- Accepts optional `"items": [{ "title_id": "...", "note": "..." }]` if `title_ids` is omitted.
- If `body.id` is present and differs from `:id`, returns `400 { "error": "id_mismatch" }`.
- `404 Not Found` if collection does not exist.
- `403 Forbidden` if `existing.pubkey !== X-PubKey`.
- `200 OK` with updated collection object.

### 3.6 `DELETE /v1/collections/:id` (Signed, Owner-only)

Delete a collection owned by `X-PubKey` and cascade-delete its likes.

- Empty body recommended (sign SHA-256 of raw bytes sent).
- `404 Not Found` if collection does not exist.
- `403 Forbidden` if `existing.pubkey !== X-PubKey`.
- `200 OK`: `{ "ok": true, "deleted": true, "id": "<id>" }`.

### 3.7 `POST /v1/collections/:id/like` (Signed, Idempotent)

Add a like from `X-PubKey` (enforced 1 pubkey = 1 like in D1 primary key).

- `404 Not Found` if collection does not exist.
- `200 OK`: `{ "id": "<id>", "likes": 42, "liked": true }`.

### 3.8 `DELETE /v1/collections/:id/like` (Signed, Idempotent)

Remove a like from `X-PubKey`.

- `404 Not Found` if collection does not exist.
- `200 OK`: `{ "id": "<id>", "likes": 41, "liked": false }`.

---

## 4. Validation, Limits & Error Codes

### 4.1 Field Constraints

| Field | Rule |
| --- | --- |
| `id` | `^[a-z0-9][a-z0-9_-]{2,63}$` (3..64 chars). |
| `title` | Trimmed, 3..64 Unicode code points, no ASCII control characters. |
| `description` | Trimmed, 0..280 Unicode code points, no control chars except `\n`. |
| `author` | Trimmed, 1..32 Unicode code points, no ASCII control characters. |
| `title_ids` | Array of 1..150 strings, each strictly `^[0-9a-f]{16}$` (lowercase hex). Deduplicated server-side preserving order. |
| `notes` | Optional object mapping lowercase 16-hex `title_id` (must exist in `title_ids`) → trimmed UTF-8 string (1..120 Unicode code points, no ASCII control characters). Empty strings are omitted/ignored. Always returned as `{}` when empty. |
| `items` | Optional write-only alias when `title_ids` is omitted: array of 1..150 `{ "title_id", "note"? }` objects, normalized into `title_ids` + `notes`. |
| Request body | Max 32,768 bytes (32 KiB). |
| Forbidden strings | Case-insensitive check on `title`, `description`, `author`, and all `notes` values: rejects `http://`, `https://`, `magnet:`, `ftp://`, and `.nsp`, `.xci`, `.nsz`, `.xcz`, `.torrent` file extensions. |

### 4.2 Quotas & Rate Limits

- Max **20 collections** per `pubkey`.
- Max **150 `title_ids`** per collection.
- Lightweight D1 fixed-window rate limits (client IP hashed with SHA-256, never stored raw):
  - Collection writes (`POST`/`PUT`/`DELETE /v1/collections*`): **20 / hour** per `pubkey`, **60 / hour** per IP hash.
  - Like writes (`POST`/`DELETE /v1/collections/:id/like`): **120 / hour** per `pubkey`, **240 / hour** per IP hash.

### 4.3 Standard Error Responses

| HTTP | `error` | Meaning |
| --- | --- | --- |
| `400` | `invalid_json`, `invalid_id`, `id_mismatch`, `invalid_title`, `invalid_description`, `invalid_author`, `invalid_title_ids`, `invalid_title_id`, `invalid_notes`, `invalid_note`, `forbidden_content`, `body_too_large` | Malformed request or content policy violation. |
| `401` | `missing_auth`, `invalid_pubkey`, `invalid_timestamp`, `invalid_signature`, `clock_skew` | Missing/invalid Ed25519 auth or timestamp outside ±900s (`clock_skew` includes `server_time`). |
| `403` | `forbidden`, `limit_exceeded` | Not the collection owner, or 20-collection quota reached. |
| `404` | `not_found` | Route or collection ID does not exist. |
| `405` | `method_not_allowed` | Unsupported HTTP verb. |
| `429` | `rate_limited` | Rate limit hit (includes `retry_after` and `Retry-After` header). |
| `500` | `internal_error` | Unexpected server/D1 error. |

---

## 5. Static Mirror (`scripts/mirror_collections.py`)

`scripts/mirror_collections.py` downloads `https://pipensx-collections.i3sey.workers.dev/v1/index.json`,
validates the schema and metadata-only safety rules (rejects URLs, magnets,
invalid Title IDs, oversized payloads), and publishes `index.json` to the public
GitLab Generic Package Registry:

```text
https://gitlab.com/api/v4/projects/88330126/packages/generic/community-collections/latest/index.json
```

Skips upload when the remote `index.json` already has identical `collections`
(ignoring `generated_at` drift). Uses `CI_JOB_TOKEN` in CI or `glab` locally.
