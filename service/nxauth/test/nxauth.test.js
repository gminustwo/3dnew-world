import { exports } from "cloudflare:workers";
import { describe, expect, it } from "vitest";

let ipn = 0;
const get = (path, ip) =>
    exports.default.fetch(`https://nxauth.test${path}`,
                          { redirect: "manual", headers: { "CF-Connecting-IP": ip || `10.1.0.${++ipn}` } });
const state = () => [...crypto.getRandomValues(new Uint8Array(16))].map((b) => b.toString(16).padStart(2, "0")).join("");

describe("nxauth", () => {
    it("hands a code to the game once", async () => {
        const s = state();
        expect((await get(`/poll?state=${s}`)).status).toBe(204);
        const cb = await get(`/cb?code=abc-123_x.y~z&state=${s}`);
        expect(cb.status).toBe(200);
        expect(await cb.text()).toContain("You're signed in");
        const p = await get(`/poll?state=${s}`);
        expect(p.status).toBe(200);
        expect(await p.json()).toEqual({ code: "abc-123_x.y~z" });
        expect((await get(`/poll?state=${s}`)).status).toBe(204);
    });
    it("passes a refusal on", async () => {
        const s = state();
        expect((await get(`/cb?error=access_denied&state=${s}`)).status).toBe(200);
        expect(await (await get(`/poll?state=${s}`)).json()).toEqual({ error: "access_denied" });
    });
    it("sends the short link on to Nextendo's page, and only there", async () => {
        const s = state(), c = "A".repeat(40) + "b-_";
        const r = await get(`/go?s=${s}&c=${c}`);
        expect(r.status).toBe(302);
        const to = new URL(r.headers.get("Location"));
        expect(to.origin + to.pathname).toBe("https://nextendo.network/oauth/authorize");
        expect(to.searchParams.get("client_id")).toBe("nxc_Ar7bd7YXMbso");
        expect(to.searchParams.get("redirect_uri")).toBe("https://nxauth.test/cb");
        expect(to.searchParams.get("scope")).toBe("identity friends presence game.matchmaking");
        expect(to.searchParams.get("state")).toBe(s);
        expect(to.searchParams.get("code_challenge")).toBe(c);
        expect(to.searchParams.get("code_challenge_method")).toBe("S256");
        expect((await get(`/go?s=${s}&c=short`)).status).toBe(400);
        expect((await get(`/go?s=nothex&c=${c}`)).status).toBe(400);
    });
    it("refuses what the game didn't make", async () => {
        expect((await get(`/cb?code=abc&state=nothex`)).status).toBe(400);
        expect((await get(`/cb?code=<script>&state=${state()}`)).status).toBe(400);
        expect((await get(`/poll?state=short`)).status).toBe(400);
        expect((await get(`/elsewhere`)).status).toBe(404);
        const post = await exports.default.fetch("https://nxauth.test/poll", { method: "POST" });
        expect(post.status).toBe(405);
    });
    it("keeps one sign-in's answer from another's", async () => {
        const a = state(), b = state();
        await get(`/cb?code=one&state=${a}`);
        expect((await get(`/poll?state=${b}`)).status).toBe(204);
        expect(await (await get(`/poll?state=${a}`)).json()).toEqual({ code: "one" });
    });
});
