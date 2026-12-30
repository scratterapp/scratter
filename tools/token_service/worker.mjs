// A Cloudflare Worker that signs an Apple Music developer token for each request (#406).
// GET /token answers with the token and nothing else, which is what a build with AM_TOKEN_URL
// downloads. It logs nothing. README.md says how to set it up.

const LIFETIME_S = 7 * 24 * 60 * 60; // the app refuses more than 14 days
const APPLE_ID = /^[A-Z0-9]{10}$/; // a Key ID or a Team ID

function answer(status, body, headers) {
    return new Response(body, {
        status,
        headers: {
            "Content-Type": "text/plain; charset=utf-8",
            // Each install gets its own token, so no cache may hand one out again.
            "Cache-Control": "no-store",
            ...headers,
        },
    });
}

const base64url = (bytes) =>
    btoa(String.fromCharCode(...bytes)).replace(/\+/g, "-").replace(/\//g, "_").replace(/=+$/, "");

const part = (claims) => base64url(new TextEncoder().encode(JSON.stringify(claims)));

async function signToken({ MUSICKIT_KEY, MUSICKIT_KEY_ID, MUSICKIT_TEAM_ID }) {
    if (!APPLE_ID.test(MUSICKIT_KEY_ID) || !APPLE_ID.test(MUSICKIT_TEAM_ID)) {
        throw new Error();
    }
    // MUSICKIT_KEY is the whole .p8 file from Apple: a PEM private key.
    const base64 = MUSICKIT_KEY.replace(/-----[^-]+-----|\s/g, "");
    const key = await crypto.subtle.importKey(
        "pkcs8", Uint8Array.from(atob(base64), (c) => c.charCodeAt(0)),
        { name: "ECDSA", namedCurve: "P-256" }, false, ["sign"]);
    const now = Math.floor(Date.now() / 1000);
    const input = `${part({ alg: "ES256", kid: MUSICKIT_KEY_ID })}.`
        + part({ iss: MUSICKIT_TEAM_ID, iat: now, exp: now + LIFETIME_S });
    // ECDSA signs with a random number, so no two tokens are the same, not even in one second.
    const signature = await crypto.subtle.sign(
        { name: "ECDSA", hash: "SHA-256" }, key, new TextEncoder().encode(input));
    return `${input}.${base64url(new Uint8Array(signature))}`;
}

// What the limit counts by. One home or server gets a whole IPv6 /64 and can use any address in it.
function network(address) {
    if (!address.includes(":")) {
        return address;
    }
    const [left, right] = address.split("::").map((side) => (side ? side.split(":") : []));
    const groups = right
        ? [...left, ...Array(8 - left.length - right.length).fill("0"), ...right]
        : left;
    return groups.slice(0, 4).map((group) => parseInt(group, 16).toString(16)).join(":");
}

export default {
    async fetch(request, env) {
        if (new URL(request.url).pathname !== "/token") {
            return answer(404, "not found\n");
        }
        if (request.method !== "GET") {
            return answer(405, "only GET\n", { Allow: "GET" });
        }
        try {
            // Cloudflare sets this header, so a client can't choose it.
            const address = request.headers.get("cf-connecting-ip") ?? "";
            const { success } = await env.LIMITER.limit({ key: network(address) });
            if (!success) {
                return answer(429, "too many requests\n");
            }
            return answer(200, await signToken(env));
        } catch {
            // The error can hold parts of a setting, so it goes nowhere.
            return answer(500, "the service is not set up\n");
        }
    },
};
