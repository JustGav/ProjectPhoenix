# DSP profiles

How to shape the ZP100's sound from the dashboard's **DSP Profiles** card, and how it works inside. This page describes release 2026.12.29-1752. What changed in each release is in the [changelog](../CHANGELOG.md).

The DSP needs its code from your own speaker first: see [The DSP firmware](../README.md#11-the-dsp-firmware).

## Controls

| Control | What it does |
|---|---|
| **Audio Processor** | The character of a classic valve amplifier, or Flat |
| **Destination speakers** | A correction for the speakers you are driving, or Flat |
| **Preset** | Flat, Bass Boost, Vocal, Night, Loudness, or a profile you saved. Press **Load** to apply it |
| **Bass**, **Treble** | −10 to 10. Boosts are limited near full volume |
| **Loudness** | On or off |
| **Parametric EQ** | Five filters of your own |
| **Shaper** | Saved with the profile, but does not change the sound yet |

Except for presets, changes to the sound apply as soon as you make them. The graph shows the combined response of all the filters: bright is everything, dim is the Audio Processor and Destination alone. It does not show bass, treble, loudness or valve warmth.

**Audio Processor and Destination belong to the speaker, not to a preset.** Loading or saving a preset leaves them alone.

## Audio Processor

| Choice | API name | Bass filter (78 Hz) | Treble filter (16 kHz) | Harmonics |
|---|---|---|---|---|
| Flat | `flat` | – | – | – |
| McIntosh MC275 | `mc275` | +1.0 dB | −0.5 dB | – |
| McIntosh MC275 + valve warmth | `mc275w` | +1.0 dB | −0.5 dB | 2nd and 3rd |
| Quad II | `quad2` | +1.2 dB | −2.0 dB | – |
| Quad II + valve warmth | `quad2w` | +1.2 dB | −2.0 dB | 2nd and 3rd |
| Marantz Model 8B | `marantz8b` | +0.7 dB | −1.0 dB | – |
| Marantz Model 8B + valve warmth | `marantz8bw` | +0.7 dB | −1.0 dB | 2nd and 3rd |
| Dynaco Stereo 70 | `st70` | +1.0 dB | −0.6 dB | – |
| Dynaco Stereo 70 + valve warmth | `st70w` | +1.0 dB | −0.6 dB | 2nd and 3rd |

These are tones inspired by the amplifiers, based on published figures and made larger so that you can hear them. They are not measurements or models of the amplifiers. The names only say what inspired each one; there is no connection to the manufacturers.

### Valve warmth

An equaliser changes how loud each frequency is. It can't add the harmonics that a valve amplifier makes, so the **+ valve warmth** choices have a separate stage for them. The harmonics grow with the level of the recording, so loud passages get more than quiet ones.

Harmonics added to a full-level test tone, simulated:

| Choice | 1 kHz | 40 Hz | Character |
|---|---|---|---|
| MC275 + valve warmth | 2.4% 2nd, 0.6% 3rd | 2.7% 2nd, 2.2% 3rd | Mostly 2nd |
| Quad II + valve warmth | 2.9% 2nd, 0.8% 3rd | 3.3% 2nd, 3.1% 3rd | The most 2nd, with a fuller bass |
| Marantz 8B + valve warmth | 1.6% 2nd, 1.4% 3rd | 1.7% 2nd, 2.3% 3rd | The least added |
| Stereo 70 + valve warmth | 2.2% 2nd, 2.0% 3rd | 2.5% 2nd, 4.5% 3rd | The most 3rd, strongest in the bass |

With a tone 20 dB quieter, the 2nd harmonic is about a tenth of these figures and the 3rd almost disappears.

- **It is exaggerated on purpose.** The real amplifiers measure about 0.2% or less in the midrange. Valve warmth follows the pattern of the published figures below at a much higher level. The amounts are our own choice.
- **It works at any volume setting**, because the speaker's volume control comes after it.
- **It applies to everything the speaker plays**, Line In included. It does not change the line-in audio shared with Music Assistant.
- **It is slightly quieter** than the tone-only choice: about 0.6 to 0.9 dB at 1 kHz on the loudest peaks, and up to 1.6 dB in the deep bass. Allow for that when you compare them.
- **It adds no buffering**, so Line In and SendSpin's low-delay mode are not delayed further.
- **It adds about 5 to 7 points of CPU use**, measured with Line In playing.

What the amounts are based on:

| Amplifier | Published figures | Estimated |
|---|---|---|
| MC275 | [Stereophile](https://stereophile.com/content/mcintosh-mc275-power-amplifier-measurements): well below 0.1% under normal loads, mostly 2nd harmonic, more 3rd in the bass at higher power | – |
| Quad II | [Keith Snook](https://keith-snook.info/quad-ii-valve-power-amplifier.html): 0.14% at 1 kHz and about 10 W, 2nd usually largest, often above 0.7% at 50 Hz. [Turner Audio](https://www.turneraudio.com.au/quad2powerampmods.html) found mainly 3rd instead | Amount of 3rd harmonic |
| Marantz 8B | [rubli.net](https://rubli.net/classic_amps/files/tests/marantz/8b.htm): about 0.1% at 35 W, 0.29% at 20 Hz | Split between 2nd and 3rd: no published figure found |
| Stereo 70 | [Bench tests of a stock amplifier](https://audiokarma.org/forums/threads/dynaco-st-70-base-line-testing.578485/): 0.18% at 1 kHz and 1.0% at 20 Hz, at about 27 W | Split between 2nd and 3rd, from [Stereophile's test](https://www.stereophile.com/content/dynaco-stereo-70-ii-power-amplifier-measurements) of the later Stereo 70 II, where they were equal |

## Destination speakers

| Choice | API name | Filters (frequency, gain, Q) |
|---|---|---|
| Flat (no correction) | `none` | – |
| B&W 683 S2 | `bw683s2` | 2 kHz +2.5 dB Q 1.4; 3.7 kHz −1.5 dB Q 2.5; 6 kHz +1.5 dB Q 2.5; 10 kHz −2 dB Q 2 |
| Monitor Audio Bronze 50 6G | `bronze50` | 78 Hz +2.5 dB Q 1 |
| Monitor Audio Radius 90HD | `radius90hd` | 55 Hz −4 dB Q 1; 110 Hz +2.5 dB Q 1 |

They come from published specifications, reviews and owner reports, not from our own measurements, so treat them as a starting point. If a subwoofer covers the bass, Flat is the better choice for the Bronze 50 and the Radius 90HD.

## Parametric EQ

Each filter has a frequency (50 to 16000 Hz), a gain (−15 to +15 dB, 0 = off) and a Q (0.3 to 10; a higher Q is narrower).

- **The DSP runs ten filters in all.** Destination uses up to four, the Audio Processor up to two, and yours use the rest. If one of yours doesn't fit, the card says which was left out.
- **Low frequencies move in steps.** The dashboard picks the nearest centre that the DSP can produce exactly.
- **EQ boosts can clip near full volume.** Unlike bass and treble, they are not limited. Cutting other frequencies is safer than a large boost.
- **A strong, wide treble boost may not fit the DSP.** The card tells you if a filter was left out for that reason.

## API

Every setting is also available over HTTP, with the API key from the **Credentials** card. **API Details** on the dashboard lists all the endpoints.

```sh
# Which Audio Processor is on
curl -H "X-API-Key: $KEY" http://<speaker-address>/cgi-bin/api/dsp/processor

# Turn valve warmth on
curl -H "X-API-Key: $KEY" -d value=mc275w http://<speaker-address>/cgi-bin/api/dsp/processor

# Choose the speakers
curl -H "X-API-Key: $KEY" -d value=bw683s2 http://<speaker-address>/cgi-bin/api/dsp/dest

# Second filter: 2 kHz, +2.5 dB, Q 1.4
curl -H "X-API-Key: $KEY" -d value=2000:2.5:1.4 http://<speaker-address>/cgi-bin/api/dsp/peq2
```

## How it works

```text
network players ──┐
                  ├─> valve warmth ─> bass, treble, loudness ─> up to 10 filters ─> DAC ─> amplifier
Line In ──────────┘   SH-4 processor  └──────────────── TI DSP ───────────────┘
```

- **Valve warmth** runs on the main processor, in the `zp100_dsp` kernel driver, on the samples as they are copied to the DSP. It makes harmonics only from the sound below about 6 kHz, because harmonics of high treble would fold back as unrelated tones (aliasing). A full-level 15 kHz tone leaves such tones 60 dB down. When warmth is off, the samples pass through unchanged.
- **The filters** run on the DSP, in a small routine that the driver adds after the original tone stages. It is added only if the DSP code is the expected version.
- **`/proc/driver/audio/dsp`** shows what is running: `eq=installed` and `eq_stages` (two for each filter), and `warm=on` with its factors in `warm_k`.

### Add an amplifier or a speaker

The choices are lines in [`dsp-voicing.conf`](../ZP100/source/buildroot-external/board/sonos/zp100/rootfs-overlay/etc/dsp-voicing.conf), which is built into the firmware, so a new one needs a new image:

```text
kind|id|label|filters|warmth
proc|mc275w|McIntosh MC275 + valve warmth|78:1.0:0.70 16000:-0.5:0.50|2.5:0.6:2.0
```

- **kind** is `proc` for the Audio Processor (up to two filters) or `dest` for Destination speakers (up to four).
- **id** may contain only lower-case letters and digits.
- **filters** are `frequency:gain:q`, separated by spaces.
- **warmth** is optional and only for `proc`: `2nd:3rd:bass`, each from 0 to 3. The first two are the approximate percentage of 2nd and 3rd harmonic at full level. The last is extra 3rd harmonic in the deep bass, where the actual amount depends on the frequency.
