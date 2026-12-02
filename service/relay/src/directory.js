// One game's public room list (a Durable Object per game title id). Rooms that are listed publish themselves here
// (room.js) when they open or change and every few minutes while open; a room not heard from for 10 minutes is
// dropped (its host's copy stopped without saying so).
// Lobby socket (the client's scan): it sends {t: "list"} whenever it wants the list and gets back
//   {t: "rooms", rooms: [{code, name, players, max, info}]}   (info: the room's NetworkInfo, base64; newest first)
import { DurableObject } from "cloudflare:workers";

const STALE_MS = 10 * 60e3;
const MAX_LISTED = 50;

export class Directory extends DurableObject {
    constructor(ctx, env) {
        super(ctx, env);
        this.sql = ctx.storage.sql;
        this.sql.exec(`CREATE TABLE IF NOT EXISTS rooms (code TEXT PRIMARY KEY, name TEXT, players INTEGER, max INTEGER,
                       info TEXT, updated INTEGER)`);
    }

    async fetch(request) {
        if (request.headers.get("Upgrade") !== "websocket") return new Response(null, { status: 426 });
        if (this.ctx.getWebSockets().length >= 256) return new Response(null, { status: 503 });
        const [client, server] = Object.values(new WebSocketPair());
        this.ctx.acceptWebSocket(server);
        return new Response(null, { status: 101, webSocket: client });
    }

    async webSocketMessage(ws, message) {
        if (typeof message !== "string" || message.length > 1024) return ws.close(4000, "bad");
        let m;
        try { m = JSON.parse(message); } catch { return ws.close(4000, "bad"); }
        if (m.t === "list") ws.send(JSON.stringify({ t: "rooms", rooms: this.list() }));
    }

    async webSocketClose(ws, code) { try { ws.close(code === 1005 ? 1000 : code, ""); } catch { } }

    list(now = Date.now()) {
        this.sql.exec("DELETE FROM rooms WHERE updated < ?", now - STALE_MS);
        return this.sql.exec("SELECT code, name, players, max, info FROM rooms ORDER BY updated DESC LIMIT ?", MAX_LISTED)
            .toArray();
    }

    publish(room, now = Date.now()) {
        this.sql.exec(`INSERT INTO rooms (code, name, players, max, info, updated) VALUES (?, ?, ?, ?, ?, ?)
                       ON CONFLICT (code) DO UPDATE SET name = excluded.name, players = excluded.players, max = excluded.max,
                       info = excluded.info, updated = excluded.updated`,
                      room.code, room.name, room.players, room.max, room.info, now);
    }

    remove(code) { this.sql.exec("DELETE FROM rooms WHERE code = ?", code); }
}
