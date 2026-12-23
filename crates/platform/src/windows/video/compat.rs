//! Use Media Foundation for normal MP4/MOV/WMV. Probe other video by content.
//! Only the isolated video host touches the decoder. Arke still owns playback and the UI.
use std::cell::Cell;
use std::ffi::c_void;
use std::io::Read;
use std::os::windows::ffi::OsStrExt;
use std::path::Path;
use std::ptr::NonNull;

use super::{PlayerEvent, VideoError, display_size};

#[derive(PartialEq, Debug)]
pub(super) enum Route {
    Native,
    TryNative,
    Compat,
}

fn choose(ext: &str, head: &[u8]) -> Route {
    use arke_core::filetype::{FileKind, kind_for_extension};
    match ext {
        "mp4" | "mov" | "m4v" if head.get(4..8) == Some(b"ftyp") => Route::TryNative,
        "wmv" if head.starts_with(b"\x30\x26\xb2\x75") => Route::TryNative,
        "" if arke_core::filetype::kind_of_content(head) == FileKind::Audio => Route::Native,
        "" | "dat" | "mod" | "ts" => Route::Compat,
        _ if kind_for_extension(ext) == FileKind::Video => Route::Compat,
        _ => Route::Native,
    }
}

pub(super) fn route(path: &Path) -> Route {
    let ext = path.extension().unwrap_or_default().to_string_lossy().to_ascii_lowercase();
    let mut head = [0; 512];
    if matches!(ext.as_str(), "" | "mp4" | "mov" | "m4v" | "wmv") {
        let _ = std::fs::File::open(path).and_then(|mut file| file.read(&mut head));
    }
    choose(&ext, &head)
}

unsafe extern "C" {
    fn arke_ff_open(
        path: *const u16,
        out: *mut *mut c_void,
        width: *mut u32,
        height: *mut u32,
        duration: *mut f64,
        audio: *mut i32,
    ) -> i32;
    fn arke_ff_close(handle: *mut c_void);
    fn arke_ff_control(handle: *mut c_void, op: i32, value: f64) -> i32;
    fn arke_ff_position(handle: *mut c_void) -> f64;
    fn arke_ff_state(handle: *mut c_void) -> i32;
    fn arke_ff_frame(handle: *mut c_void, bgra: *mut u8, width: u32, height: u32) -> i32;
}

struct Graph(NonNull<c_void>);

impl Drop for Graph {
    fn drop(&mut self) {
        // SAFETY: uniquely owned graph, on the COM thread which created it.
        unsafe { arke_ff_close(self.0.as_ptr()) };
    }
}

pub(super) struct Decoder {
    graph: Graph,
    volume: Cell<f64>,
    muted: Cell<bool>,
    last_state: i32,
    error: Cell<Option<i32>>,
    pub(super) size: (u32, u32),
    pub(super) duration: Option<f64>,
    pub(super) audio: bool,
    pixels: Vec<u8>,
}

impl Decoder {
    pub(super) fn open(path: &Path, max: (u32, u32)) -> Result<Self, VideoError> {
        let path: Vec<u16> = path.as_os_str().encode_wide().chain([0]).collect();
        let mut handle = std::ptr::null_mut();
        let (mut w, mut h, mut duration, mut audio) = (0, 0, 0., 0);
        // SAFETY: live terminated string, local out-pointers, COM initialized by Player.
        let status = unsafe {
            arke_ff_open(
                path.as_ptr(),
                &raw mut handle,
                &raw mut w,
                &raw mut h,
                &raw mut duration,
                &raw mut audio,
            )
        };
        let graph = NonNull::new(handle)
            .map(Graph)
            .ok_or_else(|| VideoError::Media(format!("FFmpeg source: 0x{status:08x}")))?;
        let size = display_size((w, h), None, max)
            .filter(|&(x, y)| x <= 4096 && y <= 4096)
            .ok_or_else(|| VideoError::Media("invalid decoder frame size".into()))?;
        let decoder = Self {
            graph,
            volume: Cell::new(1.0),
            muted: Cell::new(false),
            last_state: 0,
            error: Cell::new(None),
            size,
            duration: (duration.is_finite() && duration > 0.).then_some(duration),
            audio: audio != 0,
            pixels: vec![0; (size.0 * size.1 * 4) as usize],
        };
        decoder.apply_volume();
        Ok(decoder)
    }

    fn control(&self, op: i32, value: f64) {
        // SAFETY: the graph stays live throughout this synchronous command.
        let hr = unsafe { arke_ff_control(self.graph.0.as_ptr(), op, value) };
        if hr < 0 {
            self.error.set(Some(hr));
        }
    }

    pub(super) fn play(&self) {
        self.control(1, 0.);
    }

    pub(super) fn pause(&self) {
        self.control(2, 0.);
    }

    pub(super) fn seek(&self, seconds: f64) {
        if seconds.is_finite() {
            self.control(3, seconds.clamp(0., self.duration.unwrap_or(f64::MAX)));
        }
    }

    fn apply_volume(&self) {
        if self.audio {
            self.control(
                4,
                if self.muted.get() {
                    0.
                } else {
                    self.volume.get()
                },
            );
        }
    }

    pub(super) fn volume(&self, value: f64) {
        self.volume.set(value.clamp(0., 1.));
        self.apply_volume();
    }

    pub(super) fn mute(&self, muted: bool) {
        self.muted.set(muted);
        self.apply_volume();
    }

    pub(super) fn position(&self) -> f64 {
        // SAFETY: getter on the live graph.
        unsafe { arke_ff_position(self.graph.0.as_ptr()) }
    }

    fn state(&self) -> i32 {
        // SAFETY: getter on the live graph.
        unsafe { arke_ff_state(self.graph.0.as_ptr()) }
    }

    pub(super) fn playing(&self) -> bool {
        self.state() == 1
    }

    pub(super) fn event(&mut self) -> Option<PlayerEvent> {
        let state = self.error.take().unwrap_or_else(|| self.state());
        if state == self.last_state {
            return None;
        }
        self.last_state = state;
        Some(match state {
            0 => PlayerEvent::Paused,
            1 => PlayerEvent::Playing,
            2 => PlayerEvent::Ended,
            hr => PlayerEvent::Error(format!("FFmpeg playback: 0x{hr:08x}")),
        })
    }

    pub(super) fn frame(&mut self) -> Option<&[u8]> {
        // SAFETY: the vector was allocated for these exact dimensions, four bytes per pixel.
        let result = unsafe {
            arke_ff_frame(
                self.graph.0.as_ptr(),
                self.pixels.as_mut_ptr(),
                self.size.0,
                self.size.1,
            )
        };
        if result < 0 {
            self.error.set(Some(result));
        }
        (result == 1).then_some(&self.pixels)
    }
}

#[cfg(test)]
mod tests {
    use super::{choose, Route};

    #[test]
    fn routes_media_by_signature() {
        assert_eq!(choose("avi", b"\0\0\x01\xba"), Route::Compat);
        assert_eq!(choose("mp4", b"RIFF\x20\0\0\0AVI LIST"), Route::Compat);
        assert_eq!(choose("mp4", b"\0\0\0\x18ftypisom"), Route::TryNative);
        assert_eq!(choose("rmvb", b".RMF"), Route::Compat);
        assert_eq!(choose("m4a", b"\0\0\0\x18ftypM4A "), Route::Native);
    }
}
