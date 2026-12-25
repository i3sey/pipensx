const SERVICE_NAME = "pipensx-collections";
const API_VERSION = 1;
const SCHEMA_VERSION = 1;

const MAX_BODY_BYTES = 32 * 1024;
const CLOCK_SKEW_SEC = 900; // ±15 minutes
export const MAX_COLLECTIONS_PER_PUBKEY = 5;
export const MAX_INDEX_COLLECTIONS = 1000;
export const MAX_INDEX_BYTES = 3500 * 1024;
const MAX_TITLE_IDS = 150;
const MAX_NOTE_LEN = 120;
const INDEX_CACHE_TTL_SEC = 60;
export const INDEX_S_MAXAGE_SEC = 600;
const RATE_WINDOW_SEC = 3600;

export const AUTO_HIDE_REPORT_THRESHOLD = 5;
const REPORT_REASONS = new Set(["spam", "offensive", "links", "broken"]);

export const RATE_LIMITS = {
  write: { pubkey: 10, ip: 10 },
  like: { pubkey: 120, ip: 240 },
  report: { pubkey: 10, ip: 20 },
  search: { ip: 60 },
};

const HEX64_RE = /^[0-9a-f]{64}$/;
const HEX128_RE = /^[0-9a-f]{128}$/;
const TITLE_ID_RE = /^[0-9a-f]{16}$/;
const ZERO_TITLE_ID = "0000000000000000";
const COLLECTION_ID_RE = /^[a-z0-9][a-z0-9_-]{2,63}$/;
const TIMESTAMP_RE = /^\d{1,12}$/;
const RESERVED_AUTHORS = new Set([
  "pipensx",
  "admin",
  "administrator",
  "moderator",
  "mod",
  "official",
  "system",
  "support",
  "langegen",
]);
const SUMMARY_PREVIEW_COUNT = 6;
const DEFAULT_PAGE_LIMIT = 50;
const MAX_PAGE_LIMIT = 100;

