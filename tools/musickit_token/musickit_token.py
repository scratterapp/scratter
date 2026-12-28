#!/usr/bin/env python3
"""Sign an Apple Music developer token with our MusicKit key.

    tools/musickit_token/musickit_token.py --key ~/keys/AuthKey_ABC123DEFG.p8 --team-id XXXXXXXXXX
    ... --days 30              shorter than the 6-month maximum
    ... --check                also ask Apple's API whether it accepts the token
    ... --out dev.token        write it to a file (only you can read it) instead of printing it
    tools/musickit_token/musickit_token.py --self-test

The daemon needs a developer token to talk to Apple Music (MusicKit JS and the
catalog API, issue #4). The token is a JWT signed with ES256 by the MusicKit
private key from the Apple Developer account: the .p8 file Apple lets you
download once, when you make a key with Media Services turned on.

Keep the .p8 on your own machine, outside the repo (.gitignore blocks *.p8 and
*.token anyway). To give someone else access, send them a token this script
made, never the key: a token stops working at its "exp", while whoever has the
key can sign tokens as the account until the key is revoked in the developer
portal, and revoking it breaks every token it signed.

What goes in the token (Apple's "Generating developer tokens" page):
  header   {"alg": "ES256", "kid": <Key ID>}
  payload  {"iss": <Team ID>, "iat": <now>, "exp": <now + up to 15777000 s>}
           plus "origin": [...] if you pass --origin. Apple then only accepts
           the token from those web origins. The daemon's player page is
           https://player.invalid (spec 3.1.1), so leave it out or pass that.

The Key ID is the 10 characters on the key's page in the developer portal, and
Apple puts it in the file name (AuthKey_<Key ID>.p8), so --key-id is only
needed if you renamed the file. The Team ID is on the Membership page.

Needs Python 3.9 or newer and the cryptography package (pip install
cryptography, or python-cryptography on Arch).
"""

from __future__ import annotations

import argparse
import base64
import json
import os
import re
import sys
import tempfile
import time
import urllib.error
import urllib.request
from pathlib import Path

try:
    from cryptography.exceptions import InvalidSignature
    from cryptography.hazmat.primitives import hashes, serialization
    from cryptography.hazmat.primitives.asymmetric import ec
    from cryptography.hazmat.primitives.asymmetric.utils import (
        decode_dss_signature,
        encode_dss_signature,
    )
except ImportError:
    sys.exit("musickit_token: needs the cryptography package (pip install cryptography)")

# Apple's longest token lifetime, about 182 days.
MAX_LIFETIME_S = 15777000
DAY_S = 24 * 60 * 60

APPLE_ID_RE = re.compile(r"^[A-Z0-9]{10}$")
KEY_FILE_RE = re.compile(r"^AuthKey_([A-Z0-9]{10})\.p8$")

# Apple's token-check address. Cached paths like /v1/storefronts/us can return 200 without a valid token.
CHECK_URL = "https://api.music.apple.com/v1/test"


def b64url(data: bytes) -> str:
    return base64.urlsafe_b64encode(data).rstrip(b"=").decode("ascii")


def b64url_decode(text: str) -> bytes:
    return base64.urlsafe_b64decode(text + "=" * (-len(text) % 4))


def key_id_from_filename(path: Path) -> str | None:
    match = KEY_FILE_RE.match(path.name)
    return match.group(1) if match else None


def load_key(path: Path) -> ec.EllipticCurvePrivateKey:
    """Reads a .p8 (a PEM PKCS#8 P-256 key). Exits with a message if it isn't one."""
    try:
        data = path.read_bytes()
    except OSError as e:
        sys.exit(f"musickit_token: can't read {path}: {e.strerror}")
    try:
        key = serialization.load_pem_private_key(data, password=None)
    except (ValueError, TypeError):
        sys.exit(f"musickit_token: {path} isn't an unencrypted PEM private key (the .p8 from Apple)")
    if not isinstance(key, ec.EllipticCurvePrivateKey) or key.curve.name != "secp256r1":
        sys.exit(f"musickit_token: {path} isn't a P-256 key; MusicKit keys from Apple always are")
    return key


