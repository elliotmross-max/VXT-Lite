//! Render single notes of V-Synth XT patches to raw stereo WAV files, faster than real time.
//! usage: render_notes <package.zip> <cache-dir> <out-dir> <patch[,patch..]|A-B> [lo hi step]
//! SPDX-License-Identifier: GPL-3.0-only
use std::{fs, io::Write, path::Path};
use machine::Machine;
use machine::dsp::{CPU_HZ, DspEngine};
use vxt_engine::{Options, SynthState, cache, setup};

const HOLD: f64 = 4.0;
const TAIL: f64 = 2.0;

fn run(m: &mut Machine, secs: f64, out: &mut Vec<[i32; 2]>) {
    let end = m.cycles + (secs * CPU_HZ as f64) as u64;
    while m.cycles < end {
        let t = (m.cycles + 200_000).min(end);
        m.run_cycles(t);
        out.extend(m.board.dsp.take_capture());
    }
}

fn wav(path: &Path, data: &[[i32; 2]]) {
    let mut f = std::io::BufWriter::new(fs::File::create(path).expect("create"));
    let n = (data.len() * 6) as u32;
    let mut h = Vec::new();
    h.extend(b"RIFF"); h.extend((36 + n).to_le_bytes()); h.extend(b"WAVEfmt ");
    h.extend(16u32.to_le_bytes()); h.extend(1u16.to_le_bytes()); h.extend(2u16.to_le_bytes());
    h.extend(44_100u32.to_le_bytes()); h.extend((44_100u32 * 6).to_le_bytes());
    h.extend(6u16.to_le_bytes()); h.extend(24u16.to_le_bytes()); h.extend(b"data"); h.extend(n.to_le_bytes());
    f.write_all(&h).expect("header");
    for s in data { for v in s {
        f.write_all(&(v >> 8).to_le_bytes()[..3]).expect("sample");
    } }
}

fn main() {
    let a: Vec<String> = std::env::args().skip(1).collect();
    let (pkg, cdir, out) = (&a[0], Path::new(&a[1]), Path::new(&a[2]));
    let patches: Vec<usize> = a[3].split(',').flat_map(|p| match p.split_once('-') {
        Some((x, y)) => (x.parse().unwrap()..=y.parse().unwrap()).collect::<Vec<usize>>(),
        None => vec![p.parse().unwrap()],
    }).collect();
    let arg = |i: usize, d: u8| a.get(i).map_or(d, |s| s.parse().unwrap());
    let (lo, hi, step) = (arg(4, 36), arg(5, 84), arg(6, 4));

    let opts = Options::default();
    let hash = cache::hash_file(Path::new(pkg)).expect("hash");
    let mut m = cache::load_snapshot(&cache::snapshot_path(cdir, &hash), &hash)
        .expect("no snapshot: run the bench example once first");
    m.idle_skip = true;
    m.set_block_timing(true);
    m.enable_jit().expect("jit");
    m.board.dsp_enabled = true;
    m.board.dsp.set_engine(DspEngine::Native);
    m.board.irl_sources.clear();
    setup::enable_audio(&mut m, opts.audio_period);
    m.board.audio_capture.clear();
    let mut sink = Vec::new();
    run(&mut m, 2.0, &mut sink);

    for p in patches {
        let n = p - 1;
        for msg in [vec![0xb0, 0, 87], vec![0xb0, 0x20, (n / 128) as u8], vec![0xc0, (n % 128) as u8]] {
            m.board.soc.serial_rx_push(1, &msg);
        }
        run(&mut m, 2.0, &mut sink);
        let name = SynthState::read_from_machine(&m).map_or_else(String::new, |s| s.patch_name);
        let dir = out.join(format!("{p:03}"));
        fs::create_dir_all(&dir).expect("dir");
        fs::write(dir.join("name.txt"), &name).expect("name");
        for note in (lo..=hi).step_by(step as usize) {
            // All sound off, then settle, so no tail leaks into the next sample.
            m.board.soc.serial_rx_push(1, &[0xb0, 120, 0]);
            sink.clear();
            run(&mut m, 0.5, &mut sink);
            let mut data = Vec::new();
            m.board.soc.serial_rx_push(1, &[0x90, note, 100]);
            run(&mut m, HOLD, &mut data);
            m.board.soc.serial_rx_push(1, &[0x80, note, 64]);
            run(&mut m, TAIL, &mut data);
            wav(&dir.join(format!("{note:03}.wav")), &data);
        }
        println!("{p:03} {name}");
    }
}
