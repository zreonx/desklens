#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

use desklens_core::{DeskLensHost, HostConfig, HostStatus};
use desklens_protocol::{CameraFacing, ControlMessage};
use serde::Deserialize;
use std::sync::Arc;
use std::sync::atomic::{AtomicBool, Ordering};
use tauri::menu::{Menu, MenuItem};
use tauri::tray::{MouseButton, MouseButtonState, TrayIconBuilder, TrayIconEvent};
use tauri::{AppHandle, Emitter, Manager, State, WindowEvent};
use tokio::time::{Duration, sleep};

struct AppState {
    host: Arc<DeskLensHost>,
    minimize_to_tray: Arc<AtomicBool>,
}

#[derive(Debug, Deserialize)]
struct UpdateConfigArgs {
    require_password: bool,
    password: String,
    minimize_to_tray: Option<bool>,
}

#[derive(Debug, Deserialize)]
struct CameraControlArgs {
    width: Option<u16>,
    height: Option<u16>,
    fps: Option<u8>,
    facing: Option<String>,
    torch: Option<bool>,
    request_keyframe: Option<bool>,
}

fn show_main_window(app: &AppHandle) {
    if let Some(w) = app.get_webview_window("main") {
        let _ = w.unminimize();
        let _ = w.show();
        let _ = w.set_focus();
    }
}

#[tauri::command]
async fn get_status(state: State<'_, AppState>) -> Result<HostStatus, String> {
    let s = state.host.status().await;
    state
        .minimize_to_tray
        .store(s.minimize_to_tray, Ordering::Relaxed);
    Ok(s)
}

#[tauri::command]
async fn update_config(
    args: UpdateConfigArgs,
    state: State<'_, AppState>,
) -> Result<HostStatus, String> {
    let s = state
        .host
        .update_config(args.require_password, args.password, args.minimize_to_tray)
        .await?;
    state
        .minimize_to_tray
        .store(s.minimize_to_tray, Ordering::Relaxed);
    Ok(s)
}

#[tauri::command]
async fn send_camera_control(
    args: CameraControlArgs,
    state: State<'_, AppState>,
) -> Result<(), String> {
    let facing = match args.facing.as_deref() {
        Some("front") => Some(CameraFacing::Front),
        Some("back") => Some(CameraFacing::Back),
        _ => None,
    };
    let msg = ControlMessage::CameraControl {
        width: args.width,
        height: args.height,
        fps: args.fps,
        bitrate_kbps: None,
        facing,
        torch: args.torch,
        request_keyframe: args.request_keyframe.unwrap_or(false),
    };
    state.host.send_remote_control(msg).await
}

#[tauri::command]
async fn disconnect_client(state: State<'_, AppState>) -> Result<(), String> {
    state.host.disconnect_client().await
}

#[tauri::command]
async fn register_vcam(state: State<'_, AppState>) -> Result<HostStatus, String> {
    state.host.register_virtual_camera().await
}

#[tauri::command]
async fn hide_to_tray(app: AppHandle) -> Result<(), String> {
    if let Some(w) = app.get_webview_window("main") {
        w.hide().map_err(|e| e.to_string())?;
    }
    Ok(())
}

#[tauri::command]
async fn quit_app(app: AppHandle) {
    app.exit(0);
}

#[derive(Debug, Deserialize)]
struct TransformArgs {
    rotation_override: Option<u16>,
    mirror_override: Option<bool>,
}

#[tauri::command]
async fn set_video_transform(
    args: TransformArgs,
    state: State<'_, AppState>,
) -> Result<HostStatus, String> {
    Ok(state
        .host
        .set_video_transform(args.rotation_override, args.mirror_override)
        .await)
}

#[derive(Debug, Deserialize)]
struct MicControlArgs {
    enabled: bool,
}

#[tauri::command]
async fn set_mic_control(
    args: MicControlArgs,
    state: State<'_, AppState>,
) -> Result<(), String> {
    state.host.send_mic_control(args.enabled).await
}

