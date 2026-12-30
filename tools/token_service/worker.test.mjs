// node worker.test.mjs <take_token>. Runs the token service with a key made here, and gives one of
// its tokens to take_token, which checks it the way the app checks a download (#406).

import assert from "node:assert/strict";
import { spawnSync } from "node:child_process";
import { generateKeyPairSync, verify, webcrypto } from "node:crypto";
import { test } from "node:test";

import worker from "./worker.mjs";

globalThis.crypto ??= webcrypto; // Node 18 doesn't have it as a global, Workers do

const takeToken = process.argv[2];
const { privateKey, publicKey } = generateKeyPairSync("ec", { namedCurve: "P-256" });
// Stands in for Cloudflare's rate limit binding: `limit` requests for each key.
function limiter(limit = Infinity) {
    const counts = new Map();
    return {
        counts,
        async limit({ key }) {
            counts.set(key, (counts.get(key) ?? 0) + 1);
            return { success: counts.get(key) <= limit };
        },
    };
}

const env = {
    LIMITER: limiter(),
    MUSICKIT_KEY: privateKey.export({ type: "pkcs8", format: "pem" }),
    MUSICKIT_KEY_ID: "ABC123DEFG",
    MUSICKIT_TEAM_ID: "TEAM456XYZ",
};

function ask(path = "/token", { method = "GET", settings = env, address = "192.0.2.1" } = {}) {
    const request = new Request(`https://example.org${path}`,
                                { method, headers: { "cf-connecting-ip": address } });
    return worker.fetch(request, settings);
}

const decode = (part) => JSON.parse(Buffer.from(part, "base64url"));

test("the answer is a signed token and nothing else, for no cache to keep", async () => {
    const before = Math.floor(Date.now() / 1000);
    const answer = await ask();
    const after = Math.floor(Date.now() / 1000);
    assert.equal(answer.status, 200);
    assert.equal(answer.headers.get("content-type"), "text/plain; charset=utf-8");
    assert.equal(answer.headers.get("cache-control"), "no-store");

    const parts = (await answer.text()).split(".");
    assert.equal(parts.length, 3);
    assert.deepEqual(decode(parts[0]), { alg: "ES256", kid: "ABC123DEFG" });
    const payload = decode(parts[1]);
    assert.deepEqual(Object.keys(payload).sort(), ["exp", "iat", "iss"]);
    assert.equal(payload.iss, "TEAM456XYZ");
    assert.ok(payload.iat >= before && payload.iat <= after);
    assert.equal(payload.exp - payload.iat, 7 * 24 * 60 * 60);
    assert.ok(verify("sha256", Buffer.from(`${parts[0]}.${parts[1]}`),
                     { key: publicKey, dsaEncoding: "ieee-p1363" },
                     Buffer.from(parts[2], "base64url")));
});

test("two requests in the same second get two different tokens", async (t) => {
    t.mock.method(Date, "now", () => 1_800_000_000_000);
    const [first, second] = [await (await ask()).text(), await (await ask()).text()];
    assert.equal(first.split(".")[1], second.split(".")[1], "the same claims");
    assert.notEqual(first, second);
});

test("another path is 404 and another method is 405", async () => {
    for (const path of ["/", "/token/", "/Token", "/key"]) {
        assert.equal((await ask(path)).status, 404, path);
    }
    for (const method of ["HEAD", "POST", "PUT", "DELETE", "OPTIONS"]) {
        const answer = await ask("/token", { method });
        assert.equal(answer.status, 405, method);
        assert.equal(answer.headers.get("allow"), "GET");
    }
});

test("a missing or wrong setting is 500 and shows nothing, in the answer or a log", async (t) => {
    const logs = ["log", "info", "warn", "error", "debug", "trace"].map((name) =>
        t.mock.method(console, name, () => {}));
    const otherCurve = generateKeyPairSync("ec", { namedCurve: "P-384" })
        .privateKey.export({ type: "pkcs8", format: "pem" });
    const broken = [
        { MUSICKIT_KEY: undefined },
        { MUSICKIT_KEY: "" },
        { MUSICKIT_KEY: "not a key" },
        { MUSICKIT_KEY: otherCurve },
        { MUSICKIT_KEY_ID: undefined },
        { MUSICKIT_KEY_ID: "short" },
        { MUSICKIT_TEAM_ID: undefined },
        { MUSICKIT_TEAM_ID: "team456xyz" },
        { LIMITER: undefined },
    ];
    for (const change of broken) {
        const answer = await ask("/token", { settings: { ...env, ...change } });
        assert.equal(answer.status, 500, JSON.stringify(Object.keys(change)));
        assert.equal(await answer.text(), "the service is not set up\n");
        assert.equal(answer.headers.get("cache-control"), "no-store");
    }
    assert.equal((await ask()).status, 200);
    assert.equal(logs.reduce((calls, log) => calls + log.mock.callCount(), 0), 0);
});

test("an address over the limit gets 429, and another address still gets a token", async () => {
    const settings = { ...env, LIMITER: limiter(2) };
    const status = async (address) => (await ask("/token", { settings, address })).status;
    assert.deepEqual([await status("192.0.2.1"), await status("192.0.2.1")], [200, 200]);
    const answer = await ask("/token", { settings });
    assert.equal(answer.status, 429);
    assert.equal(await answer.text(), "too many requests\n");
    assert.equal(answer.headers.get("cache-control"), "no-store");
    assert.equal(await status("192.0.2.2"), 200);
});

test("an IPv6 address counts by its /64 network", async () => {
    const settings = { ...env, LIMITER: limiter() };
    const keys = async (...addresses) => {
        settings.LIMITER.counts.clear();
        for (const address of addresses) {
            await ask("/token", { settings, address });
        }
        return [...settings.LIMITER.counts.keys()];
    };
    assert.deepEqual(await keys("2001:db8:1:2:3:4:5:6", "2001:0DB8:0001:0002::9",
                                "2001:db8:1:2::"),
                     ["2001:db8:1:2"]);
    assert.deepEqual(await keys("2001:db8::1", "2001:db8:0:0:ffff::", "2001:db8:0:1::1"),
                     ["2001:db8:0:0", "2001:db8:0:1"]);
    assert.deepEqual(await keys("::1", "::"), ["0:0:0:0"]);
    assert.deepEqual(await keys("192.0.2.1", "192.0.2.2"), ["192.0.2.1", "192.0.2.2"]);
});

test("the app takes a token from the service", { skip: !takeToken }, async () => {
    const token = await (await ask()).text();
    const app = spawnSync(takeToken, [env.MUSICKIT_TEAM_ID], { input: token, encoding: "utf8" });
    assert.equal(app.status, 0, app.stderr);
});
