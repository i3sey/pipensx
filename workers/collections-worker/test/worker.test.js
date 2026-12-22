import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import { dirname, join } from "node:path";
import { DatabaseSync } from "node:sqlite";
import test from "node:test";
import { fileURLToPath } from "node:url";

import { handleRequest, sha256Hex, canonicalString, normalizeIpForRateLimit } from "../src/index.js";

const __dirname = dirname(fileURLToPath(import.meta.url));
const SCHEMA_SQL = readFileSync(join(__dirname, "../schema.sql"), "utf8");
const encoder = new TextEncoder();

function bytesToHex(bytes) {
  let out = "";
  for (let i = 0; i < bytes.length; i++) {
    out += bytes[i].toString(16).padStart(2, "0");
  }
  return out;
}

function createMockD1() {
  const db = new DatabaseSync(":memory:");
  db.exec("PRAGMA foreign_keys = ON;");
  db.exec(SCHEMA_SQL);

  function wrapStatement(sql, args = []) {
    return {
      bind(...nextArgs) {
        return wrapStatement(sql, nextArgs);
      },
      async first() {
        const stmt = db.prepare(sql);
        const row = stmt.get(...args);
        return row === undefined ? null : row;
      },
      async all() {
        const stmt = db.prepare(sql);
        const results = stmt.all(...args);
        return { results };
      },
      async run() {
        const stmt = db.prepare(sql);
        const info = stmt.run(...args);
        return { success: true, meta: { changes: Number(info.changes || 0) } };
      },
      _exec() {
        const upper = sql.trim().toUpperCase();
        const stmt = db.prepare(sql);
        if (upper.startsWith("SELECT")) {
          return { results: stmt.all(...args) };
        }
        const info = stmt.run(...args);
        return { success: true, results: [], meta: { changes: Number(info.changes || 0) } };
      },
    };
  }

  return {
    prepare(sql) {
      return wrapStatement(sql);
    },
    async batch(statements) {
      db.exec("BEGIN");
      try {
        const out = statements.map((s) => s._exec());
        db.exec("COMMIT");
        return out;
      } catch (err) {
        db.exec("ROLLBACK");
        throw err;
      }
    },
    close() {
      db.close();
    },
  };
}

function createMockCache() {
  const store = new Map();
  return {
    async match(req) {
      const cached = store.get(req.url);
      return cached ? cached.clone() : undefined;
    },
    async put(req, res) {
      store.set(req.url, res.clone());
    },
    async delete(req) {
      return store.delete(req.url);
    },
    size() {
      return store.size;
    },
  };
}

async function generateIdentity() {
  const keyPair = await crypto.subtle.generateKey(
    { name: "Ed25519" },
    true,
    ["sign", "verify"]
  );
  const rawPub = new Uint8Array(await crypto.subtle.exportKey("raw", keyPair.publicKey));
  return {
    keyPair,
    pubkey: bytesToHex(rawPub),
  };
}

async function signedRequest(identity, method, path, bodyObj = null, { timestamp = null, ip = "198.51.100.1", tamperBody = null } = {}) {
  const rawBodyStr = bodyObj === null ? "" : JSON.stringify(bodyObj);
  const rawBodyBytes = encoder.encode(rawBodyStr);
  const ts = String(timestamp !== null ? timestamp : Math.floor(Date.now() / 1000));
  const bodyHash = await sha256Hex(rawBodyBytes);
  const msg = canonicalString(method, path, ts, bodyHash);
  const sigBytes = new Uint8Array(
    await crypto.subtle.sign("Ed25519", identity.keyPair.privateKey, encoder.encode(msg))
  );
  const headers = {
    "X-PubKey": identity.pubkey,
    "X-Timestamp": ts,
    "X-Signature": bytesToHex(sigBytes),
    "CF-Connecting-IP": ip,
  };
  if (bodyObj !== null || tamperBody !== null) {
    headers["Content-Type"] = "application/json";
  }
  const init = { method, headers };
  if (method !== "GET" && method !== "HEAD") {
    init.body = tamperBody !== null ? tamperBody : rawBodyStr;
  }
  return new Request(`https://collections.test${path}`, init);
}

