use std::f64::consts::TAU;
use std::fs::{self, File, OpenOptions};
use std::io::{self, BufWriter, Write};
use std::path::PathBuf;
use std::sync::OnceLock;
#[cfg(target_os = "macos")]
use std::sync::atomic::{AtomicU64, Ordering};
use std::time::Instant;

const WIDTH: usize = 1920;
const HEIGHT: usize = 1080;
const ROW_BYTES: usize = WIDTH * 2;
const VIDEO_BYTES: usize = ROW_BYTES * HEIGHT;
const AUDIO_CHANNELS: usize = 2;
const SAMPLE_BYTES: usize = AUDIO_CHANNELS * size_of::<i16>();
const SAMPLES_PER_FRAME: usize = 1920;
const CLOCK_SCALE: usize = 6;
const CLOCK_WIDTH: usize = 5;
const CLOCK_HEIGHT: usize = 7;
const CLOCK_PADDING: usize = 12;
const CLOCK_TOP: usize = HEIGHT * 2 / 3;
const LUMA_BLACK: u8 = 16;
const LUMA_WHITE: u8 = 235;

#[cfg(not(test))]
fn local_time_ms() -> u32 {
    unsafe extern "C" {
        fn emu_local_time_ms() -> u32;
    }
    // SAFETY: The bridge defines this function; it takes no arguments and has no preconditions.
    unsafe { emu_local_time_ms() }
}

#[cfg(test)]
fn local_time_ms() -> u32 {
    12 * 3_600_000 + 34 * 60_000 + 56 * 1_000 + 789
}

const DIGITS: [[u8; CLOCK_HEIGHT]; 10] = [
    [0b01110, 0b10001, 0b10011, 0b10101, 0b11001, 0b10001, 0b01110],
    [0b00100, 0b01100, 0b00100, 0b00100, 0b00100, 0b00100, 0b01110],
    [0b01110, 0b10001, 0b00001, 0b00010, 0b00100, 0b01000, 0b11111],
    [0b11110, 0b00001, 0b00001, 0b01110, 0b00001, 0b00001, 0b11110],
    [0b00010, 0b00110, 0b01010, 0b10010, 0b11111, 0b00010, 0b00010],
    [0b11111, 0b10000, 0b10000, 0b11110, 0b00001, 0b00001, 0b11110],
    [0b00110, 0b01000, 0b10000, 0b11110, 0b10001, 0b10001, 0b01110],
    [0b11111, 0b00001, 0b00010, 0b00100, 0b01000, 0b01000, 0b01000],
    [0b01110, 0b10001, 0b10001, 0b01110, 0b10001, 0b10001, 0b01110],
    [0b01110, 0b10001, 0b10001, 0b01111, 0b00001, 0b00010, 0b11100],
];
const COLON: u8 = 10;

fn luma_offset(x: usize, y: usize) -> usize {
    y * ROW_BYTES + x / 2 * 4 + 1 + x % 2 * 2
}

fn fill_luma(frame: &mut [u8], x: usize, y: usize, size: usize, luma: u8) {
    for y in y..y + size {
        for x in x..x + size {
            frame[luma_offset(x, y)] = luma;
        }
    }
}

// Draws HH:MM:SS:mmm in white on black, centered in the lower third.
fn draw_clock(frame: &mut [u8], time_ms: u32) {
    let [hours, minutes, seconds, millis] =
        [time_ms / 3_600_000, time_ms / 60_000 % 60, time_ms / 1_000 % 60, time_ms % 1_000];
    let text = [
        hours / 10,
        hours % 10,
        COLON as u32,
        minutes / 10,
        minutes % 10,
        COLON as u32,
        seconds / 10,
        seconds % 10,
        COLON as u32,
        millis / 100,
        millis / 10 % 10,
        millis % 10,
    ];
    let cell = (CLOCK_WIDTH + 1) * CLOCK_SCALE;
    let text_width = text.len() * cell - CLOCK_SCALE;
    let x0 = (WIDTH - text_width) / 2;
    // UYVY pixel pairs share chroma, so the box must start and end on even pixels.
    let box_x0 = (x0 - CLOCK_PADDING) & !1;
    let box_x1 = (x0 + text_width + CLOCK_PADDING + 1) & !1;
    let box_y0 = CLOCK_TOP - CLOCK_PADDING;
    let box_y1 = CLOCK_TOP + CLOCK_HEIGHT * CLOCK_SCALE + CLOCK_PADDING;

    for y in box_y0..box_y1 {
        for x in (box_x0..box_x1).step_by(2) {
            let pair = y * ROW_BYTES + x / 2 * 4;
            frame[pair..pair + 4].copy_from_slice(&[128, LUMA_BLACK, 128, LUMA_BLACK]);
        }
    }

    for (index, &glyph) in text.iter().enumerate() {
        let x = x0 + index * cell;
        if glyph == COLON as u32 {
            let dot_x = x + 2 * CLOCK_SCALE;
            for row in [1, CLOCK_HEIGHT - 2] {
                fill_luma(frame, dot_x, CLOCK_TOP + row * CLOCK_SCALE, CLOCK_SCALE, LUMA_WHITE);
            }
            continue;
        }
        for (row, bits) in DIGITS[glyph as usize].iter().enumerate() {
            for column in (0..CLOCK_WIDTH).filter(|column| bits & (1 << (CLOCK_WIDTH - 1 - column)) != 0) {
                let (px, py) = (x + column * CLOCK_SCALE, CLOCK_TOP + row * CLOCK_SCALE);
                fill_luma(frame, px, py, CLOCK_SCALE, LUMA_WHITE);
            }
        }
    }
}

