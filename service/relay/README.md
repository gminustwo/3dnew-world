# Online co-op room service

A Cloudflare Worker that lets copies of a game port find each other's online rooms and connect: 3DWorldRecomp's
online co-op, recomp-force's Local Play (Metroid Prime: Federation Force), Reluxe's online co-op (New Super Mario Bros.
U Deluxe), A Link Between Screens' online co-op (The Legend of Zelda: A Link Between Worlds) and 3DNewLand's online
co-op (Super Mario 3D Land), each game with its own rooms and public list (`GAMES`). It never carries play: each player's copy connects to the host's copy over WebRTC,
directly or through Cloudflare's TURN relay.
The service hands out the relay's short-lived credentials, lists public rooms, and passes the few connection-setup
messages between a host and its players. The message formats are at the top of `src/room.js` and `src/directory.js`.

## What it keeps

- **Rooms:** code, the host's chosen name, player count, the room's Local Wireless data (`NetworkInfo`), and whether it
  is listed. It is all deleted when the room closes, and after 6 hours at the latest.
- **Network addresses:** never stored. They are only used, hashed, as rate-limiter keys.
- **Counters:** rooms made and relay credentials issued per day; this month's relay traffic for the spend guard.

No request or message is logged (`observability` is off).

## Limits

- **Games:** only the games listed in `GAMES`, on protocol `PROTO`.
- **Rate limits:** 20 room admissions and 120 lobby look-ups a minute per network.
- **Daily caps:** `CREATE_LIMIT` rooms and `TURN_LIMIT` relay credentials a day.
- **Spend guard:** an hourly cron reads this month's TURN egress. Once it passes `GUARD_GB`, no more relay credentials
  are issued that month and the ones still valid are revoked. Players can still connect directly.

## Running it

```
npm ci
npm test                 # Workers runtime tests (Vitest), no Cloudflare account needed
npm run dev              # local service on http://127.0.0.1:8787, relay off
npx wrangler deploy
npx wrangler secret put TURN_KEY_ID       # Realtime > TURN Server: the key's ID
npx wrangler secret put TURN_API_TOKEN    # ...and its API token
npx wrangler secret put ANALYTICS_TOKEN   # an API token with Account Analytics: Read (the spend guard)
npx wrangler secret put ACCOUNT_ID        # the account the TURN key belongs to
```

Without the secrets the service still runs: players connect directly (STUN only) and the spend guard does nothing.
The game finds the service at its built-in address. For tests, `LARECOMP_NET_SERVICE` points it elsewhere.
