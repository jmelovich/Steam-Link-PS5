# Steam Remote Play for PS5

A native PS5 app for jailbroken consoles that acts as a Steam Remote Play client, allowing you
to stream your PC's Steam library to your PS5. The console finds PCs running Steam on your
local network, pairs with a PIN, and streams Big Picture Mode with hardware video decoding &
most DualSense features. Your PC requires no additional software beyond a basic Steam
installation.

Unofficial and not affiliated with Valve or Sony.

```
PC running Steam  ──►  LAN  ──►  PS5 homebrew app  ──►  your TV
```

### Demo

[![Steam Remote Play running on a PS5 — video demo](https://img.youtube.com/vi/-9CHqKcT_ec/maxresdefault.jpg)](https://youtu.be/-9CHqKcT_ec)

## What works

Tested on a PS5 **CFI-2015, firmware 13.20**, with etaHEN and ShadowMount+ 1.7beta4.

| | |
| --- | --- |
| **Video** | H.264, hardware decoded, 1080p60 by default. Native (the TV's resolution), 2160p and 1440p are selectable but experimental — see [Known issues](#known-issues). Any stream resolution is scaled to fit, including when it changes mid-stream. |
| **Audio** | Opus, stereo. |
| **Controller** | DualSense over ScePad. Steam sees a genuine PS5 controller (VID `054C` / PID `0CE6`), so you get PlayStation glyphs and correct bindings, plus rumble, lightbar, gyro and the touchpad (two fingers, click included). Each controller signed in to its own PS5 user (a guest is fine) is a separate pad, so local multiplayer works. Controllers can be turned on, off and back on mid-stream. |
| **Pairing** | LAN discovery, PIN pairing, and the key is remembered. Auto-connects to the last PC, and keeps looking if Steam isn't running yet. |
| **In-stream** | Options + touchpad click opens the Steam menu; hold both 1.5 s to quit the stream. Options + R3 is the Create button, which the console keeps for itself. |
| **Smoothness** | A configurable frame buffer absorbs network jitter. |

Implemented but **not verified** — wired up and expected to work, but nothing has confirmed
them on hardware:

- **HEVC** and **5.1 audio** — selectable, never exercised. Steam only offers HEVC when the PC
  has a hardware encoder it can use.
- **Above 1080p** — the console side keeps up at 4K (decode, convert and draw take under 5 ms
  a frame), but no PC tested so far could feed it: see [Known issues](#known-issues).
- **120 Hz output** — never run on a 120 Hz display. On a 60 Hz panel the console declines the
  mode and the app stays at 60, which is the intended fallback.

**Not implemented:**

- **PS5 microphone passthrough** — *completely untested, because it was never built.* The
  console's microphone is never captured or sent, so voice chat through the PS5 does not
  work. ihslib provides the protocol side and the Opus encoder is already linked; what is
  missing is console-side capture (`sceAudioIn`) and registering the microphone callbacks.
  Since the capability is never advertised during negotiation, the host never asks for it —
  so nothing misbehaves, the feature simply isn't there.
- **Keyboard and mouse** — no USB HID forwarding.
- **HDR**.


## Future work

- **PyroWave video.** Steam's new beta codec (`k_EStreamVideoCodecPyrowave = 9`): a wavelet,
  intra-only codec by Themaister ([MIT](https://github.com/Themaister/pyrowave)) for very low
  latency at very high bitrate (roughly 200–500 Mbit/s, so wired only). What's known:
  - **Host:** Steam only encodes it in its experimental 64-bit Linux client (Vulkan compute,
    no NVENC needed), so it may also suit hosts where NVENC is unavailable.
  - **Protocol:** ihslib's `remoteplay.proto` predates it. A client advertises it through new
    `CStreamingClientConfig` fields (`enable_video_pyrowave`, `pyrowave_bitrate_kbps`, …).
    Steam's packet framing and parity scheme for it are undocumented; a packet capture will
    show them.
  - **Decoding:** there is no CPU decoder anywhere. The format has no entropy coder (raw
    coefficient bits in 32×32 blocks plus an inverse 9/7 wavelet), so an AVX2 decoder is
    plausible: an estimated 0.5 ms a frame at 1080p and 2–3 ms at 4K. Alternatively the
    reference GPU shaders could run on the console's GPU, if the system OpenGL ES library
    (see `ps5-opengl`) supports compute shaders.
  - **Plan:** check whether the 64-bit Steam client works on the host; build the reference
    encoder/decoder on a PC; write and verify a scalar, then AVX2, decoder; patch the proto,
    select codec 9 and dump the first frames to work out the framing; then integrate at
    1080p.
- **Microphone passthrough**, **keyboard and mouse**, **HDR** — see *Not implemented* above.

## What you need

**On the PS5** — a jailbroken console (developed on firmware 13.20) running:

- a payload loader such as etaHEN
- **ShadowMount+ 1.7beta4 or newer** — required; it puts `/data` inside the app's sandbox and
  registers homebrew on the home screen
- **some way to write files into `/data/homebrew/` on the console.** Any method works — the
  app doesn't care how it got there. `ftpsrv` on port 2121 is the usual choice (etaHEN
  bundles one), but a file-manager payload or a browser-based uploader such as PS5 Upload is
  equally fine. Only the `make deploy` and `tools/relaunch.sh` developer helpers assume FTP
  specifically.

**On the PC** — Steam with Remote Play enabled, on the same network.

## Install

Download the latest `PPSA99350.zip` from [Releases](../../releases) and unpack it into
`/data/homebrew/` on the console, so you end up with:

```
/data/homebrew/PPSA99350/
├── eboot.bin
├── sce_module/libc.prx
├── sce_sys/
└── assets/
```

Copy it across however you like — an FTP client against `ftpsrv` on port 2121, a file-manager
payload, or an uploader like PS5 Upload. ShadowMount+ notices the new title within about 15
seconds and it appears on the home screen. There is no firmware requirement baked into the
app, so the same build works on any firmware your jailbreak supports.

Building it yourself instead? See [Building](#building).

## Using it

1. On the PC: **Steam → Settings → Remote Play** → enable it.
2. Launch **Steam Remote Play** on the console. It finds the PC on its own.
3. First time only: Steam shows a PIN — type it on the console.
4. It connects and streams Big Picture.

While streaming, **Options + touchpad click** opens the Steam menu (the PS button belongs to
the console and can't be forwarded). Hold both for 1.5 seconds to leave the stream.
**Options + R3** is the Create button, which the console also keeps for itself.

**On the PC, set Steam → Settings → Controller → PlayStation Controller Support to
"Enabled".** On the default ("Enabled in Games w/o Support") Steam keeps rumble and the
lightbar switched off for a streamed PlayStation pad until a game's Steam Input layout or that
pad's LED/calibration page turns its motion sensors on. Also turn on the game rumble option
in the same settings page.
After updating the app, restart Steam on the PC once so it re-reads the controller's
capabilities (gyro shows up only then).

Press Options on the launcher for settings:

| Setting | Default | Meaning |
| --- | --- | --- |
| Resolution | 1080p | cap requested of the host: Native (the TV's resolution), 2160p, 1440p, 1080p or 720p. An explicit value is honoured even above the TV's (the console scales down). The host streams at most its own desktop resolution. Above 1080p is experimental and limited to 60 fps |
| Bitrate cap | AUTO | advertises 100 Mbit so Steam's own bandwidth setting decides |
| Quality | Fast | host encoder preset |
| HEVC | Off | offer HEVC instead of H.264 (unverified) |
| Auto connect | On | reconnect to the last PC without asking |
| Smoothing buffer | 2 frames | frames held back to absorb network jitter, ~17 ms each. 0 = lowest latency, more stutter |

## Known issues

- **Keep the PC's display awake.** When it sleeps, Steam stops capturing and the stream goes
  black or hitches badly. This looks exactly like a bug in the app and is not one.
- **Linux/Wayland hosts need `steam -pipewire`**, or Steam captures a black frame. Start Steam
  with that flag and click *Share* on the monitor picker.
- **Above 1080p needs a PC that can encode it.** On Linux, Steam's Remote Play encoder runs in
  the 32-bit client, and NVIDIA RTX 50-series cards have no 32-bit CUDA, so Steam can't use
  NVENC ("NVENC - No CUDA support" in `streaming_log.txt`), falls back to software x264 and
  greys out HEVC. Desktop capture on KDE/Wayland also copies every frame through the CPU. At
  1440p–4K the result is a stream that freezes for seconds while audio carries on. Steam's
  experimental 64-bit client may lift the NVENC limit.
- **A controller that shows up in Steam, lights and rumbles but sends no input** is usually
  held by the PS5 itself (a system notification or menu for that user). The app logs
  `pad N taken by the system`; it passes input again once the console lets go.
- Games see the forwarded pad as an XInput device; only Steam Input sees a DualSense. That is
  how Remote Play forwards controllers everywhere, not a limitation of this app.
- On a weak Wi-Fi link, loss shows up as brief artifacts rather than freezes — the client
  deliberately decodes through small losses instead of blanking the picture.
- Every stream logs a few decoder resets in its first seconds while the first keyframes land.
  Harmless and self-correcting.

## Building

Linux or WSL. On Debian or Ubuntu:

```bash
sudo apt install git make ninja-build clang clang-format clang-tidy llvm lld \
                 python3 wget unzip tar
```

```bash
git clone --recursive https://github.com/<you>/Steam-Link-PS5
cd Steam-Link-PS5
make doctor     # checks the host for what the build needs; changes nothing
make            # fetches the PS5 payload SDK on first run, then builds
```

`make doctor` names anything missing. The first build downloads the public
[PS5 payload SDK](https://github.com/ps5-payload-dev/sdk) and a zlib tarball into `.deps/`,
both SHA-256 verified, then cross-builds ihslib, protobuf-c, Mbed-TLS and Opus from the
pinned submodules.

Output is `dist/PPSA99350/` plus `dist/PPSA99350.zip` — the same layout as a release.

Deploy straight to a console over FTP:

```bash
PS5_HOST=192.168.x.x make deploy
```

For the edit-build-test loop (needs `shsrv` on port 2323), `tools/relaunch.sh` stops the title,
uploads, relaunches and tails the log:

```bash
PS5_HOST=192.168.x.x tools/relaunch.sh
```

The console writes `/data/steamlink-ps5/log.txt`, readable over FTP, and mirrors it to the
kernel log.

### Cutting a release

`.github/workflows/build.yml` builds on every push, but **a release is made by pushing a `v*`
tag** — nothing else triggers one. Use the helper, which does the steps in the order that
matters:

```bash
tools/release.sh 1.1.0     # bumps contentVersion, commits, tags v1.1.0
git push origin main
git push origin v1.1.0
```

CI then builds and opens a **draft** release with the ZIP attached. **Publish it** from the
Releases page — a draft cannot be downloaded, so stores and users can't see it.

You can do it entirely in the browser instead: edit `sce_sys/param.json` to raise
`contentVersion`, commit it to `main`, then **Releases → Draft a new release**, type the
matching new tag (`v1.1.0`), and **Publish release**. That creates the tag and the release
together; CI then verifies the version and uploads the ZIP into the release you just made,
leaving your notes untouched. Either route works — the only rule is that the committed
`contentVersion` and the tag agree, and CI fails the release if they don't.

Why the order matters: a PS5 decides an installed copy is out of date by comparing
`sce_sys/param.json`'s `contentVersion`, and [ps5-homebrew-catalog][catalog] reads that value
from the **committed** `param.json` at the release tag. If the bump isn't in the commit the tag
points at, the listing shows a new release that no console ever offers as an update.
`tools/release.sh` bumps and commits it before tagging; CI re-checks that the committed value
matches the tag with `tools/set-content-version.sh --check` and fails the release if it
doesn't. The mapping is `vMAJOR.MINOR.PATCH` → `NN.NNN.NNN` (`v1.2.3` → `01.002.003`).

[catalog]: https://github.com/blackbearreloaded/ps5-homebrew-catalog

## How it works

- **Protocol** — [ihslib](https://github.com/mariotaku/ihslib), built from a patched copy.
  `patches/ihslib/` holds every change and [PINS.md](PINS.md) explains each one, plus why each
  dependency is pinned where it is.
- **Video** — VideoDec2 hardware decode → CPU NV12→RGBA (AVX2, 6 threads) → tiled blit to VideoOut
  (whole 64-byte lines, 5 threads), behind a small frame-pacing buffer.
- **Audio** — Opus → `sceAudioOut`.
- **Input** — ScePad behind an ihslib HID provider advertising the DualSense VID/PID, sending
  Steam's 73-byte controller report: buttons, sticks, triggers, gyro/accelerometer and two
  touchpad fingers. Rumble and the lightbar come back as Steam's controller commands.

`docs/` covers the native tooling and PS5 platform notes.

## Credits

[ihslib](https://github.com/mariotaku/ihslib) for the protocol, and its
[`auth` branch](https://github.com/scaronni/ihslib) for current Steam pairing;
[ProsperoLight](https://github.com/blackbearreloaded/ProsperoLight) and
[ps5-native-app-boilerplate](https://github.com/blackbearreloaded/ps5-native-app-boilerplate)
for the PS5 platform layer and build system; protobuf-c, Mbed-TLS, Opus and TLSF.

## Licence

GPL-3.0-or-later for this repository's own code — see [LICENSE](LICENSE) and
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md). The `sce_module/libc.prx` shipped with the
app is generated from the clean-room source in `runtime/`.

No Sony SDK, firmware or keys, and no Valve code, are included or required.

One exception to the licence above: `sce_sys/icon0.png` is the Steam Link logo, Valve's
trademark, used only to show which service the app connects to. It is not this project's to
relicense — replace it if you redistribute a modified build.

## Disclaimer

This is an unofficial, community-built project. It is **not affiliated with, endorsed by,
sponsored by, or supported by Valve Corporation or Sony Interactive Entertainment**, and
neither company has any involvement in it. Do not report problems with this app to either of
them.

**No proprietary or licensed code is used.** Nothing here is derived from, copied out of, or
linked against Valve or Sony source code, SDKs, system libraries, firmware images, or signing
keys, and none of those are included in a release or needed to build one:

- The Remote Play protocol comes from [ihslib](https://github.com/mariotaku/ihslib), an
  independent clean-room implementation of a protocol Valve has never published. It talks to
  Steam the way any third-party client does, over the network.
- The PS5 side builds against the community-maintained, publicly available
  [ps5-payload-dev SDK](https://github.com/ps5-payload-dev/sdk) — header definitions and
  linker stubs for system calls, written by the homebrew community, not Sony's SDK.
- `sce_module/libc.prx` is generated from the clean-room source in `runtime/`.
- Everything else is either original work in this repository or third-party open-source code
  used under its own licence, each one listed in
  [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

"Steam", "Steam Link" and "Steam Remote Play" are trademarks of Valve Corporation.
"PlayStation", "PS5" and "DualSense" are trademarks of Sony Interactive Entertainment. They
appear here only to describe, truthfully, what this software interoperates with; all marks
remain the property of their respective owners.

Running homebrew requires a modified console, which may void your warranty and is entirely at
your own risk. This project is for use on hardware you own, with games you own. It is provided
with no warranty of any kind — see sections 15 and 16 of the [LICENSE](LICENSE). It contains
no piracy tooling and does not help you obtain, decrypt, or run software you have not paid
for.
