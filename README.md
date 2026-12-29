# VXT Lite

A low-CPU sample synth for [Schwung](https://github.com/charlesvestal/schwung) on Ableton Move.
Its oscillators are notes you render from Roland V-Synth XT patches with the
[vxt](https://github.com/zerosize-audio/vxt) emulator on a computer.

**Status: not yet run on a Move.** It is tested on x86-64 and, cross-built for ARM, under QEMU.

It is not an emulation of the V-Synth. The patch's sound is recorded into the samples; the
controls below are this synth's own.

No Roland software or sounds are included. You supply your own OS update ZIP.

## Controls

| Control | What it does |
|---|---|
| Time % | Playback speed independent of pitch: 100 normal, 0 freeze, negative reverse |
| Start | Where in the sample a note begins |
| Cutoff, Reso, Env>Filter, Vel>Filter | Low-pass filter per voice |
| Attack, Decay, Sustain, Release | Amplitude envelope (Release 0 uses the patch's own) |
| LFO Hz, LFO>Pitch, LFO>Filter | One LFO; the mod wheel adds vibrato |
| Drive, Tune, Gain | Output shaping |

16 voices, pitch bend of 2 semitones, sustain pedal. At Time 100 samples play by plain
resampling; other values use two overlapping grains, which can smear sharp attacks.

## CPU

With 16 voices held it used about 1-3% of one core of a 2.1 GHz x86-64 server. Move's
Cortex-A72 is several times slower; it has not been measured there. One patch is loaded into
memory at a time (roughly 8-13 MB).

## Build and install

    ./scripts/test.sh     # needs a C compiler, Python 3 and numpy
    ./scripts/build.sh    # needs aarch64-linux-gnu-gcc; writes dist/vxtlite/
    scp -r dist/vxtlite ableton@move.local:/data/UserData/schwung/modules/sound_generators/

## Make patches

Needs Rust 1.97+, a C++ compiler, git, Python 3 with numpy. `$REPO` is this repository.

    git clone https://github.com/zerosize-audio/vxt
    cd vxt && git checkout 07bff4d
    cp $REPO/tools/render_notes.rs crates/engine/examples/
    cargo run --release -p vxt-engine --example bench -- VSYNTHXTv202.zip ../cache 5 none
    cargo run --release -p vxt-engine --example render_notes -- VSYNTHXTv202.zip ../cache ../raw 1-16
    python3 $REPO/tools/make_sfz.py ../raw ../patches

Copy the folders inside `../patches` into the module's `instruments/` folder. Each patch takes
about 8-13 MB. Rendered notes are C2 to C6 in major thirds, one velocity, 4 s held.
Don't share rendered factory patches.

## Licence

GPL-3.0-only (`LICENSE`); `tools/render_notes.rs` links the GPL vxt engine.
`third_party/schwung/` is Schwung's plugin header, MIT licensed.
