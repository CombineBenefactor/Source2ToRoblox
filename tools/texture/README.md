# Texture placement fits (dev)

Scripts used to measure how Roblox maps a `Texture` onto a part face, from Studio screenshots of test plates
(run with `tools\clipvenv\Scripts\python.exe -I <script> <screenshot>`; each has the camera of its screenshot
built in). The result is the formula in `src/convert/WorldGeometry.cpp` (`placeTexture`):

    uv = c + R(-Rotation) * diag(1 / StudsPerTileU, 1 / StudsPerTileV) * ((s, t) - m)

- `texfit.py`: Top-face axes, pivot (the face centre) and rotation direction.
- `wedgefit.py`: a WedgePart's Right face (origin at the +Y +Z corner, U toward -Z, V toward -Y).
- `placecheck.py`: rendered plates against the source mappings the converter computed (99.8 - 100 %).
- `uvscalefit.py`: `UVScale` is ignored on Textures, so textures stretched unevenly *and* rotated stay approximate.
