import { env, exports } from "cloudflare:workers";
import { runDurableObjectAlarm, runInDurableObject } from "cloudflare:test";
import { describe, expect, it } from "vitest";
import { spendGuard } from "../src/index.js";
import { monthOf } from "../src/budget.js";

const GAME = "010028600ebda000";
const INFO = btoa("a NetworkInfo stand-in");
let ipn = 0;

// A WebSocket to the Worker, its messages as a queue (each test from its own address: the rate limiters count per one)
async function open(path, ip) {
    const res = await exports.default.fetch(`https://relay.test${path}`,
                                            { headers: { Upgrade: "websocket", "CF-Connecting-IP": ip || `10.0.0.${++ipn}` } });
    expect(res.status).toBe(101);
    const ws = res.webSocket;
    const queue = [], waiting = [];
    ws.addEventListener("message", (e) => {
        const m = JSON.parse(e.data);
        const w = waiting.shift();
        if (w) w(m); else queue.push(m);
    });
    ws.accept();
    ws.next = () => queue.length ? Promise.resolve(queue.shift()) : Promise.race([
        new Promise((r) => waiting.push(r)),
        new Promise((_, no) => setTimeout(() => no(new Error("no message")), 3000)),
    ]);
    ws.json = (m) => ws.send(JSON.stringify(m));
    return ws;
}

async function newRoom(opts = {}) {
    const host = await open(`/v1/host?game=${GAME}&proto=1`);
    const hello = await host.next();
    expect(hello.t).toBe("hello");
    host.json({ t: "create", scene: 0, max: opts.max || 4, name: "Host", public: !!opts.public, info: INFO });
    const created = await host.next();
    expect(created.t).toBe("created");
    expect(created.code).toBe(hello.code);
    return { host, code: created.code, token: created.token, created };
}

describe("routes", () => {
    it("takes WebSockets only, on /v1", async () => {
        expect((await exports.default.fetch("https://relay.test/")).status).toBe(404);
        expect((await exports.default.fetch(`https://relay.test/v1/lobby?game=${GAME}&proto=1`)).status).toBe(426);
    });
    it("refuses another protocol version and other games", async () => {
        const old = await open(`/v1/host?game=${GAME}&proto=0`);
        expect(await old.next()).toEqual({ t: "error", why: "update" });
        const other = await open(`/v1/host?game=0100000000010000&proto=1`);
        expect(await other.next()).toEqual({ t: "error", why: "game" });
    });
    it("keeps each game's public rooms apart", async () => {
        const ff = "000400000016e300";
        const host = await open(`/v1/host?game=${ff}&proto=1`);
        expect((await host.next()).t).toBe("hello");
        host.json({ t: "create", scene: 0, max: 6, name: "FF", public: true, info: INFO });
        const created = await host.next();
        expect(created.t).toBe("created");
        const own = await open(`/v1/lobby?game=${ff}&proto=1`);
        own.json({ t: "list" });
        expect((await own.next()).rooms.map((r) => r.code)).toContain(created.code);
        const other = await open(`/v1/lobby?game=${GAME}&proto=1`);
        other.json({ t: "list" });
        expect((await other.next()).rooms.map((r) => r.code)).not.toContain(created.code);
    });
    it("refuses an unknown room", async () => {
        const p = await open("/v1/join/AAAAAA?proto=1");
        expect(await p.next()).toEqual({ t: "error", why: "no-room" });
    });
    it("limits admissions per network", async () => {
        let last;
        for (let i = 0; i < 22; i++) last = await (await open("/v1/join/BBBBBB?proto=1", "10.9.9.9")).next();
        expect(last).toEqual({ t: "error", why: "busy" });
    });
});

