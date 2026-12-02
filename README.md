# Jade Empire for PS Vita

This is my PS Vita port of *Jade Empire: Special Edition*. It runs the 32-bit Android release using a homebrew loader. I’ve confirmed that v0.1.50 reaches the title screen from a fresh install on my Vita using the three files listed below.

## Performance

I strongly recommend overclocking your PS Vita for this port.
I tested using [PSVshellPlus](https://github.com/GrapheneCt/PSVshellPlus), with all clock speeds set to their maximum available values.

Running the game at stock clock speeds may result in significantly
lower performance.

## Install

1. Install the [kubridge](https://github.com/bythos14/kubridge/releases) kernel plugin and place `libshacccg.suprx` in `ur0:data/` or `ur0:data/external/`.
2. Download the latest [Jade Empire VPK](https://github.com/Arterious/jade-empire-vita/releases) and install it using VitaShell.
3. Copy the 32-bit Android APK and both expansion files from your own legally obtained copy of Jade Empire: Special Edition to `ux0:data/jadeempire/`. If you are unsure which version is compatible, refer to the exact filenames of the tested release listed below. Make sure you have three separate files:

   - `Jade-Empire-v1-0-0-143255.apk`
   - `main.10.com.aspyr.jadeempire.obb`
   - `patch.10.com.aspyr.jadeempire.obb`

4. Launch Jade Empire. The loader extracts the libraries on first launch.

If you’re upgrading, install the new VPK over the previous version. Settings and logs are in `ux0:data/jadeempire/`.

## Language

The game follows your Vita’s system language by default. It has English, French, German, Spanish, Italian, Polish, Russian, Czech, Hungarian and Chinese text. Any other system language plays in English.

To choose a different language, press SELECT while the loading screen shows "Press SELECT to change the language", then pick one from the list and confirm. Your choice is saved for future launches. Choose "Automatic" to go back to the system language.

You can also set it under `[Vita]` in `ux0:data/jadeempire/settings.ini`, for example `Language=French` or `Language=Auto`. The Vita has no Czech or Hungarian system language, so pick those from the list or set them here.

## Known issue

I lost audio once during the boss fight in the Spirit Cave. The game kept running and the sound came back on its own after a few minutes I'm investigating.

If you run into this or another issue, please tell me which loader version you were using and what was happening in the game. Attach `ux0:data/jadeempire/log.txt` from that session so I can look into it.

## Build

I built the loader with the softfp VitaSDK snapshot `sdk-vita_softfp-snapshot-20260828.667.1` from the [nightly-softfp channel](https://vitasdk.org/vitasdk-web/channel/nightly-softfp/downloads.html) and the following dependencies:

- SDL2 `2.32.8` with the VitaSDK `sdl2_vitagl` patch
- vitaGL at commit `464876a`, with `vitagl/vitagl-je.patch` from this repository
- vitaShaRK `v1.7` and SceShaccCgExt `v1.0.1`
- The bythos14 fork of `kubridge` at commit `417ddde`
- `math-neon` at commit `0faab81`, zlib `1.4` and taiHEN `0.11`

`tools/setup_deps.sh` builds all of these at those versions and installs them into your SDK, including the vitaGL patch and its build flags (`NO_SPLASHSCREEN=1`, `SOFTFP_ABI=1`, `HAVE_SHARK_LOG=1`, `LOG_ERRORS=1` and `HAVE_SHADER_CACHE=1`):

```sh
export VITASDK=/path/to/vitasdk
export PATH=$VITASDK/bin:$PATH
tools/setup_deps.sh
```

Then build the loader from the repository root:

```sh
cmake -S . -B build
cmake --build build -j4
```

The installable package is `build/JadeEmpire.vpk`. Keep the matching unstripped ELF at `build/JadeEmpire` alongside the release so you can trace crash addresses back to the source.

## Support Development

If you would like to support my independent homebrew development, voluntary donations are appreciated but never required. All releases and source code remain freely accessible.

[![Donate with PayPal](https://img.shields.io/badge/Donate-PayPal-00457C?style=for-the-badge&logo=paypal&logoColor=white)](https://www.paypal.com/donate/?hosted_button_id=MJ278SX6UTE26)


## Licence

My code in this repository is released into the public domain under [CC0 1.0](LICENSE), so you’re free to use, change and share it however you like.

A few parts come from other projects and keep their own licences:

- `vitagl/vitagl-je.patch`: changes to vitaGL, LGPL 2.1 ([vitagl/COPYING.LESSER](vitagl/COPYING.LESSER))
- `loader/third_party/stb_vorbis.c`: public domain or MIT (see the end of the file)
- `loader/debugScreenFont.c`: PSPSDK BSD licence (see the file header)

Jade Empire, its Android libraries and its data files belong to their respective owners. They aren’t covered by this licence and are never included in this repository or its releases.

## Disclaimer

This is an unofficial PS Vita compatibility project for *Jade Empire: Special Edition*.

This project is not endorsed by or affiliated with EA or its licensors.
