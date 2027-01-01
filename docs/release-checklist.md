# Release checklist

Go through this before publishing any build other people can download: a GitHub
release, an AUR package, a Windows installer. Nothing has been released yet, and
the first three items are open questions, not chores. None of this is legal advice;
[`LEGAL.md`](../LEGAL.md) is the public notice, and the spec's Non-goals section
(`SPECIFICATION.md`, just before section 6) lists what the project won't do.

## Making the draft

Set the version in the root `CMakeLists.txt` and `pkgver` in `packaging/linux/PKGBUILD`, and
merge that. For a beta, CMake keeps the plain version and only `pkgver` names the beta:
`0.1.0beta1` goes with the tag `v0.1.0-beta.1`, since Arch allows no hyphen there. The
PKGBUILD works out its tag from `pkgver`. Run the "Release" workflow by hand on `main` and wait
for it to pass. It builds and tries the Windows installer and the Arch package, and makes no
draft. Then tag that commit with a signed tag and push the tag:

```sh
git tag -s v0.1.0 -m "Scratter 0.1.0"
git push origin v0.1.0
```

A tag like `v0.1.0-beta.1` makes a pre-release. `.github/workflows/release.yml` then builds
and tests the Windows installer, installs and uninstalls it once, builds the Arch package and
tries it (`packaging/linux/check-package.sh`), and puts both in a **draft** release with their
checksums. Only maintainers can see a draft. Go through the list below, fix the notes, and press
Publish by hand.

A ticked box says what showed it. Look again if that part has changed since.

## Blockers

These have to be settled before the first public binary.

- [ ] **Widevine is not in the release.** No `libwidevinecdm.so` or
  `widevinecdm.dll` in the archive, the package or the installer, and nothing
  that downloads it for the user. The daemon uses the copy already on the user's
  machine (spec 3.1.1). Google licenses the CDM, and only its licensees may hand
  it out.
- [ ] **The release has no AAC decoder in it, or its patents are licensed.** AAC is
  covered by patents, so the aim is not to ship a decoder at all. Robbie and Kero
  both sign this off before the first release.
  - **Windows:** the system's WebView2 decodes the songs (#200).
  - **Linux:** the plan is the system's QtWebEngine (#426), which comes from the
    distribution's own packages. We don't bundle it.
  - **A Flatpak is a separate decision.** Flathub's QtWebEngine base has an AAC
    decoder in it, and the Flatpak would hand that out.
- [ ] **Apple's terms are accounted for.** The developer token comes from our own
  Apple Developer account, never the token Apple's web player uses, and the key
  that signs it is not in the repo or the release. Apple's terms say its services
  should be used through Apple's software; every third-party client lives with
  that, but the README should be honest about it and the app should stay inside
  the Non-goals (one stream per account, no scraping, respect `429` rate limits).
