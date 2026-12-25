# Old copies of the sign-in

The text below is for the first release's notes
([#295](https://github.com/scratterapp/scratter/issues/295)). No release or installer was
published before the fixes, so it's only for people who built from source.

---

**Did you build Scratter from source and sign in before 12 December 2026?** Old builds kept
the hidden browser's files on disk. They can hold your Apple Music sign-in, and Apple ID
sign-in cookies. Backups, synced folders and other copies of these folders still have them:

- Linux: `~/.cache/scratter/browser`. A current build deletes it when it starts.
- Windows: `%LOCALAPPDATA%\scratter\browser-wv2`. A current build deletes it when it starts.
- Windows, if you built with CEF: `%LOCALAPPDATA%\scratter\browser`. Nothing deletes this
  one, so quit Scratter and delete it yourself.

What to do:

1. Run a current build once, so the old folder goes.
2. Delete those folders from your backups and synced copies, where you can.
3. [Change your Apple Account password](https://support.apple.com/en-us/101567). If you're
   asked about your other devices, sign them out.
4. Remove Scratter's access to Apple Music, if it's listed. On an iPhone or iPad:
   Settings > Privacy & Security > Media & Apple Music. On a Mac: System Settings >
   Privacy & Security > Privacy > Media & Apple Music.
5. Go to [icloud.com/settings](https://www.icloud.com/settings) and choose
   [Sign Out Of All Browsers](https://support.apple.com/guide/icloud/sign-in-and-use-icloudcom-mm281e3e7d/icloud).
6. In Scratter, sign out and sign in again.

Apple doesn't promise that this ends every old copy. It says an Apple Music sign-in
[may stop working](https://developer.apple.com/videos/play/wwdc2022/10148/) after a password
change or after you remove the app's access, and may expire with time. Its documentation
gives no lifetime (Apple staff on its developer forums have said
[six months](https://developer.apple.com/forums/thread/654814), in 2020). It also doesn't say
that any of these steps ends Apple ID cookies copied from another browser. Signing out in
Scratter only deletes your own copy. So delete the old copies too.
