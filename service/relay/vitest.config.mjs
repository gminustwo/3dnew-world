import { cloudflareTest } from "@cloudflare/vitest-plugin";
import { defineConfig } from "vitest/config";

// (tests: no relay credentials are asked for, no secrets exist)
export default defineConfig({
    plugins: [
        cloudflareTest({
            wrangler: { configPath: "./wrangler.jsonc" },
            miniflare: { bindings: { TURN_ENABLED: "false", CREATE_LIMIT: "50", TURN_LIMIT: "3" } },
        }),
    ],
});
