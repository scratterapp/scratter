# Privacy

Scratter has no accounts, ads, analytics or telemetry of its own. Nothing about you is sent to
the people who make it, apart from your IP address when it asks our service for a developer token
(see [Who it talks to](#who-it-talks-to)).

## What it keeps on your computer

- **Your Apple Music sign-in**, a token Apple gives Scratter when you sign in. It's in your
  system's keyring: Credential Manager on Windows, your login keyring on Linux. Scratter
  never sees your Apple ID password: you type it on Apple's page in your own browser.
- **An Apple Music developer token**, in the same place. It identifies the app to Apple, not
  you.
- **Your last 10 searches**, in a plain file in Scratter's settings folder, so the Search page
  can list them. You can remove them there, and signing out in Scratter's window clears them.
- **Your settings**, such as the volume and the theme, in the same folder.
- **Logs**, for finding out what went wrong. They can show what you played: the titles, artists
  and albums of songs and their Apple Music numbers. They also show whether you're signed in,
  and can hold file paths with your user name in them. They're never sent anywhere, and no
  sign-in is written to them on purpose. Read one before you post it in a bug report.

On Linux, the settings folder is `~/.local/state/scratter`, and the log is there too when the
window starts the player.

The hidden browser that unlocks the songs is your system's own: QtWebEngine on Linux and WebView2
on Windows. Scratter runs both in private mode, so their cookies aren't kept either. On Linux,
QtWebEngine makes a certificate database in `~/.pki` if there is none.

A crash dump could contain the sign-in, so Scratter turns them off for itself. The exception is
Microsoft's WebView2 on Windows, which saves its own in `%LOCALAPPDATA%\scratter\webview2` when it
crashes. Scratter deletes those when it quits, or the next time it starts. Don't share one publicly.

## Who it talks to

- **Apple**, for the sign-in, search, your library, covers and the songs. Apple sees what you
  search for and play, as it does with its own apps, under
  [its privacy policy](https://www.apple.com/legal/privacy/).
- **On Linux, the hidden browser** may only load from Apple's sites. QtWebEngine comes from your
  distribution, which also updates it. Whole songs need Google's Widevine, which you install
  yourself. Scratter doesn't come with it or download it.
- **Microsoft, on Windows only.** Songs play through Microsoft's WebView2, which is part of
  Windows 11 and keeps itself up to date. The installer downloads it if it's missing.
  Scratter turns off its SmartScreen check, which would send Microsoft the addresses it
  opens. WebView2 may still send Microsoft its own crash reports and diagnostics; Windows'
  privacy settings and Microsoft's policy cover those.
- **Our developer token service**, in a build that downloads its own token. Scratter asks it for
  one only when the saved one won't do: there's none, it has 5 days or less left, or Apple
  doesn't confirm it. It checks that when it starts, twice a day, and when a song needs a token,
  and tries again if it can't get one. Each request gets a new token. The service sees your IP
  address, as any site does, and counts requests by it to limit them. Scratter sends it nothing
  else about you. It keeps no log, though whoever runs it can watch requests arrive. It runs on
  Cloudflare, which handles each request under
  [its privacy policy](https://www.cloudflare.com/privacypolicy/).

While something plays, your system's media controls show the song. Other programs on your
computer can read that, such as one that shows it on Discord.

## Removing it

- **Sign out** in Scratter deletes the sign-in from your keyring. It may stay valid at Apple
  for a while, and an old backup of your computer may still hold a copy.
- **Uninstalling on Windows** asks whether to delete the sign-in, the logs and the recent searches too.
- **Removing the package on Linux** doesn't delete them. Sign out first, then delete
  `~/.local/state/scratter`. If Start at login is on, turn it off before you remove the
  package, or its entry stays in `~/.config/autostart`.

Questions, or something here that isn't true? Open an issue, or see
[SECURITY.md](SECURITY.md) if it's a security problem.
