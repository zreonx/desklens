use libloading::{Library, Symbol};
use serde::{Deserialize, Serialize};
use std::ffi::{CStr, CString, c_char, c_void};

use crate::vcam::find_controller_dll;

pub const NATIVE_MIC_DEVICE_ID: &str = "__desklens_native_mic__";

#[repr(C)]
#[derive(Clone, Copy)]
struct DeskLensAudioDeviceInfoRaw {
    id: [c_char; 256],
    name: [c_char; 128],
    is_virtual_cable: u32,
    is_default: u32,
}

impl Default for DeskLensAudioDeviceInfoRaw {
    fn default() -> Self {
        Self {
            id: [0; 256],
            name: [0; 128],
            is_virtual_cable: 0,
            is_default: 0,
        }
    }
}

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
pub struct AudioDeviceInfo {
    pub id: String,
    pub name: String,
    pub is_virtual_cable: bool,
    pub is_default: bool,
}

type FnHasNativeMic = unsafe extern "C" fn() -> u32;
type FnListDevices = unsafe extern "C" fn(*mut DeskLensAudioDeviceInfoRaw, u32, *mut u32) -> i32;
type FnCreateAudio = unsafe extern "C" fn(*const c_char, u32, u32) -> *mut c_void;
type FnPushPcm16 = unsafe extern "C" fn(*mut c_void, *const i16, u32) -> i32;
type FnSetGain = unsafe extern "C" fn(*mut c_void, f32);
type FnSetMuted = unsafe extern "C" fn(*mut c_void, u32);
type FnGetLevel = unsafe extern "C" fn(*mut c_void) -> u32;
type FnDestroyAudio = unsafe extern "C" fn(*mut c_void);

pub fn has_native_mic_driver() -> bool {
    let Some(dll_path) = find_controller_dll() else {
        return false;
    };
    let Ok(lib) = (unsafe { Library::new(&dll_path) }) else {
        return false;
    };
    unsafe {
        let Ok(fn_has) = lib.get::<Symbol<FnHasNativeMic>>(b"desklens_audio_has_native_mic") else {
            return false;
        };
        fn_has() != 0
    }
}

fn cstr_to_string(buf: &[c_char]) -> String {
    unsafe {
        CStr::from_ptr(buf.as_ptr())
            .to_string_lossy()
            .trim_end_matches('\0')
            .to_string()
    }
}

pub fn list_devices() -> Vec<AudioDeviceInfo> {
    let Some(dll_path) = find_controller_dll() else {
        return Vec::new();
    };
    let Ok(lib) = (unsafe { Library::new(&dll_path) }) else {
        return Vec::new();
    };
    unsafe {
        let Ok(fn_list) = lib.get::<Symbol<FnListDevices>>(b"desklens_audio_list_devices") else {
            return Vec::new();
        };
        let mut raw = vec![DeskLensAudioDeviceInfoRaw::default(); 32];
        let mut count: u32 = 0;
        if fn_list(raw.as_mut_ptr(), raw.len() as u32, &mut count) != 0 {
            return Vec::new();
        }
        let n = (count as usize).min(raw.len());
        raw[..n]
            .iter()
            .map(|r| AudioDeviceInfo {
                id: cstr_to_string(&r.id),
                name: cstr_to_string(&r.name),
                is_virtual_cable: r.is_virtual_cable != 0,
                is_default: r.is_default != 0,
            })
            .collect()
    }
}

pub struct AudioOutput {
    _lib: Library,
    session: *mut c_void,
    fn_push: FnPushPcm16,
    fn_set_gain: FnSetGain,
    fn_set_muted: FnSetMuted,
    fn_get_level: FnGetLevel,
    fn_destroy: FnDestroyAudio,
    pub device_id: String,
    pub sample_rate: u32,
    pub channels: u32,
    scratch: Vec<i16>,
}

unsafe impl Send for AudioOutput {}
unsafe impl Sync for AudioOutput {}

impl AudioOutput {
    pub fn open(device_id: &str, sample_rate: u32, channels: u32) -> Result<Self, String> {
        let dll_path =
            find_controller_dll().ok_or_else(|| "desklens_vcam.dll not found".to_string())?;
        let lib = unsafe { Library::new(&dll_path) }
            .map_err(|e| format!("Failed to load {}: {e}", dll_path.display()))?;

        let c_id = CString::new(device_id).unwrap_or_else(|_| CString::new("").unwrap());
        unsafe {
            let fn_create: FnCreateAudio = *lib
                .get::<FnCreateAudio>(b"desklens_audio_create")
                .map_err(|e| e.to_string())?;
            let fn_push: FnPushPcm16 = *lib
                .get::<FnPushPcm16>(b"desklens_audio_push_pcm16")
                .map_err(|e| e.to_string())?;
            let fn_set_gain: FnSetGain = *lib
                .get::<FnSetGain>(b"desklens_audio_set_gain")
                .map_err(|e| e.to_string())?;
            let fn_set_muted: FnSetMuted = *lib
                .get::<FnSetMuted>(b"desklens_audio_set_muted")
                .map_err(|e| e.to_string())?;
            let fn_get_level: FnGetLevel = *lib
                .get::<FnGetLevel>(b"desklens_audio_get_level")
                .map_err(|e| e.to_string())?;
            let fn_destroy: FnDestroyAudio = *lib
                .get::<FnDestroyAudio>(b"desklens_audio_destroy")
                .map_err(|e| e.to_string())?;

            let session = fn_create(c_id.as_ptr(), sample_rate, channels);
            if session.is_null() {
                let msg = if device_id.is_empty() {
                    "No DeskLens Virtual Mic driver or Virtual Audio Cable detected."
                } else {
                    "Failed to open selected audio output device."
                };
                return Err(msg.to_string());
            }

            Ok(Self {
                _lib: lib,
                session,
                fn_push,
                fn_set_gain,
                fn_set_muted,
                fn_get_level,
                fn_destroy,
                device_id: device_id.to_string(),
                sample_rate,
                channels,
                scratch: Vec::with_capacity(2048),
            })
        }
    }

    pub fn push_pcm16(&mut self, pcm_le_bytes: &[u8]) -> Result<(), String> {
        if pcm_le_bytes.len() < 2 {
            return Ok(());
        }
        self.scratch.clear();
        for chunk in pcm_le_bytes.chunks_exact(2) {
            self.scratch.push(i16::from_le_bytes([chunk[0], chunk[1]]));
        }
        let rc = unsafe {
            (self.fn_push)(
                self.session,
                self.scratch.as_ptr(),
                self.scratch.len() as u32,
            )
        };
        if rc < 0 {
            Err("Audio output session stopped".to_string())
        } else {
            Ok(())
        }
    }

    pub fn set_gain(&self, gain: f32) {
        unsafe {
            (self.fn_set_gain)(self.session, gain);
        }
    }

    pub fn set_muted(&self, muted: bool) {
        unsafe {
            (self.fn_set_muted)(self.session, u32::from(muted));
        }
    }

    pub fn level(&self) -> u8 {
        unsafe { (self.fn_get_level)(self.session).min(100) as u8 }
    }
}

impl Drop for AudioOutput {
    fn drop(&mut self) {
        if !self.session.is_null() {
            unsafe {
                (self.fn_destroy)(self.session);
            }
            self.session = std::ptr::null_mut();
        }
    }
}
