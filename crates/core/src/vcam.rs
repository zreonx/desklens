use libloading::{Library, Symbol};
use std::ffi::{CStr, c_void};
use std::path::{Path, PathBuf};

#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct DeskLensVcamCapsRaw {
    pub mf_api_available: u32,
    pub com_source_registered: u32,
    pub h264_decoder_available: u32,
    pub decoder_name: [i8; 128],
    pub note: [i8; 256],
}

impl Default for DeskLensVcamCapsRaw {
    fn default() -> Self {
        Self {
            mf_api_available: 0,
            com_source_registered: 0,
            h264_decoder_available: 0,
            decoder_name: [0; 128],
            note: [0; 256],
        }
    }
}

#[derive(Debug, Clone, Default)]
pub struct VcamProbeInfo {
    pub dll_loaded: bool,
    pub mf_api_available: bool,
    pub com_source_registered: bool,
    pub h264_decoder_available: bool,
    pub decoder_name: String,
    pub note: String,
    pub com_dll_path: Option<PathBuf>,
}

type FnProbe = unsafe extern "C" fn(*mut DeskLensVcamCapsRaw) -> i32;
type FnCreate = unsafe extern "C" fn(u32, u32, u32) -> *mut c_void;
type FnStart = unsafe extern "C" fn(*mut c_void, *mut u32) -> i32;
type FnLastHr = unsafe extern "C" fn(*mut c_void) -> i32;
type FnPushH264 = unsafe extern "C" fn(*mut c_void, *const u8, u32, u64, *mut u64) -> i32;
type FnPushH264Ex = unsafe extern "C" fn(*mut c_void, *const u8, u32, u64, u32, u32, *mut u64) -> i32;
type FnSetStandby = unsafe extern "C" fn(*mut c_void);
type FnStop = unsafe extern "C" fn(*mut c_void);
type FnDestroy = unsafe extern "C" fn(*mut c_void);

fn candidate_dirs() -> Vec<PathBuf> {
    let mut dirs = Vec::new();
    if let Ok(exe) = std::env::current_exe() {
        if let Some(parent) = exe.parent() {
            dirs.push(parent.to_path_buf());
            dirs.push(parent.join("resources"));
            if let Some(gp) = parent.parent().and_then(|p| p.parent()) {
                dirs.push(gp.join("native/windows/virtual-camera/build"));
                dirs.push(gp.join("apps/desktop/src-tauri/resources"));
            }
        }
    }
    if let Ok(cwd) = std::env::current_dir() {
        dirs.push(cwd.clone());
        dirs.push(cwd.join("resources"));
        dirs.push(cwd.join("apps/desktop/src-tauri/resources"));
        dirs.push(cwd.join("native/windows/virtual-camera/build"));
    }
    dirs
}

pub fn find_com_source_dll() -> Option<PathBuf> {
    for dir in candidate_dirs() {
        let p = dir.join("DeskLensVirtualCameraSource.dll");
        if p.is_file() {
            return Some(p);
        }
    }
    None
}

pub(crate) fn find_controller_dll() -> Option<PathBuf> {
    for dir in candidate_dirs() {
        let p = dir.join("desklens_vcam.dll");
        if p.is_file() {
            return Some(p);
        }
    }
    None
}

fn cstr_to_string(buf: &[i8]) -> String {
    unsafe {
        CStr::from_ptr(buf.as_ptr())
            .to_string_lossy()
            .trim_end_matches('\0')
            .to_string()
    }
}

pub struct VirtualCamera {
    _lib: Library,
    session: *mut c_void,
    fn_start: FnStart,
    fn_last_hr: FnLastHr,
    fn_push_h264: FnPushH264,
    fn_push_h264_ex: Option<FnPushH264Ex>,
    fn_set_standby: FnSetStandby,
    fn_stop: FnStop,
    fn_destroy: FnDestroy,
    pub os_camera_active: bool,
}

unsafe impl Send for VirtualCamera {}
unsafe impl Sync for VirtualCamera {}

impl VirtualCamera {
    pub fn probe() -> VcamProbeInfo {
        let mut info = VcamProbeInfo {
            com_dll_path: find_com_source_dll(),
            ..Default::default()
        };
        let Some(dll_path) = find_controller_dll() else {
            info.note = "desklens_vcam.dll not found next to executable.".to_string();
            return info;
        };
        let Ok(lib) = (unsafe { Library::new(&dll_path) }) else {
            info.note = format!("Failed to load {}", dll_path.display());
            return info;
        };
        info.dll_loaded = true;
        unsafe {
            if let Ok(probe_fn) = lib.get::<Symbol<FnProbe>>(b"desklens_vcam_probe") {
                let mut raw = DeskLensVcamCapsRaw::default();
                if probe_fn(&mut raw) == 0 {
                    info.mf_api_available = raw.mf_api_available != 0;
                    info.com_source_registered = raw.com_source_registered != 0;
                    info.h264_decoder_available = raw.h264_decoder_available != 0;
                    info.decoder_name = cstr_to_string(&raw.decoder_name);
                    info.note = cstr_to_string(&raw.note);
                }
            }
        }
        info
    }

