// One online co-op room (a Durable Object per room code). The host's copy keeps a socket here while the room is open,
// so new players can be put in touch with it; a player's socket lasts until its connection to the host is up. The room
// itself (who's in it, its NetworkInfo) is the host game's business, as on Local Wireless: what's kept here is what a
// player needs to find the room and reach the host.
//
// Host socket (/v1/host): {t: "hello", code} first, then
//   -> {t: "create", scene, max, name, public, info}   max: the room's players (2..8), info: NetworkInfo, base64
//   <- {t: "created", code, token, ice, relay, why}    token: to come back on /v1/host/<code> if the socket drops
//   -> {t: "info", info, players, open}                the room changed (pushed to those looking at it)
//   <- {t: "member", id}  /  {t: "left", id}           a player took seat id (1..7) / its socket is gone
//   -> {t: "signal", to, data}  <- {t: "signal", from, data}   WebRTC offer / answer / candidates, passed on as they are
//   -> {t: "close"}
// Player socket (/v1/join/<code>): {t: "room", name, players, max, open, info} first and whenever the host's changes, then
//   -> {t: "join"}  <- {t: "joined", id, ice, relay}  and signals as above (to the host only, so no "to")
// Both: {t: "closed", why} when the room ends; {t: "error", why} for a refusal (the socket then closes).
// ice: the WebRTC servers - Cloudflare's STUN, and TURN with a credential of TURN_TTL seconds when relay is true;
// without, why says what stopped it: "off" (no TURN set up), "limit" (the day's credentials or the spend guard),
// "turn-http-<status>" / "turn-error" / "turn-reply" (Cloudflare's TURN service refused, failed or answered oddly).
import { DurableObject } from "cloudflare:workers";

const HOST_GRACE_MS = 60e3;     // the room waits this long for its host's socket to come back
const CLAIM_MS = 120e3;         // a code claimed but never made into a room is let go after this
const HEARTBEAT_MS = 5 * 60e3;  // listed rooms tell the directory they're still there
const ROOM_MS = 6 * 3600e3;
const MAX_MESSAGE = 8192;
const MAX_SIGNALS = 300;        // per player socket: an ICE exchange takes a few dozen
const MAX_SOCKETS = 24;         // host, up to 7 players and those looking

const STUN = [{ urls: ["stun:stun.cloudflare.com:3478"] }];

function hex(bytes) { return [...bytes].map((b) => b.toString(16).padStart(2, "0")).join(""); }
function cleanName(s) {
    return typeof s === "string" ? s.replace(/[\u0000-\u001f\u007f]/g, "").slice(0, 32) : "";
}

function refuse(why) {
    const [client, server] = Object.values(new WebSocketPair());
    server.accept();
    server.send(JSON.stringify({ t: "error", why }));
    server.close(4000, why);
    return new Response(null, { status: 101, webSocket: client });
}

export class Room extends DurableObject {
    async state() { return (await this.ctx.storage.get("room")) || null; }
    async save(r) { await this.ctx.storage.put("room", r); }

    // (index.js) this code for a new room, if it's free
    async claim(game) {
        const r = await this.state();
        if (r) return false;
        await this.save({ claimed: Date.now(), game, created: false });
        await this.ctx.storage.setAlarm(Date.now() + CLAIM_MS);
        return true;
    }

    async fetch(request) {
        const url = new URL(request.url);
        const r = await this.state();
        const now = Date.now();
        if (this.ctx.getWebSockets().length >= MAX_SOCKETS) return refuse("full");
        if (url.pathname === "/host") {
            if (!r || r.created || this.host()) return refuse("no-room");
            r.code = url.searchParams.get("code");
            await this.save(r);
            return this.accept({ role: "host" }, { t: "hello", code: r.code });
        }
        if (url.pathname === "/resume") {
            if (!r || !r.created || r.token !== url.searchParams.get("token") || this.host()) return refuse("no-room");
            r.hostGone = 0;
            await this.save(r);
            return this.accept({ role: "host" }, { t: "resumed", code: r.code });
        }
        if (url.pathname === "/join") {
            if (!r || !r.created || r.expires < now) return refuse("no-room");
            return this.accept({ role: "look" }, this.roomMessage(r));
        }
        return refuse("no-room");
    }

