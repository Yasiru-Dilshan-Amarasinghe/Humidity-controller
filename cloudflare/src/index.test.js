import test from "node:test";
import assert from "node:assert/strict";

import {
  ControllerStore,
  constantTimeEqual,
  corsHeaders,
  isValidConfig,
  isValidState,
  verifyGoogleIdToken,
} from "./index.js";
import worker from "./index.js";

const sampleState = {
  activeSensor: 0,
  weather: {
    humidity: 45.5,
    temperature: 23.2,
    humThreshold: 60,
    tempThreshold: 32,
    error: false,
  },
  dht22: {
    humidity: 46,
    temperature: 23.4,
    humThreshold: 55,
    tempThreshold: 31,
    error: false,
  },
};

test("validates bounded setpoints and rejects invalid sensors", () => {
  assert.equal(isValidConfig({ activeSensor: 1, humThreshold: 0, tempThreshold: 50 }), true);
  assert.equal(isValidConfig({ activeSensor: 2, humThreshold: 50, tempThreshold: 20 }), false);
  assert.equal(isValidConfig({ activeSensor: 0, humThreshold: 101, tempThreshold: 20 }), false);
  assert.equal(isValidConfig({ activeSensor: 0, humThreshold: 50, tempThreshold: 51 }), false);
});

test("validates complete sensor state and rejects non-finite readings", () => {
  assert.equal(isValidState(sampleState), true);
  assert.equal(isValidState({
    ...sampleState,
    weather: { ...sampleState.weather, humidity: 101 },
  }), false);
  assert.equal(isValidState({
    ...sampleState,
    dht22: { ...sampleState.dht22, temperature: Infinity },
  }), false);
});

test("compares device tokens without accepting unequal lengths", () => {
  assert.equal(constantTimeEqual("a".repeat(64), "a".repeat(64)), true);
  assert.equal(constantTimeEqual("a".repeat(63), "a".repeat(64)), false);
  assert.equal(constantTimeEqual("", ""), false);
});

test("limits CORS headers to the configured Pages origin", () => {
  const allowed = corsHeaders("https://dashboard.example", "https://dashboard.example");
  assert.equal(allowed["Access-Control-Allow-Origin"], "https://dashboard.example");
  assert.equal(
    corsHeaders("https://attacker.example", "https://dashboard.example")["Access-Control-Allow-Origin"],
    undefined,
  );
});

test("stores latest readings and applies remote configuration to device polls", async () => {
  const storageData = new Map();
  const store = new ControllerStore({
    storage: {
      async get(key) {
        if (Array.isArray(key)) {
          return Object.fromEntries(key.map((item) => [item, storageData.get(item)]));
        }
        return storageData.get(key);
      },
      async put(key, value) {
        if (typeof key === "object") {
          for (const [item, itemValue] of Object.entries(key)) {
            storageData.set(item, itemValue);
          }
        } else {
          storageData.set(key, value);
        }
      },
    },
  });

  const initialPoll = await store.fetch(new Request("https://internal/internal/poll", {
    method: "POST",
    body: JSON.stringify(sampleState),
  }));
  assert.deepEqual(await initialPoll.json(), {
    activeSensor: 0,
    humThreshold: 60,
    tempThreshold: 32,
  });

  const config = { activeSensor: 1, humThreshold: 58, tempThreshold: 29 };
  await store.fetch(new Request("https://internal/internal/config", {
    method: "POST",
    body: JSON.stringify(config),
  }));
  const nextPoll = await store.fetch(new Request("https://internal/internal/poll", {
    method: "POST",
    body: JSON.stringify(sampleState),
  }));
  assert.deepEqual(await nextPoll.json(), config);

  const response = await store.fetch(new Request("https://internal/internal/state"));
  const savedState = await response.json();
  assert.equal(savedState.weather.humidity, sampleState.weather.humidity);
  assert.equal(Number.isFinite(savedState.lastSeen), true);

  const localConfig = { activeSensor: 1, humThreshold: 62, tempThreshold: 27 };
  const localChangePoll = await store.fetch(new Request("https://internal/internal/poll", {
    method: "POST",
    body: JSON.stringify({ state: sampleState, localConfig, localRevision: 42 }),
  }));
  assert.deepEqual(await localChangePoll.json(), localConfig);

  const cloudConfig = { activeSensor: 0, humThreshold: 48, tempThreshold: 24 };
  await store.fetch(new Request("https://internal/internal/config", {
    method: "POST",
    body: JSON.stringify(cloudConfig),
  }));
  const repeatedLocalPoll = await store.fetch(new Request("https://internal/internal/poll", {
    method: "POST",
    body: JSON.stringify({ state: sampleState, localConfig, localRevision: 42 }),
  }));
  assert.deepEqual(await repeatedLocalPoll.json(), cloudConfig);
});