def make_token(
    key: ec.EllipticCurvePrivateKey,
    key_id: str,
    team_id: str,
    lifetime_s: int,
    origins: list[str],
    now: int,
) -> str:
    header = {"alg": "ES256", "kid": key_id}
    payload: dict[str, object] = {"iss": team_id, "iat": now, "exp": now + lifetime_s}
    if origins:
        payload["origin"] = origins

    def part(obj: dict[str, object]) -> str:
        return b64url(json.dumps(obj, separators=(",", ":")).encode("utf-8"))

    signing_input = f"{part(header)}.{part(payload)}".encode("ascii")
    # cryptography returns DER; JWT wants r and s as 32 bytes each.
    r, s = decode_dss_signature(key.sign(signing_input, ec.ECDSA(hashes.SHA256())))
    signature = r.to_bytes(32, "big") + s.to_bytes(32, "big")
    return f"{signing_input.decode('ascii')}.{b64url(signature)}"


def check_with_apple(token: str, origins: list[str]) -> bool:
    """Asks Apple's API whether it takes the token. Prints what happened."""
    request = urllib.request.Request(CHECK_URL, headers={"Authorization": f"Bearer {token}"})
    if origins:
        request.add_header("Origin", origins[0])
    try:
        with urllib.request.urlopen(request, timeout=15) as response:
            print(f"check: Apple accepted the token (HTTP {response.status})", file=sys.stderr)
            return True
    except urllib.error.HTTPError as e:
        hint = ""
        if e.code == 401:
            hint = (": wrong Key ID or Team ID, a key without Media Services,"
                    " or a revoked key")
        elif e.code == 403:
            hint = ": the key may not have MusicKit turned on for its Media ID"
        print(f"check: Apple refused the token (HTTP {e.code}){hint}", file=sys.stderr)
    except (urllib.error.URLError, TimeoutError) as e:
        reason = getattr(e, "reason", e)
        print(f"check: couldn't reach {CHECK_URL}: {reason}", file=sys.stderr)
    return False


def write_private(path: Path, text: str) -> None:
    """Writes text to path so only the current user can read it."""
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "w", encoding="ascii") as f:
        f.write(text + "\n")
    # O_CREAT's mode only applies to a new file, so tighten an existing one.
    os.chmod(path, 0o600)