const FORBIDDEN_PROTOCOL_RE = /(?:https?:\/\/|ftp:\/\/|magnet:)/i;
const FORBIDDEN_EXT_RE = /\.(?:nsp|xci|nsz|xcz|torrent)(?:$|[\s/\\?#.,;:!?)}\]"'])/i;
const CTRL_STRICT_RE = /[\u0000-\u001f\u007f]/;
const CTRL_ALLOW_NEWLINE_RE = /[\u0000-\u0009\u000b-\u001f\u007f]/;

const CORS_HEADERS = {
  "Access-Control-Allow-Origin": "*",
  "Access-Control-Allow-Methods": "GET, HEAD, POST, PUT, DELETE, OPTIONS",
  "Access-Control-Allow-Headers": "Content-Type, X-PubKey, X-Timestamp, X-Signature, If-None-Match",
  "Access-Control-Expose-Headers": "ETag",
};

const encoder = new TextEncoder();
const decoder = new TextDecoder("utf-8", { fatal: true });

function jsonResponse(body, status = 200, extraHeaders = {}) {
  return new Response(JSON.stringify(body), {
    status,
    headers: {
      "Content-Type": "application/json; charset=utf-8",
      ...CORS_HEADERS,
      ...extraHeaders,
    },
  });
}

function errorResponse(code, status, message, extra = {}, extraHeaders = {}) {
  const body = { error: code };
  if (message) body.message = message;
  Object.assign(body, extra);
  return jsonResponse(body, status, extraHeaders);
}

function bytesToHex(bytes) {
  let out = "";
  for (let i = 0; i < bytes.length; i++) {
    out += bytes[i].toString(16).padStart(2, "0");
  }
  return out;
}

function hexToBytes(hex) {
  const out = new Uint8Array(hex.length / 2);
  for (let i = 0; i < out.length; i++) {
    out[i] = parseInt(hex.slice(i * 2, i * 2 + 2), 16);
  }
  return out;
}

export async function sha256Hex(bytes) {
  const digest = await crypto.subtle.digest("SHA-256", bytes);
  return bytesToHex(new Uint8Array(digest));
}

export function canonicalString(method, path, timestamp, bodySha256Hex) {
  return `${method.toUpperCase()}\n${path}\n${timestamp}\n${bodySha256Hex}`;
}

export function containsForbiddenContent(text) {
  return FORBIDDEN_PROTOCOL_RE.test(text) || FORBIDDEN_EXT_RE.test(text);
}

function codePointLength(str) {
  return [...str].length;
}

export function slugifyTitle(title) {
  const ascii = title
    .toLowerCase()
    .replace(/[^a-z0-9]+/g, "-")
    .replace(/^-+|-+$/g, "")
    .slice(0, 50)
    .replace(/-+$/g, "");
  return ascii.length >= 3 ? ascii : "col";
}

export function isValidTitleId(value) {
  return typeof value === "string" && TITLE_ID_RE.test(value) && value !== ZERO_TITLE_ID;
}

export function normalizeIpForRateLimit(rawIp) {
  const ip = typeof rawIp === "string" ? rawIp.trim().toLowerCase() : "";
  if (!ip) return "unknown";
  // Strip IPv4-mapped IPv6 prefix if present
  if (ip.startsWith("::ffff:") && ip.includes(".")) {
    return ip.slice(7);
  }
  if (!ip.includes(":")) {
    return ip;
  }
  // Normalize IPv6 to /64 prefix so rotating host bits within one /64 shares a bucket
  const zoneIdx = ip.indexOf("%");
  const clean = zoneIdx >= 0 ? ip.slice(0, zoneIdx) : ip;
  const parts = clean.split("::");
  if (parts.length > 2) return clean;
  const left = parts[0] ? parts[0].split(":").filter(Boolean) : [];
  const right = parts.length === 2 && parts[1] ? parts[1].split(":").filter(Boolean) : [];
  const missing = 8 - (left.length + right.length);
  if (missing < 0 || (parts.length === 1 && missing !== 0)) return clean;
  const full = [
    ...left,
    ...new Array(parts.length === 2 ? missing : 0).fill("0"),
    ...right,
  ];
  if (full.length !== 8) return clean;
  return `${full.slice(0, 4).map((g) => g.padStart(4, "0")).join(":")}::/64`;
}

function getOfficialPubkeys(env) {
  const raw = env && typeof env.OFFICIAL_PUBKEYS === "string" ? env.OFFICIAL_PUBKEYS : "";
  if (!raw) return [];
  const seen = new Set();
  const out = [];
  for (const part of raw.split(",")) {
    const pk = part.trim().toLowerCase();
    if (pk && !seen.has(pk)) {
      seen.add(pk);
      out.push(pk);
    }
  }
  return out;
}

function isOfficialPubkey(pubkey, env) {
  return getOfficialPubkeys(env).includes(pubkey);
}

function isReservedAuthor(author) {
  const normalized = author.trim().toLowerCase().replace(/[\s._-]+/g, "");
  return RESERVED_AUTHORS.has(normalized);
}

function formatSummaryRow(row) {
  const full = formatCollectionRow(row);
  return {
    id: full.id,
    title: full.title,
    description: full.description,
    author: full.author,
    pubkey: full.pubkey,
    item_count: full.title_ids.length,
    notes_count: Object.keys(full.notes).length,
    preview_title_ids: full.title_ids.slice(0, SUMMARY_PREVIEW_COUNT),
    likes: full.likes,
    created_at: full.created_at,
    updated_at: full.updated_at,
  };
}

function generateCollectionId(title) {
  const rand = new Uint8Array(4);
  crypto.getRandomValues(rand);
  return `${slugifyTitle(title)}-${bytesToHex(rand)}`;
}

function formatCollectionRow(row) {
  let titleIds = [];
  try {
    const parsed = JSON.parse(row.title_ids_json);
    if (Array.isArray(parsed)) titleIds = parsed;
  } catch {
    titleIds = [];
  }
  const titleIdSet = new Set(titleIds);
  const notes = {};
  if (typeof row.notes_json === "string" && row.notes_json.length > 0) {
    try {
      const parsedNotes = JSON.parse(row.notes_json);
      if (parsedNotes && typeof parsedNotes === "object" && !Array.isArray(parsedNotes)) {
        for (const [k, v] of Object.entries(parsedNotes)) {
          if (titleIdSet.has(k) && typeof v === "string") {
            const trimmed = v.trim();
            if (trimmed.length > 0) notes[k] = trimmed;
          }
        }
      }
    } catch {
      // leave notes empty
    }
  }
  return {
    id: row.id,
    title: row.title,
    description: row.description,
    author: row.author,
    pubkey: row.pubkey,
    title_ids: titleIds,
    notes,
    likes: Number(row.likes_count || 0),
    created_at: Number(row.created_at),
    updated_at: Number(row.updated_at),
  };
}

function validateNoteText(rawNote) {
  if (typeof rawNote !== "string") {
    return { error: "invalid_note", message: "Each note must be a string." };
  }
  const note = rawNote.trim();
  if (note.length === 0) {
    return { value: "" };
  }
  const noteLen = codePointLength(note);
  if (noteLen > MAX_NOTE_LEN || CTRL_STRICT_RE.test(note)) {
    return { error: "invalid_note", message: `Each note must be 1..${MAX_NOTE_LEN} printable characters.` };
  }
  if (containsForbiddenContent(note)) {
    return {
      error: "forbidden_content",
      message: "URLs, magnet links, and ROM/torrent file extensions are not allowed.",
    };
  }
  return { value: note };
}

export function validateCollectionPayload(payload, { requireId = false, expectedId = null } = {}) {
  if (!payload || typeof payload !== "object" || Array.isArray(payload)) {
    return { error: "invalid_json", message: "Request body must be a JSON object." };
  }

  let id = null;
  if (payload.id !== undefined && payload.id !== null && payload.id !== "") {
    if (typeof payload.id !== "string" || !COLLECTION_ID_RE.test(payload.id)) {
      return { error: "invalid_id", message: "Collection id must match ^[a-z0-9][a-z0-9_-]{2,63}$." };
    }
    if (expectedId && payload.id !== expectedId) {
      return { error: "id_mismatch", message: "Body id must match path id." };
    }
    id = payload.id;
  } else if (requireId) {
    id = expectedId;
  }

  if (typeof payload.title !== "string") {
    return { error: "invalid_title", message: "title is required and must be a string." };
  }
  const title = payload.title.trim();
  const titleLen = codePointLength(title);
  if (titleLen < 3 || titleLen > 64 || CTRL_STRICT_RE.test(title)) {
    return { error: "invalid_title", message: "title must be 3..64 printable characters." };
  }

  let description = "";
  if (payload.description !== undefined && payload.description !== null) {
    if (typeof payload.description !== "string") {
      return { error: "invalid_description", message: "description must be a string." };
    }
    description = payload.description.replace(/\r\n?/g, "\n").trim();
    const descLen = codePointLength(description);
    if (descLen > 280 || CTRL_ALLOW_NEWLINE_RE.test(description)) {
      return { error: "invalid_description", message: "description must be 0..280 printable characters." };
    }
  }

  if (typeof payload.author !== "string") {
    return { error: "invalid_author", message: "author is required and must be a string." };
  }
  const author = payload.author.trim();
  const authorLen = codePointLength(author);
  if (authorLen < 1 || authorLen > 32 || CTRL_STRICT_RE.test(author)) {
    return { error: "invalid_author", message: "author must be 1..32 printable characters." };
  }

  if (containsForbiddenContent(title) || containsForbiddenContent(description) || containsForbiddenContent(author)) {
    return {
      error: "forbidden_content",
      message: "URLs, magnet links, and ROM/torrent file extensions are not allowed.",
    };
  }

  const seen = new Set();
  const titleIds = [];
  const notes = {};

  if (payload.title_ids !== undefined) {
    if (!Array.isArray(payload.title_ids) || payload.title_ids.length < 1 || payload.title_ids.length > MAX_TITLE_IDS) {
      return {
        error: "invalid_title_ids",
        message: `title_ids must be an array of 1..${MAX_TITLE_IDS} lowercase 16-hex Title IDs.`,
      };
    }
    for (const rawId of payload.title_ids) {
      if (!isValidTitleId(rawId)) {
        return {
          error: "invalid_title_id",
          message: "Every Title ID must be 16 non-zero lowercase hexadecimal characters.",
        };
      }
      if (!seen.has(rawId)) {
        seen.add(rawId);
        titleIds.push(rawId);
      }
    }
  } else if (payload.items !== undefined) {
    if (!Array.isArray(payload.items) || payload.items.length < 1 || payload.items.length > MAX_TITLE_IDS) {
      return {
        error: "invalid_title_ids",
        message: `items must be an array of 1..${MAX_TITLE_IDS} entries with lowercase 16-hex title_id.`,
      };
    }
    for (const item of payload.items) {
      if (!item || typeof item !== "object" || Array.isArray(item)) {
        return {
          error: "invalid_title_ids",
          message: "Each entry in items must be an object with title_id.",
        };
      }
      const rawId = item.title_id;
      if (!isValidTitleId(rawId)) {
        return {
          error: "invalid_title_id",
          message: "Every Title ID must be 16 non-zero lowercase hexadecimal characters.",
        };
      }
      if (!seen.has(rawId)) {
        seen.add(rawId);
        titleIds.push(rawId);
      }
      if (item.note !== undefined && item.note !== null) {
        const checkedNote = validateNoteText(item.note);
        if (checkedNote.error) return checkedNote;
        if (checkedNote.value.length > 0) {
          notes[rawId] = checkedNote.value;
        }
      }
    }
  } else {
    return {
      error: "invalid_title_ids",
      message: `title_ids must be an array of 1..${MAX_TITLE_IDS} lowercase 16-hex Title IDs.`,
    };
  }

  if (payload.notes !== undefined && payload.notes !== null) {
    if (typeof payload.notes !== "object" || Array.isArray(payload.notes)) {
      return { error: "invalid_notes", message: "notes must be a JSON object mapping title_id to text." };
    }
    for (const [rawId, rawNote] of Object.entries(payload.notes)) {
      if (!isValidTitleId(rawId)) {
        return {
          error: "invalid_notes",
          message: "notes keys must be 16 non-zero lowercase hexadecimal Title IDs.",
        };
      }
      if (!seen.has(rawId)) {
        return {
          error: "invalid_notes",
          message: "notes keys must exist in title_ids.",
        };
      }
      const checkedNote = validateNoteText(rawNote);
      if (checkedNote.error) return checkedNote;
      if (checkedNote.value.length > 0) {
        notes[rawId] = checkedNote.value;
      } else {
        delete notes[rawId];
      }
    }
  }

  return {
    value: {
      id,
      title,
      description,
      author,
      title_ids: titleIds,
      notes,
    },
  };
}

async function readRawBody(request) {
  const contentLength = request.headers.get("Content-Length");
  if (contentLength !== null) {
    const parsed = Number(contentLength);
    if (Number.isFinite(parsed) && parsed > MAX_BODY_BYTES) {
      return { error: "body_too_large" };
    }
  }
  const buf = await request.arrayBuffer();
  if (buf.byteLength > MAX_BODY_BYTES) {
    return { error: "body_too_large" };
  }
  return { bytes: new Uint8Array(buf) };
}

export async function verifySignedRequest(request, path, rawBytes, nowSec) {
  const pubkey = request.headers.get("X-PubKey");
  const timestampStr = request.headers.get("X-Timestamp");
  const signature = request.headers.get("X-Signature");

  if (!pubkey || !timestampStr || !signature) {
    return { status: 401, error: "missing_auth", message: "Missing X-PubKey, X-Timestamp, or X-Signature header." };
  }
  if (!HEX64_RE.test(pubkey)) {
    return { status: 401, error: "invalid_pubkey", message: "X-PubKey must be 64 lowercase hex characters." };
  }
  if (!TIMESTAMP_RE.test(timestampStr)) {
    return { status: 401, error: "invalid_timestamp", message: "X-Timestamp must be Unix seconds." };
  }
  if (!HEX128_RE.test(signature)) {
    return { status: 401, error: "invalid_signature", message: "X-Signature must be 128 lowercase hex characters." };
  }

  const timestamp = Number(timestampStr);
  if (Math.abs(nowSec - timestamp) > CLOCK_SKEW_SEC) {
    return {
      status: 401,
      error: "clock_skew",
      message: "Request timestamp is outside the ±15 minute window.",
      extra: { server_time: nowSec },
    };
  }

  const bodyHash = await sha256Hex(rawBytes);
  const message = canonicalString(request.method, path, timestampStr, bodyHash);

  let ok = false;
  try {
    const key = await crypto.subtle.importKey(
      "raw",
      hexToBytes(pubkey),
      { name: "Ed25519" },
      false,
      ["verify"]
    );
    ok = await crypto.subtle.verify(
      "Ed25519",
      key,
      hexToBytes(signature),
      encoder.encode(message)
    );
  } catch {
    ok = false;
  }

  if (!ok) {
    return { status: 401, error: "invalid_signature", message: "Ed25519 signature verification failed." };
  }

  return { pubkey };
}

async function consumeRateLimit(db, key, limit, nowSec) {
  const expiredBefore = nowSec - RATE_WINDOW_SEC;
  const row = await db
    .prepare(
      `INSERT INTO rate_limits (bucket_key, window_start, count)
       VALUES (?1, ?2, 1)
       ON CONFLICT(bucket_key) DO UPDATE SET
         count = CASE WHEN window_start <= ?3 THEN 1 ELSE count + 1 END,
         window_start = CASE WHEN window_start <= ?3 THEN ?2 ELSE window_start END
       RETURNING window_start, count`
    )
    .bind(key, nowSec, expiredBefore)
    .first();

  if (!row) return { allowed: true, retryAfter: 0 };
  const count = Number(row.count);
  const windowStart = Number(row.window_start);
  if (count > limit) {
    const retryAfter = Math.max(1, windowStart + RATE_WINDOW_SEC - nowSec);
    return { allowed: false, retryAfter };
  }
  return { allowed: true, retryAfter: 0 };
}

async function enforceIpRateLimit(request, env, kind, nowSec, ctx) {
  const db = env.DB;
  const limits = RATE_LIMITS[kind];
  const rawIp = request.headers.get("CF-Connecting-IP") || request.headers.get("X-Forwarded-For") || "unknown";
  const normalizedIp = normalizeIpForRateLimit(rawIp);
  const pepper = typeof env.IP_HASH_PEPPER === "string" ? env.IP_HASH_PEPPER : "";
  const ipHash = (await sha256Hex(encoder.encode(`${pepper}:${normalizedIp}`))).slice(0, 16);
  const ipCheck = await consumeRateLimit(db, `ip:${ipHash}:${kind}`, limits.ip, nowSec);
  if (!ipCheck.allowed) return ipCheck;

  if (Math.random() < 0.02) {
    const cleanup = db
      .prepare("DELETE FROM rate_limits WHERE window_start <= ?1")
      .bind(nowSec - RATE_WINDOW_SEC)
      .run()
      .catch(() => {});
    if (ctx && typeof ctx.waitUntil === "function") {
      ctx.waitUntil(cleanup);
    }
  }
  return { allowed: true, retryAfter: 0 };
}

async function enforceRateLimits(request, env, pubkey, kind, nowSec, ctx) {
  const db = env.DB;
  const limits = RATE_LIMITS[kind];
  const pkCheck = await consumeRateLimit(db, `pk:${pubkey}:${kind}`, limits.pubkey, nowSec);
  if (!pkCheck.allowed) return pkCheck;
  return await enforceIpRateLimit(request, env, kind, nowSec, ctx);
}

async function isPubkeyBanned(db, pubkey) {
  const row = await db
    .prepare("SELECT pubkey FROM banned_pubkeys WHERE pubkey = ?1")
    .bind(pubkey)
    .first();
  return Boolean(row);
}

function getCacheKeyForPath(requestUrl, targetPath) {
  const cacheUrl = new URL(targetPath, requestUrl);
  return new Request(cacheUrl.toString(), { method: "GET" });
}

function purgeIndexCache(requestUrl, ctx, cacheOverride) {
  const cache = cacheOverride !== undefined ? cacheOverride : globalThis.caches?.default;
  if (!cache) return;
  const p1 = cache.delete(getCacheKeyForPath(requestUrl, "/v1/index.json")).catch(() => {});
  const p2 = cache.delete(getCacheKeyForPath(requestUrl, "/v1/index_summary.json")).catch(() => {});
  if (ctx && typeof ctx.waitUntil === "function") {
    ctx.waitUntil(Promise.all([p1, p2]));
  }
}

function etagMatches(ifNoneMatch, etag) {
  if (!ifNoneMatch || !etag) return false;
  if (ifNoneMatch.trim() === "*") return true;
  return ifNoneMatch
    .split(",")
    .map((part) => part.trim())
    .some((part) => part === etag || part === `W/${etag}`);
}

async function handleGetIndex(request, env, ctx, nowSec, cacheOverride, { summary = false, headOnly = false } = {}) {
  const cache = cacheOverride !== undefined ? cacheOverride : globalThis.caches?.default;
  const cachePath = summary ? "/v1/index_summary.json" : "/v1/index.json";
  const cacheKey = getCacheKeyForPath(request.url, cachePath);
  const ifNoneMatch = request.headers.get("If-None-Match");

  if (cache) {
    const cached = await cache.match(cacheKey);
    if (cached) {
      const etag = cached.headers.get("ETag");
      if (etagMatches(ifNoneMatch, etag)) {
        return new Response(null, {
          status: 304,
          headers: {
            ETag: etag,
            "Cache-Control": `public, max-age=${INDEX_CACHE_TTL_SEC}, s-maxage=${INDEX_S_MAXAGE_SEC}`,
            ...CORS_HEADERS,
          },
        });
      }
      const headers = new Headers(cached.headers);
      for (const [k, v] of Object.entries(CORS_HEADERS)) {
        headers.set(k, v);
      }
      return new Response(headOnly ? null : cached.body, { status: 200, headers });
    }
  }

  const officialPubkeys = getOfficialPubkeys(env);
  let querySql;
  let bindParams;
  if (officialPubkeys.length > 0) {
    const placeholders = officialPubkeys.map((_, idx) => `?${idx + 1}`).join(", ");
    const limitParam = `?${officialPubkeys.length + 1}`;
    querySql = `SELECT c.id, c.pubkey, c.title, c.description, c.author, c.title_ids_json, c.notes_json,
                       c.likes_count, c.created_at, c.updated_at
                FROM collections c
                LEFT JOIN banned_pubkeys b ON b.pubkey = c.pubkey
                WHERE c.hidden = 0 AND b.pubkey IS NULL
                ORDER BY CASE WHEN c.pubkey IN (${placeholders}) THEN 0 ELSE 1 END ASC,
                         c.likes_count DESC, c.updated_at DESC, c.id ASC
                LIMIT ${limitParam}`;
    bindParams = [...officialPubkeys, MAX_INDEX_COLLECTIONS];
  } else {
    querySql = `SELECT c.id, c.pubkey, c.title, c.description, c.author, c.title_ids_json, c.notes_json,
                       c.likes_count, c.created_at, c.updated_at
                FROM collections c
                LEFT JOIN banned_pubkeys b ON b.pubkey = c.pubkey
                WHERE c.hidden = 0 AND b.pubkey IS NULL
                ORDER BY c.likes_count DESC, c.updated_at DESC, c.id ASC
                LIMIT ?1`;
    bindParams = [MAX_INDEX_COLLECTIONS];
  }

  const result = await env.DB.prepare(querySql).bind(...bindParams).all();

  const rows = result.results || [];
  const formatted = summary ? rows.map(formatSummaryRow) : rows.map(formatCollectionRow);

  // Enforce strict serialized byte budget (MAX_INDEX_BYTES < 4 MiB client/mirror ceiling).
  // Official pubkeys are already ordered first, so breaking once the budget is reached
  // trims tail non-official entries first while keeping ranking deterministic.
  const prefix = `{"schema_version":${SCHEMA_VERSION},"generated_at":${nowSec},"collections":[`;
  const suffix = `]}`;
  let totalBytes = encoder.encode(prefix).byteLength + encoder.encode(suffix).byteLength;
  const serializedItems = [];
  for (const item of formatted) {
    const itemJson = JSON.stringify(item);
    const itemBytes = encoder.encode(itemJson).byteLength;
    const sepBytes = serializedItems.length > 0 ? 1 : 0;
    if (totalBytes + sepBytes + itemBytes > MAX_INDEX_BYTES) {
      break;
    }
    serializedItems.push(itemJson);
    totalBytes += sepBytes + itemBytes;
  }

  const payload = `${prefix}${serializedItems.join(",")}${suffix}`;

  const payloadBytes = encoder.encode(payload);
  const etag = `"${(await sha256Hex(payloadBytes)).slice(0, 32)}"`;
  const headers = {
    "Content-Type": "application/json; charset=utf-8",
    ETag: etag,
    "Cache-Control": `public, max-age=${INDEX_CACHE_TTL_SEC}, s-maxage=${INDEX_S_MAXAGE_SEC}`,
    ...CORS_HEADERS,
  };

  if (cache) {
    const cacheResp = new Response(payload, { status: 200, headers });
    const putPromise = cache.put(cacheKey, cacheResp).catch(() => {});
    if (ctx && typeof ctx.waitUntil === "function") {
      ctx.waitUntil(putPromise);
    }
  }

  // Optional static snapshot offload to R2 when SNAPSHOT_BUCKET binding is configured
  if (env.SNAPSHOT_BUCKET && typeof env.SNAPSHOT_BUCKET.put === "function") {
    const r2Key = summary ? "v1/index_summary.json" : "v1/index.json";
    const r2Promise = env.SNAPSHOT_BUCKET
      .put(r2Key, payload, {
        httpMetadata: {
          contentType: "application/json; charset=utf-8",
          cacheControl: `public, max-age=${INDEX_CACHE_TTL_SEC}, s-maxage=${INDEX_S_MAXAGE_SEC}`,
        },
      })
      .catch(() => {});
    if (ctx && typeof ctx.waitUntil === "function") {
      ctx.waitUntil(r2Promise);
    }
  }

  if (etagMatches(ifNoneMatch, etag)) {
    return new Response(null, { status: 304, headers });
  }

  return new Response(headOnly ? null : payload, { status: 200, headers });
}

async function handleListCollections(request, env, ctx, nowSec, cacheOverride) {
  const url = new URL(request.url);
  const rawSort = (url.searchParams.get("sort") || "popular").toLowerCase();
  const sort = rawSort === "new" ? "new" : "popular";
  const rawOffset = Number.parseInt(url.searchParams.get("offset") || "0", 10);
  const rawLimit = Number.parseInt(url.searchParams.get("limit") || String(DEFAULT_PAGE_LIMIT), 10);
  const offset = Number.isFinite(rawOffset) && rawOffset > 0
    ? Math.min(MAX_INDEX_COLLECTIONS, rawOffset)
    : 0;
  const limit = Number.isFinite(rawLimit)
    ? Math.max(1, Math.min(MAX_PAGE_LIMIT, rawLimit))
    : DEFAULT_PAGE_LIMIT;
  const q = (url.searchParams.get("q") || "").trim().slice(0, 64);

  const cache = cacheOverride !== undefined ? cacheOverride : globalThis.caches?.default;
  const cacheUrl = new URL("/v1/collections", request.url);
  cacheUrl.searchParams.set("sort", sort);
  cacheUrl.searchParams.set("offset", String(offset));
  cacheUrl.searchParams.set("limit", String(limit));
  if (q.length > 0) cacheUrl.searchParams.set("q", q.toLowerCase());
  const cacheKey = new Request(cacheUrl.toString(), { method: "GET" });

  if (cache) {
    const cached = await cache.match(cacheKey);
    if (cached) {
      const headers = new Headers(cached.headers);
      for (const [k, v] of Object.entries(CORS_HEADERS)) {
        headers.set(k, v);
      }
      return new Response(cached.body, { status: 200, headers });
    }
  }

  // Guard D1 free-tier read quota against uncached LIKE-scan storms.
  if (q.length > 0) {
    const rl = await enforceIpRateLimit(request, env, "search", nowSec, ctx);
    if (!rl.allowed) {
      return errorResponse(
        "rate_limited",
        429,
        "Too many search requests. Please retry later.",
        { retry_after: rl.retryAfter },
        { "Retry-After": String(rl.retryAfter) }
      );
    }
  }

  const orderClause =
    sort === "new"
      ? "ORDER BY c.updated_at DESC, c.likes_count DESC, c.id ASC"
      : "ORDER BY c.likes_count DESC, c.updated_at DESC, c.id ASC";

  let whereClause = "WHERE c.hidden = 0 AND b.pubkey IS NULL";
  const bindParams = [];
  if (q.length > 0) {
    const escaped = q.replace(/[\\%_]/g, "\\$&");
    whereClause +=
      " AND (LOWER(c.title) LIKE LOWER(?) ESCAPE '\\' OR LOWER(c.description) LIKE LOWER(?) ESCAPE '\\' OR LOWER(c.author) LIKE LOWER(?) ESCAPE '\\')";
    const pat = `%${escaped}%`;
    bindParams.push(pat, pat, pat);
  }

  const totalRow = await env.DB
    .prepare(
      `SELECT COUNT(*) AS cnt
       FROM collections c
       LEFT JOIN banned_pubkeys b ON b.pubkey = c.pubkey
       ${whereClause}`
    )
    .bind(...bindParams)
    .first();

  const rowsResult = await env.DB
    .prepare(
      `SELECT c.id, c.pubkey, c.title, c.description, c.author, c.title_ids_json, c.notes_json,
              c.likes_count, c.created_at, c.updated_at
       FROM collections c
       LEFT JOIN banned_pubkeys b ON b.pubkey = c.pubkey
       ${whereClause}
       ${orderClause}
       LIMIT ? OFFSET ?`
    )
    .bind(...bindParams, limit, offset)
    .all();

  const payload = JSON.stringify({
    schema_version: SCHEMA_VERSION,
    total: Number(totalRow?.cnt || 0),
    offset,
    limit,
    sort,
    collections: (rowsResult.results || []).map(formatSummaryRow),
  });
  const headers = {
    "Content-Type": "application/json; charset=utf-8",
    "Cache-Control": "public, max-age=60, s-maxage=120",
    ...CORS_HEADERS,
  };
  if (cache) {
    const putPromise = cache.put(cacheKey, new Response(payload, { status: 200, headers })).catch(() => {});
    if (ctx && typeof ctx.waitUntil === "function") {
      ctx.waitUntil(putPromise);
    }
  }
  return new Response(payload, { status: 200, headers });
}

async function handleGetCollection(db, id) {
  if (!COLLECTION_ID_RE.test(id)) {
    return errorResponse("invalid_id", 400, "Collection id must match ^[a-z0-9][a-z0-9_-]{2,63}$.");
  }
  const row = await db
    .prepare(
      `SELECT c.id, c.pubkey, c.title, c.description, c.author, c.title_ids_json, c.notes_json,
              c.likes_count, c.created_at, c.updated_at
       FROM collections c
       LEFT JOIN banned_pubkeys b ON b.pubkey = c.pubkey
       WHERE c.id = ?1 AND c.hidden = 0 AND b.pubkey IS NULL`
    )
    .bind(id)
    .first();
  if (!row) {
    return errorResponse("not_found", 404, "Collection not found.");
  }
  return jsonResponse(formatCollectionRow(row), 200, {
    "Cache-Control": "public, max-age=60, s-maxage=120",
  });
}

function parseJsonBody(rawBytes) {
  let text;
  try {
    text = decoder.decode(rawBytes);
  } catch {
    return { error: "invalid_json", message: "Request body must be valid UTF-8." };
  }
  try {
    return { data: JSON.parse(text) };
  } catch {
    return { error: "invalid_json", message: "Request body must be valid JSON." };
  }
}

async function handlePostCollection(request, env, ctx, path, nowSec, cacheOverride) {
  const bodyRead = await readRawBody(request);
  if (bodyRead.error) {
    return errorResponse(bodyRead.error, 400, `Request body exceeds ${MAX_BODY_BYTES} bytes.`);
  }

  const auth = await verifySignedRequest(request, path, bodyRead.bytes, nowSec);
  if (auth.error) {
    return errorResponse(auth.error, auth.status, auth.message, auth.extra);
  }

  if (await isPubkeyBanned(env.DB, auth.pubkey)) {
    return errorResponse("banned", 403, "This identity is banned from publishing.");
  }

  const rl = await enforceRateLimits(request, env, auth.pubkey, "write", nowSec, ctx);
  if (!rl.allowed) {
    return errorResponse(
      "rate_limited",
      429,
      "Too many collection writes. Please retry later.",
      { retry_after: rl.retryAfter },
      { "Retry-After": String(rl.retryAfter) }
    );
  }

  const parsed = parseJsonBody(bodyRead.bytes);
  if (parsed.error) {
    return errorResponse(parsed.error, 400, parsed.message);
  }

  const validated = validateCollectionPayload(parsed.data);
  if (validated.error) {
    return errorResponse(validated.error, 400, validated.message);
  }

  const data = validated.value;
  if (isReservedAuthor(data.author) && !isOfficialPubkey(auth.pubkey, env)) {
    return errorResponse("reserved_author", 403, "This author name is reserved.");
  }

  const titleIdsJson = JSON.stringify(data.title_ids);
  const notesJson = JSON.stringify(data.notes);

  let id = data.id;
  if (id) {
    const existing = await env.DB
      .prepare(
        `SELECT id, pubkey, likes_count, created_at FROM collections WHERE id = ?1`
      )
      .bind(id)
      .first();

    if (existing) {
      if (existing.pubkey !== auth.pubkey) {
        return errorResponse("forbidden", 403, "You do not own this collection.");
      }
      await env.DB
        .prepare(
          `UPDATE collections
           SET title = ?1, description = ?2, author = ?3, title_ids_json = ?4, notes_json = ?5, updated_at = ?6
           WHERE id = ?7 AND pubkey = ?8`
        )
        .bind(data.title, data.description, data.author, titleIdsJson, notesJson, nowSec, id, auth.pubkey)
        .run();

      purgeIndexCache(request.url, ctx, cacheOverride);
      return jsonResponse(
        {
          id,
          title: data.title,
          description: data.description,
          author: data.author,
          pubkey: auth.pubkey,
          title_ids: data.title_ids,
          notes: data.notes,
          likes: Number(existing.likes_count || 0),
          created_at: Number(existing.created_at),
          updated_at: nowSec,
        },
        200
      );
    }
  } else {
    for (let attempt = 0; attempt < 3; attempt++) {
      const candidate = generateCollectionId(data.title);
      const clash = await env.DB
        .prepare("SELECT id FROM collections WHERE id = ?1")
        .bind(candidate)
        .first();
      if (!clash) {
        id = candidate;
        break;
      }
    }
    if (!id) {
      return errorResponse("id_collision", 503, "Could not allocate a unique collection ID.");
    }
  }

  // Atomic per-pubkey cap enforcement (avoids TOCTOU race on concurrent POSTs)
  const insertResult = await env.DB
    .prepare(
      `INSERT INTO collections (id, pubkey, title, description, author, title_ids_json, notes_json, likes_count, hidden, created_at, updated_at)
       SELECT ?1, ?2, ?3, ?4, ?5, ?6, ?7, 0, 0, ?8, ?8
       WHERE (SELECT COUNT(*) FROM collections WHERE pubkey = ?2) < ?9`
    )
    .bind(
      id,
      auth.pubkey,
      data.title,
      data.description,
      data.author,
      titleIdsJson,
      notesJson,
      nowSec,
      MAX_COLLECTIONS_PER_PUBKEY
    )
    .run();

  if (Number(insertResult?.meta?.changes || 0) === 0) {
    return errorResponse(
      "limit_exceeded",
      403,
      `Maximum of ${MAX_COLLECTIONS_PER_PUBKEY} collections per identity reached.`
    );
  }

  purgeIndexCache(request.url, ctx, cacheOverride);
  return jsonResponse(
    {
      id,
      title: data.title,
      description: data.description,
      author: data.author,
      pubkey: auth.pubkey,
      title_ids: data.title_ids,
      notes: data.notes,
      likes: 0,
      created_at: nowSec,
      updated_at: nowSec,
    },
    201
  );
}

async function handlePutCollection(request, env, ctx, path, id, nowSec, cacheOverride) {
  if (!COLLECTION_ID_RE.test(id)) {
    return errorResponse("invalid_id", 400, "Collection id must match ^[a-z0-9][a-z0-9_-]{2,63}$.");
  }

  const bodyRead = await readRawBody(request);
  if (bodyRead.error) {
    return errorResponse(bodyRead.error, 400, `Request body exceeds ${MAX_BODY_BYTES} bytes.`);
  }

  const auth = await verifySignedRequest(request, path, bodyRead.bytes, nowSec);
  if (auth.error) {
    return errorResponse(auth.error, auth.status, auth.message, auth.extra);
  }

  if (await isPubkeyBanned(env.DB, auth.pubkey)) {
    return errorResponse("banned", 403, "This identity is banned from editing.");
  }

  const rl = await enforceRateLimits(request, env, auth.pubkey, "write", nowSec, ctx);
  if (!rl.allowed) {
    return errorResponse(
      "rate_limited",
      429,
      "Too many collection writes. Please retry later.",
      { retry_after: rl.retryAfter },
      { "Retry-After": String(rl.retryAfter) }
    );
  }

  const parsed = parseJsonBody(bodyRead.bytes);
  if (parsed.error) {
    return errorResponse(parsed.error, 400, parsed.message);
  }

  const validated = validateCollectionPayload(parsed.data, { requireId: true, expectedId: id });
  if (validated.error) {
    return errorResponse(validated.error, 400, validated.message);
  }

  const data = validated.value;
  if (isReservedAuthor(data.author) && !isOfficialPubkey(auth.pubkey, env)) {
    return errorResponse("reserved_author", 403, "This author name is reserved.");
  }

  const existing = await env.DB
    .prepare("SELECT id, pubkey, likes_count, created_at FROM collections WHERE id = ?1")
    .bind(id)
    .first();
  if (!existing) {
    return errorResponse("not_found", 404, "Collection not found.");
  }
  if (existing.pubkey !== auth.pubkey) {
    return errorResponse("forbidden", 403, "You do not own this collection.");
  }

  await env.DB
    .prepare(
      `UPDATE collections
       SET title = ?1, description = ?2, author = ?3, title_ids_json = ?4, notes_json = ?5, updated_at = ?6
       WHERE id = ?7 AND pubkey = ?8`
    )
    .bind(
      data.title,
      data.description,
      data.author,
      JSON.stringify(data.title_ids),
      JSON.stringify(data.notes),
      nowSec,
      id,
      auth.pubkey
    )
    .run();

  purgeIndexCache(request.url, ctx, cacheOverride);
  return jsonResponse(
    {
      id,
      title: data.title,
      description: data.description,
      author: data.author,
      pubkey: auth.pubkey,
      title_ids: data.title_ids,
      notes: data.notes,
      likes: Number(existing.likes_count || 0),
      created_at: Number(existing.created_at),
      updated_at: nowSec,
    },
    200
  );
}

async function handleDeleteCollection(request, env, ctx, path, id, nowSec, cacheOverride) {
  if (!COLLECTION_ID_RE.test(id)) {
    return errorResponse("invalid_id", 400, "Collection id must match ^[a-z0-9][a-z0-9_-]{2,63}$.");
  }

  const bodyRead = await readRawBody(request);
  if (bodyRead.error) {
    return errorResponse(bodyRead.error, 400, `Request body exceeds ${MAX_BODY_BYTES} bytes.`);
  }

  const auth = await verifySignedRequest(request, path, bodyRead.bytes, nowSec);
  if (auth.error) {
    return errorResponse(auth.error, auth.status, auth.message, auth.extra);
  }

  const rl = await enforceRateLimits(request, env, auth.pubkey, "write", nowSec, ctx);
  if (!rl.allowed) {
    return errorResponse(
      "rate_limited",
      429,
      "Too many collection writes. Please retry later.",
      { retry_after: rl.retryAfter },
      { "Retry-After": String(rl.retryAfter) }
    );
  }

  const existing = await env.DB
    .prepare("SELECT id, pubkey FROM collections WHERE id = ?1")
    .bind(id)
    .first();
  if (!existing) {
    return errorResponse("not_found", 404, "Collection not found.");
  }
  if (existing.pubkey !== auth.pubkey) {
    return errorResponse("forbidden", 403, "You do not own this collection.");
  }

  await env.DB.batch([
    env.DB.prepare("DELETE FROM collection_reports WHERE collection_id = ?1").bind(id),
    env.DB.prepare("DELETE FROM collection_likes WHERE collection_id = ?1").bind(id),
    env.DB.prepare("DELETE FROM collections WHERE id = ?1 AND pubkey = ?2").bind(id, auth.pubkey),
  ]);

  purgeIndexCache(request.url, ctx, cacheOverride);
  return jsonResponse({ ok: true, deleted: true, id }, 200);
}

async function handleLike(request, env, ctx, path, id, addLike, nowSec) {
  if (!COLLECTION_ID_RE.test(id)) {
    return errorResponse("invalid_id", 400, "Collection id must match ^[a-z0-9][a-z0-9_-]{2,63}$.");
  }

  const bodyRead = await readRawBody(request);
  if (bodyRead.error) {
    return errorResponse(bodyRead.error, 400, `Request body exceeds ${MAX_BODY_BYTES} bytes.`);
  }

  const auth = await verifySignedRequest(request, path, bodyRead.bytes, nowSec);
  if (auth.error) {
    return errorResponse(auth.error, auth.status, auth.message, auth.extra);
  }

  if (await isPubkeyBanned(env.DB, auth.pubkey)) {
    return errorResponse("banned", 403, "This identity is banned.");
  }

  const rl = await enforceRateLimits(request, env, auth.pubkey, "like", nowSec, ctx);
  if (!rl.allowed) {
    return errorResponse(
      "rate_limited",
      429,
      "Too many like requests. Please retry later.",
      { retry_after: rl.retryAfter },
      { "Retry-After": String(rl.retryAfter) }
    );
  }

  const existing = await env.DB
    .prepare(
      `SELECT c.id, c.likes_count
       FROM collections c
       LEFT JOIN banned_pubkeys b ON b.pubkey = c.pubkey
       WHERE c.id = ?1 AND c.hidden = 0 AND b.pubkey IS NULL`
    )
    .bind(id)
    .first();
  if (!existing) {
    return errorResponse("not_found", 404, "Collection not found.");
  }

  // O(1) like update: mutate collection_likes first and only touch collections.likes_count if a row changed.
  const mutateRes = addLike
    ? await env.DB
        .prepare("INSERT OR IGNORE INTO collection_likes (collection_id, pubkey, created_at) VALUES (?1, ?2, ?3)")
        .bind(id, auth.pubkey, nowSec)
        .run()
    : await env.DB
        .prepare("DELETE FROM collection_likes WHERE collection_id = ?1 AND pubkey = ?2")
        .bind(id, auth.pubkey)
        .run();

  const changed = Number(mutateRes?.meta?.changes || 0) > 0;
  let likes = Number(existing.likes_count || 0);
  if (changed) {
    const delta = addLike ? 1 : -1;
    const updated = await env.DB
      .prepare(
        `UPDATE collections
         SET likes_count = MAX(0, likes_count + ?1)
         WHERE id = ?2
         RETURNING likes_count`
      )
      .bind(delta, id)
      .first();
    likes = Number(updated?.likes_count ?? Math.max(0, likes + delta));
  }

  return jsonResponse({ id, likes, liked: addLike }, 200);
}

let telegramWebhookEnsured = false;

export async function deriveTelegramWebhookSecret(env) {
  if (env && typeof env.TELEGRAM_WEBHOOK_SECRET === "string" && env.TELEGRAM_WEBHOOK_SECRET.trim()) {
    return env.TELEGRAM_WEBHOOK_SECRET.trim();
  }
  if (!env || !env.TELEGRAM_BOT_TOKEN) return "";
  const hash = await sha256Hex(encoder.encode(`pipensx-tg-webhook:${env.TELEGRAM_BOT_TOKEN}`));
  return hash.slice(0, 48);
}

function buildModerationKeyboard(collectionId, { hidden = false, banned = false } = {}) {
  if (banned) return { inline_keyboard: [] };
  const shortId = collectionId.slice(0, 62);
  const firstRow = hidden
    ? [
        { text: "👁 Вернуть (показать)", callback_data: `u:${shortId}` },
        { text: "🚫 Забанить автора", callback_data: `b:${shortId}` },
      ]
    : [
        { text: "🙈 Скрыть коллекцию", callback_data: `h:${shortId}` },
        { text: "🚫 Забанить автора", callback_data: `b:${shortId}` },
      ];
  return {
    inline_keyboard: [
      firstRow,
      [{ text: "✅ Оставить (сбросить жалобы)", callback_data: `k:${shortId}` }],
    ],
  };
}

export function formatTelegramReportText(info) {
  const reasonLabels = {
    spam: "Спам / дубликат",
    offensive: "Оскорбления / мат",
    links: "Ссылки / пиратский контент",
    broken: "Битые игры / нерабочая",
  };
  const statusLine = info.autoHidden
    ? "Статус: АВТОСКРЫТА (hidden=1)"
    : info.isOfficial
      ? "Статус: официальная (без автоскрытия)"
      : "Статус: активна";

  const lines = [
    `[pipensx] Жалоба на коллекцию (#${info.reports})`,
    `ID: ${info.id}`,
    `Название: ${info.title}`,
    `Автор: ${info.author} (${info.authorPubkey.slice(0, 12)}…)`,
    `Причина: ${reasonLabels[info.reason] || info.reason}`,
    `От: ${info.reporterPubkey.slice(0, 12)}…`,
    statusLine,
  ];

  const desc = typeof info.description === "string" ? info.description.trim() : "";
  lines.push("");
  lines.push(`Описание: ${desc || "—"}`);

  const titleIds = Array.isArray(info.titleIds) ? info.titleIds : [];
  const notes = info.notes && typeof info.notes === "object" ? info.notes : {};
  const notesCount = Object.keys(notes).length;
  lines.push("");
  lines.push(`Игры (${titleIds.length}), заметок (${notesCount}):`);

  // Prioritize games that have user notes so moderators can inspect all free-text content first.
  const orderedIds = [
    ...titleIds.filter((tid) => typeof notes[tid] === "string" && notes[tid].length > 0),
    ...titleIds.filter((tid) => !(typeof notes[tid] === "string" && notes[tid].length > 0)),
  ];

  const MAX_LEN = 3850;
  let shown = 0;
  for (const tid of orderedIds) {
    const note = notes[tid];
    const line = note ? `• ${tid} — «${note}»` : `• ${tid}`;
    const candidate = `${lines.join("\n")}\n${line}`;
    if (candidate.length > MAX_LEN) break;
    lines.push(line);
    shown++;
  }
  const remaining = orderedIds.length - shown;
  if (remaining > 0) {
    lines.push(`…и ещё ${remaining} игр(ы)`);
  }

  return lines.join("\n").slice(0, 4000);
}

async function ensureTelegramWebhook(env, requestUrl) {
  if (telegramWebhookEnsured || !env || !env.TELEGRAM_BOT_TOKEN || !requestUrl) {
    return;
  }
  const targetUrl = new URL("/v1/telegram/webhook", requestUrl).toString();
  const base = `https://api.telegram.org/bot${env.TELEGRAM_BOT_TOKEN}`;
  try {
    const infoRes = await fetch(`${base}/getWebhookInfo`);
    if (!infoRes.ok) return;
    const infoJson = await infoRes.json();
    const currentUrl = infoJson?.result?.url || "";
    // Never overwrite a webhook pointing to a different service.
    if (currentUrl && currentUrl !== targetUrl) {
      telegramWebhookEnsured = true;
      return;
    }
    const secretToken = await deriveTelegramWebhookSecret(env);
    const setRes = await fetch(`${base}/setWebhook`, {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({
        url: targetUrl,
        secret_token: secretToken,
        allowed_updates: ["callback_query"],
      }),
    });
    if (setRes.ok) {
      telegramWebhookEnsured = true;
    }
  } catch (err) {
    console.error("Failed to ensure Telegram webhook:", err);
  }
}

async function sendTelegramReportAlert(env, requestUrl, info) {
  if (!env || !env.TELEGRAM_BOT_TOKEN || !env.TELEGRAM_CHAT_ID) {
    return false;
  }
  await ensureTelegramWebhook(env, requestUrl);
  const text = formatTelegramReportText(info);
  const replyMarkup = buildModerationKeyboard(info.id, { hidden: Boolean(info.autoHidden) });

  try {
    const res = await fetch(`https://api.telegram.org/bot${env.TELEGRAM_BOT_TOKEN}/sendMessage`, {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({
        chat_id: env.TELEGRAM_CHAT_ID,
        text,
        reply_markup: replyMarkup,
      }),
    });
    return res.ok;
  } catch (err) {
    console.error("Failed to send Telegram report alert:", err);
    return false;
  }
}

async function resolveCollectionByShortId(db, shortId) {
  if (!shortId || shortId.length < 3 || shortId.length > 64) return null;
  const exact = await db
    .prepare("SELECT id, pubkey, title, author, hidden FROM collections WHERE id = ?1")
    .bind(shortId)
    .first();
  if (exact) return exact;
  if (shortId.length === 62) {
    const escaped = shortId.replace(/[\\%_]/g, "\\$&");
    return await db
      .prepare("SELECT id, pubkey, title, author, hidden FROM collections WHERE id LIKE ?1 ESCAPE '\\' LIMIT 1")
      .bind(`${escaped}%`)
      .first();
  }
  return null;
}

async function handleTelegramWebhook(request, env, ctx, nowSec, cacheOverride) {
  if (!env || !env.TELEGRAM_BOT_TOKEN || !env.TELEGRAM_CHAT_ID) {
    return errorResponse("not_configured", 503, "Telegram moderation is not configured.");
  }
  const expectedSecret = await deriveTelegramWebhookSecret(env);
  const providedSecret = request.headers.get("X-Telegram-Bot-Api-Secret-Token") || "";
  if (!expectedSecret || providedSecret !== expectedSecret) {
    return errorResponse("unauthorized", 401, "Invalid Telegram webhook secret.");
  }

  let update;
  try {
    update = await request.json();
  } catch {
    return errorResponse("invalid_json", 400, "Invalid JSON payload.");
  }

  const cq = update?.callback_query;
  if (!cq || typeof cq.data !== "string" || !cq.id) {
    return jsonResponse({ ok: true, ignored: true }, 200);
  }

  const chatId = cq.message?.chat?.id;
  if (String(chatId) !== String(env.TELEGRAM_CHAT_ID)) {
    return errorResponse("forbidden", 403, "Unauthorized Telegram chat.");
  }

  const sep = cq.data.indexOf(":");
  if (sep !== 1) {
    return jsonResponse({ ok: true, ignored: true }, 200);
  }
  const action = cq.data.slice(0, 1);
  const shortId = cq.data.slice(2);
  const base = `https://api.telegram.org/bot${env.TELEGRAM_BOT_TOKEN}`;

  const answerCallback = async (text) => {
    await fetch(`${base}/answerCallbackQuery`, {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ callback_query_id: cq.id, text, show_alert: false }),
    }).catch(() => {});
  };

  const editMessage = async (suffix, keyboard) => {
    const origText = typeof cq.message?.text === "string" ? cq.message.text : "";
    const cleaned = origText.replace(/\n\n(?:🙈|👁|🚫|✅) Действие:.*$/s, "");
    const nextText = `${cleaned}\n\n${suffix}`.slice(0, 4096);
    if (!cq.message?.message_id) return;
    await fetch(`${base}/editMessageText`, {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({
        chat_id: chatId,
        message_id: cq.message.message_id,
        text: nextText,
        reply_markup: keyboard,
      }),
    }).catch(() => {});
  };

  const col = await resolveCollectionByShortId(env.DB, shortId);
  if (!col) {
    await answerCallback("Коллекция не найдена (возможно уже удалена).");
    return jsonResponse({ ok: true, action, status: "not_found" }, 200);
  }

  if (action === "h") {
    await env.DB.prepare("UPDATE collections SET hidden = 1 WHERE id = ?1").bind(col.id).run();
    purgeIndexCache(request.url, ctx, cacheOverride);
    await answerCallback("Коллекция скрыта");
    await editMessage("🙈 Действие: коллекция скрыта (hidden=1)", buildModerationKeyboard(col.id, { hidden: true }));
    return jsonResponse({ ok: true, action: "hide", id: col.id }, 200);
  }

  if (action === "u") {
    await env.DB.prepare("UPDATE collections SET hidden = 0 WHERE id = ?1").bind(col.id).run();
    purgeIndexCache(request.url, ctx, cacheOverride);
    await answerCallback("Коллекция возвращена в каталог");
    await editMessage("👁 Действие: коллекция возвращена (hidden=0)", buildModerationKeyboard(col.id, { hidden: false }));
    return jsonResponse({ ok: true, action: "unhide", id: col.id }, 200);
  }

  if (action === "k") {
    await env.DB.batch([
      env.DB.prepare("UPDATE collections SET hidden = 0 WHERE id = ?1").bind(col.id),
      env.DB.prepare("DELETE FROM collection_reports WHERE collection_id = ?1").bind(col.id),
    ]);
    purgeIndexCache(request.url, ctx, cacheOverride);
    await answerCallback("Жалобы сброшены, коллекция оставлена");
    await editMessage("✅ Действие: жалобы сброшены, коллекция активна", buildModerationKeyboard(col.id, { hidden: false }));
    return jsonResponse({ ok: true, action: "keep", id: col.id }, 200);
  }

  if (action === "b") {
    if (isOfficialPubkey(col.pubkey, env)) {
      await answerCallback("Нельзя забанить официальный ключ pipensx!");
      return jsonResponse({ ok: false, error: "cannot_ban_official", id: col.id }, 200);
    }
    await env.DB.batch([
      env.DB
        .prepare("INSERT OR IGNORE INTO banned_pubkeys (pubkey, reason, created_at) VALUES (?1, ?2, ?3)")
        .bind(col.pubkey, `telegram_mod:${col.id}`, nowSec),
      env.DB.prepare("UPDATE collections SET hidden = 1 WHERE pubkey = ?1").bind(col.pubkey),
    ]);
    purgeIndexCache(request.url, ctx, cacheOverride);
    await answerCallback("Автор забанен, все его коллекции скрыты");
    await editMessage(
      `🚫 Действие: автор (${col.pubkey.slice(0, 12)}…) забанен, коллекции скрыты`,
      buildModerationKeyboard(col.id, { banned: true })
    );
    return jsonResponse({ ok: true, action: "ban", id: col.id, pubkey: col.pubkey }, 200);
  }

  return jsonResponse({ ok: true, ignored: true }, 200);
}

