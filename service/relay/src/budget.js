// What the service may hand out (one Durable Object, "global"): rooms per day (CREATE_LIMIT) and relay credentials per
// day (TURN_LIMIT), counted per UTC day; and the spend guard's state - this month's relay traffic as last read, and
// whether it went past GUARD_GB (index.js spendGuard), in which case no more relay credentials this month and the ones
// still valid are revoked (so they stop relaying at once, not when they expire).
import { DurableObject } from "cloudflare:workers";

export function monthOf(d) { return d.toISOString().slice(0, 7); }
function dayOf(d) { return d.toISOString().slice(0, 10); }

export class Budget extends DurableObject {
    constructor(ctx, env) {
        super(ctx, env);
        this.sql = ctx.storage.sql;
        this.sql.exec(`CREATE TABLE IF NOT EXISTS counts (day TEXT, kind TEXT, n INTEGER, PRIMARY KEY (day, kind));
                       CREATE TABLE IF NOT EXISTS issued (username TEXT PRIMARY KEY, expires INTEGER);
                       CREATE TABLE IF NOT EXISTS guard (month TEXT PRIMARY KEY, bytes INTEGER, tripped INTEGER)`);
    }

    // One more of kind ("room" or "turn") today, if there's room for it
    take(kind, now = Date.now()) {
        const d = new Date(now);
        if (kind === "turn") {
            const g = this.sql.exec("SELECT tripped FROM guard WHERE month = ?", monthOf(d)).toArray()[0];
            if (g && g.tripped) return false;
        }
        const limit = Number(kind === "turn" ? this.env.TURN_LIMIT || 2000 : this.env.CREATE_LIMIT || 500);
        const day = dayOf(d);
        const row = this.sql.exec("SELECT n FROM counts WHERE day = ? AND kind = ?", day, kind).toArray()[0];
        const n = row ? row.n : 0;
        if (n >= limit) return false;
        this.sql.exec("INSERT INTO counts (day, kind, n) VALUES (?, ?, 1) ON CONFLICT (day, kind) DO UPDATE SET n = n + 1",
                      day, kind);
        this.sql.exec("DELETE FROM counts WHERE day < ?", dayOf(new Date(now - 7 * 86400e3)));  // (a week is plenty)
        return true;
    }

    // A relay credential handed out: kept until it expires, to revoke it if the guard trips
    issued(username, expires) {
        this.sql.exec("INSERT OR REPLACE INTO issued (username, expires) VALUES (?, ?)", username, expires);
        this.sql.exec("DELETE FROM issued WHERE expires < ?", Date.now());
    }

    note(month, bytes) {
        this.sql.exec("INSERT INTO guard (month, bytes, tripped) VALUES (?, ?, 0) ON CONFLICT (month) DO UPDATE SET bytes = ?",
                      month, bytes, bytes);
    }

    // Past the month's allowance: no more credentials, and the ones out are revoked
    async trip(month, fetchImpl = fetch) {
        const g = this.sql.exec("SELECT tripped FROM guard WHERE month = ?", month).toArray()[0];
        this.sql.exec("INSERT INTO guard (month, bytes, tripped) VALUES (?, 0, 1) ON CONFLICT (month) DO UPDATE SET tripped = 1",
                      month);
        if (g && g.tripped) return 0;
        const live = this.sql.exec("SELECT username FROM issued WHERE expires >= ?", Date.now()).toArray();
        let revoked = 0;
        if (this.env.TURN_KEY_ID && this.env.TURN_API_TOKEN) {
            for (const { username } of live) {
                const r = await fetchImpl(`https://rtc.live.cloudflare.com/v1/turn/keys/${this.env.TURN_KEY_ID.trim()}/credentials/` +
                                          `${encodeURIComponent(username)}/revoke`,
                                          { method: "POST", headers: { Authorization: `Bearer ${this.env.TURN_API_TOKEN.trim()}` } });
                if (r.ok) revoked++;
            }
        }
        this.sql.exec("DELETE FROM issued");
        return revoked;
    }

    status(now = Date.now()) {
        const d = new Date(now);
        const counts = Object.fromEntries(this.sql.exec("SELECT kind, n FROM counts WHERE day = ?", dayOf(d)).toArray()
                                              .map((r) => [r.kind, r.n]));
        const g = this.sql.exec("SELECT bytes, tripped FROM guard WHERE month = ?", monthOf(d)).toArray()[0];
        return { counts, bytes: g ? g.bytes : 0, tripped: !!(g && g.tripped) };
    }
}
