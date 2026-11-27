# Jade Empire for PS Vita

Homebrew loader for the 32-bit Android release of Jade Empire: Special Edition.

## Install

1. Install the kubridge kernel plugin and place libshacccg.suprx in `ur0:data/` or `ur0:data/external/`.
2. Install the VPK with VitaShell.
3. Copy your game APK (armeabi-v7a) and both expansions to `ux0:data/jadeempire/`:

   - `main.10.com.aspyr.jadeempire.obb`
   - `patch.10.com.aspyr.jadeempire.obb`

4. Launch Jade Empire. The loader extracts the libraries on first use.

For upgrades, install the VPK over the previous version. Settings and logs are in `ux0:data/jadeempire/`.

## Known issue

Temporary loss of audio was reported during the Spirit Cave fight. Include the loader version and session log with bug reports.

## Build

Use the softfp VitaSDK (sdk-vita_softfp-snapshot-20260828.667.1). The loader links SDL2 with VitaGL support, vitaGL, vitaShaRK, SceShaccCgExt, math-neon, kubridge, zlib and taiHEN. The dependency baseline is SDL2 2.32.8 with the VitaSDK sdl2_vitagl patch, vitaShaRK v1.7, SceShaccCgExt v1.0.1 and the bythos14 kubridge fork at 417ddde.

Apply vitagl/vitagl-je.patch to vitaGL revision 464876a. Build and install vitaGL for the softfp SDK with NO_SPLASHSCREEN=1, SOFTFP_ABI=1, HAVE_SHARK_LOG=1, LOG_ERRORS=1 and HAVE_SHADER_CACHE=1. With VITASDK set and its bin directory on PATH, run:

```sh
cmake -S . -B build
cmake --build build -j4
```

The installable package is build/JadeEmpire.vpk. The matching unstripped ELF is build/JadeEmpire. Keep it alongside the release for crash diagnosis.