test("health endpoint and CORS preflight", async () => {
  const env = { DB: createMockD1() };
  try {
    const opt = await handleRequest(new Request("https://collections.test/v1/collections", { method: "OPTIONS" }), env);
    assert.equal(opt.status, 204);
    assert.equal(opt.headers.get("Access-Control-Allow-Origin"), "*");

    const res = await handleRequest(new Request("https://collections.test/v1/health"), env, null, { nowSec: 1700000000 });
    assert.equal(res.status, 200);
    const json = await res.json();
    assert.deepEqual(json, {
      ok: true,
      service: "pipensx-collections",
      version: 1,
      server_time: 1700000000,
    });
  } finally {
    env.DB.close();
  }
});

test("full CRUD, ownership, likes, idempotency, index sorting, ETag and edge cache", async () => {
  const db = createMockD1();
  const cache = createMockCache();
  const ctx = { waitUntil(p) { return p; } };
  const now = 1766000000;
  const alice = await generateIdentity();
  const env = { DB: db, OFFICIAL_PUBKEYS: alice.pubkey };
  const bob = await generateIdentity();

  try {
    // Empty index
    let res = await handleRequest(new Request("https://collections.test/v1/index.json"), env, ctx, { nowSec: now, cache });
    assert.equal(res.status, 200);
    const emptyEtag = res.headers.get("ETag");
    assert.ok(emptyEtag && emptyEtag.startsWith('"'));
    assert.equal(cache.size(), 1);
    let index = await res.json();
    assert.equal(index.schema_version, 1);
    assert.deepEqual(index.collections, []);

    // If-None-Match returns 304 from cache
    res = await handleRequest(
      new Request("https://collections.test/v1/index.json", { headers: { "If-None-Match": emptyEtag } }),
      env,
      ctx,
      { nowSec: now + 5, cache }
    );
    assert.equal(res.status, 304);

    // Create collection as Alice (server-generated ID)
    const createReq = await signedRequest(
      alice,
      "POST",
      "/v1/collections",
      {
        title: "Cozy Couch Co-op",
        description: "Local multiplayer classics.\nTwo players minimum.",
        author: "Alice",
        title_ids: ["0100000000010000", "01006a800016e000", "0100000000010000"],
      },
      { timestamp: now }
    );
    res = await handleRequest(createReq, env, ctx, { nowSec: now, cache });
    assert.equal(res.status, 201);
    const created = await res.json();
    assert.match(created.id, /^cozy-couch-co-op-[0-9a-f]{8}$/);
    assert.equal(created.pubkey, alice.pubkey);
    assert.deepEqual(created.title_ids, ["0100000000010000", "01006a800016e000"]);
    assert.deepEqual(created.notes, {});
    assert.equal(created.likes, 0);
    assert.equal(cache.size(), 0); // purged on write

    // Create second collection with explicit ID as Bob
    const bobCreateReq = await signedRequest(
      bob,
      "POST",
      "/v1/collections",
      {
        id: "metroidvania-gems",
        title: "Metroidvania Gems",
        description: "Best indie exploration games",
        author: "Bob",
        title_ids: ["01007ef00011e000"],
      },
      { timestamp: now + 1 }
    );
    res = await handleRequest(bobCreateReq, env, ctx, { nowSec: now + 1, cache });
    assert.equal(res.status, 201);

    // Bob cannot upsert Alice's ID
    const hijackReq = await signedRequest(
      bob,
      "POST",
      "/v1/collections",
      {
        id: created.id,
        title: "Hijacked",
        author: "Bob",
        title_ids: ["0100000000010000"],
      },
      { timestamp: now + 2 }
    );
    res = await handleRequest(hijackReq, env, ctx, { nowSec: now + 2, cache });
    assert.equal(res.status, 403);
    assert.equal((await res.json()).error, "forbidden");

    // Bob cannot PUT or DELETE Alice's collection
    res = await handleRequest(
      await signedRequest(
        bob,
        "PUT",
        `/v1/collections/${created.id}`,
        { title: "Nope", author: "Bob", title_ids: ["0100000000010000"] },
        { timestamp: now + 2 }
      ),
      env,
      ctx,
      { nowSec: now + 2, cache }
    );
    assert.equal(res.status, 403);

    res = await handleRequest(
      await signedRequest(bob, "DELETE", `/v1/collections/${created.id}`, null, { timestamp: now + 2 }),
      env,
      ctx,
      { nowSec: now + 2, cache }
    );
    assert.equal(res.status, 403);

    // Alice updates via PUT
    res = await handleRequest(
      await signedRequest(
        alice,
        "PUT",
        `/v1/collections/${created.id}`,
        {
          title: "Cozy Couch Co-op v2",
          description: "Updated picks",
          author: "Alice",
          title_ids: ["0100000000010000", "01006a800016e000", "01007ef00011e000"],
        },
        { timestamp: now + 3 }
      ),
      env,
      ctx,
      { nowSec: now + 3, cache }
    );
    assert.equal(res.status, 200);
    const updated = await res.json();
    assert.equal(updated.title, "Cozy Couch Co-op v2");
    assert.equal(updated.created_at, now);
    assert.equal(updated.updated_at, now + 3);
    assert.equal(updated.title_ids.length, 3);

    // Likes: Alice and Bob like Alice's collection; duplicate like is idempotent
    res = await handleRequest(
      await signedRequest(alice, "POST", `/v1/collections/${created.id}/like`, null, { timestamp: now + 4 }),
      env,
      ctx,
      { nowSec: now + 4, cache }
    );
    assert.equal(res.status, 200);
    assert.deepEqual(await res.json(), { id: created.id, likes: 1, liked: true });

    res = await handleRequest(
      await signedRequest(alice, "POST", `/v1/collections/${created.id}/like`, null, { timestamp: now + 5 }),
      env,
      ctx,
      { nowSec: now + 5, cache }
    );
    assert.equal(res.status, 200);
    assert.deepEqual(await res.json(), { id: created.id, likes: 1, liked: true });

    res = await handleRequest(
      await signedRequest(bob, "POST", `/v1/collections/${created.id}/like`, null, { timestamp: now + 6 }),
      env,
      ctx,
      { nowSec: now + 6, cache }
    );
    assert.equal(res.status, 200);
    assert.deepEqual(await res.json(), { id: created.id, likes: 2, liked: true });

    // Index sorted by likes DESC
    res = await handleRequest(new Request("https://collections.test/v1/index.json"), env, ctx, { nowSec: now + 7, cache });
    assert.equal(res.status, 200);
    index = await res.json();
    assert.equal(index.collections.length, 2);
    assert.equal(index.collections[0].id, created.id);
    assert.equal(index.collections[0].likes, 2);
    assert.equal(index.collections[1].id, "metroidvania-gems");

    // Unlike is idempotent
    res = await handleRequest(
      await signedRequest(bob, "DELETE", `/v1/collections/${created.id}/like`, null, { timestamp: now + 8 }),
      env,
      ctx,
      { nowSec: now + 8, cache }
    );
    assert.equal(res.status, 200);
    assert.deepEqual(await res.json(), { id: created.id, likes: 1, liked: false });

    res = await handleRequest(
      await signedRequest(bob, "DELETE", `/v1/collections/${created.id}/like`, null, { timestamp: now + 9 }),
      env,
      ctx,
      { nowSec: now + 9, cache }
    );
    assert.equal(res.status, 200);
    assert.deepEqual(await res.json(), { id: created.id, likes: 1, liked: false });

    // GET single collection reflects count
    res = await handleRequest(new Request(`https://collections.test/v1/collections/${created.id}`), env, ctx, { nowSec: now + 9 });
    assert.equal(res.status, 200);
    assert.equal((await res.json()).likes, 1);

    // Owner DELETE cascades likes and removes from index
    res = await handleRequest(
      await signedRequest(alice, "DELETE", `/v1/collections/${created.id}`, null, { timestamp: now + 10 }),
      env,
      ctx,
      { nowSec: now + 10, cache }
    );
    assert.equal(res.status, 200);
    assert.deepEqual(await res.json(), { ok: true, deleted: true, id: created.id });

    res = await handleRequest(new Request(`https://collections.test/v1/collections/${created.id}`), env, ctx, { nowSec: now + 10 });
    assert.equal(res.status, 404);
  } finally {
    db.close();
  }
});