fn test_pattern() -> &'static [u8] {
    static PATTERN: OnceLock<Vec<u8>> = OnceLock::new();
    PATTERN.get_or_init(|| {
        // BT.709 limited-range bars, packed as UYVY.
        let bars = [
            [128, 180, 128, 180],
            [44, 168, 136, 168],
            [147, 145, 44, 145],
            [63, 133, 52, 133],
            [193, 63, 204, 63],
            [109, 51, 212, 51],
            [212, 28, 120, 28],
            [128, 16, 128, 16],
        ];
        let mut row = Vec::with_capacity(ROW_BYTES);
        for bar in bars {
            for _ in 0..WIDTH / bars.len() / 2 {
                row.extend_from_slice(&bar);
            }
        }
        row.repeat(HEIGHT)
    })
}

#[unsafe(no_mangle)]
extern "C" fn emu_clock_ns() -> i64 {
    static EPOCH: OnceLock<Instant> = OnceLock::new();
    EPOCH.get_or_init(Instant::now).elapsed().as_nanos() as i64
}

// The bridge supplies writable buffers of exactly VIDEO_BYTES and
// SAMPLES_PER_FRAME * AUDIO_CHANNELS elements respectively.
#[unsafe(no_mangle)]
unsafe extern "C" fn emu_test_video(dst: *mut u8) {
    let frame = unsafe { std::slice::from_raw_parts_mut(dst, VIDEO_BYTES) };
    frame.copy_from_slice(test_pattern());
    draw_clock(frame, local_time_ms());
}

#[unsafe(no_mangle)]
unsafe extern "C" fn emu_test_audio(dst: *mut i16) {
    let dst = unsafe { std::slice::from_raw_parts_mut(dst, SAMPLES_PER_FRAME * AUDIO_CHANNELS) };
    // 1 kHz at 48 kHz is a 48-sample period, which divides 1920 exactly.
    let (stereo_frames, _) = dst.as_chunks_mut::<AUDIO_CHANNELS>();
    for (sample, stereo) in stereo_frames.iter_mut().enumerate() {
        let phase = (sample % 48) as f64 * TAU / 48.0;
        stereo.fill((phase.sin() * 8192.0).round() as i16);
    }
}

// Each v210 group stores six pixels as twelve 10-bit UYVY components
// in four little-endian words. Record their eight most significant bits.
#[unsafe(no_mangle)]
unsafe extern "C" fn emu_v210_to_uyvy(src: *const u8, stride: usize, dst: *mut u8) {
    let src = unsafe { std::slice::from_raw_parts(src, stride * HEIGHT) };
    let dst = unsafe { std::slice::from_raw_parts_mut(dst, VIDEO_BYTES) };
    let (rows, _) = dst.as_chunks_mut::<ROW_BYTES>();
    for (input, output) in src.chunks_exact(stride).zip(rows) {
        let (words, _) = input[..WIDTH / 6 * 16].as_chunks::<4>();
        let (components, _) = output.as_chunks_mut::<3>();
        for (word, component) in words.iter().zip(components) {
            let value = u32::from_le_bytes(*word);
            *component = [(value >> 2) as u8, (value >> 12) as u8, (value >> 22) as u8];
        }
    }
}

struct Recording {
    video: BufWriter<File>,
    audio: BufWriter<File>,
    next_video: u64,
    next_sample: u64,
}

fn recording_directory() -> io::Result<PathBuf> {
    if let Some(dir) = std::env::var_os("DECKLINK_EMU_OUTPUT") {
        return Ok(PathBuf::from(dir));
    }

    // LaunchServices can start the host inside its signed application bundle.
    // Give each recording a writable location outside that bundle.
    #[cfg(target_os = "macos")]
    if std::env::current_dir()?
        .ancestors()
        .any(|path| path.extension().is_some_and(|ext| ext == "app"))
    {
        static NEXT_RECORDING: AtomicU64 = AtomicU64::new(0);
        let root = std::env::temp_dir().join("virtual-decklink");
        fs::create_dir_all(&root)?;
        loop {
            let index = NEXT_RECORDING.fetch_add(1, Ordering::Relaxed);
            let dir = root.join(format!("{}-{index}", std::process::id()));
            match fs::create_dir(&dir) {
                Ok(()) => {
                    eprintln!("Virtual DeckLink recording: {}", dir.display());
                    return Ok(dir);
                }
                Err(error) if error.kind() == io::ErrorKind::AlreadyExists => {}
                Err(error) => return Err(error),
            }
        }
    }

    Ok(PathBuf::from("decklink-output"))
}