#[derive(Debug, Deserialize)]
struct MicSettingsArgs {
    device_id: String,
    muted: bool,
    gain: f32,
}

#[tauri::command]
async fn set_mic_settings(
    args: MicSettingsArgs,
    state: State<'_, AppState>,
) -> Result<HostStatus, String> {
    state
        .host
        .update_mic_settings(args.device_id, args.muted, args.gain)
        .await
}

pub fn run() {
    tauri::Builder::default()
        .plugin(tauri_plugin_single_instance::init(|app, _args, _cwd| {
            show_main_window(app);
        }))
        .setup(|app| {
            let cfg_path = HostConfig::default_path();
            let initial_tray = HostConfig::load_from(&cfg_path).minimize_to_tray;
            let minimize_to_tray = Arc::new(AtomicBool::new(initial_tray));
            let host = DeskLensHost::new(cfg_path);

            let bg_host = Arc::clone(&host);
            tauri::async_runtime::spawn(async move {
                bg_host.start_background().await;
            });

            let emit_host = Arc::clone(&host);
            let app_handle = app.handle().clone();
            tauri::async_runtime::spawn(async move {
                loop {
                    let visible = app_handle
                        .get_webview_window("main")
                        .and_then(|w| w.is_visible().ok())
                        .unwrap_or(false);
                    if !visible {
                        sleep(Duration::from_millis(1000)).await;
                        continue;
                    }
                    let snapshot = emit_host.status().await;
                    let delay_ms = if snapshot.connected { 500 } else { 1500 };
                    let _ = app_handle.emit("desklens://status", &snapshot);
                    sleep(Duration::from_millis(delay_ms)).await;
                }
            });

            let show_item = MenuItem::with_id(app, "show", "Show DeskLens", true, None::<&str>)?;
            let hide_item = MenuItem::with_id(app, "hide", "Hide to Tray", true, None::<&str>)?;
            let quit_item = MenuItem::with_id(app, "quit", "Quit DeskLens", true, None::<&str>)?;
            let tray_menu = Menu::with_items(app, &[&show_item, &hide_item, &quit_item])?;

            let mut tray_builder = TrayIconBuilder::with_id("desklens-tray")
                .menu(&tray_menu)
                .tooltip("DeskLens — Phone Webcam")
                .show_menu_on_left_click(false)
                .on_menu_event(|app, event| match event.id.as_ref() {
                    "show" => show_main_window(app),
                    "hide" => {
                        if let Some(w) = app.get_webview_window("main") {
                            let _ = w.hide();
                        }
                    }
                    "quit" => app.exit(0),
                    _ => {}
                })
                .on_tray_icon_event(|tray, event| {
                    if let TrayIconEvent::Click {
                        button: MouseButton::Left,
                        button_state: MouseButtonState::Up,
                        ..
                    } = event
                    {
                        show_main_window(tray.app_handle());
                    }
                });

            if let Some(icon) = app.default_window_icon().cloned() {
                tray_builder = tray_builder.icon(icon);
            }
            tray_builder.build(app)?;

            app.manage(AppState {
                host,
                minimize_to_tray,
            });
            Ok(())
        })
        .on_window_event(|window, event| {
            let state = window.app_handle().state::<AppState>();
            if !state.minimize_to_tray.load(Ordering::Relaxed) {
                return;
            }
            match event {
                WindowEvent::CloseRequested { api, .. } => {
                    api.prevent_close();
                    let _ = window.hide();
                }
                WindowEvent::Resized(_) => {
                    if window.is_minimized().unwrap_or(false) {
                        let _ = window.hide();
                    }
                }
                _ => {}
            }
        })
        .invoke_handler(tauri::generate_handler![
            get_status,
            update_config,
            send_camera_control,
            disconnect_client,
            register_vcam,
            hide_to_tray,
            quit_app,
            set_video_transform,
            set_mic_control,
            set_mic_settings,
        ])
        .run(tauri::generate_context!())
        .expect("error while running DeskLens desktop");
}

fn main() {
    run();
}