test("clock skew, tampered signature, and auth validation", async () => {
  const db = createMockD1();
  const env = { DB: db };
  const now = 1766000000;
  const alice = await generateIdentity();

  try {
    // Missing auth headers
    let res = await handleRequest(
      new Request("https://collections.test/v1/collections", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: "{}",
      }),
      env,
      null,
      { nowSec: now }
    );
    assert.equal(res.status, 401);
    assert.equal((await res.json()).error, "missing_auth");

    // Clock skew > 15 minutes
    const skewedReq = await signedRequest(
      alice,
      "POST",
      "/v1/collections",
      { title: "Valid Title", author: "Alice", title_ids: ["0100000000010000"] },
      { timestamp: now - 901 }
    );
    res = await handleRequest(skewedReq, env, null, { nowSec: now });
    assert.equal(res.status, 401);
    const skewBody = await res.json();
    assert.equal(skewBody.error, "clock_skew");
    assert.equal(skewBody.server_time, now);

    // Retry with synced timestamp succeeds
    const syncedReq = await signedRequest(
      alice,
      "POST",
      "/v1/collections",
      { title: "Valid Title", author: "Alice", title_ids: ["0100000000010000"] },
      { timestamp: skewBody.server_time }
    );
    res = await handleRequest(syncedReq, env, null, { nowSec: now });
    assert.equal(res.status, 201);

    // Tampered body fails signature check
    const tamperedReq = await signedRequest(
      alice,
      "POST",
      "/v1/collections",
      { title: "Original", author: "Alice", title_ids: ["0100000000010000"] },
      { timestamp: now, tamperBody: JSON.stringify({ title: "Tampered", author: "Alice", title_ids: ["0100000000010000"] }) }
    );
    res = await handleRequest(tamperedReq, env, null, { nowSec: now });
    assert.equal(res.status, 401);
    assert.equal((await res.json()).error, "invalid_signature");
  } finally {
    db.close();
  }
});

