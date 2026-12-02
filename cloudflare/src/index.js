const JSON_HEADERS = {
  "Content-Type": "application/json; charset=utf-8",
  "Cache-Control": "no-store",
};
const MAX_BODY_BYTES = 2048;
const GOOGLE_JWKS_URL = "https://www.googleapis.com/oauth2/v3/certs";

let cachedGoogleKeys;
let nextUnknownKeyRefreshAt = 0;

function jsonResponse(body, status, corsHeaders) {
  return new Response(JSON.stringify(body), {
    status,
    headers: { ...JSON_HEADERS, ...corsHeaders },
  });
}

function corsHeaders(origin, allowedOrigin) {
  if (!origin || origin !== allowedOrigin) return {};
  return {
    "Access-Control-Allow-Origin": allowedOrigin,
    "Access-Control-Allow-Methods": "GET, POST, OPTIONS",
    "Access-Control-Allow-Headers": "Authorization, Content-Type",
    "Access-Control-Max-Age": "600",
    Vary: "Origin",
  };
}

function isValidConfig(value) {
  return value !== null &&
    typeof value === "object" &&
    Number.isInteger(value.activeSensor) &&
    (value.activeSensor === 0 || value.activeSensor === 1) &&
    Number.isFinite(value.humThreshold) &&
    value.humThreshold >= 0 &&
    value.humThreshold <= 100 &&
    Number.isFinite(value.tempThreshold) &&
    value.tempThreshold >= 0 &&
    value.tempThreshold <= 50;
}

function isValidSensor(value) {
  return value !== null &&
    typeof value === "object" &&
    Number.isFinite(value.humidity) &&
    value.humidity >= 0 &&
    value.humidity <= 100 &&
    Number.isFinite(value.temperature) &&
    value.temperature >= -50 &&
    value.temperature <= 100 &&
    Number.isFinite(value.humThreshold) &&
    value.humThreshold >= 0 &&
    value.humThreshold <= 100 &&
    Number.isFinite(value.tempThreshold) &&
    value.tempThreshold >= 0 &&
    value.tempThreshold <= 50 &&
    typeof value.error === "boolean";
}

function isValidState(value) {
  return value !== null &&
    typeof value === "object" &&
    Number.isInteger(value.activeSensor) &&
    (value.activeSensor === 0 || value.activeSensor === 1) &&
    isValidSensor(value.weather) &&
    isValidSensor(value.dht22);
}

function constantTimeEqual(left, right) {
  if (typeof left !== "string" || typeof right !== "string" || !left || !right) {
    return false;
  }
  const length = Math.max(left.length, right.length);
  let difference = left.length ^ right.length;
  for (let index = 0; index < length; index += 1) {
    difference |= (left.charCodeAt(index) || 0) ^ (right.charCodeAt(index) || 0);
  }
  return difference === 0;
}

function decodeBase64Url(value) {
  const base64 = value.replace(/-/g, "+").replace(/_/g, "/");
  const binary = atob(base64.padEnd(Math.ceil(base64.length / 4) * 4, "="));
  return Uint8Array.from(binary, (character) => character.charCodeAt(0));
}

async function getGoogleKeys(forceRefresh = false) {
  const now = Date.now();
  if (forceRefresh && now < nextUnknownKeyRefreshAt && cachedGoogleKeys) {
    return cachedGoogleKeys.keys;
  }
  if (!forceRefresh && cachedGoogleKeys && cachedGoogleKeys.expiresAt > now) {
    return cachedGoogleKeys.keys;
  }
  if (forceRefresh) nextUnknownKeyRefreshAt = now + 60000;

  const response = await fetch(GOOGLE_JWKS_URL, { cf: { cacheTtl: 300 } });
  if (!response.ok) throw new Error("Google signing keys are unavailable");

  const body = await response.json();
  if (!body || !Array.isArray(body.keys)) {
    throw new Error("Google signing key response is invalid");
  }

  const cacheControl = response.headers.get("Cache-Control") || "";
  const match = cacheControl.match(/max-age=(\d+)/i);
  const maxAge = match ? Math.min(Number(match[1]), 86400) : 300;
  cachedGoogleKeys = {
    keys: body.keys,
    expiresAt: now + Math.max(maxAge, 60) * 1000,
  };
  return cachedGoogleKeys.keys;
}

