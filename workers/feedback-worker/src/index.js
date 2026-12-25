const MAX_FILES = 4;
const MAX_TOTAL_BYTES = 10 * 1024 * 1024; // 10 MB
const ALLOWED_EXT = /\.(log|txt|zip|jpe?g|png|webp)$/i;
const TEXT_LOG_EXT = /\.(log|txt)$/i;

const PIPENSX_LOG_MARKERS =
  /(?:\[\d+\]\s+\[(?:startup|ui|metadata|catalog|download|install|web|debrid|torrent|net|update|storage|error|warn)\]|Borealis\s+createWindow|CatalogService|DownloadManager|MainActivity|GameMetadataService|InstalledTitleService|pipensx)/i;

const ATMOSPHERE_CRASH_MARKERS =
  /(?:Atmosph[eè]re\s+Crash\s+Report|Report\s+formatted\s+by\s+Atmosph[eè]re|Program\s+ID:\s*[0-9a-fA-F]{16})/i;

const TYPE_META = {
  bug: { tag: "Bug", label: "bug", requireLogs: true },
  autodeploy_check: { tag: "Autodeploy Check", label: "autodeploy-check", requireLogs: false },
  catalog_request: { tag: "Catalog Request", label: "catalog-request", requireLogs: false },
  feedback: { tag: "Feedback", label: "enhancement", requireLogs: false },
  question: { tag: "Question", label: "question", requireLogs: false }
};

function resolveCorsOrigin(request, env) {
  const allowed = (env.ALLOWED_ORIGIN || "").trim();
  if (!allowed || allowed === "*") return "*";

  const origin = request.headers.get("Origin") || "";
  const list = allowed.split(",").map((s) => s.trim()).filter(Boolean);
  return list.includes(origin) ? origin : null;
}

function jsonResponse(body, status, corsOrigin) {
  const headers = {
    "Content-Type": "application/json; charset=utf-8",
    "Access-Control-Allow-Methods": "POST, OPTIONS",
    "Access-Control-Allow-Headers": "Content-Type"
  };
  if (corsOrigin) {
    headers["Access-Control-Allow-Origin"] = corsOrigin;
    headers["Vary"] = "Origin";
  }
  return new Response(JSON.stringify(body), { status, headers });
}

function cleanField(formData, name, maxLen) {
  return String(formData.get(name) || "").trim().slice(0, maxLen);
}

function buildIssueTitle(typeTag, gameName, description) {
  const firstLine = (gameName ? `${gameName} — ` : "") + description.split(/\r?\n/)[0].trim();
  const short = firstLine.length > 72 ? `${firstLine.slice(0, 69)}...` : firstLine;
  return `[${typeTag}] ${short}`;
}

async function validateTextLogFile(file) {
  const slice = file.slice(0, 65536);
  const text = await slice.text();
  if (!text.trim()) {
    return `File "${file.name}" is empty. Attach /switch/pipensx/pipensx.log or a photo of the QR logs screen.`;
  }
  if (PIPENSX_LOG_MARKERS.test(text)) {
    return null;
  }
  if (ATMOSPHERE_CRASH_MARKERS.test(text)) {
    return `File "${file.name}" looks like an Atmosphère crash report, not pipensx.log. Please attach /switch/pipensx/pipensx.log or a photo of the 3x Minus QR logs screen.`;
  }
  return `File "${file.name}" does not look like a pipensx.log file. Please attach /switch/pipensx/pipensx.log or a photo of the 3x Minus QR logs screen.`;
}

function buildStructuredMetadataLines(payload) {
  const items = [
    payload.category ? `- **Category:** ${payload.category}` : null,
    payload.wizardPath ? `- **Wizard path:** ${payload.wizardPath}` : null,
    payload.gameName ? `- **Game / Port:** ${payload.gameName}` : null,
    payload.launchMode ? `- **Launch mode:** ${payload.launchMode}` : null,
    payload.source ? `- **Download source:** ${payload.source}` : null,
    payload.stage ? `- **Stage:** ${payload.stage}` : null,
    payload.version ? `- **Version / Firmware:** ${payload.version}` : null,
    payload.verification ? `- **Client verification:** ${payload.verification}` : null
  ].filter(Boolean);
  return items;
}

async function createGitHubIssue(env, payload) {
  if (!env.GITHUB_TOKEN || !env.GITHUB_REPO) {
    return { attempted: false, ok: false, url: "" };
  }

  const { typeInfo, description, contact, files, gameName } = payload;
  const metaLines = buildStructuredMetadataLines(payload);
  const fileLines = files.length
    ? files.map((f) => `- \`${f.name}\` (${f.size} bytes)`).join("\n")
    : "_No attachments_";

  const bodyParts = [
    `### Type\n${typeInfo.tag}`,
    metaLines.length ? `### Diagnostics\n${metaLines.join("\n")}` : null,
    `### Description\n${description}`,
    contact ? `### Contact\n${contact}` : null,
    `### Attachments (forwarded to Telegram)\n${fileLines}`
  ].filter(Boolean);

  const labels = ["user-report", typeInfo.label];

  const res = await fetch(`https://api.github.com/repos/${env.GITHUB_REPO}/issues`, {
    method: "POST",
    headers: {
      Authorization: `Bearer ${env.GITHUB_TOKEN}`,
      Accept: "application/vnd.github+json",
      "User-Agent": "pipensx-feedback-worker",
      "Content-Type": "application/json"
    },
    body: JSON.stringify({
      title: buildIssueTitle(typeInfo.tag, gameName, description),
      body: bodyParts.join("\n\n"),
      labels
    })
  });

  if (!res.ok) {
    return { attempted: true, ok: false, url: "" };
  }
  const data = await res.json();
  return { attempted: true, ok: true, url: data.html_url || "" };
}