    accept(attachment, first) {
        const [client, server] = Object.values(new WebSocketPair());
        this.ctx.acceptWebSocket(server);
        server.serializeAttachment(attachment);
        server.send(JSON.stringify(first));
        return new Response(null, { status: 101, webSocket: client });
    }

    // (open sockets only: one being closed may still be listed while its close is handled)
    sockets(pred) {
        return this.ctx.getWebSockets().filter((ws) => ws.readyState === 1 && pred(ws.deserializeAttachment() || {}));
    }
    host() { return this.sockets((a) => a.role === "host")[0] || null; }
    member(id) { return this.sockets((a) => a.role === "member" && a.id === id)[0] || null; }

    roomMessage(r) {
        return { t: "room", name: r.name, players: r.players, max: r.max, open: r.open, info: r.info };
    }

    async webSocketMessage(ws, message) {
        if (typeof message !== "string" || message.length > MAX_MESSAGE) return ws.close(4000, "bad");
        let m;
        try { m = JSON.parse(message); } catch { return ws.close(4000, "bad"); }
        const a = ws.deserializeAttachment() || {};
        const r = await this.state();
        if (!r) return ws.close(4000, "closed");
        if (a.role === "host") return this.fromHost(ws, r, m);
        if (a.role === "look" && m.t === "join") return this.join(ws, r);
        if (a.role === "member" && m.t === "signal" && m.data && typeof m.data === "object") {
            if (++a.signals > MAX_SIGNALS) return ws.close(4000, "bad");
            ws.serializeAttachment(a);
            const h = this.host();
            if (h) h.send(JSON.stringify({ t: "signal", from: a.id, data: m.data }));
        }
    }

    async fromHost(ws, r, m) {
        const now = Date.now();
        if (m.t === "create" && !r.created) {
            const max = Number(m.max), scene = Number(m.scene);
            if (!(max >= 2 && max <= 8) || !Number.isInteger(scene) || scene < 0 || scene > 65535 || typeof m.info !== "string" ||
                m.info.length > 2048 || !/^[A-Za-z0-9+/=]*$/.test(m.info))
                return ws.close(4000, "bad");
            Object.assign(r, {
                created: true, scene, max, name: cleanName(m.name) || "Player", public: m.public === true, info: m.info,
                players: 1, open: true, members: [], expires: now + ROOM_MS, hostGone: 0,
                token: hex(crypto.getRandomValues(new Uint8Array(16))),
            });
            await this.save(r);
            const { ice, relay, why } = await this.ice();
            ws.send(JSON.stringify({ t: "created", code: r.code, token: r.token, ice, relay, why }));
            await this.publish(r);
            await this.schedule(r);
            return;
        }
        if (!r.created) return;
        if (m.t === "info") {
            if (typeof m.info === "string" && m.info.length <= 2048 && /^[A-Za-z0-9+/=]*$/.test(m.info)) r.info = m.info;
            if (Number.isInteger(m.players) && m.players >= 1 && m.players <= 8) r.players = m.players;
            if (typeof m.open === "boolean") r.open = m.open;
            await this.save(r);
            const msg = JSON.stringify(this.roomMessage(r));
            for (const s of this.sockets((x) => x.role === "look")) s.send(msg);
            await this.publish(r);
        } else if (m.t === "signal" && Number.isInteger(m.to) && m.data && typeof m.data === "object") {
            const s = this.member(m.to);
            if (s) s.send(JSON.stringify({ t: "signal", from: 0, data: m.data }));
            else ws.send(JSON.stringify({ t: "left", id: m.to }));
        } else if (m.t === "close") {
            await this.end(r, "host-closed");
        }
    }

    async join(ws, r) {
        if (!r.open) return this.drop(ws, "closed");
        let id = 0;
        for (let i = 1; i < r.max && !id; i++) if (!r.members.includes(i)) id = i;
        if (!id) return this.drop(ws, "full");
        r.members.push(id);
        await this.save(r);
        ws.serializeAttachment({ role: "member", id, signals: 0 });
        const { ice, relay, why } = await this.ice();
        ws.send(JSON.stringify({ t: "joined", id, ice, relay, why }));
        const h = this.host();
        if (h) h.send(JSON.stringify({ t: "member", id }));
    }

    drop(ws, why) {
        ws.send(JSON.stringify({ t: "error", why }));
        ws.close(4000, why);
    }

