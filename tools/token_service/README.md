# The developer token service

A [Cloudflare Worker](https://developers.cloudflare.com/workers/) that gives each install its own
Apple Music developer token (#406). `GET /token` signs a new one, good for 7 days, and answers
with the token alone. A build with `AM_TOKEN_URL` set to that address downloads it at start and
twice a day (see [SETUP.md](../../docs/SETUP.md#the-apple-music-developer-token)).

The tokens come from our MusicKit key, so anyone who can reach the address can get one. The
limit below slows that down and doesn't stop it.

## Deploying

This needs a Cloudflare account, Node.js and the MusicKit key (the `.p8` file) with its Key ID
and Team ID. Run these in this folder:

```sh
npx wrangler@4 login
npx wrangler@4 deploy
npx wrangler@4 secret put MUSICKIT_KEY < /path/to/AuthKey_ABC123DEFG.p8
npx wrangler@4 secret put MUSICKIT_KEY_ID
npx wrangler@4 secret put MUSICKIT_TEAM_ID
```

`deploy` prints the address. Until all three secrets are set, the service answers 500. Give
`secret put` the key as a file, as above: its prompt takes one line, and the key has several.
Never write the key or an ID into `wrangler.toml`.

To try it without printing a token, ask for the status (200 is good), or save a token and search
with it:

```sh
curl -s -o /dev/null -w '%{http_code}\n' https://<your address>/token
curl -fsS https://<your address>/token | ../../build/linux-debug/amapi token import -
../../build/linux-debug/amapi search daft punk
```

The address is built into the app, so installs keep asking the one their build has. Choose it
before a release. A
[custom domain](https://developers.cloudflare.com/workers/configuration/routing/custom-domains/)
can be moved to another host later, and a `workers.dev` address can't. With a custom domain, set
`workers_dev = false` in `wrangler.toml`, and don't turn on bot challenges for it: the app can't
answer one.

## The limit

One IPv4 address, or one IPv6 /64 network, gets 10 tokens a minute. Over that the answer is 429,
and the app tries again after a minute, then 2, 4 and so on up to an hour, keeping the token it
has.

An install asks when it starts and twice a day, and again when it has no token Apple takes. Many
people can share one address (a mobile carrier, a school), so the limit leaves room for 10 of
them starting in the same minute. It still lets one address collect 14,400 tokens a day.

It's Cloudflare's
[rate limiting binding](https://developers.cloudflare.com/workers/runtime-apis/bindings/rate-limit/),
set in `wrangler.toml`. Its count is approximate and separate in each Cloudflare location, so more
than 10 can get through. Refused requests still run the Worker and count against the account's
[daily requests](https://developers.cloudflare.com/workers/platform/limits/#daily-requests).

## Changing the key

Apple allows
[two keys](https://developer.apple.com/help/account/capabilities/create-a-media-identifier-and-private-key/)
for each media identifier, so the old one can stay while the new one takes over.

1. Make the new key in the developer portal.
2. Run `secret put` for `MUSICKIT_KEY` and then for `MUSICKIT_KEY_ID`. In between, the service
   hands out tokens Apple refuses. The app tries each one at Apple first and doesn't save those.
3. Revoke the old key after 7 days, when its last token has ended.

If a key got out, don't wait 7 days. Revoking it ends every token it signed, and installs have no
music until they've downloaded one signed by the new key.

## Stopping it

```sh
npx wrangler@4 secret delete MUSICKIT_KEY
```

This deploys at once, and every request then gets 500. `secret put` starts it again.
`npx wrangler@4 delete` removes the service altogether.

Stopping it doesn't end the tokens it gave out: each works for up to 7 more days. Only revoking
the key in Apple's portal does.

## What gets recorded

The Worker logs nothing, and `wrangler.toml` turns
[Workers Logs](https://developers.cloudflare.com/workers/observability/logs/workers-logs/) off.
Keep it off: those logs hold each request's headers, including the client's address. They don't
hold the answer, so no token.

Cloudflare itself still:

- handles each request and its IP address, under
  [its privacy policy](https://www.cloudflare.com/privacypolicy/);
- counts requests by address (or /64) for the limit;
- shows totals of requests, errors and CPU time in the
  [dashboard](https://developers.cloudflare.com/workers/observability/metrics-and-analytics/);
- shows each request, with its headers, to someone on the account who watches the
  [live log](https://developers.cloudflare.com/workers/observability/logs/real-time-logs/) while
  it happens. It isn't stored.