    pub fn open_and_start(width: u32, height: u32, fps: u32) -> Result<Self, String> {
        let dll_path = find_controller_dll()
            .ok_or_else(|| "desklens_vcam.dll not found".to_string())?;
        let lib = unsafe { Library::new(&dll_path) }
            .map_err(|e| format!("Failed to load {}: {e}", dll_path.display()))?;

        unsafe {
            let fn_create: FnCreate = *lib
                .get::<FnCreate>(b"desklens_vcam_create")
                .map_err(|e| e.to_string())?;
            let fn_start: FnStart = *lib
                .get::<FnStart>(b"desklens_vcam_start")
                .map_err(|e| e.to_string())?;
            let fn_last_hr: FnLastHr = *lib
                .get::<FnLastHr>(b"desklens_vcam_last_hr")
                .map_err(|e| e.to_string())?;
            let fn_push_h264: FnPushH264 = *lib
                .get::<FnPushH264>(b"desklens_vcam_push_h264")
                .map_err(|e| e.to_string())?;
            let fn_push_h264_ex: Option<FnPushH264Ex> = lib
                .get::<FnPushH264Ex>(b"desklens_vcam_push_h264_ex")
                .ok()
                .map(|s| *s);
            let fn_set_standby: FnSetStandby = *lib
                .get::<FnSetStandby>(b"desklens_vcam_set_standby")
                .map_err(|e| e.to_string())?;
            let fn_stop: FnStop = *lib
                .get::<FnStop>(b"desklens_vcam_stop")
                .map_err(|e| e.to_string())?;
            let fn_destroy: FnDestroy = *lib
                .get::<FnDestroy>(b"desklens_vcam_destroy")
                .map_err(|e| e.to_string())?;

            let session = fn_create(width, height, fps);
            if session.is_null() {
                return Err("desklens_vcam_create returned null".to_string());
            }

            let mut os_active: u32 = 0;
            fn_start(session, &mut os_active);

            Ok(Self {
                _lib: lib,
                session,
                fn_start,
                fn_last_hr,
                fn_push_h264,
                fn_push_h264_ex,
                fn_set_standby,
                fn_stop,
                fn_destroy,
                os_camera_active: os_active != 0,
            })
        }
    }

    pub fn ensure_started(&mut self) -> bool {
        let mut active: u32 = 0;
        unsafe {
            (self.fn_start)(self.session, &mut active);
        }
        self.os_camera_active = active != 0;
        self.os_camera_active
    }

    pub fn last_hr(&self) -> i32 {
        unsafe { (self.fn_last_hr)(self.session) }
    }

    pub fn push_h264(
        &self,
        nal: &[u8],
        timestamp_us: u64,
        rotation_deg: u16,
        mirror_x: bool,
    ) -> Result<(bool, u64), i32> {
        let mut decode_us: u64 = 0;
        let rc = unsafe {
            if let Some(ex) = self.fn_push_h264_ex {
                ex(
                    self.session,
                    nal.as_ptr(),
                    nal.len() as u32,
                    timestamp_us,
                    rotation_deg as u32,
                    u32::from(mirror_x),
                    &mut decode_us,
                )
            } else {
                (self.fn_push_h264)(
                    self.session,
                    nal.as_ptr(),
                    nal.len() as u32,
                    timestamp_us,
                    &mut decode_us,
                )
            }
        };
        if rc < 0 {
            Err(rc)
        } else {
            Ok((rc > 0, decode_us))
        }
    }

    pub fn set_standby(&self) {
        unsafe {
            (self.fn_set_standby)(self.session);
        }
    }
}

impl Drop for VirtualCamera {
    fn drop(&mut self) {
        if !self.session.is_null() {
            unsafe {
                (self.fn_stop)(self.session);
                (self.fn_destroy)(self.session);
            }
            self.session = std::ptr::null_mut();
        }
    }
}

pub fn register_com_source_elevated(com_dll: &Path) -> Result<(), String> {
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        use std::process::Command;

        const CREATE_NO_WINDOW: u32 = 0x0800_0000;
        let path_str = com_dll.to_string_lossy().replace('\'', "''");
        let ps = format!(
            "Start-Process -FilePath 'regsvr32.exe' -ArgumentList '/s', '\"{}\"' -Verb RunAs -Wait",
            path_str
        );
        let status = Command::new("powershell.exe")
            .creation_flags(CREATE_NO_WINDOW)
            .args(["-NoProfile", "-ExecutionPolicy", "Bypass", "-Command", &ps])
            .status()
            .map_err(|e| format!("Failed to invoke UAC registration: {e}"))?;
        if status.success() {
            Ok(())
        } else {
            Err(format!("regsvr32 elevation exited with {status}"))
        }
    }
    #[cfg(not(windows))]
    {
        let _ = com_dll;
        Err("Virtual camera COM registration is Windows-only".to_string())
    }
}