impl Recording {
    fn open() -> io::Result<Self> {
        let dir = recording_directory()?;
        fs::create_dir_all(&dir)?;
        let video_path = dir.join("video.uyvy");
        let video = OpenOptions::new()
            .write(true)
            .create_new(true)
            .open(&video_path)?;
        let audio = match OpenOptions::new()
            .write(true)
            .create_new(true)
            .open(dir.join("audio.s16le"))
        {
            Ok(audio) => audio,
            Err(error) => {
                drop(video);
                let _ = fs::remove_file(video_path);
                return Err(error);
            }
        };
        Ok(Self {
            video: BufWriter::new(video),
            audio: BufWriter::new(audio),
            next_video: 0,
            next_sample: 0,
        })
    }

    fn video(&mut self, slot: u64, bytes: &[u8], stride: usize) -> io::Result<()> {
        if slot < self.next_video {
            return Ok(());
        }
        static BLACK: OnceLock<Vec<u8>> = OnceLock::new();
        if self.next_video < slot {
            let black = BLACK.get_or_init(|| [128, 16, 128, 16].repeat(VIDEO_BYTES / 4));
            for _ in self.next_video..slot {
                self.video.write_all(black)?;
            }
        }
        if stride == ROW_BYTES {
            self.video.write_all(bytes)?;
        } else {
            for row in bytes.chunks_exact(stride) {
                self.video.write_all(&row[..ROW_BYTES])?;
            }
        }
        self.next_video = slot + 1;
        Ok(())
    }

    fn audio(&mut self, first: u64, bytes: &[u8]) -> io::Result<()> {
        let end = first + (bytes.len() / SAMPLE_BYTES) as u64;
        if end <= self.next_sample {
            return Ok(());
        }
        let mut gap = first.saturating_sub(self.next_sample) * SAMPLE_BYTES as u64;
        let silence = [0; 8192];
        while gap > 0 {
            let count = gap.min(silence.len() as u64) as usize;
            self.audio.write_all(&silence[..count])?;
            gap -= count as u64;
        }
        let overlap = self.next_sample.saturating_sub(first) as usize * SAMPLE_BYTES;
        self.audio.write_all(&bytes[overlap..])?;
        self.next_sample = end;
        Ok(())
    }
}

fn report(result: io::Result<()>) -> bool {
    if let Err(error) = result {
        eprintln!("Virtual DeckLink recording: {error}");
        return false;
    }
    true
}

#[unsafe(no_mangle)]
extern "C" fn emu_recording_open() -> *mut Recording {
    match Recording::open() {
        Ok(recording) => Box::into_raw(Box::new(recording)),
        Err(error) => {
            report(Err(error));
            std::ptr::null_mut()
        }
    }
}

// Recording and data pointers come from the bridge and remain valid for the
// call. The bridge serializes calls for a recording and closes it once.
#[unsafe(no_mangle)]
unsafe extern "C" fn emu_record_video(
    recording: *mut Recording,
    slot: u64,
    data: *const u8,
    stride: usize,
) -> bool {
    let bytes = unsafe { std::slice::from_raw_parts(data, stride * HEIGHT) };
    report(unsafe { &mut *recording }.video(slot, bytes, stride))
}

#[unsafe(no_mangle)]
unsafe extern "C" fn emu_record_audio(
    recording: *mut Recording,
    first: u64,
    data: *const u8,
    count: usize,
) -> bool {
    let bytes = unsafe { std::slice::from_raw_parts(data, count * SAMPLE_BYTES) };
    report(unsafe { &mut *recording }.audio(first, bytes))
}

#[unsafe(no_mangle)]
unsafe extern "C" fn emu_recording_close(recording: *mut Recording) -> bool {
    let mut recording = unsafe { Box::from_raw(recording) };
    let video = report(recording.video.flush());
    let audio = report(recording.audio.flush());
    video && audio
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn clock_is_centered_white_on_black() {
        let pattern = test_pattern();
        let mut frame = pattern.to_vec();
        draw_clock(&mut frame, local_time_ms());

        let padding_row = (CLOCK_TOP - 1) * ROW_BYTES;
        let changed: Vec<usize> = (0..ROW_BYTES)
            .filter(|&i| frame[padding_row + i] != pattern[padding_row + i])
            .collect();
        let (first, last) = (changed[0] / 4 * 2, changed.last().unwrap() / 4 * 2 + 1);
        assert_eq!(first + last + 1, WIDTH);
        assert!(frame[padding_row + changed[0] / 4 * 4 + 1] == LUMA_BLACK);

        let digit_rows = CLOCK_TOP..CLOCK_TOP + CLOCK_HEIGHT * CLOCK_SCALE;
        let white = digit_rows
            .flat_map(|y| (0..WIDTH).map(move |x| luma_offset(x, y)))
            .filter(|&offset| frame[offset] == LUMA_WHITE)
            .count();
        assert!(white > 0);
        assert_eq!(&frame[..ROW_BYTES], &pattern[..ROW_BYTES]);
    }
}
