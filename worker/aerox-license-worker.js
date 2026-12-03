// AeroX beta license Worker.
//
// LICENSES KV holds one record per key:
//   { "active": true, "plan": "beta", "max_devices": 1,
//     "expires_at": "2027-01-01T00:00:00Z",
//     "devices": ["<48 hex chars>", ...] }
//
// The first install_id to present a key is appended to "devices". Later
// installs are refused once the list reaches max_devices. Key revocation is a
// manual KV edit.
//
// This endpoint receives license keys and a random per-install id only.
// Roblox cookies are validated directly against Roblox and are never sent here.

const json = (body, status = 200) => new Response(JSON.stringify(body), {
  status,
  headers: { "content-type": "application/json", "cache-control": "no-store" },
});

const validKey = value => typeof value === "string" &&
  /^[A-Za-z0-9_-]{8,128}$/.test(value.trim());

const validInstallId = value => typeof value === "string" &&
  /^[0-9a-f]{48}$/.test(value.trim());

export default {
  async fetch(request, env) {
    try {
      const url = new URL(request.url);
      if (request.method !== "POST" || url.pathname !== "/v1/license/validate") {
        return json({ active: false, error: "not_found" }, 404);
      }

      let body;
      try {
        body = await request.json();
      } catch (_) {
        return json({ active: false, error: "invalid_json" }, 400);
      }

      const key = typeof body.key === "string" ? body.key.trim() : "";
      const installId = typeof body.install_id === "string" ? body.install_id.trim() : "";
      if (!validKey(key) || !validInstallId(installId)) {
        return json({ active: false, error: "invalid_request" }, 400);
      }

      const definition = await env.LICENSES.get(key, "json");
      if (!definition || definition.active !== true) {
        return json({ active: false, error: "unknown_key" });
      }
      if (definition.expires_at && Date.parse(definition.expires_at) <= Date.now()) {
        return json({ active: false, error: "expired" });
      }

      const maxDevices = Number(definition.max_devices || 1);
      const devices = Array.isArray(definition.devices) ? definition.devices.slice() : [];
      const known = devices.includes(installId);

      if (!known) {
        if (devices.length >= maxDevices) {
          return json({ active: false, error: "device_limit" }, 409);
        }
        devices.push(installId);
        await env.LICENSES.put(key, JSON.stringify({
          ...definition,
          devices,
          bound_at: new Date().toISOString(),
        }));
      }

      return json({
        active: true,
        plan: definition.plan || "beta",
        expires_at: definition.expires_at || null,
        device_bound: true,
      });
    } catch (error) {
      return json({ active: false, error: "worker_failure", detail: String(error) }, 500);
    }
  },
};