async function sendTelegramReport(env, payload, issueUrl) {
  if (!env.TELEGRAM_BOT_TOKEN || !env.TELEGRAM_CHAT_ID) {
    return { attempted: false, ok: false };
  }

  const { typeInfo, description, contact, files } = payload;
  const base = `https://api.telegram.org/bot${env.TELEGRAM_BOT_TOKEN}`;
  const lines = [
    `[pipensx] ${typeInfo.tag}`,
    issueUrl ? `Issue: ${issueUrl}` : null,
    payload.wizardPath ? `Path: ${payload.wizardPath}` : null,
    payload.gameName ? `Game/Port: ${payload.gameName}` : null,
    payload.launchMode ? `Launch: ${payload.launchMode}` : null,
    payload.source ? `Source: ${payload.source}` : null,
    payload.stage ? `Stage: ${payload.stage}` : null,
    payload.version ? `Version: ${payload.version}` : null,
    payload.verification ? `Check: ${payload.verification}` : null,
    contact ? `Contact: ${contact}` : null,
    "",
    description
  ].filter((line) => line !== null);

  const text = lines.join("\n").slice(0, 4000);
  const msgRes = await fetch(`${base}/sendMessage`, {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify({
      chat_id: env.TELEGRAM_CHAT_ID,
      text
    })
  });

  if (!msgRes.ok) {
    return { attempted: true, ok: false };
  }

  // Send all attachments as documents (not compressed photos) so dense QR codes stay sharp.
  for (const file of files) {
    const fd = new FormData();
    fd.append("chat_id", env.TELEGRAM_CHAT_ID);
    fd.append("document", file, file.name);
    if (issueUrl) {
      fd.append("caption", issueUrl);
    }
    const docRes = await fetch(`${base}/sendDocument`, {
      method: "POST",
      body: fd
    });
    if (!docRes.ok) {
      return { attempted: true, ok: false };
    }
  }

  return { attempted: true, ok: true };
}

export default {
  async fetch(request, env) {
    const corsOrigin = resolveCorsOrigin(request, env);
    if (!corsOrigin) {
      return jsonResponse({ ok: false, error: "Origin not allowed." }, 403, null);
    }

    if (request.method === "OPTIONS") {
      return new Response(null, {
        status: 204,
        headers: {
          "Access-Control-Allow-Methods": "POST, OPTIONS",
          "Access-Control-Allow-Headers": "Content-Type",
          "Access-Control-Allow-Origin": corsOrigin,
          Vary: "Origin"
        }
      });
    }

    if (request.method !== "POST") {
      return jsonResponse({ ok: false, error: "Method not allowed." }, 405, corsOrigin);
    }

    let formData;
    try {
      formData = await request.formData();
    } catch {
      return jsonResponse({ ok: false, error: "Invalid multipart form data." }, 400, corsOrigin);
    }

    const rawType = cleanField(formData, "type", 40) || "bug";
    const typeInfo = TYPE_META[rawType] || TYPE_META.bug;
    const description = cleanField(formData, "description", 4000);
    const version = cleanField(formData, "version", 120);
    const contact = cleanField(formData, "contact", 120);
    const category = cleanField(formData, "category", 64);
    const wizardPath = cleanField(formData, "wizardPath", 240);
    const gameName = cleanField(formData, "gameName", 160);
    const launchMode = cleanField(formData, "launchMode", 64);
    const source = cleanField(formData, "source", 64);
    const stage = cleanField(formData, "stage", 120);
    const verification = cleanField(formData, "verification", 200);

    if (!description) {
      return jsonResponse({ ok: false, error: "Description is required." }, 400, corsOrigin);
    }

    const files = formData
      .getAll("files")
      .filter((item) => item && typeof item === "object" && "arrayBuffer" in item && item.size > 0);

    if (typeInfo.requireLogs && files.length === 0) {
      return jsonResponse(
        { ok: false, error: "At least one pipensx.log file or QR log photo is required for bug reports." },
        400,
        corsOrigin
      );
    }
    if (files.length > MAX_FILES) {
      return jsonResponse({ ok: false, error: `Maximum ${MAX_FILES} files allowed.` }, 400, corsOrigin);
    }

    let totalBytes = 0;
    for (const file of files) {
      const name = file.name || "";
      if (!ALLOWED_EXT.test(name)) {
        return jsonResponse({ ok: false, error: "Unsupported file type." }, 400, corsOrigin);
      }
      totalBytes += file.size;
      if (TEXT_LOG_EXT.test(name)) {
        const logError = await validateTextLogFile(file);
        if (logError) {
          return jsonResponse({ ok: false, error: logError }, 400, corsOrigin);
        }
      }
    }
    if (totalBytes > MAX_TOTAL_BYTES) {
      return jsonResponse({ ok: false, error: "Total file size exceeds 10 MB." }, 400, corsOrigin);
    }

    const payload = {
      typeInfo,
      description,
      version,
      contact,
      category,
      wizardPath,
      gameName,
      launchMode,
      source,
      stage,
      verification,
      files
    };

    const gh = await createGitHubIssue(env, payload);
    const tg = await sendTelegramReport(env, payload, gh.url);

    if (!gh.ok && !tg.ok) {
      return jsonResponse(
        { ok: false, error: "Report delivery failed on the server. Check Worker secrets." },
        502,
        corsOrigin
      );
    }

    return jsonResponse(
      {
        ok: true,
        issueUrl: gh.url || null
      },
      200,
      corsOrigin
    );
  }
};