describe("a room", () => {
    it("is made with a code and the WebRTC servers (STUN only without TURN)", async () => {
        const { created } = await newRoom();
        expect(created.code).toMatch(/^[A-HJKMNP-Z2-9]{6}$/);
        expect(created.token).toMatch(/^[0-9a-f]{32}$/);
        expect(created.relay).toBe(false);
        expect(created.why).toBe("off");
        expect(created.ice).toEqual([{ urls: ["stun:stun.cloudflare.com:3478"] }]);
    });

    it("shows itself, seats a player and passes signals both ways", async () => {
        const { host, code } = await newRoom();
        const p = await open(`/v1/join/${code}?proto=1`);
        expect(await p.next()).toEqual({ t: "room", name: "Host", players: 1, max: 4, open: true, info: INFO });
        p.json({ t: "join" });
        const joined = await p.next();
        expect(joined).toMatchObject({ t: "joined", id: 1, relay: false });
        expect(await host.next()).toEqual({ t: "member", id: 1 });
        host.json({ t: "signal", to: 1, data: { type: "offer", sdp: "o" } });
        expect(await p.next()).toEqual({ t: "signal", from: 0, data: { type: "offer", sdp: "o" } });
        p.json({ t: "signal", data: { candidate: "c", mid: "0" } });
        expect(await host.next()).toEqual({ t: "signal", from: 1, data: { candidate: "c", mid: "0" } });
        p.close(1000, "done");
        expect(await host.next()).toEqual({ t: "left", id: 1 });
        host.json({ t: "signal", to: 1, data: { sdp: "late" } });  // (to a player gone: the host is told)
        expect(await host.next()).toEqual({ t: "left", id: 1 });
    });

    it("gives each player its own seat and refuses one past the room's size", async () => {
        const { host, code } = await newRoom({ max: 3 });
        const ids = [];
        for (let i = 0; i < 2; i++) {
            const p = await open(`/v1/join/${code}?proto=1`);
            await p.next();
            p.json({ t: "join" });
            ids.push((await p.next()).id);
            await host.next();
        }
        expect(ids).toEqual([1, 2]);
        const extra = await open(`/v1/join/${code}?proto=1`);
        await extra.next();
        extra.json({ t: "join" });
        expect(await extra.next()).toEqual({ t: "error", why: "full" });
    });

    it("tells those looking when it changes, and refuses joins once closed to newcomers", async () => {
        const { host, code } = await newRoom();
        const p = await open(`/v1/join/${code}?proto=1`);
        await p.next();
        host.json({ t: "info", players: 2, open: false, info: INFO });
        expect(await p.next()).toMatchObject({ t: "room", players: 2, open: false });
        p.json({ t: "join" });
        expect(await p.next()).toEqual({ t: "error", why: "closed" });
    });

    it("ends when the host closes it", async () => {
        const { host, code } = await newRoom();
        const p = await open(`/v1/join/${code}?proto=1`);
        await p.next();
        host.json({ t: "close" });
        expect(await p.next()).toEqual({ t: "closed", why: "host-closed" });
        const later = await open(`/v1/join/${code}?proto=1`);
        expect(await later.next()).toEqual({ t: "error", why: "no-room" });
    });

    it("waits for its host to come back, with the token only, then gives up", async () => {
        const { host, code, token } = await newRoom();
        host.close(1000, "drop");
        const wrong = await open(`/v1/host/${code}?token=${"0".repeat(32)}&proto=1`);
        expect(await wrong.next()).toEqual({ t: "error", why: "no-room" });
        const back = await open(`/v1/host/${code}?token=${token}&proto=1`);
        expect(await back.next()).toEqual({ t: "resumed", code });
        back.close(1000, "drop again");
        const stub = env.ROOM.getByName(code);
        await runInDurableObject(stub, async (room) => {  // (as if the 60 s had passed)
            await new Promise((r) => setTimeout(r, 50));
            const r = await room.state();
            r.hostGone = Date.now() - 61e3;
            await room.save(r);
        });
        await runDurableObjectAlarm(stub);
        const p = await open(`/v1/join/${code}?proto=1`);
        expect(await p.next()).toEqual({ t: "error", why: "no-room" });
    });
});

describe("the public list", () => {
    it("lists public rooms of a game until they close, and not private ones", async () => {
        const pub = await newRoom({ public: true });
        const priv = await newRoom();
        const lobby = await open(`/v1/lobby?game=${GAME}&proto=1`);
        lobby.json({ t: "list" });
        const { rooms } = await lobby.next();
        expect(rooms.find((r) => r.code === pub.code)).toEqual({ code: pub.code, name: "Host", players: 1, max: 4, info: INFO });
        expect(rooms.some((r) => r.code === priv.code)).toBe(false);
        pub.host.json({ t: "close" });
        await new Promise((r) => setTimeout(r, 100));
        lobby.json({ t: "list" });
        expect((await lobby.next()).rooms.some((r) => r.code === pub.code)).toBe(false);
    });
});

describe("the budget", () => {
    it("hands out up to the day's limit", async () => {
        const b = env.BUDGET.getByName("test-limit");
        expect([await b.take("turn"), await b.take("turn"), await b.take("turn"), await b.take("turn")])
            .toEqual([true, true, true, false]);  // (TURN_LIMIT 3 in the tests)
        expect(await b.take("turn", Date.now() + 86400e3)).toBe(true);  // (the next day)
    });

    it("stops relay credentials for the rest of the month once the guard trips", async () => {
        const b = env.BUDGET.getByName("test-guard");
        const now = Date.UTC(2026, 11, 15);
        await b.trip(monthOf(new Date(now)));
        expect(await b.take("turn", now)).toBe(false);
        expect(await b.take("room", now)).toBe(true);
        expect(await b.take("turn", Date.UTC(2027, 0, 2))).toBe(true);  // (a new month)
    });

    it("trips from the month's relay traffic (the spend guard)", async () => {
        const seen = [];
        const fake = async (url, init) => {
            seen.push({ url, body: JSON.parse(init.body) });
            return Response.json({ data: { viewer: { accounts: [{ callsTurnUsageAdaptiveGroups: [{ sum: { egressBytes: 2e9 } }] }] } } });
        };
        const e = { ...env, ANALYTICS_TOKEN: "t", ACCOUNT_ID: "a", TURN_KEY_ID: "k", GUARD_GB: "1" };
        const now = new Date(Date.UTC(2026, 10, 20, 12));
        expect(await spendGuard(e, now, fake)).toEqual({ checked: true, bytes: 2e9, tripped: true });
        expect(seen[0].url).toBe("https://api.cloudflare.com/client/v4/graphql");
        expect(seen[0].body.variables).toEqual({ account: "a", key: "k", from: "2026-11-01", to: "2026-11-20" });
        expect(await env.BUDGET.getByName("global").take("turn", now.getTime())).toBe(false);
        expect(await spendGuard({ ...env }, now, fake)).toEqual({ checked: false });  // (no analytics token: nothing to read)
    });
});