    async webSocketClose(ws) {
        const a = ws.deserializeAttachment() || {};
        const r = await this.state();
        if (!r || !r.created) return;
        if (a.role === "host" && !this.sockets((x) => x.role === "host").some((s) => s !== ws)) {  // (the room waits for it)
            r.hostGone = Date.now();
            await this.save(r);
            await this.schedule(r);
        } else if (a.role === "member") {
            r.members = r.members.filter((i) => i !== a.id);
            await this.save(r);
            const h = this.host();
            if (h) h.send(JSON.stringify({ t: "left", id: a.id }));
        }
    }

    async webSocketError(ws) { await this.webSocketClose(ws); }

    async alarm() {
        const r = await this.state();
        const now = Date.now();
        if (!r) return;
        if (!r.created) {
            if (now - r.claimed >= CLAIM_MS) await this.ctx.storage.deleteAll();
            else await this.ctx.storage.setAlarm(r.claimed + CLAIM_MS);
            return;
        }
        if (now >= r.expires) return this.end(r, "expired");
        if (r.hostGone && now - r.hostGone >= HOST_GRACE_MS) return this.end(r, "host-left");
        await this.publish(r);
        await this.schedule(r);
    }

    async schedule(r) {
        const now = Date.now();
        let at = Math.min(r.expires, now + HEARTBEAT_MS);
        if (r.hostGone) at = Math.min(at, r.hostGone + HOST_GRACE_MS);
        await this.ctx.storage.setAlarm(Math.max(at, now + 1000));
    }

    async publish(r) {
        if (!r.public) return;
        await this.env.DIRECTORY.getByName(r.game).publish(
            { code: r.code, name: r.name, players: r.players, max: r.max, info: r.info });
    }

    async end(r, why) {
        const msg = JSON.stringify({ t: "closed", why });
        for (const s of this.ctx.getWebSockets()) {
            try { s.send(msg); s.close(1000, why); } catch { }
        }
        if (r.public) await this.env.DIRECTORY.getByName(r.game).remove(r.code);
        await this.ctx.storage.deleteAlarm();
        await this.ctx.storage.deleteAll();
    }

    // The WebRTC servers for one copy: Cloudflare's STUN always, TURN when there's a credential to be had
    async ice() {
        const env = this.env;
        const keyId = (env.TURN_KEY_ID || "").trim(), token = (env.TURN_API_TOKEN || "").trim();  // (pasted: maybe a space)
        if (env.TURN_ENABLED !== "true" || !keyId || !token) return { ice: STUN, relay: false, why: "off" };
        // (a TURN key's ID is 32 hex digits: anything else is a mix-up in the secrets, said without showing them)
        if (!/^[0-9a-f]{32}$/i.test(keyId)) return { ice: STUN, relay: false, why: `turn-key-id-not-an-id (${keyId.length} chars)` };
        if (!(await env.BUDGET.getByName("global").take("turn"))) return { ice: STUN, relay: false, why: "limit" };
        const ttl = Number(env.TURN_TTL || 21600);
        let servers;
        try {
            const r = await fetch(`https://rtc.live.cloudflare.com/v1/turn/keys/${keyId}/credentials/generate-ice-servers`, {
                method: "POST",
                headers: { Authorization: `Bearer ${token}`, "Content-Type": "application/json" },
                body: JSON.stringify({ ttl }),
            });
            if (!r.ok) return { ice: STUN, relay: false, why: `turn-http-${r.status}` };
            servers = (await r.json()).iceServers;
        } catch {
            return { ice: STUN, relay: false, why: "turn-error" };
        }
        if (!Array.isArray(servers)) return { ice: STUN, relay: false, why: "turn-reply" };
        const ice = [];
        for (const s of servers) {
            const urls = (Array.isArray(s.urls) ? s.urls : [s.urls]).filter((u) => typeof u === "string" && !/:53(\?|$)/.test(u));
            if (urls.length) ice.push(s.username ? { urls, username: s.username, credential: s.credential } : { urls });
            if (s.username) await env.BUDGET.getByName("global").issued(s.username, Date.now() + ttl * 1000);
        }
        const relay = ice.some((s) => s.username);
        return relay ? { ice, relay } : { ice, relay, why: "turn-reply" };
    }
}
