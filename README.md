<p align="center">
  <picture>
    <source media="(prefers-color-scheme: light)" srcset="assets/icon-dark-bg-1024.png">
    <img src="assets/icon-1024.png" width="160" alt="Source2ToRoblox icon">
  </picture>
</p>

<h1 align="center">Source2ToRoblox</h1>

<p align="center">Turn Source 2 maps into Roblox places.<br>
<a href="../../releases"><b>Download</b></a> · <a href="#getting-started-classic">Getting started</a> · <a href="#content-check">Content check</a> · <a href="#building-from-source">Building</a></p>

---

Converts Source 2 maps (Half-Life: Alyx, Counter-Strike 2, ...) into Roblox places. Map geometry becomes Parts with
textures lined up (and rotated) like in the original, named after their material. Props become MeshParts named after
the prop, one Model per prop that has several meshes. Both get PBR materials (normal, roughness and metalness maps,
and the glow of self-illuminated surfaces such as lamps and screens). Lighting, the sky, fog, post-processing and
soundscapes are carried over. Textures, meshes and sounds are uploaded to your Roblox account through Roblox Open
Cloud, each asset only once.

Made by CombineSupremacy, with help from Claude (Anthropic).

## Download

Get the latest zip from **[Releases](../../releases)**. There are two editions:

| Edition | Zip | Finishing the map |
|---|---|---|
| **Classic** | `Source2ToRoblox-v<version>-win64.zip` | You open the converted place in Roblox Studio and press **Finalize Map** in the included Studio plugin. |
| **Cloud** | `Source2ToRoblox-Cloud-v<version>-win64.zip` | No Studio plugin: the app publishes the place and finishes it on a Roblox-hosted server. Needs an experience of yours and more API key permissions. |

If unsure, start with **Classic**.

Unzip it somewhere you can write to (for example Documents), not into Program Files. Keep `onnxruntime.dll` and the
`models` folder next to the exe: they run the image check.

## Requirements

- Windows 10 or 11, 64-bit. Nothing else to install.
- The Source 2 game installed. Steam games are found automatically; others can be added with **File > Add game folder**.
- A Roblox Open Cloud API key of your own, from [create.roblox.com](https://create.roblox.com) > Open Cloud > API Keys:
  - Classic: `asset:read`, `asset:write`, `legacy-asset:manage` (and `universe-places:write` if the app should publish places).
  - Cloud: the above, plus `universe-places:write`, `universe.place.luau-execution-session:read` and `:write`,
    `universe:write` and `universe:publish`. The key must belong to you, not to a group.

## Getting started (Classic)

1. Run `Source2ToRoblox.exe`. If Windows warns about an unknown publisher, click **More info > Run anyway**.
2. **Settings**: paste your API key, choose **User** or **Group** and enter that id. The key is stored encrypted for
   your Windows account only.
3. **Tools > Install Roblox Studio plugin**, then restart Roblox Studio.
4. **Maps & Queue**: pick a game, select maps, **Add to queue**, press **Start**. Maps convert one after another.
5. Open the finished `.rbxl` from the data folder's `output` folder in Studio, publish it
   (**File > Publish to Roblox**), press **Finalize Map** in the Source2ToRoblox toolbar, and publish again. A progress
   window shows each step, how far along it is and the time left, with a **Cancel** button.

## Getting started (Cloud)

1. Make (or pick) an experience with an empty place for the maps; every map in the queue overwrites that place.
   Turn on Team Create for it.
2. Run `Source2ToRoblox-Cloud.exe` > **Settings**: API key, **User** and your user id, then the universe id and
   place id. **Test the place** checks that everything works without saving anything.
3. Queue maps and press **Start**. For each map the app uploads the assets, publishes the place, builds mesh
   collisions, PBR materials and the sun on a Roblox server, and saves the place.
4. Keep the place closed in Studio while maps convert.

## Settings worth knowing

- **Data folder** (Settings > Output): caches, the upload history, converted maps and flagged images. By default
  this is `S2R_Data` next to the exe. The texture cache can grow to several GB, so pick a big drive. Restart after
  changing it; **Copy the current data there first** keeps your upload history so nothing is uploaded twice.
- **World surfaces** (Settings > Appearance): **Textures on each part** (default) works in any place right away (their
  PBR maps and glow show once **Finalize Map** has built the texture packs in a published place);
  **MaterialVariants** only render in a published place after Studio builds their texture packs; **Average texture
  colors** gives each part one plain colour.
- **MeshPart PBR** (Settings > Appearance): SurfaceAppearances are **written into the place file** (default) with the
  uploaded images, so props have their PBR materials as soon as the place opens. Roblox draws the maps from a texture
  pack that Studio builds when the published place opens; **Finalize Map** rebuilds, paced, any that Roblox's rate
  limit refused. **Created by the Studio plugin** leaves them to **Finalize Map** instead.
- **Content check** (Settings): hold flagged images back (default), blur them, or only list them.

## Content check

Before anything is uploaded, every image is checked, because images Roblox rejects can get your account warned or
banned:

- texture and material names (blood, gore, cigarettes, beer, ...),
- readable text, using Windows' built-in text recognition (tobacco, alcohol, drugs, gambling, profanity, links),
- barcodes and QR codes,
- the picture itself, with OpenAI's open-source CLIP image model: blood and gore, alcohol and tobacco (beer and liquor
  bottles and labels, cigarette packs) and drugs. It compares each picture with descriptions of those and of harmless
  look-alikes such as red paint, rust, soap and water bottles, plants and signs.

