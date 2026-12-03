// Cloudflare Worker: AeroX beta license validation.
// KV namespace bindings: LICENSES and REDEEM_CODES.
// LICENSES[key] = {"active":true,"expires_at":"2027-01-01T00:00:00Z","plan":"beta"}
// This endpoint receives license keys only. Never add cookie fields here.

const json = (body, status = 200) => new Response(JSON.stringify(body), {
  status,
  headers: { "content-type": "application/json", "cache-control": "no-store" },
});

function allowedOrigin(request) {
  const configured = request.headers.get("Origin");
  const expected = request.headers.get("X-AeroX-Client-Origin");
  return !configured || configured === expected;
}

export default {
  async fetch(request, env) {
    if (request.method !== "POST" || new URL(request.url).pathname !== "/v1/license/validate") {
      return json({ active: false, error: "not_found" }, 404);
    }
    if (!allowedOrigin(request)) return json({ active: false, error: "origin" }, 403);

    let body;
    try { body = await request.json(); } catch (_) {
      return json({ active: false, error: "invalid_json" }, 400);
    }
    const key = typeof body.key === "string" ? body.key.trim() : "";
    if (key.length < 8 || key.length > 128 || !/^[A-Za-z0-9_-]+$/.test(key)) {
      return json({ active: false, error: "invalid_key" }, 400);
    }
    const record = await env.LICENSES.get(key, "json");
    if (!record || record.active !== true) return json({ active: false }, 200);
    if (record.expires_at && Date.parse(record.expires_at) <= Date.now()) {
      return json({ active: false, error: "expired" }, 200);
    }
    return json({ active: true, plan: record.plan || "beta", expires_at: record.expires_at || null });
  },
};
