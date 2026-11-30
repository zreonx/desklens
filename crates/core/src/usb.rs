use std::path::PathBuf;
use std::process::Command;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use tokio::time::{Duration, sleep};

#[cfg(windows)]
use std::os::windows::process::CommandExt;

#[cfg(windows)]
const CREATE_NO_WINDOW: u32 = 0x0800_0000;

pub fn find_adb_binary() -> Option<PathBuf> {
    if let Ok(exe) = std::env::current_exe() {
        if let Some(dir) = exe.parent() {
            let bundled = dir.join("adb.exe");
            if bundled.is_file() {
                return Some(bundled);
            }
        }
    }
    if let Ok(local) = std::env::var("LOCALAPPDATA") {
        let sdk_adb = PathBuf::from(local).join("Android/Sdk/platform-tools/adb.exe");
        if sdk_adb.is_file() {
            return Some(sdk_adb);
        }
    }
    if let Ok(sdk) = std::env::var("ANDROID_HOME") {
        let sdk_adb = PathBuf::from(sdk).join("platform-tools/adb.exe");
        if sdk_adb.is_file() {
            return Some(sdk_adb);
        }
    }
    None
}

fn run_adb_silent(adb: &PathBuf, args: &[&str]) -> Option<String> {
    let mut cmd = Command::new(adb);
    cmd.args(args);
    #[cfg(windows)]
    cmd.creation_flags(CREATE_NO_WINDOW);
    let out = cmd.output().ok()?;
    if out.status.success() {
        Some(String::from_utf8_lossy(&out.stdout).to_string())
    } else {
        None
    }
}

pub fn spawn_usb_reverse_watcher(port: u16, usb_ready_flag: Arc<AtomicBool>) {
    tokio::spawn(async move {
        let Some(adb) = find_adb_binary() else {
            return;
        };
        let tcp_spec = format!("tcp:{port}");
        loop {
            let spec_clone = tcp_spec.clone();
            let adb_clone = adb.clone();
            let attached = tokio::task::spawn_blocking(move || {
                let Some(devices_out) = run_adb_silent(&adb_clone, &["devices"]) else {
                    return false;
                };
                let mut found_device = false;
                for line in devices_out.lines().skip(1) {
                    let trimmed = line.trim();
                    if !trimmed.is_empty() && trimmed.ends_with("\tdevice") {
                        found_device = true;
                        break;
                    }
                }
                if !found_device {
                    return false;
                }
                run_adb_silent(&adb_clone, &["reverse", &spec_clone, &spec_clone]).is_some()
            })
            .await
            .unwrap_or(false);

            usb_ready_flag.store(attached, Ordering::Relaxed);
            sleep(Duration::from_secs(if attached { 10 } else { 6 })).await;
        }
    });
}
