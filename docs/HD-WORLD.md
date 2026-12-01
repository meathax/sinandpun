# HD world and character textures

Graphics > **HD world and character textures** (default on, `[video] hd_world = true`) loads 292 remastered
environment, object and character textures, 8 remastered sky cloud layers and 292 material maps from `hd_world/` beside `sinandpun.exe`. Effects, sky glows and the HUD are
not part of it (the HUD has its own pack, see [HD-HUD.md](HD-HUD.md)). Turning it off restores the original art
immediately. A user texture pack (`texture_replacements/`) takes priority.

* Runtime: `ApplyHdWorld` in `runtime/src/settings_overlay.cpp` registers the directory at priority -8 (HUD pack -10).
  It does not need the "Custom textures" option. Files are `tex1_<W>x<H>_<hash>_<format>.dds`.
* Source of truth: `assets-local/hd_world/` (git-ignored). `tools/update_ready.ps1` copies it into `ready\`;
  `tools/package_recomplauncher.ps1` refuses to package a release without it.
* Size: 346 MB installed, 178 MB as 7z. About 350 MB of extra video memory when every texture is resident.

## How it was made (`build/qa/texpack/`)

1. `dump.py STAGE` runs the game headless with `texture_dumps = true` on each of the 8 stages.
2. Kept: CMPR (format 14) and RGBA8 (format 6) textures, at least 64 px on a side, excluding anything already in the HUD
   pack. Effects, glows and UI (I8/IA8/C8) are skipped. 292 textures.
3. `remaster_all.py`: 4xTextureDAT2 (bf16, circular padding for tileable textures, reflect padding otherwise), then the
   low band is replaced by the Lanczos original so colour and tone match exactly, plus light local contrast. Cutout
   textures get colour bled under transparent texels and an upscaled alpha with sharpened edges.
4. `pack.py 3.0` (`bc.py`): textures whose detail metric is below 3 are stored at 2x; all others at 4x. Output is
   GPU-encoded DXT1 (opaque) or DXT5 (cutout) with a full alpha-weighted mip chain. PSNR against the lossless upscale
   is 35-40 dB.

## Sky layers and material maps (2026-12-01)

* `sky.py`: the eight I8/IA8 cloud and nebula layers (stages 1-7) at 4x. AI detail is added at 60% over a Lanczos
  base so soft gradients stay soft; intensity and alpha are upscaled separately and packed as DXT5.
* `materials.py`: `<name>_m.dds` beside each HD texture (half resolution, DXT5): RG = tangent-space normal from
  multi-scale luminance relief, B = gloss from local smoothness, A = cavity. The loader picks the sibling up with the
  colour texture; GX shaders with per-pixel lighting perturb the normal through a derivative tangent frame (skinned
  meshes at 35% strength) and scale the highlight by gloss. Graphics > **HD material detail** (default on). About
  156 MB on disk.