async function verifyGoogleIdToken(token, clientId, allowedEmail) {
  if (typeof token !== "string" || token.length > 8192) return false;
  const parts = token.split(".");
  if (parts.length !== 3) return false;

  let header;
  let claims;
  let signature;
  try {
    header = JSON.parse(new TextDecoder().decode(decodeBase64Url(parts[0])));
    claims = JSON.parse(new TextDecoder().decode(decodeBase64Url(parts[1])));
    signature = decodeBase64Url(parts[2]);
  } catch {
    return false;
  }
  if (!header || typeof header !== "object" || Array.isArray(header) ||
      !claims || typeof claims !== "object" || Array.isArray(claims) ||
      header.alg !== "RS256" || typeof header.kid !== "string") {
    return false;
  }

  let keys = await getGoogleKeys();
  let keyData = keys.find((key) => key.kid === header.kid);
  if (!keyData) {
    keys = await getGoogleKeys(true);
    keyData = keys.find((key) => key.kid === header.kid);
  }
  if (!keyData) return false;
  const key = await crypto.subtle.importKey(
    "jwk",
    keyData,
    { name: "RSASSA-PKCS1-v1_5", hash: "SHA-256" },
    false,
    ["verify"],
  );
  const signedContent = new TextEncoder().encode(`${parts[0]}.${parts[1]}`);
  const signatureValid = await crypto.subtle.verify(
    "RSASSA-PKCS1-v1_5",
    key,
    signature,
    signedContent,
  );
  const now = Math.floor(Date.now() / 1000);
  const audienceValid = claims.aud === clientId ||
    (Array.isArray(claims.aud) &&
      claims.aud.includes(clientId) &&
      claims.azp === clientId);

  return signatureValid &&
    audienceValid &&
    ["accounts.google.com", "https://accounts.google.com"].includes(claims.iss) &&
    Number.isFinite(claims.exp) &&
    claims.exp > now &&
    Number.isFinite(claims.iat) &&
    claims.iat <= now + 60 &&
    claims.email_verified === true &&
    typeof claims.email === "string" &&
    claims.email.toLowerCase() === allowedEmail.toLowerCase();
}

async function readJson(request) {
  const contentType = request.headers.get("Content-Type") || "";
  if (!/^application\/json(?:\s*;|$)/i.test(contentType)) return null;

  const contentLength = Number(request.headers.get("Content-Length") || 0);
  if (contentLength > MAX_BODY_BYTES) return null;
  const text = await request.text();
  if (new TextEncoder().encode(text).byteLength > MAX_BODY_BYTES) return null;
  try {
    return JSON.parse(text);
  } catch {
    return null;
  }
}

function controllerStore(env) {
  const id = env.CONTROLLER_STORE.idFromName("primary-controller");
  return env.CONTROLLER_STORE.get(id);
}

async function fetchStore(env, path, init) {
  const stub = controllerStore(env);
  return stub.fetch(`https://controller.internal${path}`, init);
}

