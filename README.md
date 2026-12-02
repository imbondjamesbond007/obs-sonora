<h1 align="center">SONORA for OBS</h1>

<p align="center"><b>Epidemic Sound music for your stream, built into OBS.</b><br>
Pick a vibe, talk over it, switch it with a hotkey mid-game. Your viewers see what's playing.</p>

<p align="center">
  <img alt="Windows x64" src="https://img.shields.io/badge/Windows-x64-0078D6">
  <img alt="OBS 32" src="https://img.shields.io/badge/OBS%20Studio-32.x-302E31">
  <img alt="License GPL-3.0" src="https://img.shields.io/badge/license-GPL--3.0-blue">
</p>

<p align="center"><img src="docs/images/overlay.png" width="560" alt="SONORA's now-playing overlay on stream"></p>

<table><tr>
<td width="46%"><img src="docs/images/dock-top.png" alt="The SONORA dock: now playing, modes and your vibes"></td>
<td>

### What it does

- **Plays music from your own Epidemic Sound subscription** as a normal OBS audio source, with smooth crossfades.
- **Vibes:** mix your own style, mood, tempo and vocals, e.g. *Just Chatting* (slow, cozy lo-fi to talk over) or
  *Gaming* (fast beats). Save up to 12 and give each a hotkey.
- **Sounds like…** type artists or songs you love and Epidemic Sound finds its own music that sounds like them.
- **Modes and genres:** Gaming, Chill, Horror, Cinematic and Fun modes, plus 14 genres and all of Epidemic Sound's
  moods, one click or one key away.
- **Hotkeys that work in-game:** F6–F9 for modes, Ctrl+Alt+→ for the next song, and more. All rebindable.
- **A stream overlay** with cover art, genre and mood, and a live equalizer. Turn it off from the dock.
- **A floating mini player** that stays on top of your game without stealing focus.
- **Music dips while you talk** (optional): the music lowers itself when your mic hears you.
- **Search, favourites, "play similar", recently played**, instrumental-only mode, volume.

</td></tr></table>

---

## Before you start (prerequisites)

| You need | Notes |
|---|---|
| **Windows 10 or 11, 64-bit** | SONORA is a Windows plugin. |
| **OBS Studio 32.x (64-bit)** | Built and tested against OBS 32.2.2. Other major versions may need a rebuild. |
| **An Epidemic Sound subscription that has API keys** | e.g. Pro or Creator. You make the key yourself on epidemicsound.com (see below). Songs are played under *your* subscription. |
| **Your stream channels connected to Epidemic Sound** | In your Epidemic Sound account, connect the YouTube / Twitch / ... channels you stream to, so the music is cleared there. |
| **Internet connection** | Songs are fetched as you play them. |