test("rejects forbidden content, invalid title IDs, and enforces 20-collection quota", async () => {
  const db = createMockD1();
  const env = { DB: db };
  const now = 1766000000;
  const alice = await generateIdentity();

  try {
    const badPayloads = [
      [{ title: "See https://example.com", author: "Alice", title_ids: ["0100000000010000"] }, "forbidden_content"],
      [{ title: "Good Title", description: "magnet:?xt=urn:btih:1234", author: "Alice", title_ids: ["0100000000010000"] }, "forbidden_content"],
      [{ title: "Good Title", description: "grab game.nsp here", author: "Alice", title_ids: ["0100000000010000"] }, "forbidden_content"],
      [{ title: "Good Title", description: "dump.xci", author: "Alice", title_ids: ["0100000000010000"] }, "forbidden_content"],
      [{ title: "Good Title", description: "file.nsz", author: "Alice", title_ids: ["0100000000010000"] }, "forbidden_content"],
      [{ title: "Good Title", description: "pack.torrent", author: "Alice", title_ids: ["0100000000010000"] }, "forbidden_content"],
      [{ title: "Good Title", author: "Alice", title_ids: ["010000000001000A"] }, "invalid_title_id"],
      [{ title: "Good Title", author: "Alice", title_ids: ["1234"] }, "invalid_title_id"],
      [{ title: "Good Title", author: "Alice", title_ids: [] }, "invalid_title_ids"],
      [{ title: "Good Title", author: "Alice", title_ids: Array(151).fill("0100000000010000") }, "invalid_title_ids"],
      [{ title: "Hi", author: "Alice", title_ids: ["0100000000010000"] }, "invalid_title"],
      [{ title: "Good Title", author: "", title_ids: ["0100000000010000"] }, "invalid_author"],
      [{ title: "Good Title", description: "x".repeat(281), author: "Alice", title_ids: ["0100000000010000"] }, "invalid_description"],
    ];

    for (const [payload, expectedError] of badPayloads) {
      const req = await signedRequest(alice, "POST", "/v1/collections", payload, { timestamp: now, ip: "203.0.113.1" });
      const res = await handleRequest(req, env, null, { nowSec: now });
      assert.equal(res.status, 400, `expected 400 for ${JSON.stringify(payload)}`);
      assert.equal((await res.json()).error, expectedError);
    }

    // Create 20 collections cleanly, advancing window slightly past rate limit check by using a second test identity after 20
    const bob = await generateIdentity();
    for (let i = 0; i < 20; i++) {
      const req = await signedRequest(
        bob,
        "POST",
        "/v1/collections",
        {
          id: `col-${String(i).padStart(2, "0")}`,
          title: `Collection ${i}`,
          author: "Bob",
          title_ids: ["0100000000010000"],
        },
        { timestamp: now + i * 200 }
      );
      const res = await handleRequest(req, env, null, { nowSec: now + i * 200 });
      assert.equal(res.status, 201, `collection ${i} should succeed`);
    }

    // 21st collection hits quota limit (after rate limit window resets)
    const overQuotaNow = now + 20 * 200 + 3601;
    const req21 = await signedRequest(
      bob,
      "POST",
      "/v1/collections",
      { id: "col-21", title: "Too Many", author: "Bob", title_ids: ["0100000000010000"] },
      { timestamp: overQuotaNow }
    );
    const res21 = await handleRequest(req21, env, null, { nowSec: overQuotaNow });
    assert.equal(res21.status, 403);
    assert.equal((await res21.json()).error, "limit_exceeded");
  } finally {
    db.close();
  }
});