**Tools > Flagged images** lists everything that was flagged, with the reason (click a thumbnail to see it larger):

- **Approve & upload** uploads the image right away; maps converted after that use it.
- **Reject** keeps it out.
- **Not a problem** / **Is a problem** (on images the image model flagged) teach it: later images that look almost the
  same get your verdict. Approving such an image counts as "not a problem", rejecting it as "a problem" (**Restore**
  undoes that).

Conversions never wait for you to review. The check is a best-effort filter, not a guarantee.

If Roblox warns or bans your account while maps convert, the map does not fail: it waits, retries every few minutes,
and continues once uploads work again. After you acknowledge a warning on roblox.com, press **Check now** in the status
bar to retry at once instead of waiting. Press **Cancel** to stop waiting.

## Command line

`s2r-cli.exe` (Cloud: `s2r-cloud-cli.exe`) is the same converter for scripts. It uses the settings and API key saved
by the app.

```
s2r-cli games                                List detected Source 2 games
s2r-cli maps "Counter-Strike 2"              List a game's maps
s2r-cli convert "Counter-Strike 2" de_mirage Convert (several maps can follow)
s2r-cli convert "Half-Life: Alyx" a2_quarantine_entrance --offline
```

Run it without arguments for every option (`--offline`, `--cache-only`, `--textures`, `--variants`, `--colors`,
`--no-props`, `--no-unions`, ...).

## Building from source

Needs Visual Studio 2022 with the **Desktop development with C++** workload (it brings CMake and Ninja).

1. ONNX Runtime and the CLIP model are too big for git. Download them once; `.gitignore` lists the exact files and
   their SHA-256 checksums:
   - [onnxruntime-win-x64-1.32.0.zip](https://github.com/microsoft/onnxruntime/releases/tag/v1.32.0), unpacked into
     `third_party\onnxruntime` without its top folder (the headers are already in the repo; `lib\` is what is missing),
   - `onnx/vision_model_int8.onnx` from [Xenova/clip-vit-base-patch32](https://huggingface.co/Xenova/clip-vit-base-patch32)
     into `models\clip-vit-b32\`.
2. Run `build.bat` (or `build.bat Debug`). The programs land in `build\Release`, with `onnxruntime.dll` and
   `models\` copied next to them. Other libraries are fetched by CMake on the first build.

Source layout:

| Folder | What is in it |
|---|---|
| `src/core` | Helpers, logging, maths, HTTP |
| `src/source2` | Reading Source 2 files: VPKs, textures, models, maps, sounds |
| `src/roblox` | Writing place files, Roblox Open Cloud |
| `src/convert` | The converter: geometry, materials, lighting, uploads, content check, image model |
| `src/app` | The app window, the CLI, settings, queue, flagged images |
| `plugin`, `scripts` | The Studio plugin and the in-game Lua scripts (embedded into the programs) |
| `packaging` | The README and licenses that go into the release zips |
| `assets` | The app icon (light, and on a dark background) as PNG and SVG |
| `tools/gore` | Calibration tools for the image model's descriptions and thresholds (`prompts.py`, `tune2.py`) |

## Making a release

1. Raise the version in `src/app/Version.h` (`S2R_VERSION_RC` and `S2R_VERSION_TEXT`), commit. The exe details, the
   Help menu, the command line and the zip names all take it from there.
2. `build.bat`, then `powershell -ExecutionPolicy Bypass -File tools\package.ps1`. This writes
   `dist\Source2ToRoblox-v<version>-win64.zip` and `dist\Source2ToRoblox-Cloud-v<version>-win64.zip`.
3. Tag and publish it with both zips attached:
   ```
   git tag v<version>
   git push origin main v<version>
   gh release create v<version> dist\Source2ToRoblox-v<version>-win64.zip dist\Source2ToRoblox-Cloud-v<version>-win64.zip --title "Source2ToRoblox <version>" --notes "What changed"
   ```

## Third-party software and notes

- [ONNX Runtime](https://github.com/microsoft/onnxruntime) (Microsoft, MIT) and OpenAI's
  [CLIP](https://github.com/openai/CLIP) image model (MIT) for the image check; their licenses ship in the
  zips' `licenses` folder.
- Fetched at build time: [lz4](https://github.com/lz4/lz4), [zstd](https://github.com/facebook/zstd),
  [meshoptimizer](https://github.com/zeux/meshoptimizer), [nlohmann/json](https://github.com/nlohmann/json),
  [Dear ImGui](https://github.com/ocornut/imgui), [stb](https://github.com/nothings/stb) and
  [bcdec](https://github.com/iOrange/bcdec), each under its own license.
- Inspired by [MaximumADHD/Source2Roblox](https://github.com/MaximumADHD/Source2Roblox).
- Not affiliated with Valve or Roblox. Game content belongs to its owners: only upload what you have the right to
  use, and follow Roblox's terms.