async function handleReport(request, env, ctx, path, id, nowSec, cacheOverride) {
  if (!COLLECTION_ID_RE.test(id)) {
    return errorResponse("invalid_id", 400, "Collection id must match ^[a-z0-9][a-z0-9_-]{2,63}$.");
  }

  const bodyRead = await readRawBody(request);
  if (bodyRead.error) {
    return errorResponse(bodyRead.error, 400, `Request body exceeds ${MAX_BODY_BYTES} bytes.`);
  }

  const auth = await verifySignedRequest(request, path, bodyRead.bytes, nowSec);
  if (auth.error) {
    return errorResponse(auth.error, auth.status, auth.message, auth.extra);
  }

  if (await isPubkeyBanned(env.DB, auth.pubkey)) {
    return errorResponse("banned", 403, "This identity is banned.");
  }

  let reason = "spam";
  if (bodyRead.bytes.byteLength > 0) {
    const parsed = parseJsonBody(bodyRead.bytes);
    if (parsed.error) {
      return errorResponse(parsed.error, 400, parsed.message);
    }
    if (!parsed.data || typeof parsed.data !== "object" || Array.isArray(parsed.data)) {
      return errorResponse("invalid_json", 400, "Request body must be a JSON object.");
    }
    if (parsed.data.reason !== undefined && parsed.data.reason !== null && parsed.data.reason !== "") {
      if (typeof parsed.data.reason !== "string") {
        return errorResponse("invalid_reason", 400, "Invalid report reason.");
      }
      const norm = parsed.data.reason.trim().toLowerCase();
      if (!REPORT_REASONS.has(norm)) {
        return errorResponse("invalid_reason", 400, "Reason must be one of: spam, offensive, links, broken.");
      }
      reason = norm;
    }
  }

  const rl = await enforceRateLimits(request, env, auth.pubkey, "report", nowSec, ctx);
  if (!rl.allowed) {
    return errorResponse(
      "rate_limited",
      429,
      "Too many reports. Please retry later.",
      { retry_after: rl.retryAfter },
      { "Retry-After": String(rl.retryAfter) }
    );
  }

  const existing = await env.DB
    .prepare(
      `SELECT c.id, c.pubkey, c.title, c.description, c.author, c.title_ids_json, c.notes_json
       FROM collections c
       LEFT JOIN banned_pubkeys b ON b.pubkey = c.pubkey
       WHERE c.id = ?1 AND c.hidden = 0 AND b.pubkey IS NULL`
    )
    .bind(id)
    .first();
  if (!existing) {
    return errorResponse("not_found", 404, "Collection not found.");
  }

  const insertRes = await env.DB
    .prepare(
      `INSERT OR IGNORE INTO collection_reports (collection_id, pubkey, reason, created_at)
       VALUES (?1, ?2, ?3, ?4)`
    )
    .bind(id, auth.pubkey, reason, nowSec)
    .run();

  const changed = Number(insertRes?.meta?.changes || 0) > 0;
  const countRow = await env.DB
    .prepare("SELECT COUNT(*) AS cnt FROM collection_reports WHERE collection_id = ?1")
    .bind(id)
    .first();
  const reports = Number(countRow?.cnt || 0);

  const isOfficial = isOfficialPubkey(existing.pubkey, env);
  const rawThreshold = Number.parseInt(String(env.AUTO_HIDE_REPORT_THRESHOLD || ""), 10);
  const threshold = Number.isFinite(rawThreshold) && rawThreshold > 0
    ? rawThreshold
    : AUTO_HIDE_REPORT_THRESHOLD;
  let autoHidden = false;

  if (changed && !isOfficial && reports >= threshold) {
    await env.DB
      .prepare("UPDATE collections SET hidden = 1 WHERE id = ?1")
      .bind(id)
      .run();
    purgeIndexCache(request.url, ctx, cacheOverride);
    autoHidden = true;
  }

  if (changed) {
    const formatted = formatCollectionRow(existing);
    const alertPromise = sendTelegramReportAlert(env, request.url, {
      id: formatted.id,
      title: formatted.title,
      description: formatted.description,
      author: formatted.author,
      authorPubkey: formatted.pubkey,
      titleIds: formatted.title_ids,
      notes: formatted.notes,
      reporterPubkey: auth.pubkey,
      reason,
      reports,
      isOfficial,
      autoHidden,
    });
    if (ctx && typeof ctx.waitUntil === "function") {
      ctx.waitUntil(alertPromise);
    } else {
      await alertPromise;
    }
  }

  return jsonResponse(
    {
      ok: true,
      id,
      reported: true,
      already_reported: !changed,
      reports,
      auto_hidden: autoHidden,
    },
    200
  );
}

