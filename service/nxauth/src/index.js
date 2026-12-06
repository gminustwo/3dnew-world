// nxauth: the phone half of 3DNewWorld's Nextendo Network sign-in (Cloudflare Worker).
//
// A Steam Deck (or any copy where a browser is a bother) signs in with a phone: the game shows a QR code of Nextendo's
// sign-in page (OAuth 2.0 with PKCE, this Worker's /cb as the return address); the phone signs in there, and
// Nextendo sends it back here with a one-time code; the game, polling /poll with the same random state, picks the code
// up and trades it at Nextendo for the account's tokens. The code alone is worth nothing: the trade needs the PKCE
// verifier, which never leaves the game (runtime/hle/nextendo.c). Nothing else passes through here.
//
//   GET /go?s=<state>&c=<challenge> the QR code's short link: on to Nextendo's sign-in page for the port's application
//                                  (CLIENT_ID, SCOPES; this Worker's /cb the return address) - nowhere else
//   GET /cb?code=<c>&state=<s>     (or ?error=<e>&state=<s>) Nextendo's return: kept for the game, a page for the phone
//   GET /poll?state=<s>            the game: {"code": c} or {"error": e} once (then gone), 204 while there's nothing
//
// A state is 32 hex digits the game makes for one sign-in: it names a Pending (one Durable Object per sign-in) which
// keeps the answer at most 3 minutes (Nextendo's codes last 60 s). Rate limits per network (CB, POLL); nothing is
// logged, no address kept (a hash goes into the rate limiters only).

import { DurableObject } from "cloudflare:workers";

const KEEP_MS = 3 * 60 * 1000;

export class Pending extends DurableObject {
    async put(v) {
        await this.ctx.storage.put("v", v);
        await this.ctx.storage.setAlarm(Date.now() + KEEP_MS);
    }
    async take() {
        const v = await this.ctx.storage.get("v");
        if (v) await this.ctx.storage.deleteAll();
        return v || null;
    }
    async alarm() {
        await this.ctx.storage.deleteAll();
    }
}

const isState = (s) => typeof s === "string" && /^[0-9a-f]{32}$/.test(s);
// (Nextendo's codes and error names: URL-safe text, short)
const isToken = (s) => typeof s === "string" && s.length > 0 && s.length <= 600 && /^[A-Za-z0-9._~\-]+$/.test(s);

async function networkKey(request) {
    const ip = request.headers.get("CF-Connecting-IP") || "local";
    const d = await crypto.subtle.digest("SHA-256", new TextEncoder().encode("3dw-nxauth/" + ip));
    return [...new Uint8Array(d).slice(0, 12)].map((b) => b.toString(16).padStart(2, "0")).join("");
}
async function allowed(limiter, request) {
    if (!limiter) return true;
    const { success } = await limiter.limit({ key: await networkKey(request) });
    return success;
}

const SECURITY = {
    "Cache-Control": "no-store",
    "Referrer-Policy": "no-referrer",
    "X-Content-Type-Options": "nosniff",
    "Content-Security-Policy": "default-src 'none'; style-src 'unsafe-inline'",
};

// The phone's page, in the port's look (the game's red, a white card)
function page(status, title, text) {
    const html = `<!DOCTYPE html><html lang="en"><head><meta charset="utf-8"><meta name="viewport"
content="width=device-width,initial-scale=1"><title>3DNewWorld</title><style>body{font-family:system-ui,sans-serif;
background:#d60000;color:#fff;display:flex;align-items:center;justify-content:center;min-height:100vh;margin:0}
div{background:#fff;color:#333;border-radius:18px;padding:32px 40px;max-width:420px;margin:16px;text-align:center}
h1{color:#d60000;font-size:1.4em}</style></head><body><div><h1>${title}</h1><p>${text}</p></div></body></html>`;
    return new Response(html, { status, headers: { "Content-Type": "text/html; charset=utf-8", ...SECURITY } });
}
function json(status, v) {
    return new Response(v === null ? null : JSON.stringify(v),
                        { status, headers: { "Content-Type": "application/json", ...SECURITY } });
}

export default {
    async fetch(request, env) {
        const url = new URL(request.url);
        if (request.method !== "GET") return json(405, { error: "method" });
        const state = url.searchParams.get("state");
        if (url.pathname === "/go") {  // (a short QR code: the full link is three times as long)
            const s = url.searchParams.get("s"), c = url.searchParams.get("c");
            if (!isState(s) || !/^[A-Za-z0-9_-]{43}$/.test(c))
                return page(400, "That didn't work", "This link isn't one the game made. Start the sign-in again from the game.");
            const to = new URL("https://nextendo.network/oauth/authorize");
            to.search = new URLSearchParams({ response_type: "code", client_id: env.CLIENT_ID, redirect_uri: url.origin + "/cb",
                                              scope: env.SCOPES, state: s, code_challenge: c,
                                              code_challenge_method: "S256" }).toString();
            return new Response(null, { status: 302, headers: { Location: to.toString(), ...SECURITY } });
        }
        if (url.pathname === "/cb") {
            if (!(await allowed(env.CB, request))) return page(429, "Too many tries", "Wait a minute, then sign in again from the game.");
            const code = url.searchParams.get("code"), err = url.searchParams.get("error");
            if (!isState(state) || (!isToken(code) && !isToken(err)))
                return page(400, "That didn't work", "This link isn't one the game made. Start the sign-in again from the game.");
            const stub = env.PENDING.get(env.PENDING.idFromName(state));
            await stub.put(isToken(code) ? { code } : { error: err });
            return isToken(code)
                ? page(200, "You're signed in", "Go back to your game: it finishes signing in by itself. You can close this page.")
                : page(200, "Not signed in", "Nextendo didn't sign you in. You can close this page and try again from the game.");
        }
        if (url.pathname === "/poll") {
            if (!(await allowed(env.POLL, request))) return json(429, { error: "slow_down" });
            if (!isState(state)) return json(400, { error: "state" });
            const v = await env.PENDING.get(env.PENDING.idFromName(state)).take();
            return v ? json(200, v) : json(204, null);
        }
        if (url.pathname === "/") return new Response("3DNewWorld's Nextendo sign-in helper.\n", { headers: SECURITY });
        return json(404, { error: "not_found" });
    },
};
