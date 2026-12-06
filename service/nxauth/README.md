# nxauth: the phone sign-in's helper

A Cloudflare Worker (https://nxauth.gminustwo.workers.dev) for 3DNewWorld's **Sign in with your phone** (Nextendo
Network, `runtime/hle/nextendo.c`): the game shows a QR code of `/go`, which sends the phone on to Nextendo's sign-in
page for the "3DNewWorld (phone sign-in)" application with `/cb` as the return address; `/cb` keeps the one-time code
under the sign-in's random state, and the game picks it up from `/poll` and trades it at Nextendo with its PKCE
verifier (which never leaves the game). The routes and limits are described at the top of `src/index.js`.

Nothing is logged (observability off); a network address only goes into the rate limiters, hashed; an answer is kept
at most three minutes. No secrets.

    npm install
    npm test            # vitest, the Workers runtime locally
    npx wrangler deploy # (logged in to the account with the gminustwo.workers.dev subdomain)

The application's client id and scopes are `vars` in `wrangler.jsonc` and must match `NEXTENDO_PHONE_CLIENT_ID` and
`NX_SCOPES` in `runtime/hle/nextendo.c`. Its only return address at Nextendo is `https://nxauth.gminustwo.workers.dev/cb`
(Nextendo won't mix 127.0.0.1 and web addresses in one application, so the browser sign-in has its own).