- [ ] **Downloaded tokens are tried with real songs before a build sets `AM_TOKEN_URL`.**
  The page has to get a new token between songs without a stop, on a real Apple Music
  account with two short-lived tokens (#786, #406). (Windows, tried 2026-12-29: full songs with
  two real tokens from a server on the same PC. Going over to the new token gave about 1.2 s of
  silence. A token that Apple refuses in the middle of a song wasn't tried.) Linux has only been
  tried against a stand-in for Apple.

## Licenses for what we bundle

- [ ] **Third-party notices file.** A binary release includes the license text of
  everything compiled or bundled into it, in `THIRD_PARTY_NOTICES.txt` next to the
  binaries. On Windows `packaging/windows/CMakeLists.txt` puts it together from the
  sources being built. `packaging/linux/CMakeLists.txt` does the same for Linux, with what
  that build links in, and `packaging/linux/PKGBUILD` installs it. Catch2 is only
  for tests and shouldn't end up in a shipped binary.
- [x] **Qt's license terms are met** (Linux with QtWebEngine). We use Qt under the LGPL,
  version 3. It asks for these:
  - The notices say that Scratter uses Qt and that the LGPL covers it, and include the
    texts of the LGPL 3 and the GPL 3.
  - Qt stays a shared library from the user's system, so they can swap in their own
    build of it. Don't link it statically.
  - Nothing we publish forbids changing Qt or reverse engineering Scratter to debug such
    a change. The MIT license doesn't.
  - Every Qt module we link is offered under the LGPL. Some are GPL only.
  - The package depends on the distribution's Qt and doesn't carry it. A release that
    carries Qt also has to offer Qt's source and list Chromium's own licenses. (Checked
    2026-12-29 on a Release package made with `makepkg` on CachyOS: the notices name Qt and
    carry the LGPL 3 and GPL 3 texts, `readelf -d` shows Qt only as shared libraries, the
    headers of the nine Qt modules on the link line offer LGPL 3, and the package depends on
    `qt6-base` and `qt6-webengine` and holds no Qt file.)
- [x] **Fonts can be redistributed.** Any font bundled with `am-ui` has a license
  that allows shipping it (the OFL, used by most Google Fonts, does; many system
  and commercial fonts don't). Dear ImGui's built-in font is fine. Today that's
  Atkinson Hyperlegible, Instrument Serif and Noto Sans/Serif (SIL OFL 1.1), plus Twemoji COLR
  (Apache 2.0 / CC BY 4.0): their license texts are in `src/client/fonts/` and go in the notices
  file. (Checked 2026-12-25: every font there has its license beside it.)
- [x] **Images and icons are ours or licensed.** The logo and icons in
  `docs/assets/` and the `.desktop` icon are our own work, except the wordmark's
  letters, outlined from Figtree (SIL OFL 1.1; see `docs/assets/README.md`). No
  Apple logo, no Apple Music icon, no album art bundled in the release. The README's
  first screenshot, `docs/assets/now-playing.png`, shows a real album cover. The installer doesn't
  carry it, and `.gitattributes` keeps it out of the source archive GitHub adds to every release.
  (Checked 2026-12-31 by looking at the images: the logo, the wordmarks and the Linux and Windows
  icons show only our logo and name, and `home.png` and `playlist.png` show drawn covers and
  made-up names. `git archive` leaves out `now-playing.png`, `installer.iss` copies no image file,
  and the Linux install has no image but our icons.)

## What we say about it

- [x] **The release notes carry this:** the text about old copies of the sign-in, in
  [`old-sign-in-copies.md`](old-sign-in-copies.md). For the betas and 0.1.0. `release.yml`
  adds it to the draft from that file, so take that out of `release.yml` after 0.1.0. (Checked
  2026-12-29: the notes steps of the draft job, run by hand, end with that text. No draft has
  been made with it yet.)
- [x] **No claim that Apple makes or endorses it.** The README, release notes,
  AUR description and app's About text say Scratter is unofficial and not
  affiliated with Apple (as `LEGAL.md` already does). Use "Apple Music" only to
  describe what it plays ("a client for Apple Music"), never as part of a name. (Checked
  2026-12-31: the README, the notes `release.yml` writes and the `PKGBUILD` description say
  unofficial and not affiliated with Apple, and the About text says unofficial and not connected
  with Apple. "Apple Music" is part of no name. There's no AUR page yet, so for the AUR this covers
  only the `PKGBUILD` description.)
- [x] **No promises we can't back.** Don't claim lossless, Dolby Atmos or "better
  quality than the official app". The stream is 256 kbps AAC, the same as the web
  player. (Checked 2026-12-25: the README, app and packaging say none of it. The release
  notes still have to be read.)

## Privacy note

- [x] **A short privacy note**, in plain words: [`PRIVACY.md`](../PRIVACY.md), linked from the
  README. It has to change when Linux moves to QtWebEngine or users get their developer token
  from a server of ours (#406).
- [ ] **Check that it's true.** Logging out really deletes the token from the
  vault (checked 2026-12-25 with a real GNOME keyring; Credential Manager is still to do),
  and a network capture of a normal session shows only Apple's servers (and,
  on Windows, Microsoft's, from WebView2).

## Accessibility

- [x] **Keyboard navigation.** Every control in `am-ui` can be reached and used
  with the keyboard alone (Tab to move, Enter or Space to press, arrows for
  sliders), and the focused control is visible. Dear ImGui supports this with
  `ImGuiConfigFlags_NavEnableKeyboard`. (Checked 2026-12-25 in the real window, signed
  out: Tab goes round the player bar and to the side bar and the page, Enter goes into
  those two and presses what's in them. `tests/test_library_view.cpp` opens a song's menu
  with the Menu key.)
- [x] **Readable contrast.** Text against its background meets at least 4.5:1
  (the WCAG AA level) in the default theme, and the UI stays usable when scaled up.
  (`tests/test_theme.cpp` works the contrast out for every theme. The library view was looked
  at in 2x on 2026-12-25.)

## Security

The October 2026 security audit found these.

- [x] **The browser gets security updates.** WebView2 updates itself, and on Linux the
  distribution updates QtWebEngine. The notes that `release.yml` writes say that Linux
  users get browser fixes only as fast as their distribution ships them. (Checked 2026-12-29:
  the Arch package depends on the distribution's `qt6-webengine` and holds no browser, the
  Windows installer fetches Microsoft's Evergreen WebView2, the daemon names no fixed WebView2
  folder, and `release.yml` writes the Linux sentence.)
- [x] **The GPU decision is made.** We keep what each browser does. Robbie and Kero both
  agreed on 2026-12-25.
  - **Windows:** WebView2 runs its GPU and audio code in processes of its own, never in ours.
  - **Linux:** QtWebEngine draws on threads of the daemon, which also holds the login (seen
    with QtWebEngine 6.12: no GPU process). Its audio service has a process of its own. The GPU is off
    and the page shows nothing, so the only drawing is a blank page in software, and only
    Apple's code runs in that page. Moving it out would take a program of our own between the
    daemon and Qt.
- [ ] **The browser is fenced in.** The page may only navigate to Apple's
  hosts (no `file://`), popups are blocked or limited to Apple's sign-in,
  permission requests are refused except what Widevine needs, there are no
  downloads, no remote debugging port and no `--ignore-certificate-errors`.
  (Linux, checked 2026-12-31 for permissions and downloads: each permission request that
  reaches the app is refused, Widevine needs none, and a download writes no file. A request
  for the location gets no answer and no position, because the page is hidden.
  `tests/test_qt_web_view.cpp` covers the rest. Windows is still to do.)
- [ ] **No secrets in logs.** Only expected lines from the page's console reach
  the daemon's log, and a full session's log doesn't contain
  the Music-User-Token or the developer token.
- [x] **Network code is strict.** libcurl verifies TLS certificates, only talks
  to Apple's hosts, and has timeouts and size limits; the JSON parser in
  `src/net/` has a fuzzer in CI like the IPC one. (Checked 2026-12-25: a self-signed server is
  refused, a redirect isn't followed, and covers and API requests go only to Apple's hosts.
  `tests/test_http_client.cpp` covers the time and size limits.)
- [ ] **The release build is hardened.** Compiler hardening flags are on
  (`_FORTIFY_SOURCE`, `_GLIBCXX_ASSERTIONS`, stack protector, full RELRO, PIE;
  on Windows `/guard:cf` and `/CETCOMPAT`), and `checksec --file=scratterd`
  confirms it on the shipped binary.
- [x] **Crash dumps are decided.** A crash dump holds the token. Either mark
  release builds non-dumpable or say in the privacy note where dumps go.
  (Decided: release builds write none, unless started with `--crash-dumps`. WebView2 still
  writes its own on Windows. The daemon deletes them when it quits or next starts, and
  `PRIVACY.md` says so.) (Checked 2026-12-29: in the programs of a Release package, `scratterd`,
  `am-ui` and QtWebEngine's processes all run with a core file limit of 1 byte, and
  `test_crash_dumps_linux` passes. On Windows the CI tests cover the error mode and the deleting
  of WebView2's dumps.)
- [ ] **Downloads can be checked.** Each release lists SHA-256 checksums of its
  files, and the release tag is signed. Before publishing `packaging/linux/PKGBUILD` anywhere,
  such as the AUR, run `updpkgsums` (from `pacman-contrib`) on that copy, so it holds the tag's
  checksum instead of `SKIP` and a moved tag stops the build.
- [x] **GitHub's safety switches are on.** Secret scanning with push
  protection, Dependabot alerts, private vulnerability reporting (which
  `SECURITY.md` points to), and passing CI required before a merge to `main`. (Checked
  2026-12-29 with `gh api`: the first three are on, and the ruleset on `main` requires status
  checks, with no one able to bypass it.)

## Last checks

- [ ] No credentials, tokens, keys, browser binaries or Widevine files anywhere in the
  release or the repo history (`.gitignore` covers the usual names; check anyway).
  The history was clean on 2026-12-25: gitleaks over every branch and pull request found only
  the tests' made-up tokens, and no version of any file is a Windows or Linux program or
  library.
- [x] `LICENSE` (MIT) and `LEGAL.md` are in the release. (Checked 2026-12-29: the Arch package
  installs both, the same as in the repo. `installer.iss` copies both, and `release.yml` stops
  if the installed app lacks either.)
