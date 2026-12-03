// AeroX beta license Worker.
// LICENSES KV stores license definitions. Durable Objects make first-device
// binding atomic; KV alone is eventually consistent and allows races.
// Never accept or store Roblox cookies here.

const json = (body, status = 200) => new Response(JSON.stringify(body), {
  status,
  headers: { "content-type": "application/json", "cache-control": "no-store" },
});

const validKey = value => typeof value === "string" &&
  /^[A-Za-z0-9_-]{8,128}$/.test(value.trim());

async function digest(value) {
  const bytes = new TextEncoder().encode(value);
  const hash = await crypto.subtle.digest("SHA-256", bytes);
  return [...new Uint8Array(hash)].map(x => x.toString(16).padStart(2, "0")).join("");
}

export class LicenseBinding {
  constructor(state, env) { this.state = state; this.env = env; }

  async fetch(request) {
    const body = await request.json();
    const key = body.key.trim();
    const installHash = await digest(body.install_id.trim());
    const definition = await this.env.LICENSES.get(key, "json");
    if (!definition || definition.active !== true) return json({ active: false });
    if (definition.expires_at && Date.parse(definition.expires_at) <= Date.now()) {
      return json({ active: false, error: "expired" });
    }

    const current = await this.state.storage.get("binding") || {
      devices: [],
      max_devices: Number(definition.max_devices || 1),
    };
    const devices = Array.isArray(current.devices) ? current.devices : [];
    const known = devices.includes(installHash);
    if (!known && devices.length >= current.max_devices) {
      return json({ active: false, error: "device_limit" }, 409);
    }
    if (!known) {
      devices.push(installHash);
      await this.state.storage.put("binding", {
        devices,
        max_devices: current.max_devices,
        bound_at: new Date().toISOString(),
      });
    }
    return json({
      active: true,
      plan: definition.plan || "beta",
      expires_at: definition.expires_at || null,
      device_bound: true,
    });
  }
}

export default {
  async fetch(request, env) {
    const url = new URL(request.url);
    if (request.method !== "POST" || url.pathname !== "/v1/license/validate") {
      return json({ active: false, error: "not_found" }, 404);
    }
    let body;
    try { body = await request.json(); } catch (_) {
      return json({ active: false, error: "invalid_json" }, 400);
    }
    const key = typeof body.key === "string" ? body.key.trim() : "";
    const installId = typeof body.install_id === "string" ? body.install_id.trim() : "";
    if (!validKey(key) || !/^[0-9a-f]{48}$/.test(installId)) {
      return json({ active: false, error: "invalid_request" }, 400);
    }
    const id = env.LICENSE_BINDINGS.idFromName(key);
    return env.LICENSE_BINDINGS.get(id).fetch("https://binding/claim", {
      method: "POST",
      headers: { "content-type": "application/json" },
      body: JSON.stringify({ key, install_id: installId }),
    });
  },
};