test("verifies Google token signature, audience, issuer, and email allowlist", async () => {
  const originalFetch = globalThis.fetch;
  const { publicKey, privateKey } = await crypto.subtle.generateKey({
    name: "RSASSA-PKCS1-v1_5",
    modulusLength: 2048,
    publicExponent: new Uint8Array([1, 0, 1]),
    hash: "SHA-256",
  }, true, ["sign", "verify"]);
  const jwk = await crypto.subtle.exportKey("jwk", publicKey);
  jwk.kid = "test-key";
  globalThis.fetch = async () => new Response(JSON.stringify({ keys: [jwk] }), {
    headers: { "Cache-Control": "public, max-age=60" },
  });

  try {
    const encode = (value) => Buffer.from(JSON.stringify(value)).toString("base64url");
    const header = encode({ alg: "RS256", kid: "test-key" });
    const clientId = "test-client.apps.googleusercontent.com";
    const claims = {
      iss: "https://accounts.google.com",
      aud: clientId,
      email: "owner@example.com",
      email_verified: true,
      exp: Math.floor(Date.now() / 1000) + 300,
      iat: Math.floor(Date.now() / 1000),
    };
    const payload = encode(claims);
    const signed = `${header}.${payload}`;
    const signature = await crypto.subtle.sign(
      "RSASSA-PKCS1-v1_5",
      privateKey,
      new TextEncoder().encode(signed),
    );
    const token = `${signed}.${Buffer.from(signature).toString("base64url")}`;

    assert.equal(await verifyGoogleIdToken(token, clientId, "OWNER@example.com"), true);
    assert.equal(await verifyGoogleIdToken(token, clientId, "other@example.com"), false);
    assert.equal(await verifyGoogleIdToken(`${header}.${payload}.%%%`, clientId, "owner@example.com"), false);

    const storageData = new Map();
    const store = new ControllerStore({
      storage: {
        async get(key) {
          if (Array.isArray(key)) {
            return Object.fromEntries(key.map((item) => [item, storageData.get(item)]));
          }
          return storageData.get(key);
        },
        async put(key, value) {
          if (typeof key === "object") {
            for (const [item, itemValue] of Object.entries(key)) {
              storageData.set(item, itemValue);
            }
          } else {
            storageData.set(key, value);
          }
        },
      },
    });
    const env = {
      PAGES_ORIGIN: "https://dashboard.example",
      GOOGLE_CLIENT_ID: clientId,
      ALLOWED_GOOGLE_EMAIL: "owner@example.com",
      DEVICE_API_TOKEN: "a".repeat(64),
      CONTROLLER_STORE: {
        idFromName: () => "controller",
        get: () => ({
          fetch: (input, init) => store.fetch(new Request(input, init)),
        }),
      },
    };
    const config = { activeSensor: 1, humThreshold: 58, tempThreshold: 29 };
    const savedConfig = await worker.fetch(new Request("https://api.example/api/config", {
      method: "POST",
      headers: {
        Authorization: `Bearer ${token}`,
        Origin: env.PAGES_ORIGIN,
        "Content-Type": "application/json",
      },
      body: JSON.stringify(config),
    }), env);
    assert.equal(savedConfig.status, 200);
    assert.equal(savedConfig.headers.get("Access-Control-Allow-Origin"), env.PAGES_ORIGIN);

    const devicePoll = await worker.fetch(new Request("https://api.example/api/device/poll", {
      method: "POST",
      headers: {
        Authorization: `Bearer ${env.DEVICE_API_TOKEN}`,
        "Content-Type": "application/json",
      },
      body: JSON.stringify(sampleState),
    }), env);
    assert.deepEqual(await devicePoll.json(), config);

    const readings = await worker.fetch(new Request("https://api.example/api/state", {
      headers: {
        Authorization: `Bearer ${token}`,
        Origin: env.PAGES_ORIGIN,
      },
    }), env);
    assert.equal(readings.status, 200);
    assert.equal((await readings.json()).weather.humidity, sampleState.weather.humidity);
  } finally {
    globalThis.fetch = originalFetch;
  }
});

test("rejects foreign browser origins and invalid device tokens", async () => {
  const env = {
    PAGES_ORIGIN: "https://dashboard.example",
    DEVICE_API_TOKEN: "a".repeat(64),
    CONTROLLER_STORE: {
      idFromName() {
        throw new Error("Store must not be reached for unauthorized requests");
      },
    },
  };
  const foreignOrigin = await worker.fetch(new Request("https://api.example/api/state", {
    headers: { Origin: "https://attacker.example" },
  }), env);
  assert.equal(foreignOrigin.status, 403);

  const preflight = await worker.fetch(new Request("https://api.example/api/config", {
    method: "OPTIONS",
    headers: {
      Origin: "https://dashboard.example",
      "Access-Control-Request-Method": "POST",
      "Access-Control-Request-Headers": "authorization,content-type",
    },
  }), env);
  assert.equal(preflight.status, 204);
  assert.equal(
    preflight.headers.get("Access-Control-Allow-Origin"),
    "https://dashboard.example",
  );

  const badToken = await worker.fetch(new Request("https://api.example/api/device/poll", {
    method: "POST",
    headers: {
      Authorization: "Bearer " + "b".repeat(64),
      "Content-Type": "application/json",
    },
    body: JSON.stringify(sampleState),
  }), env);
  assert.equal(badToken.status, 401);
});
