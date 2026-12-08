# Fonts

The fonts `am-ui` draws with. They're compiled into the program
(`am_embed_file()` in `cmake/EmbedFile.cmake`), so nothing has to be installed
next to it.

| File | Font | Used for | License |
| --- | --- | --- | --- |
| `AtkinsonHyperlegible-*.ttf` | [Atkinson Hyperlegible](https://www.brailleinstitute.org/freefont/), Braille Institute | body text, labels | SIL OFL 1.1, `AtkinsonHyperlegible-OFL.txt` |
| `InstrumentSerif-*.ttf` | [Instrument Serif](https://github.com/Instrument/instrument-serif) | big titles | SIL OFL 1.1, `InstrumentSerif-OFL.txt` |
| `NotoSans-Regular.ttf`, `NotoSerif-Regular.ttf` | [Noto](https://github.com/notofonts/latin-greek-cyrillic), the Noto Project | letters the two above lack: Greek, Cyrillic, Vietnamese, more Latin | SIL OFL 1.1, `Noto-OFL.txt` |
| `TwemojiMozilla.ttf` | [Twemoji COLR](https://github.com/mozilla/twemoji-colr), Mozilla / Twitter | full-color vector emoji in playlist and track names | Apache 2.0 (font build) & CC BY 4.0 (artwork), `Twemoji-LICENSE.txt` |

The first three families come from [google/fonts](https://github.com/google/fonts)
at commit `e7db6ca603fd4862010383ff17ffd6cc4ffac1c0` (`ofl/atkinsonhyperlegible/`,
`ofl/instrumentserif/`, `ofl/notosans/` and `ofl/notoserif/`). Atkinson
Hyperlegible and Instrument Serif are unchanged. `TwemojiMozilla.ttf` comes
unchanged from [mozilla/twemoji-colr](https://github.com/mozilla/twemoji-colr)
release `v0.7.0` (`Twemoji.Mozilla.ttf`).

Google ships Noto only as variable fonts (one file holding every weight and
width, about 2 MB each). We keep just the regular style, which is about a third
of that, made with [fontTools](https://github.com/fonttools/fonttools):

```sh
fonttools varLib.instancer 'NotoSans[wdth,wght].ttf' wght=400 wdth=100 --static --update-name-table -o NotoSans-Regular.ttf
fonttools varLib.instancer 'NotoSerif[wdth,wght].ttf' wght=400 wdth=100 --static --update-name-table -o NotoSerif-Regular.ttf
```

`theme.cpp` merges them in behind each of our fonts (Noto Sans or Noto Serif
first, then Twemoji with `ImGuiFreeTypeLoaderFlags_LoadColor`), so a title in
Greek, Russian or with emoji renders crisply in full color at every size
through FreeType on both Linux and Windows. Chinese, Japanese and Korean aren't
covered yet: a font with those is 15 MB or more, too big to build in.

The OFL, Apache 2.0 and CC BY 4.0 all allow bundling these fonts with a program
as long as their notices come along. A release has to ship the three `-OFL.txt`
files and `Twemoji-LICENSE.txt` (see "Licenses for what we bundle" in
`docs/release-checklist.md`).
