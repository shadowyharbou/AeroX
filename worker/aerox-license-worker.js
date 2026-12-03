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

// Durable Object that handles license binding claims directly.
export class LicenseBinding {
  constructor(state, env) { this.state = state; this.env = env; }

  async fetch(request) {
    // This is called directly via stub.fetch() from the global worker.
    // We only handle POST requests for claim operations.
    if (request.method !== "POST") {
      return new Response(JSON.stringify({ error: "method_not_allowed" }), { status: 405 });
    }
    let body;
    try { body = await request.json(); } catch (_) {
      return new Response(JSON.stringify({ error: "invalid_json" }), { status: 400 });
    }
    const key = body.key.trim();
    const installId = body.install_id.trim();
    if (!validKey(key) || !/^[0-9a-f]{48}$/.test(installId)) {
      return new Response(JSON.stringify({ error: "invalid_request" }), { status: 400 });
    }
    const definition = await this.env.LICENSES.get(key, "json");
    if (!definition || definition.active !== true) return new Response(JSON.stringify({ active: false }));
    if (definition.expires_at && Date.parse(definition.expires_at) <= Date.now()) {
      return new Response(JSON.stringify({ active: false, error: "expired" }));
    }
    const current = await this.state.storage.get("binding") || {
      devices: [],
      max_devices: Number(definition.max_devices || 1),
    };
    const devices = Array.isArray(current.devices) ? current.devices : [];
    const known = devices.includes(installId);
    if (!known && devices.length >= current.max_devices) {
      return new Response(JSON.stringify({ active: false, error: "device_limit" }), { status: 409 });
    }
    if (!known) {
      devices.push(installId);
      await this.state.storage.put("binding", {
        devices,
        max_devices: current.max_devices,
        bound_at: new Date().toISOString(),
      });
    }
    return new Response(JSON.stringify({
      active: true,
      plan: definition.plan || "beta",
      expires_at: definition.expires_at || null,
      device_bound: true,
    }));
  }
}

// Global worker entry point.
// Routes /v1/license/validate to the LicenseBinding Durable Object.
export default {
  async fetch(request, env) {
    const url = new URL(request.url);
    if (request.method !== "POST" || url.pathname !== "/v1/license/validate") {
      return new Response(JSON.stringify({ active: false, error: "not_found" }), { status: 404 });
    }
    let body;
    try { body = await request.json(); } catch (_) {
      return new Response(JSON.stringify({ active: false, error: "invalid_json" }), { status: 400 });
    }
    const key = typeof body.key === "string" ? body.key.trim() : "";
    const installId = typeof body.install_id === "string" ? body.install_id.trim() : "";
    if (!validKey(key) || !/^[0-9a-f]{48}$/.test(installId)) {
      return new Response(JSON.stringify({ active: false, error: "invalid_request" }), { status: 400 });
    }
    // Route to the LicenseBinding Durable Object.
    // The stub.fetch() will invoke the DO's fetch() handler directly.
    const stub = env.LICENSE_BINDINGS.idFromName(key);
    // Pass the claim payload directly to the DO.
    return stub.fetch(new Request("https://aerox.darlene-rand-1994.workers.dev/claim", {
      method: "POST",
      headers: { "content-type": "application/json" },
      body: JSON.stringify({ key, install_id: installId }),
    }));
  },
};