function parsePathCollectionId(rawSegment) {
  // Valid IDs are strictly [a-z0-9][a-z0-9_-]{2,63}; reject percent-encoded or malformed segments
  // before signature checks so url.pathname is always canonical and decodeURIComponent never throws.
  if (!COLLECTION_ID_RE.test(rawSegment)) return null;
  return rawSegment;
}

export async function handleRequest(request, env, ctx, options = {}) {
  const nowSec = typeof options.nowSec === "number" ? options.nowSec : Math.floor(Date.now() / 1000);
  const cacheOverride = options.cache;

  if (request.method === "OPTIONS") {
    return new Response(null, { status: 204, headers: CORS_HEADERS });
  }

  const url = new URL(request.url);
  const path = url.pathname;
  const method = request.method.toUpperCase();

  try {
    if (path === "/v1/telegram/webhook") {
      if (method !== "POST") {
        return errorResponse("method_not_allowed", 405, "Method not allowed.");
      }
      return await handleTelegramWebhook(request, env, ctx, nowSec, cacheOverride);
    }

    if (path === "/v1/health") {
      if (method !== "GET" && method !== "HEAD") {
        return errorResponse("method_not_allowed", 405, "Method not allowed.");
      }
      if (method === "HEAD") {
        return new Response(null, { status: 200, headers: { "Content-Type": "application/json; charset=utf-8", ...CORS_HEADERS } });
      }
      return jsonResponse({
        ok: true,
        service: SERVICE_NAME,
        version: API_VERSION,
        server_time: nowSec,
      });
    }

    if (path === "/v1/index.json") {
      if (method !== "GET" && method !== "HEAD") {
        return errorResponse("method_not_allowed", 405, "Method not allowed.");
      }
      return await handleGetIndex(request, env, ctx, nowSec, cacheOverride, {
        summary: false,
        headOnly: method === "HEAD",
      });
    }

    if (path === "/v1/index_summary.json") {
      if (method !== "GET" && method !== "HEAD") {
        return errorResponse("method_not_allowed", 405, "Method not allowed.");
      }
      return await handleGetIndex(request, env, ctx, nowSec, cacheOverride, {
        summary: true,
        headOnly: method === "HEAD",
      });
    }

    if (path === "/v1/collections") {
      if (method === "GET") return await handleListCollections(request, env, ctx, nowSec, cacheOverride);
      if (method === "POST") return await handlePostCollection(request, env, ctx, path, nowSec, cacheOverride);
      return errorResponse("method_not_allowed", 405, "Method not allowed.");
    }

    const reportMatch = path.match(/^\/v1\/collections\/([^/]+)\/report$/);
    if (reportMatch) {
      const id = parsePathCollectionId(reportMatch[1]);
      if (!id) {
        return errorResponse("invalid_id", 400, "Collection id must match ^[a-z0-9][a-z0-9_-]{2,63}$.");
      }
      if (method === "POST") {
        return await handleReport(request, env, ctx, path, id, nowSec, cacheOverride);
      }
      return errorResponse("method_not_allowed", 405, "Method not allowed.");
    }

    const likeMatch = path.match(/^\/v1\/collections\/([^/]+)\/like$/);
    if (likeMatch) {
      const id = parsePathCollectionId(likeMatch[1]);
      if (!id) {
        return errorResponse("invalid_id", 400, "Collection id must match ^[a-z0-9][a-z0-9_-]{2,63}$.");
      }
      if (method === "POST") {
        return await handleLike(request, env, ctx, path, id, true, nowSec);
      }
      if (method === "DELETE") {
        return await handleLike(request, env, ctx, path, id, false, nowSec);
      }
      return errorResponse("method_not_allowed", 405, "Method not allowed.");
    }

    const itemMatch = path.match(/^\/v1\/collections\/([^/]+)$/);
    if (itemMatch) {
      const id = parsePathCollectionId(itemMatch[1]);
      if (!id) {
        return errorResponse("invalid_id", 400, "Collection id must match ^[a-z0-9][a-z0-9_-]{2,63}$.");
      }
      if (method === "GET") return await handleGetCollection(env.DB, id);
      if (method === "PUT") return await handlePutCollection(request, env, ctx, path, id, nowSec, cacheOverride);
      if (method === "DELETE") return await handleDeleteCollection(request, env, ctx, path, id, nowSec, cacheOverride);
      return errorResponse("method_not_allowed", 405, "Method not allowed.");
    }

    return errorResponse("not_found", 404, "Endpoint not found.");
  } catch (err) {
    console.error("Unhandled worker error:", err);
    return errorResponse("internal_error", 500, "Internal server error.");
  }
}

export default {
  fetch(request, env, ctx) {
    return handleRequest(request, env, ctx);
  },
};