async function handleRequest(request, env) {
  const url = new URL(request.url);
  const origin = request.headers.get("Origin");
  const allowedOrigin = env.PAGES_ORIGIN;
  const headers = corsHeaders(origin, allowedOrigin);

  if (origin && origin !== allowedOrigin) {
    return jsonResponse({ error: "Origin not allowed" }, 403, {});
  }
  if (request.method === "OPTIONS") {
    if (!origin || origin !== allowedOrigin || !url.pathname.startsWith("/api/")) {
      return jsonResponse({ error: "Origin not allowed" }, 403, {});
    }
    const requestedHeaders = (request.headers.get("Access-Control-Request-Headers") || "")
      .split(",")
      .map((header) => header.trim().toLowerCase())
      .filter(Boolean);
    if (requestedHeaders.some((header) => !["authorization", "content-type"].includes(header))) {
      return jsonResponse({ error: "Request header not allowed" }, 403, {});
    }
    return new Response(null, { status: 204, headers });
  }

  if (url.pathname === "/api/device/poll" && request.method === "POST") {
    if (!env.DEVICE_API_TOKEN) {
      return jsonResponse({ error: "Device authentication is not configured" }, 503, headers);
    }
    const authorization = request.headers.get("Authorization") || "";
    const suppliedToken = authorization.startsWith("Bearer ")
      ? authorization.slice(7)
      : "";
    if (!constantTimeEqual(suppliedToken, env.DEVICE_API_TOKEN)) {
      return jsonResponse({ error: "Unauthorized device" }, 401, headers);
    }
    const body = await readJson(request);
    const state = body && body.state ? body.state : body;
    const localConfig = body && body.state ? body.localConfig : null;
    const localRevision = body && body.state ? body.localRevision : null;
    if (!isValidState(state) ||
        (localConfig !== null && localConfig !== undefined &&
         (!isValidConfig(localConfig) ||
          !Number.isInteger(localRevision) ||
          localRevision < 0 ||
          localRevision > 0xffffffff))) {
      return jsonResponse({ error: "Invalid controller state" }, 400, headers);
    }
    const result = await fetchStore(env, "/internal/poll", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ state, localConfig, localRevision }),
    });
    return new Response(result.body, { status: result.status, headers: JSON_HEADERS });
  }

  if (url.pathname !== "/api/state" && url.pathname !== "/api/config") {
    return jsonResponse({ error: "Not found" }, 404, headers);
  }

  const authorization = request.headers.get("Authorization") || "";
  if (!env.GOOGLE_CLIENT_ID || !env.ALLOWED_GOOGLE_EMAIL) {
    return jsonResponse({ error: "Dashboard authentication is not configured" }, 503, headers);
  }
  const idToken = authorization.startsWith("Bearer ")
    ? authorization.slice(7)
    : "";
  if (!await verifyGoogleIdToken(
    idToken,
    env.GOOGLE_CLIENT_ID,
    env.ALLOWED_GOOGLE_EMAIL,
  )) {
    return jsonResponse({ error: "Sign in with the authorized Google account" }, 401, headers);
  }

  if (url.pathname === "/api/state" && request.method === "GET") {
    const result = await fetchStore(env, "/internal/state");
    return new Response(result.body, { status: result.status, headers: { ...JSON_HEADERS, ...headers } });
  }
  if (url.pathname === "/api/config" && request.method === "POST") {
    const config = await readJson(request);
    if (!isValidConfig(config)) {
      return jsonResponse({ error: "Invalid sensor or setpoint" }, 400, headers);
    }
    const result = await fetchStore(env, "/internal/config", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify(config),
    });
    return new Response(result.body, { status: result.status, headers: { ...JSON_HEADERS, ...headers } });
  }

  return jsonResponse({ error: "Method not allowed" }, 405, headers);
}

export class ControllerStore {
  constructor(state) {
    this.storage = state.storage;
  }

  async fetch(request) {
    const { pathname } = new URL(request.url);
    if (pathname === "/internal/poll" && request.method === "POST") {
      const payload = await request.json();
      const state = payload.state || payload;
      let config = await this.storage.get("config") || initialConfig(state);
      if (payload.localConfig) {
        const lastLocalRevision = await this.storage.get("lastLocalRevision");
        if (payload.localRevision !== lastLocalRevision) {
          config = payload.localConfig;
          await this.storage.put("lastLocalRevision", payload.localRevision);
        }
      }
      await this.storage.put({
        state,
        config,
        lastSeen: Date.now(),
      });
      return Response.json(config);
    }

    if (pathname === "/internal/state" && request.method === "GET") {
      const saved = await this.storage.get(["state", "lastSeen"]);
      if (!saved.state) {
        return Response.json({ error: "Controller has not connected yet" }, { status: 503 });
      }
      return Response.json({ ...saved.state, lastSeen: saved.lastSeen });
    }

    if (pathname === "/internal/config" && request.method === "POST") {
      const config = await request.json();
      await this.storage.put("config", config);
      return Response.json({ ok: true });
    }

    return Response.json({ error: "Not found" }, { status: 404 });
  }
}

function initialConfig(state) {
  const active = state.activeSensor === 0 ? state.weather : state.dht22;
  return {
    activeSensor: state.activeSensor,
    humThreshold: active.humThreshold,
    tempThreshold: active.tempThreshold,
  };
}

export default {
  async fetch(request, env) {
    try {
      return await handleRequest(request, env);
    } catch (error) {
      console.error("Controller API request failed", error);
      const origin = request.headers.get("Origin");
      return jsonResponse(
        { error: "Controller API temporarily unavailable" },
        500,
        corsHeaders(origin, env.PAGES_ORIGIN),
      );
    }
  },
};

export {
  constantTimeEqual,
  corsHeaders,
  isValidConfig,
  isValidState,
  isValidSensor,
  readJson,
  verifyGoogleIdToken,
};