Developers with an app on [developers.epidemicsound.com](https://developers.epidemicsound.com) can use that instead of
an account API key (see [Other ways to connect](#other-ways-to-connect)).

## Install

1. Download `obs-sonora-<version>-windows-x64.zip` from the [**Releases**](../../releases) page.
2. **Close OBS.**
3. Unzip it. Inside are two folders, `obs-plugins` and `data`. Copy both into your OBS folder and let Windows
   merge them with the existing folders. The OBS folder is usually `C:\Program Files\obs-studio` (or wherever you
   installed OBS; it's the folder that has `bin`, `data` and `obs-plugins` in it).
   You should end up with:
   ```
   obs-studio\obs-plugins\64bit\obs-sonora.dll
   obs-studio\data\obs-plugins\obs-sonora\web\dock.html   (and overlay.html, locale, LICENSES)
   ```
4. Start OBS.

## Set up (once, about 2 minutes)

**1. Add SONORA to your scene.** In **Sources**, click **+** and choose **SONORA (Epidemic Sound music)**. Put it in
every scene where you want music (add it as an *existing* source in other scenes). SONORA sets itself to
*Monitor and Output*, so you hear the music in your headphones and so does your stream.

**2. Connect your Epidemic Sound account.**
1. On [epidemicsound.com](https://www.epidemicsound.com), open your account, go to **API keys** and create a key.
2. In OBS, double-click the SONORA source and paste the key into **Epidemic Sound API key**. Click **OK**.
3. Reopen SONORA's properties: it should say **✔ Connected with your Epidemic Sound API key.**

**3. Add the SONORA dock** (the control panel).
1. In SONORA's properties, click **Copy dock URL**.
2. In OBS: **Docks → Custom Browser Docks…**, name it `SONORA`, paste the URL, **Apply**. Dock it wherever you like.

**4. Add the overlay** (optional): in SONORA's properties, click **Add the now-playing overlay to scenes with SONORA**.
It appears top-left; move or resize it like any source. Or add a 640×160 **Browser** source with **Copy overlay URL**.
Overlay URL options: `&side=right`, `&hide=8` (hide 8 s after a song starts; `0` = always visible), `&scale=1.5`.

**5. Music that dips while you talk** (optional): in SONORA's properties, under **Talking over the music**, tick
**Lower the music while I talk**, pick the mic you speak into and how much quieter it should get. SONORA adds a normal
OBS compressor filter named *SONORA ducking* to its source; remove it any time by unticking.

Press **F7** (Chill mode) or click a vibe in the dock, and music starts.

## Using it

### Vibes

Open the dock's **Vibe** tab.

- Click **Just Chatting**, **Cozy indie** or **Gaming** to play a starter vibe. Clicking one also opens it in the editor below.
- Build your own: pick **Style** (Lo-fi Hip Hop, Jazz, Bedroom Pop, Drum and Bass, …), **Mood**, **Tempo**
  (*Slow* under 100 BPM, *Medium* 90–125, *Fast* 120+, *Any*) and **Vocals** (*Instrumental* is best to talk over).
  Optionally fill in **Sounds like** with artists or songs.
- **▶ Play this vibe** to hear it, **Save** to keep it. Your first six vibes can have hotkeys:
  **File → Settings → Hotkeys**, search for "Vibe".

Only styles and moods that Epidemic Sound actually has are shown.

### Hotkeys

Set or change them in **File → Settings → Hotkeys** (search "SONORA" or "Vibe"). OBS warns about clashes.

| Action | Default key |
|---|---|
| Play / pause | Ctrl+Alt+Space |
| Next song / previous song | Ctrl+Alt+→ / Ctrl+Alt+← |
| Next genre (cycles all 14) | Ctrl+Alt+G |
| Random genre | Ctrl+Alt+R |
| Favourite this song | Ctrl+Alt+F |
| Show / hide mini player | Ctrl+Alt+M |
| Gaming / Chill / Horror / Cinematic mode | F6 / F7 / F8 / F9 |
| Fun mode, previous genre, play similar, shuffle, overlay on/off | not set |
| Vibe 1 … Vibe 6 (your saved vibes, in order) | not set |

### The dock

- **Now playing:** cover, title, artist, genre/mood/BPM, waveform, play/pause/next/previous, favourite, shuffle,
  similar songs, random genre, volume.
- **Modes:** Gaming, Chill, Horror, Cinematic, Fun.
- **Tabs:** Vibe, Genres (14), Moods, Search (play a song or turn the search into a station), Favourites, Recent.
- **Instrumental only** switch, overlay and mini-player buttons.

### Mini player

Ctrl+Alt+M or the dock button. Drag it anywhere, drag the corner to resize, mouse wheel for volume, Ctrl+wheel for
opacity, right-click for a transparent background, always-on-top or reset. It remembers where you left it.

## Troubleshooting

| Problem | Try |
|---|---|
| "Epidemic Sound didn't accept the API key" | Make a new key at epidemicsound.com → Account → API keys and paste it again. Check your subscription includes API keys. |
| Music plays but you can't hear it | Audio Mixer → ⚙ next to SONORA → **Advanced Audio Properties** → set *Audio Monitoring* to *Monitor and Output*, and check your monitoring device in **Settings → Audio**. |
| Viewers can't hear it | The SONORA source must be in the scene you're live on (and not muted in the mixer). |
| Dock is blank or says "OBS not reachable" | Click **Copy dock URL** again and update the dock (the URL contains a key). Make sure nothing else uses port 45823. |
| A genre plays a text search | Epidemic Sound doesn't have a matching tag for that choice; hover it in the dock to see exactly what's asked for. |
| OBS updated and SONORA disappeared | SONORA is built for OBS 32.x. Check Releases for a newer build, or build it yourself (below). |

OBS's log (**Help → Log Files → View Current Log**) has lines starting with `[SONORA]` that explain most problems.

## Privacy and security

- Your API key and sign-in tokens are stored **encrypted for your Windows user** (DPAPI) in SONORA's own config
  folder, never in OBS's scene files and never sent to the dock or overlay pages.
- The dock and overlay talk to SONORA over a small web server on **127.0.0.1 only** (port 45823), protected by a
  random access key.
- SONORA only talks to Epidemic Sound (`epidemicsound.com` and its CDNs). No analytics, nothing else.

## Other ways to connect

- **Developer app (OAuth):** create an app on [developers.epidemicsound.com](https://developers.epidemicsound.com)
  with the redirect URI `http://127.0.0.1:45823/callback`, paste its **Client ID** into SONORA's properties and click
  **Sign in with Epidemic Sound**.
- **Partner API key:** paste it into the same **Epidemic Sound API key** box. SONORA works out which kind of key it
  was given.

## How it works

SONORA is a native OBS audio source written in C. It decodes MP3s itself (minimp3), crossfades between songs and
feeds OBS's audio pipeline; the dock and overlay are local web pages fed by server-sent events.

With an account API key it uses Epidemic Sound's **MCP server** (`https://www.epidemicsound.com/a/mcp-service/mcp`):
`SearchRecordings` (genre and mood slugs, BPM range, vocals, sorted by popularity, paged by cursor),
`SearchSimilarToRecording`, `SearchExternalReferences` + `SearchRecordings(externalID)` for "sounds like", and
`DownloadRecording` for the MP3. The server has no genre/mood list, so SONORA checks each candidate slug once a week
in the background and offers only the ones that exist. With a developer app it uses the Epidemic Sound partner API
instead (`/v0/tracks/...`).

Every genre, mood and mode is a list of real Epidemic Sound tags tried in order (e.g. genre **and** mood → mood only →
genre only → text search); the dock shows exactly what's being requested. Download links are reused until they expire,
recently played songs are remembered across restarts, and covers use the CDN's 300×300 JPEG.

## Build from source

The plugin is cross-compiled from Linux with Zig; the core is portable C11 and has its own tests.

Prerequisites: Linux (or WSL), `git`, `gcc`, Python 3 with [`ziglang`](https://pypi.org/project/ziglang/)
(`pip install ziglang`).

```sh
git clone <this repository's URL> obs-sonora && cd obs-sonora
git clone --depth 1 --branch 32.2.2 https://github.com/obsproject/obs-studio deps/obs-studio   # headers only
./build.sh               # -> build/obs-sonora.dll
tests/run-all.sh         # unit and end-to-end tests, plain and with ASan/UBSan
./build.sh native tsan && build/native/test_player   # thread-sanitizer run
tools/package.sh         # -> dist/obs-sonora-<version>-windows-x64.zip
```

The end-to-end tests run the real player against fake Epidemic Sound servers (partner API and MCP).

## Project layout

```
src/        plugin (source.c, plugin-main.c, miniwin.c, http_win.c) and portable core
            (player, engine, mcp, api, catalog, vibe, auth, httpd/web, util)
data/web/   dock.html and overlay.html (open with ?demo=1 in a browser to preview)
tests/      unit and end-to-end tests
tools/      libobs import list, DLL check, packaging
```

## Disclaimer

SONORA is an independent project. It is **not affiliated with, endorsed by or sponsored by Epidemic Sound**.
"Epidemic Sound" is a trademark of its owner. You need your own Epidemic Sound subscription, and your use of the
music is governed by your agreement with Epidemic Sound.

## License

[GPL-3.0-or-later](LICENSE). Includes minimp3 (CC0) and cJSON (MIT); see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