test("enforces D1 rate limits on write endpoints", async () => {
  const db = createMockD1();
  const env = { DB: db };
  const now = 1766000000;
  const alice = await generateIdentity();

  try {
    // 20 valid writes in one hour window hit rate limit on #21
    for (let i = 0; i < 20; i++) {
      const req = await signedRequest(
        alice,
        "POST",
        "/v1/collections",
        { id: "same-col", title: `Title ${i}`, author: "Alice", title_ids: ["0100000000010000"] },
        { timestamp: now }
      );
      const res = await handleRequest(req, env, null, { nowSec: now });
      assert.equal(res.status, i === 0 ? 201 : 200);
    }
    const req21 = await signedRequest(
      alice,
      "POST",
      "/v1/collections",
      { id: "same-col", title: "Title 21", author: "Alice", title_ids: ["0100000000010000"] },
      { timestamp: now }
    );
    const res21 = await handleRequest(req21, env, null, { nowSec: now });
    assert.equal(res21.status, 429);
    assert.equal((await res21.json()).error, "rate_limited");
    assert.ok(Number(res21.headers.get("Retry-After")) > 0);
  } finally {
    db.close();
  }
});

test("supports per-game UTF-8 notes, items alias, validation, and 32 KiB body limit", async () => {
  const db = createMockD1();
  const cache = createMockCache();
  const ctx = { waitUntil(p) { return p; } };
  const now = 1766000000;
  const alice = await generateIdentity();
  const env = { DB: db, OFFICIAL_PUBKEYS: alice.pubkey };

  try {
    // Create with Russian UTF-8 notes (and empty/whitespace note omitted)
    const createRes = await handleRequest(
      await signedRequest(
        alice,
        "POST",
        "/v1/collections",
        {
          id: "zelda-ru-picks",
          title: "Игры серии Zelda",
          description: "Лучшие части на Switch.",
          author: "pipensx",
          title_ids: ["01007ef00011e000", "0100f2c0115b6000", "01006bb00c6f0000"],
          notes: {
            "01007ef00011e000": "  Признана лучшей — эталон открытого мира  ",
            "0100f2c0115b6000": "Очень рекомендую, невероятная свобода творчества",
            "01006bb00c6f0000": "   ",
          },
        },
        { timestamp: now }
      ),
      env,
      ctx,
      { nowSec: now, cache }
    );
    assert.equal(createRes.status, 201);
    const created = await createRes.json();
    assert.deepEqual(created.notes, {
      "01007ef00011e000": "Признана лучшей — эталон открытого мира",
      "0100f2c0115b6000": "Очень рекомендую, невероятная свобода творчества",
    });

    // Verify GET /v1/collections/:id and GET /v1/index.json preserve notes
    const getRes = await handleRequest(new Request("https://collections.test/v1/collections/zelda-ru-picks"), env, ctx, { nowSec: now });
    assert.equal(getRes.status, 200);
    assert.deepEqual((await getRes.json()).notes, created.notes);

    const idxRes = await handleRequest(new Request("https://collections.test/v1/index.json"), env, ctx, { nowSec: now, cache });
    assert.equal(idxRes.status, 200);
    const idx = await idxRes.json();
    assert.equal(idx.collections.length, 1);
    assert.deepEqual(idx.collections[0].notes, created.notes);

    // Update using items alias (title_ids omitted)
    const putRes = await handleRequest(
      await signedRequest(
        alice,
        "PUT",
        "/v1/collections/zelda-ru-picks",
        {
          title: "Игры серии Zelda",
          description: "Обновлённый список.",
          author: "pipensx",
          items: [
            { title_id: "01007ef00011e000", note: "Эталон открытого мира" },
            { title_id: "0100f2c0115b6000", note: "" },
          ],
        },
        { timestamp: now + 1 }
      ),
      env,
      ctx,
      { nowSec: now + 1, cache }
    );
    assert.equal(putRes.status, 200);
    const updated = await putRes.json();
    assert.deepEqual(updated.title_ids, ["01007ef00011e000", "0100f2c0115b6000"]);
    assert.deepEqual(updated.notes, { "01007ef00011e000": "Эталон открытого мира" });

    // Exactly 120 Unicode code points (Cyrillic) allowed
    const note120 = "Я".repeat(120);
    const ok120Res = await handleRequest(
      await signedRequest(
        alice,
        "PUT",
        "/v1/collections/zelda-ru-picks",
        {
          title: "Игры серии Zelda",
          author: "pipensx",
          title_ids: ["01007ef00011e000"],
          notes: { "01007ef00011e000": note120 },
        },
        { timestamp: now + 2 }
      ),
      env,
      ctx,
      { nowSec: now + 2, cache }
    );
    assert.equal(ok120Res.status, 200);
    assert.equal((await ok120Res.json()).notes["01007ef00011e000"], note120);

    // Invalid notes cases rejected with 400
    const badNoteCases = [
      [
        {
          title: "Bad Notes",
          author: "Alice",
          title_ids: ["01007ef00011e000"],
          notes: { "0100f2c0115b6000": "Unknown title id" },
        },
        "invalid_notes",
      ],
      [
        {
          title: "Bad Notes",
          author: "Alice",
          title_ids: ["01007ef00011e000"],
          notes: ["not-an-object"],
        },
        "invalid_notes",
      ],
      [
        {
          title: "Bad Notes",
          author: "Alice",
          title_ids: ["01007ef00011e000"],
          notes: { "01007ef00011e000": "https://example.com" },
        },
        "forbidden_content",
      ],
      [
        {
          title: "Bad Notes",
          author: "Alice",
          title_ids: ["01007ef00011e000"],
          notes: { "01007ef00011e000": "magnet:?xt=urn:btih:deadbeef" },
        },
        "forbidden_content",
      ],
      [
        {
          title: "Bad Notes",
          author: "Alice",
          title_ids: ["01007ef00011e000"],
          notes: { "01007ef00011e000": "patch.nsp" },
        },
        "forbidden_content",
      ],
      [
        {
          title: "Bad Notes",
          author: "Alice",
          title_ids: ["01007ef00011e000"],
          notes: { "01007ef00011e000": "Я".repeat(121) },
        },
        "invalid_note",
      ],
      [
        {
          title: "Bad Notes",
          author: "Alice",
          title_ids: ["01007ef00011e000"],
          notes: { "01007ef00011e000": "line1\nline2" },
        },
        "invalid_note",
      ],
      [
        {
          title: "Bad Notes",
          author: "Alice",
          title_ids: ["01007ef00011e000"],
          notes: { "01007ef00011e000": 123 },
        },
        "invalid_note",
      ],
    ];

    for (const [payload, expectedError] of badNoteCases) {
      const res = await handleRequest(
        await signedRequest(alice, "POST", "/v1/collections", payload, { timestamp: now + 3 }),
        env,
        ctx,
        { nowSec: now + 3, cache }
      );
      assert.equal(res.status, 400, `expected 400 for ${JSON.stringify(payload)}`);
      assert.equal((await res.json()).error, expectedError);
    }

    // Payload between 16 KiB and 32 KiB succeeds (100 games with Russian notes)
    const manyIds = Array.from({ length: 100 }, (_, i) => `01000000${String(i).padStart(8, "0")}`);
    const manyNotes = {};
    for (const id of manyIds) {
      manyNotes[id] = "Отличная игра для Switch — очень рекомендую пройти вместе с друзьями!";
    }
    const largePayload = {
      id: "large-ru-collection",
      title: "Большая коллекция",
      author: "Alice",
      title_ids: manyIds,
      notes: manyNotes,
    };
    const byteLen = encoder.encode(JSON.stringify(largePayload)).byteLength;
    assert.ok(byteLen > 16384 && byteLen <= 32768, `expected 16KiB < ${byteLen} <= 32KiB`);

    const largeRes = await handleRequest(
      await signedRequest(alice, "POST", "/v1/collections", largePayload, { timestamp: now + 4 }),
      env,
      ctx,
      { nowSec: now + 4, cache }
    );
    assert.equal(largeRes.status, 201);
    const largeCreated = await largeRes.json();
    assert.equal(largeCreated.title_ids.length, 100);
    assert.equal(Object.keys(largeCreated.notes).length, 100);
  } finally {
    db.close();
  }
});

