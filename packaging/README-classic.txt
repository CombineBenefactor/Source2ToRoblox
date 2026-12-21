Source2ToRoblox - converts Source 2 maps (Half-Life: Alyx, Counter-Strike 2, ...) into Roblox places.
Generated with Source2ToRoblox by CombineSupremacy. Made with help from Claude (Anthropic).

Requirements
- Windows 10 or 11 (64-bit). Nothing else to install.
- The Source 2 game installed (Steam games are found automatically; others via File > Add game folder).
- A Roblox Open Cloud API key of your own: create.roblox.com > Open Cloud > API Keys.
  Give it the asset:read and asset:write scopes (plus legacy-asset:manage so mesh ids can be read back,
  and universe-places:write if you want the app to publish places).

Setup
1. Put this folder somewhere you can write to (e.g. Documents), not in Program Files.
   The app keeps its settings in an "S2R_Data" folder next to the exe. Caches, the upload history and
   converted maps go there too, unless you pick another "Data folder" in Settings > Output (useful when
   that drive is small: the texture cache can grow to several GB). Restart the app after changing it;
   "Copy the current data there first" keeps your upload history so nothing is uploaded twice.
2. Windows may warn that the app is from an unknown publisher: click "More info" > "Run anyway".
3. Open Source2ToRoblox.exe > Settings: paste your API key, choose User or Group and enter that id.
   The key is stored encrypted for your Windows account only.
4. Tools > Install Roblox Studio plugin, then restart Roblox Studio.

Converting
- Maps & Queue: pick a game, select maps, "Add to queue", press Start.
  Textures, meshes and sky are uploaded to your Roblox account (each asset only once) and a .rbxl
  is written to the data folder's "output" folder (or the folder set in Settings > Output).
- Open the .rbxl in Studio, publish it (File > Publish to Roblox), then press "Finalize Map" in the
  Source2ToRoblox toolbar to build unions and PBR materials (normal, roughness and metalness maps and
  the glow of lamps, screens and other self-illuminated surfaces, on props and on world part textures),
  and publish again. Props already have their SurfaceAppearances in the place file; Finalize Map makes
  sure every texture pack got built. A progress window shows each step,
  how far along it is and the time left; Cancel stops after the current item.

Content check (before anything is uploaded)
- Every image is checked first, because images Roblox rejects can get your account warned or banned:
  texture/material names (blood, gore, cigarettes, beer, ...), readable text via Windows' built-in text
  recognition (tobacco, alcohol, drugs, gambling, profanity, links), barcodes and QR codes, and blood,
  gore, alcohol, tobacco and drugs in the picture itself.
- The picture is checked by an image model: OpenAI's open-source CLIP (onnxruntime.dll and the "models"
  folder next to the exe; they must stay there). It compares each picture with descriptions of what is
  not allowed (blood and gore, beer and liquor bottles and labels, cigarette packs, drugs) and of
  harmless look-alikes (red paint, rust, soap and water bottles, plants, signs), so bombsite letters and
  shampoo bottles pass while blood decals and beer labels are caught. Clear cases are held back; close
  calls are only listed for you to check.
  Flagged images are held back by default: world surfaces use the texture's average colour and decals
  are left out. Settings > Content check can blur them instead, or only list them.
- Tools > Flagged images shows each flagged image with the reason; click a thumbnail to see it larger. "Approve & upload" uploads it right
  away and remembers it; maps converted after that use it (maps already converted are not changed).
  Conversions never wait for you to review.
- For images the image model flagged, "Not a problem" and "Is a problem" teach it: later images that
  look almost the same (93% or more) get your verdict. Approving such an image counts as "not a
  problem", rejecting it as "a problem" (Restore undoes that). Your reviews are kept in the data folder
  (gore_reviews.json).
- It is a best-effort filter, not a guarantee: stylised or tiny text and unusual images can get through.

If Roblox warns or bans your account
- The map does not fail. It waits and retries every few minutes (shown in the status bar) and continues
  by itself once uploads work again, e.g. after you acknowledge a warning on roblox.com or a ban ends.
  "Check now" in the status bar retries at once (use it after acknowledging a warning). Press Cancel to
  stop waiting.

s2r-cli.exe is the same converter for the command line (run it without arguments for help).

Third-party software
- ONNX Runtime (Microsoft, MIT license) and OpenAI's CLIP image model (MIT license), used for the image
  check. Their licenses are in the "licenses" folder.
