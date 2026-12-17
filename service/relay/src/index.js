// The online co-op room service (Cloudflare Worker): a place to find a room, and the messages two copies of the game
// exchange to connect to each other. Play itself never passes through here: each player's copy connects to the host's
// copy over WebRTC, directly or through Cloudflare's TURN relay (the credentials for it come from here).
//
// Everything is a WebSocket, one per purpose (the game's client has no HTTP library, only a WebSocket one):
//   /v1/host?game=<title id>&proto=<n>        a host opens a room (Room: one Durable Object per room code)
//   /v1/host/<code>?token=<t>&proto=<n>        the host coming back after its socket dropped (the room waits 60 s)
//   /v1/join/<code>?proto=<n>                  the room's details at once (and when they change), then a seat on "join"
//   /v1/lobby?game=<title id>&proto=<n>        the public rooms of one game (Directory: one per game)
// The message formats are in room.js and directory.js. A refusal arrives as {t: "error", why} and the socket closes.
//
// Limits: only the games in GAMES, protocol PROTO; admissions per network per minute (ADMIT), look-ups (LOOK); rooms
// made and relay credentials handed out per day (Budget, budget.js); and the spend guard (an hourly look at this
// month's relay traffic: past GUARD_GB, no more relay credentials and the ones out are revoked).
// Nothing personal is kept: a network address only ever goes into a rate limiter, hashed; names are what players type
// for the room list; no request or message is logged.

import { Room } from "./room.js";
import { Directory } from "./directory.js";
import { Budget, monthOf } from "./budget.js";

export { Room, Directory, Budget };

const CODE_CHARS = "ABCDEFGHJKMNPQRSTUVWXYZ23456789";  // (no I, L, O, 0, 1: read aloud or typed from a screenshot)
const CODE_LEN = 6;  // (not exported: wrangler dev takes only functions and handlers from the main module)

export function isCode(s) {
    if (typeof s !== "string" || s.length !== CODE_LEN) return false;
    for (const ch of s) if (!CODE_CHARS.includes(ch)) return false;
    return true;
}

function newCode() {
    const r = crypto.getRandomValues(new Uint8Array(CODE_LEN));
    let s = "";
    for (const b of r) s += CODE_CHARS[b % CODE_CHARS.length];
    return s;
}

// A refusal before any Durable Object: a socket that says why and closes (the client's WebSocket can't read an HTTP
// status)
function refuse(why) {
    const [client, server] = Object.values(new WebSocketPair());
    server.accept();
    server.send(JSON.stringify({ t: "error", why }));
    server.close(4000, why);
    return new Response(null, { status: 101, webSocket: client });
}

async function networkKey(request) {
    const ip = request.headers.get("CF-Connecting-IP") || "local";
    const d = await crypto.subtle.digest("SHA-256", new TextEncoder().encode("3dw-relay/" + ip));
    return [...new Uint8Array(d).slice(0, 12)].map((b) => b.toString(16).padStart(2, "0")).join("");
}

async function allowed(limiter, request) {
    if (!limiter) return true;
    const { success } = await limiter.limit({ key: await networkKey(request) });
    return success;
}

function gameAllowed(env, game) {
    return /^[0-9a-f]{16}$/.test(game || "") && (env.GAMES || "").split(",").map((s) => s.trim()).includes(game);
}

export default {
    async fetch(request, env) {
        const url = new URL(request.url);
        const parts = url.pathname.split("/").filter(Boolean);
        if (parts[0] !== "v1") return new Response("Online play room service\n", { status: 404 });
        if (request.headers.get("Upgrade") !== "websocket") return new Response("WebSocket only\n", { status: 426 });
        if (url.searchParams.get("proto") !== String(env.PROTO || "1")) return refuse("update");

        if (parts[1] === "lobby" && parts.length === 2) {
            const game = url.searchParams.get("game");
            if (!gameAllowed(env, game)) return refuse("game");
            if (!(await allowed(env.LOOK, request))) return refuse("busy");
            return env.DIRECTORY.getByName(game).fetch(new Request("https://directory/lobby", request));
        }

        if (parts[1] === "join" && parts.length === 3) {
            const code = (parts[2] || "").toUpperCase();
            if (!isCode(code)) return refuse("no-room");
            if (!(await allowed(env.ADMIT, request))) return refuse("busy");
            return env.ROOM.getByName(code).fetch(new Request(`https://room/join?code=${code}`, request));
        }

        if (parts[1] === "host" && parts.length === 3) {  // the host back after its socket dropped
            const code = (parts[2] || "").toUpperCase();
            const token = url.searchParams.get("token") || "";
            if (!isCode(code) || !/^[0-9a-f]{32}$/.test(token)) return refuse("no-room");
            if (!(await allowed(env.ADMIT, request))) return refuse("busy");
            return env.ROOM.getByName(code).fetch(new Request(`https://room/resume?code=${code}&token=${token}`, request));
        }

        if (parts[1] === "host" && parts.length === 2) {
            const game = url.searchParams.get("game");
            if (!gameAllowed(env, game)) return refuse("game");
            if (!(await allowed(env.ADMIT, request))) return refuse("busy");
            if (!(await env.BUDGET.getByName("global").take("room"))) return refuse("capacity");
            for (let tries = 0; tries < 8; tries++) {  // (a code in use: another; ~887 million of them)
                const code = newCode();
                const room = env.ROOM.getByName(code);
                if (await room.claim(game)) return room.fetch(new Request(`https://room/host?code=${code}`, request));
            }
            return refuse("capacity");
        }
        return new Response("not found\n", { status: 404 });
    },

    // The spend guard: this month's relay traffic (Cloudflare's TURN analytics) against GUARD_GB
    async scheduled(controller, env) {
        await spendGuard(env, new Date(controller.scheduledTime));
    },
};

export async function spendGuard(env, now, fetchImpl = fetch) {
    const budget = env.BUDGET.getByName("global");
    if (!env.ANALYTICS_TOKEN || !env.ACCOUNT_ID || !env.TURN_KEY_ID) return { checked: false };
    const month = monthOf(now);
    const query = `query ($account: String!, $key: String!, $from: Date!, $to: Date!) {
  viewer { accounts(filter: { accountTag: $account }) {
    callsTurnUsageAdaptiveGroups(limit: 1, filter: { keyId: $key, date_geq: $from, date_leq: $to }) { sum { egressBytes } }
  } } }`;
    const variables = { account: env.ACCOUNT_ID.trim(), key: env.TURN_KEY_ID.trim(), from: `${month}-01`,
                        to: now.toISOString().slice(0, 10) };
    const r = await fetchImpl("https://api.cloudflare.com/client/v4/graphql", {
        method: "POST",
        headers: { Authorization: `Bearer ${env.ANALYTICS_TOKEN.trim()}`, "Content-Type": "application/json" },
        body: JSON.stringify({ query, variables }),
    });
    if (!r.ok) return { checked: false, status: r.status };
    const j = await r.json();
    const groups = j?.data?.viewer?.accounts?.[0]?.callsTurnUsageAdaptiveGroups;
    if (!Array.isArray(groups)) return { checked: false };
    const bytes = groups.reduce((s, g) => s + (g?.sum?.egressBytes || 0), 0);
    const limit = Number(env.GUARD_GB || 900) * 1e9;
    await budget.note(month, bytes);
    if (bytes >= limit) await budget.trip(month);
    return { checked: true, bytes, tripped: bytes >= limit };
}