test("hardening: zero title ID, bad percent-encoding, reserved authors, moderation, IPv6 /64, HEAD, summary & pagination", async () => {
  const db = createMockD1();
  const cache = createMockCache();
  const alice = await generateIdentity();
  const official = await generateIdentity();
  const banned = await generateIdentity();
  const env = { DB: db, OFFICIAL_PUBKEYS: official.pubkey, IP_HASH_PEPPER: "test-pepper" };
  const ctx = { waitUntil(p) { return p; } };
  const now = 1766100000;

  try {
    // IPv6 /64 normalization groups addresses from same /64
    assert.equal(
      normalizeIpForRateLimit("2001:db8:abcd:12::1"),
      normalizeIpForRateLimit("2001:db8:abcd:12:ffff:ffff:ffff:9999")
    );
    assert.notEqual(
      normalizeIpForRateLimit("2001:db8:abcd:12::1"),
      normalizeIpForRateLimit("2001:db8:abcd:13::1")
    );
    assert.equal(normalizeIpForRateLimit("::ffff:198.51.100.7"), "198.51.100.7");

    // Malformed percent-encoding returns 400 (never 500 URIError)
    let res = await handleRequest(new Request("https://collections.test/v1/collections/%E0%A4%A"), env, ctx, { nowSec: now });
    assert.equal(res.status, 400);
    assert.equal((await res.json()).error, "invalid_id");

    res = await handleRequest(new Request("https://collections.test/v1/collections/%61bc/like", { method: "POST" }), env, ctx, { nowSec: now });
    assert.equal(res.status, 400);
    assert.equal((await res.json()).error, "invalid_id");

    // All-zero Title ID rejected
    res = await handleRequest(
      await signedRequest(alice, "POST", "/v1/collections", {
        title: "Zero ID Test",
        author: "Alice",
        title_ids: ["0000000000000000"],
      }, { timestamp: now }),
      env,
      ctx,
      { nowSec: now, cache }
    );
    assert.equal(res.status, 400);
    assert.equal((await res.json()).error, "invalid_title_id");

    // Reserved author blocked for regular pubkey, allowed for OFFICIAL_PUBKEYS
    res = await handleRequest(
      await signedRequest(alice, "POST", "/v1/collections", {
        title: "Fake Official",
        author: "pipensx",
        title_ids: ["01007ef00011e000"],
      }, { timestamp: now }),
      env,
      ctx,
      { nowSec: now, cache }
    );
    assert.equal(res.status, 403);
    assert.equal((await res.json()).error, "reserved_author");

    res = await handleRequest(
      await signedRequest(official, "POST", "/v1/collections", {
        id: "official-zelda",
        title: "Official Zelda",
        description: "Curated Hyrule picks",
        author: "pipensx",
        title_ids: [
          "01007ef00011e000",
          "0100f2c0115b6000",
          "01006bb00c6f0000",
          "01002da013484000",
          "01008cf01baac000",
          "0100000000010000",
          "01006a800016e000",
        ],
        notes: { "01007ef00011e000": "Must play" },
      }, { timestamp: now }),
      env,
      ctx,
      { nowSec: now, cache }
    );
    assert.equal(res.status, 201);

    // Second collection by Alice (newer)
    res = await handleRequest(
      await signedRequest(alice, "POST", "/v1/collections", {
        id: "alice-indies",
        title: "Alice Indie Picks",
        description: "Cozy games",
        author: "Alice",
        title_ids: ["0100000000010000"],
      }, { timestamp: now + 10 }),
      env,
      ctx,
      { nowSec: now + 10, cache }
    );
    assert.equal(res.status, 201);

    // O(1) like idempotency & no-op unlike
    res = await handleRequest(
      await signedRequest(alice, "POST", "/v1/collections/official-zelda/like", null, { timestamp: now + 11 }),
      env,
      ctx,
      { nowSec: now + 11, cache }
    );
    assert.equal(res.status, 200);
    assert.deepEqual(await res.json(), { id: "official-zelda", likes: 1, liked: true });

    // Duplicate like stays 1
    res = await handleRequest(
      await signedRequest(alice, "POST", "/v1/collections/official-zelda/like", null, { timestamp: now + 12 }),
      env,
      ctx,
      { nowSec: now + 12, cache }
    );
    assert.equal(res.status, 200);
    assert.deepEqual(await res.json(), { id: "official-zelda", likes: 1, liked: true });

    // HEAD /v1/index.json and GET /v1/index_summary.json
    res = await handleRequest(new Request("https://collections.test/v1/index.json", { method: "HEAD" }), env, ctx, { nowSec: now + 13, cache });
    assert.equal(res.status, 200);
    assert.ok(res.headers.get("ETag"));
    assert.equal(await res.text(), "");

    res = await handleRequest(new Request("https://collections.test/v1/index_summary.json"), env, ctx, { nowSec: now + 13, cache });
    assert.equal(res.status, 200);
    const summary = await res.json();
    assert.equal(summary.collections.length, 2);
    assert.equal(summary.collections[0].id, "official-zelda");
    assert.equal(summary.collections[0].item_count, 7);
    assert.equal(summary.collections[0].notes_count, 1);
    assert.equal(summary.collections[0].preview_title_ids.length, 6);
    assert.equal(summary.collections[0].title_ids, undefined);

    // Paginated GET /v1/collections with sort=new and search q=
    res = await handleRequest(new Request("https://collections.test/v1/collections?sort=new&limit=1&offset=0"), env, ctx, { nowSec: now + 14 });
    assert.equal(res.status, 200);
    let page = await res.json();
    assert.equal(page.total, 2);
    assert.equal(page.collections.length, 1);
    assert.equal(page.collections[0].id, "alice-indies");

    res = await handleRequest(new Request("https://collections.test/v1/collections?q=Hyrule"), env, ctx, { nowSec: now + 14 });
    assert.equal(res.status, 200);
    page = await res.json();
    assert.equal(page.total, 1);
    assert.equal(page.collections[0].id, "official-zelda");

    // Moderation: hidden collection and banned pubkey are excluded
    await db.prepare("UPDATE collections SET hidden = 1 WHERE id = ?1").bind("alice-indies").run();
    res = await handleRequest(new Request("https://collections.test/v1/collections/alice-indies"), env, ctx, { nowSec: now + 15 });
    assert.equal(res.status, 404);

    await db.prepare("INSERT INTO banned_pubkeys (pubkey, reason, created_at) VALUES (?1, ?2, ?3)").bind(banned.pubkey, "spam", now + 15).run();
    res = await handleRequest(
      await signedRequest(banned, "POST", "/v1/collections", {
        title: "Spam List",
        author: "Spammer",
        title_ids: ["01007ef00011e000"],
      }, { timestamp: now + 16 }),
      env,
      ctx,
      { nowSec: now + 16, cache }
    );
    assert.equal(res.status, 403);
    assert.equal((await res.json()).error, "banned");
  } finally {
    db.close();
  }
});
