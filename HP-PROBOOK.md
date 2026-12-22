# VoodooHDA for the HP ProBook 4 G1i (branch `hp-probook-4-g1i`)

This branch is CloverHackyColor/VoodooHDA **b320ac9** ("repair AMD HDMI audio", 3.7.0) plus the changes this
hackintosh needed on the HP ProBook 4 G1i (Intel Core Ultra / Arrow Lake, Realtek ALC236 codec, SSID 103c:8dea,
Intel display codec 0x8086281D driven through XeGfx). Upstream `main` has one later commit (d9e642d, version bump for
the BL build); it is not merged here because b320ac9 is the commit the installed binary was proven to come from.

Full machine project (EFI, SSDTs, notes, other kexts): https://github.com/bangmaple/HP-PROBOOK-4-G1i-HACKINTOSH

## Commits on top of b320ac9

| build | sha256 of `VoodooHDA_BL` | what changed and why |
|---|---|---|
| x3k | aaf007d6... | Gated late probe of the Intel display codec (`vhda-lateprobe=1/2/3`: STATESTS poll, direct probe of address 2, guarded link reset) because the codec only answers after XeGfx powers the display audio; HDMI/DP device-entry selection; Intel converters unshared so each external head gets its own converter; headset mic hidden unless plugged; named outputs; ALC236 headset-mode defaults; `resume()`/`suspend()` no longer return with `mLock` held when the controller reset fails (stock deadlock). |
| x3l | 1be16e71... | The speaker/headphone output and the headset mic shared one pcmDevice, so VolumeChangeFix/MuteFix let the headset-mic volume or mute clobber the DAC and pin levels (speaker and headphone both silent after switching outputs). Output engines now set only playback levels, input engines only capture levels (`vhda-x3l=0` restores x3k). Sleep: the 10 s poll timer stops in `suspend()`, verbs are refused while the link is in reset (`vhda-sleepfix=0` restores x3k). |
| x3m | **51560e4744d955d59ed89d144be312b1cce458fd53e273172fed1d3588fc914a** (CFBundleVersion 3.7.3, the installed build) | Mic-mute key LED: user-client action `0x4d4c0000 \| mode<<8 \| state` with the five HP ALC236 LED wirings from Linux `alc269.c` (GPIO0 high/low, pin 0x1a VREF, coef 0x35 normal/inverted); re-applied after wake; readback in ioreg `VoodooHDA-MicLED`. Only the first Realtek audio function group is touched, and nothing is written until something calls the action. `vhda-micled=0` refuses every LED call. `hp/micledd.c` is the LaunchAgent that follows the default input device's mute and drives the LED. |

## LE variant, 3.7.5d1 to d6 (installed in the auxiliary kernel collection)

The BL build above compiles Apple's IOAudioFamily 740.1 into the kext, which makes the real IOAudioFamily in the system kernel
collection fail with "class IOAudioControl is a duplicate" and keeps AppleUSBAudio from loading. The LE build uses the same
sources without the embedded family and links the system IOAudioFamily (`hp/build-voodoohda-le.sh`, `hp/Info.plist.le`); it
is installed through the auxiliary kernel collection (`/Library/Extensions`), not through OpenCore.

| build | sha256 of `VoodooHDA` (LE) | what changed and why |
|---|---|---|
| x3n | (BL build, not published) | mixer index from the user client is bounds-checked (ported from WTLAudio) |
| 3.7.5d1 | `40d9dfa6d33923f03086403b24c9a33a82d4387e1c37fac305471ccb0361031e` | LE link, AppleUSBAudio can load |
| 3.7.5d2 | `fc1a1d246b97b44b196df2044a64c371f17af72fa20de0ea9283918d6bc9fc8e` | idle codec power management, runtime `debug.vhda_pm.*`, off by default |
| 3.7.5d3 | `fd033ba3bfb002fdcc1a964d584c5ea03d3de4acba9be1915f61668206caf1d0` | late probe no longer guesses codec address 2 before XeGfx wakes the display codec (no more `TIMEOUT cad=2` at boot) |
| 3.7.5d4 | `09e0cc48a3009a9a8f3f47a8bc8d56cca0ce830b5a0b31fe962c03202a627fba` | internal speaker loudness stage: plist `SpeakerGainHalfDB` (default 12 = +6 dB, 0 = off), 150 Hz high-pass, peak limiter |
| 3.7.5d5 | `49c8ccc6aaea45d816f6272a23ee4851428b8038319bd23b63398a751965b8f1` | display codec restore after wake deferred until XeGfx has powered display audio (no `cad=2` verb timeouts). Was installed, replaced by d6; the wake behaviour has no recorded verification |
| 3.7.5d6 | `c93368eca0b00243b0db5562f4b87520249234984d8b3883792fd22ddd69a9aa` | a non-finite sample can no longer leave the internal speaker stage silent until `coreaudiod` restarts. Currently installed. The cause was inferred from the code and the symptom; the non-finite sample was never captured and the fix has not been reproduced against one |

The d5 and d6 hashes are of builds that append one marker line to the end of `tranc/VoodooHDADevice.cpp`, which is not
committed. With that line appended, this branch's script and `hp/Info.plist.le` reproduce the hash byte for byte; without
it the hash differs. For d6 (d5 is the same with `d5` and its own comment text, `deferred display-codec restore after wake`):

```
/* vhda-d6-20261221 build marker: NaN-safe internal-speaker stage */
static const char vhda_d6_marker[] __attribute__((used)) = "vhda-d6-20261221";
```

(preceded by an empty line).

```
OUT=/path/to/out bash hp/build-voodoohda-le.sh
```

## Build (Command Line Tools only, no Xcode project)

```
OUT=/path/to/out bash hp/build-voodoohda-bl.sh
clang -O2 -mmacosx-version-min=13.0 -arch x86_64 -o micledd hp/micledd.c \
  -framework CoreAudio -framework IOKit -framework CoreFoundation
```

`hp/build-voodoohda-bl.sh` mirrors the `VoodooHDA_BL.xcodeproj` Release settings against the SDK's Kernel.framework
(MacOSX15.4.sdk) with LTO. From this branch it reproduces the installed x3m binary byte for byte
(51560e47...). `hp/Info.plist` is the Info.plist of the installed kext (from change-48/ALC256-ARROWLAKE-HDA, AllowMSI
false, CFBundleVersion 3.7.3).

## Boot-args

| boot-arg | effect |
|---|---|
| `vhda-lateprobe=1\|2\|3` | late probe of the Intel HDMI/DP codec (2 is used on this machine); unset = stock probing |
| `vhda-x3l=0` | old (x3k) volume/mute coupling |
| `vhda-sleepfix=0` | old (x3k) sleep behaviour |
| `vhda-micled=0` | mic-mute LED action disabled |

## Credit and license

VoodooHDA is by the VoodooHDA authors and CloverHackyColor (BSD-2-Clause, see `LICENSE`, unchanged). Bundled
IOAudioFamily sources keep their Apple license headers. LED wirings follow the Linux `sound/hda/codecs/realtek`
driver (only register values were taken, no code). The HP changes are offered under the same license as the files
they modify.