def self_test() -> int:
    """Signs with a throwaway key and checks the token the way Apple would."""
    key = ec.generate_private_key(ec.SECP256R1())
    now = 1_700_000_000
    token = make_token(key, "TESTKEY123", "TEAMID4567", 30 * DAY_S, ["https://player.invalid"], now)

    parts = token.split(".")
    assert len(parts) == 3, "a JWT has three parts"
    assert "=" not in token, "base64url without padding"
    header = json.loads(b64url_decode(parts[0]))
    payload = json.loads(b64url_decode(parts[1]))
    assert header == {"alg": "ES256", "kid": "TESTKEY123"}, header
    assert payload == {
        "iss": "TEAMID4567",
        "iat": now,
        "exp": now + 30 * DAY_S,
        "origin": ["https://player.invalid"],
    }, payload

    signature = b64url_decode(parts[2])
    assert len(signature) == 64, "ES256 signatures are r || s, 32 bytes each"
    der = encode_dss_signature(int.from_bytes(signature[:32], "big"),
                               int.from_bytes(signature[32:], "big"))
    signing_input = f"{parts[0]}.{parts[1]}".encode("ascii")
    key.public_key().verify(der, signing_input, ec.ECDSA(hashes.SHA256()))
    try:
        key.public_key().verify(der, signing_input + b"x", ec.ECDSA(hashes.SHA256()))
        raise AssertionError("a changed payload must not verify")
    except InvalidSignature:
        pass

    no_origin = json.loads(b64url_decode(make_token(key, "TESTKEY123", "TEAMID4567",
                                                    DAY_S, [], now).split(".")[1]))
    assert "origin" not in no_origin, no_origin

    assert key_id_from_filename(Path("AuthKey_ABC123DEFG.p8")) == "ABC123DEFG"
    assert key_id_from_filename(Path("musickit.p8")) is None

    assert CHECK_URL == "https://api.music.apple.com/v1/test", CHECK_URL
    seen: list[urllib.request.Request] = []
    real_urlopen = urllib.request.urlopen

    class FakeResponse:
        status = 200

        def __enter__(self) -> FakeResponse:
            return self

        def __exit__(self, *_: object) -> None:
            pass

    def fake_urlopen(request: urllib.request.Request, timeout: float = 0) -> FakeResponse:
        assert timeout > 0
        seen.append(request)
        if request.get_header("Authorization") == "Bearer bad":
            raise urllib.error.HTTPError(request.full_url, 401, "Unauthorized", {}, None)
        return FakeResponse()

    urllib.request.urlopen = fake_urlopen
    try:
        assert check_with_apple("good", ["https://player.invalid"])
        assert not check_with_apple("bad", [])
    finally:
        urllib.request.urlopen = real_urlopen
    assert [r.full_url for r in seen] == [CHECK_URL, CHECK_URL], seen
    assert seen[0].get_header("Authorization") == "Bearer good"
    assert seen[0].get_header("Origin") == "https://player.invalid"
    assert seen[1].get_header("Origin") is None

    with tempfile.TemporaryDirectory() as tmp:
        p8 = Path(tmp) / "AuthKey_TESTKEY123.p8"
        p8.write_bytes(key.private_bytes(serialization.Encoding.PEM,
                                         serialization.PrivateFormat.PKCS8,
                                         serialization.NoEncryption()))
        loaded = load_key(p8)
        assert loaded.private_numbers() == key.private_numbers()

        out = Path(tmp) / "dev.token"
        write_private(out, token)
        assert out.read_text(encoding="ascii") == token + "\n"
        if os.name == "posix":
            assert out.stat().st_mode & 0o777 == 0o600, oct(out.stat().st_mode)

    print("self-test passed")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Sign an Apple Music developer token with a MusicKit key (.p8).",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="The token goes to stdout (or --out); everything else to stderr.",
    )
    parser.add_argument("--key", type=Path, help="the MusicKit private key, AuthKey_<Key ID>.p8")
    parser.add_argument("--key-id", help="10-character Key ID (default: from the file name)")
    parser.add_argument("--team-id", help="10-character Team ID, from the Membership page")
    parser.add_argument("--days", type=float, default=180,
                        help="how long the token lasts, at most about 182 (default 180)")
    parser.add_argument("--origin", action="append", default=[],
                        help="only accept the token from this web origin (repeatable)")
    parser.add_argument("--out", type=Path, help="write the token here instead of stdout")
    parser.add_argument("--check", action="store_true",
                        help="ask api.music.apple.com whether it accepts the token")
    parser.add_argument("--self-test", action="store_true",
                        help="sign with a throwaway key and check the result, then exit")
    args = parser.parse_args()

    if args.self_test:
        return self_test()

    if args.key is None or args.team_id is None:
        parser.error("--key and --team-id are required")

    key_id = args.key_id or key_id_from_filename(args.key)
    if key_id is None:
        parser.error("--key-id is required when the file isn't named AuthKey_<Key ID>.p8")
    if not APPLE_ID_RE.match(key_id):
        parser.error(f"Key ID {key_id!r} isn't 10 upper-case letters and digits")
    if not APPLE_ID_RE.match(args.team_id):
        parser.error(f"Team ID {args.team_id!r} isn't 10 upper-case letters and digits")

    lifetime_s = int(args.days * DAY_S)
    if lifetime_s <= 0:
        parser.error("--days must be more than 0")
    if lifetime_s > MAX_LIFETIME_S:
        parser.error(f"--days can be at most {MAX_LIFETIME_S / DAY_S:.1f}; Apple refuses longer tokens")

    now = int(time.time())
    token = make_token(load_key(args.key), key_id, args.team_id, lifetime_s, args.origin, now)
    expires = time.strftime("%Y-%m-%d %H:%M UTC", time.gmtime(now + lifetime_s))

    if args.out:
        write_private(args.out, token)
        print(f"wrote the token to {args.out}; it expires {expires}", file=sys.stderr)
    else:
        print(token)
        print(f"expires {expires}. Share it privately, never in an issue, PR or chat log.",
              file=sys.stderr)

    if args.check and not check_with_apple(token, args.origin):
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
