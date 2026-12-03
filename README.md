# ALTR

An ambient pad synth for the M-VAVE FM-1, made for modern worship music.

By Trenton Durham. ALTR is a fork of [Dinghy](https://github.com/zvenson/dinghy) by zvenson, which is built on
[Felucca](https://github.com/hugelton/Felucca) by Leo Kuroshita (Hügelton Instruments) and
[SLOOP](https://github.com/isod89/sloop-fm1) by isod89. Their work is the platform ALTR runs on. The pad synth,
effects and screen are new.

## What it does

Play a root note and ALTR holds a warm pad on it, indefinitely. Or play freely and hold notes. Slow movement, reverb
and delay keep it moving, and a field of clouds rolls across the screen.

**Two modes** (PRESETS knob)
- **CHORD**: play a root note and ALTR builds the chord. The ALGO knob picks MAJ, MIN, SUS2 or ADD9. Playing a new
  root glides to it over a few seconds.
- **FREE**: play the keys as you normally would. Hold notes and press REC to keep them sounding while you play more
  on top.

**Four sections** (SELECT knob). The bottom of the screen shows what knobs 1 to 4 control in the section you picked.
- **TONE**: tone (low/high balance), air (upper harmonics), high pass, low pass
- **MOTION**: speed, move, breath
- **REVERB**: amount. FX button cycles hall, plate, cloud.
- **DELAY**: time, feedback, amount. FX button cycles ping-pong, dotted, tape.

**Buttons**
- PLAY/STOP: pad on and off
- REC: latch held notes in FREE mode
- FX: cycle the reverb or delay type
- The volume knob always controls volume.

## Install

Download `altr-0.1.fwsc` from the [releases](https://github.com/tdurham442/altr/releases) page, plug the FM-1 in over
USB, and run:

    python3 tools/fm1_install.py altr-0.1.fwsc

If the FM-1 won't start, hold OCT- while switching it on to get back to the update loader.

## Build it yourself

ALTR builds the same way Dinghy does: the JieLi toolchain in Docker and the AC79 SDK. See Dinghy's instructions, then:

    ./build.sh --release 0.1

The app is `firmware/src/dinghy.c` (the file name is kept from Dinghy).

## Licence

GPL-3.0-only, like Dinghy. See `LICENSE` and `LICENSING.md` for who made what.
