pub mod audio;
pub mod usb;
pub mod vcam;

use desklens_protocol::{
    AudioPacket, CameraFacing, Channel, ControlMessage, DEFAULT_PORT, DISCOVERY_PORT,
    DiscoveryBeacon, FLAG_KEYFRAME, FrameEnvelope, FrameHeader, HEADER_SIZE, MAX_PAYLOAD_BYTES,
    VideoPacket, decode_mirror_x, decode_rotation_deg, verify_auth_proof,
};
use rand::RngCore;
use serde::{Deserialize, Serialize};
use std::fs;
use std::net::{IpAddr, SocketAddr};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, AtomicI8, AtomicI16, AtomicU8, AtomicU16, AtomicU32, AtomicU64, Ordering};
use std::sync::{Arc, Mutex, mpsc};
use std::time::{Instant, SystemTime, UNIX_EPOCH};
use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::net::{TcpListener, TcpStream, UdpSocket};
use tokio::sync::{RwLock, mpsc as tokio_mpsc};
use tokio::time::{Duration, sleep};

fn default_true() -> bool {
    true
}

fn default_one_f32() -> f32 {
    1.0
}

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq)]
pub struct HostConfig {
    pub host_name: String,
    pub port: u16,
    pub require_password: bool,
    pub password: String,
    #[serde(default = "default_true")]
    pub minimize_to_tray: bool,
    #[serde(default)]
    pub mic_device_id: String,
    #[serde(default = "default_one_f32")]
    pub mic_gain: f32,
    #[serde(default)]
    pub mic_muted: bool,
}

impl Default for HostConfig {
    fn default() -> Self {
        let host_name = hostname::get()
            .ok()
            .and_then(|s| s.into_string().ok())
            .filter(|s| !s.trim().is_empty())
            .unwrap_or_else(|| "DeskLens PC".to_string());
        Self {
            host_name,
            port: DEFAULT_PORT,
            require_password: false,
            password: String::new(),
            minimize_to_tray: true,
            mic_device_id: String::new(),
            mic_gain: 1.0,
            mic_muted: false,
        }
    }
}

impl HostConfig {
    pub fn default_path() -> PathBuf {
        let base = std::env::var_os("APPDATA")
            .map(PathBuf::from)
            .unwrap_or_else(|| PathBuf::from("."));
        base.join("DeskLens").join("config.json")
    }

    pub fn load_from(path: &Path) -> Self {
        if let Ok(bytes) = fs::read(path) {
            if let Ok(cfg) = serde_json::from_slice::<Self>(&bytes) {
                return cfg;
            }
        }
        Self::default()
    }

    pub fn save_to(&self, path: &Path) -> Result<(), String> {
        if let Some(parent) = path.parent() {
            fs::create_dir_all(parent).map_err(|e| format!("create_dir_all failed: {e}"))?;
        }
        let json = serde_json::to_vec_pretty(self).map_err(|e| e.to_string())?;
        fs::write(path, json).map_err(|e| format!("config write failed: {e}"))
    }
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
pub struct HostStatus {
    pub host_name: String,
    pub port: u16,
    pub lan_ips: Vec<String>,
    pub usb_device_ready: bool,
    pub require_password: bool,
    pub password: String,
    pub minimize_to_tray: bool,
    pub vcam_dll_loaded: bool,
    pub vcam_registered: bool,
    pub vcam_os_active: bool,
    pub vcam_decoder: String,
    pub vcam_note: String,
    pub connected: bool,
    pub device_name: String,
    pub device_model: String,
    pub transport: String,
    pub width: u16,
    pub height: u16,
    pub fps: f32,
    pub target_fps: u8,
    pub bitrate_kbps: u32,
    pub frames_decoded: u64,
    pub frames_dropped: u64,
    pub decode_ms: f32,
    pub facing: String,
    pub torch: bool,
    pub rotation_override: Option<u16>,
    pub active_rotation_deg: u16,
    pub mirror_override: Option<bool>,
    pub last_error: Option<String>,
    pub mic_active: bool,
    pub mic_muted: bool,
    pub mic_gain: f32,
    pub mic_level: u8,
    pub mic_device_id: String,
    pub mic_sample_rate: u32,
    pub mic_channels: u8,
    pub mic_bitrate_kbps: u32,
    pub mic_packets_received: u64,
    pub mic_native_driver_active: bool,
    pub mic_output_device_name: String,
    pub mic_capture_hint: String,
    pub mic_error: Option<String>,
    pub audio_devices: Vec<audio::AudioDeviceInfo>,
}

struct DecodeItem {
    is_keyframe: bool,
    rotation_deg: u16,
    mirror_x: bool,
    timestamp_us: u64,
    width: u16,
    height: u16,
    payload: Vec<u8>,
    nal_offset: usize,
}

struct ActiveClientState {
    device_name: String,
    device_model: String,
    transport: String,
    width: u16,
    height: u16,
    target_fps: u8,
    facing: CameraFacing,
    torch: bool,
    ctrl_tx: tokio_mpsc::UnboundedSender<FrameEnvelope>,
    disconnect_tx: tokio_mpsc::UnboundedSender<()>,
}

pub struct DeskLensHost {
    config_path: PathBuf,
    config: RwLock<HostConfig>,
    usb_ready: Arc<AtomicBool>,
    vcam: Arc<Mutex<Option<vcam::VirtualCamera>>>,
    vcam_probe: RwLock<vcam::VcamProbeInfo>,
    active_client: RwLock<Option<ActiveClientState>>,
    decode_tx: Mutex<Option<mpsc::SyncSender<DecodeItem>>>,
    frames_decoded: Arc<AtomicU64>,
    frames_dropped: Arc<AtomicU64>,
    measured_fps: Mutex<f32>,
    measured_kbps: Mutex<u32>,
    decode_us_last: Arc<AtomicU64>,
    live_width: Arc<AtomicU16>,
    live_height: Arc<AtomicU16>,
    rotation_override: Arc<AtomicI16>,
    mirror_override: Arc<AtomicI8>,
    active_rotation_deg: Arc<AtomicU16>,
    last_error: RwLock<Option<String>>,
    lan_ips_cache: Mutex<(Instant, Vec<String>)>,
    audio_devices_cache: Mutex<(Instant, Vec<audio::AudioDeviceInfo>)>,
    audio_out: Arc<Mutex<Option<audio::AudioOutput>>>,
    mic_active: Arc<AtomicBool>,
    mic_sample_rate: Arc<AtomicU32>,
    mic_channels: Arc<AtomicU8>,
    mic_packets_received: Arc<AtomicU64>,
    mic_error: RwLock<Option<String>>,
}

impl DeskLensHost {
    pub fn new(config_path: PathBuf) -> Arc<Self> {
        let cfg = HostConfig::load_from(&config_path);
        let frames_decoded = Arc::new(AtomicU64::new(0));
        let frames_dropped = Arc::new(AtomicU64::new(0));
        let decode_us_last = Arc::new(AtomicU64::new(0));
        let vcam_arc: Arc<Mutex<Option<vcam::VirtualCamera>>> = Arc::new(Mutex::new(None));

        // Dedicated bounded decode worker so old frames are never buffered cleanly.
        let (tx, rx) = mpsc::sync_channel::<DecodeItem>(2);
        let vcam_worker = Arc::clone(&vcam_arc);
        let decoded_worker = Arc::clone(&frames_decoded);
        let us_worker = Arc::clone(&decode_us_last);
        std::thread::Builder::new()
            .name("desklens-decode".to_string())
            .spawn(move || {
                while let Ok(item) = rx.recv() {
                    let guard = vcam_worker.lock().unwrap();
                    if let Some(vc) = guard.as_ref() {
                        let _ = item.width;
                        let _ = item.height;
                        let _ = item.is_keyframe;
                        if let Ok((published, decode_us)) = vc.push_h264(
                            &item.payload[item.nal_offset..],
                            item.timestamp_us,
                            item.rotation_deg,
                            item.mirror_x,
                        ) {
                            us_worker.store(decode_us, Ordering::Relaxed);
                            if published {
                                decoded_worker.fetch_add(1, Ordering::Relaxed);
                            }
                        }
                    }
                }
            })
            .expect("spawn desklens-decode thread");

        let stale_ts = Instant::now() - Duration::from_secs(60);
        Arc::new(Self {
            config_path,
            config: RwLock::new(cfg),
            usb_ready: Arc::new(AtomicBool::new(false)),
            vcam: vcam_arc,
            vcam_probe: RwLock::new(vcam::VcamProbeInfo::default()),
            active_client: RwLock::new(None),
            decode_tx: Mutex::new(Some(tx)),
            frames_decoded,
            frames_dropped,
            measured_fps: Mutex::new(0.0),
            measured_kbps: Mutex::new(0),
            decode_us_last,
            live_width: Arc::new(AtomicU16::new(0)),
            live_height: Arc::new(AtomicU16::new(0)),
            rotation_override: Arc::new(AtomicI16::new(-1)),
            mirror_override: Arc::new(AtomicI8::new(-1)),
            active_rotation_deg: Arc::new(AtomicU16::new(0)),
            last_error: RwLock::new(None),
            lan_ips_cache: Mutex::new((stale_ts, Vec::new())),
            audio_devices_cache: Mutex::new((stale_ts, Vec::new())),
            audio_out: Arc::new(Mutex::new(None)),
            mic_active: Arc::new(AtomicBool::new(false)),
            mic_sample_rate: Arc::new(AtomicU32::new(0)),
            mic_channels: Arc::new(AtomicU8::new(0)),
            mic_packets_received: Arc::new(AtomicU64::new(0)),
            mic_error: RwLock::new(None),
        })
    }

    pub fn effective_rotation(&self, phone_rot_deg: u16) -> u16 {
        let ov = self.rotation_override.load(Ordering::Relaxed);
        if ov >= 0 {
            (ov as u16) % 360
        } else {
            phone_rot_deg % 360
        }
    }

    pub fn effective_mirror(&self, phone_mirror: bool) -> bool {
        match self.mirror_override.load(Ordering::Relaxed) {
            0 => false,
            1 => true,
            _ => phone_mirror,
        }
    }

    pub async fn start_background(self: &Arc<Self>) {
        let port = self.config.read().await.port;
        usb::spawn_usb_reverse_watcher(port, Arc::clone(&self.usb_ready));
        self.spawn_discovery_beacon();
        self.spawn_tcp_server();

        let vcam_host = Arc::clone(self);
        tokio::spawn(async move {
            let init_res = tokio::task::spawn_blocking(|| {
                let probe = vcam::VirtualCamera::probe();
                let vcam_inst = vcam::VirtualCamera::open_and_start(1280, 720, 30).ok();
                (probe, vcam_inst)
            })
            .await;

            if let Ok((probe, vcam_inst)) = init_res {
                *vcam_host.vcam_probe.write().await = probe;
                *vcam_host.vcam.lock().unwrap() = vcam_inst;
            }
        });
    }

    fn spawn_discovery_beacon(self: &Arc<Self>) {
        let host = Arc::clone(self);
        tokio::spawn(async move {
            let Ok(sock) = UdpSocket::bind("0.0.0.0:0").await else {
                return;
            };
            let _ = sock.set_broadcast(true);
            let target: SocketAddr = ([255, 255, 255, 255], DISCOVERY_PORT).into();
            loop {
                let cfg = host.config.read().await.clone();
                let beacon = DiscoveryBeacon {
                    magic: "DLNS".to_string(),
                    host_name: cfg.host_name,
                    port: cfg.port,
                    require_password: cfg.require_password,
                    version: env!("CARGO_PKG_VERSION").to_string(),
                };
                if let Ok(bytes) = serde_json::to_vec(&beacon) {
                    let _ = sock.send_to(&bytes, target).await;
                }
                sleep(Duration::from_millis(1500)).await;
            }
        });
    }

    fn spawn_tcp_server(self: &Arc<Self>) {
        let host = Arc::clone(self);
        tokio::spawn(async move {
            let port = host.config.read().await.port;
            let listener = match TcpListener::bind(("0.0.0.0", port)).await {
                Ok(l) => l,
                Err(e) => {
                    *host.last_error.write().await =
                        Some(format!("Failed to bind TCP port {port}: {e}"));
                    return;
                }
            };
            loop {
                match listener.accept().await {
                    Ok((stream, peer)) => {
                        let _ = stream.set_nodelay(true);
                        let host_conn = Arc::clone(&host);
                        tokio::spawn(async move {
                            if let Err(e) = host_conn.handle_client(stream, peer).await {
                                *host_conn.last_error.write().await = Some(e);
                            }
                        });
                    }
                    Err(e) => {
                        *host.last_error.write().await = Some(format!("Accept error: {e}"));
                        sleep(Duration::from_millis(250)).await;
                    }
                }
            }
        });
    }

    async fn handle_client(
        self: &Arc<Self>,
        stream: TcpStream,
        peer: SocketAddr,
    ) -> Result<(), String> {
        let (mut reader, mut writer) = stream.into_split();

        // Wait for Hello from Android device
        let hello_env = read_frame(&mut reader).await?;
        let ControlMessage::Hello {
            device_id: _,
            device_name,
            model,
            app_version: _,
        } = hello_env.decode_control().map_err(|e| e.to_string())?
        else {
            return Err("Expected Hello message first".to_string());
        };

        let cfg = self.config.read().await.clone();
        let nonce_hex = random_nonce_hex();

        let challenge = FrameEnvelope::control(
            1,
            &ControlMessage::AuthChallenge {
                require_password: cfg.require_password,
                nonce_hex: nonce_hex.clone(),
                host_name: cfg.host_name.clone(),
            },
        )
        .map_err(|e| e.to_string())?;
        write_frame(&mut writer, &challenge).await?;

        if cfg.require_password {
            let resp = read_frame(&mut reader).await?;
            let ControlMessage::AuthResponse { proof_hex } =
                resp.decode_control().map_err(|e| e.to_string())?
            else {
                let rej = FrameEnvelope::control(
                    2,
                    &ControlMessage::AuthResult {
                        accepted: false,
                        reason: "Expected AuthResponse".to_string(),
                    },
                )
                .map_err(|e| e.to_string())?;
                let _ = write_frame(&mut writer, &rej).await;
                return Err("Client did not send password proof".to_string());
            };
            if !verify_auth_proof(&cfg.password, &nonce_hex, &proof_hex) {
                let rej = FrameEnvelope::control(
                    2,
                    &ControlMessage::AuthResult {
                        accepted: false,
                        reason: "Incorrect password".to_string(),
                    },
                )
                .map_err(|e| e.to_string())?;
                let _ = write_frame(&mut writer, &rej).await;
                return Err(format!("Rejected {device_name}: incorrect password"));
            }
        }

        let acc = FrameEnvelope::control(
            2,
            &ControlMessage::AuthResult {
                accepted: true,
                reason: "Connected".to_string(),
            },
        )
        .map_err(|e| e.to_string())?;
        write_frame(&mut writer, &acc).await?;

        // Kick any previous active client cleanly before taking ownership
        {
            let prev = self.active_client.write().await.take();
            if let Some(old) = prev {
                let _ = old.disconnect_tx.send(());
            }
        }

        // Refresh virtual camera registration state when client attaches
        if let Ok(mut vc_guard) = self.vcam.lock() {
            if let Some(vc) = vc_guard.as_mut() {
                vc.ensure_started();
            } else if let Ok(vc) = vcam::VirtualCamera::open_and_start(1280, 720, 30) {
                *vc_guard = Some(vc);
            }
        }
        *self.last_error.write().await = None;
        *self.mic_error.write().await = None;
        self.frames_decoded.store(0, Ordering::Relaxed);
        self.frames_dropped.store(0, Ordering::Relaxed);
        self.live_width.store(0, Ordering::Relaxed);
        self.live_height.store(0, Ordering::Relaxed);
        self.mic_active.store(false, Ordering::Relaxed);
        self.mic_sample_rate.store(0, Ordering::Relaxed);
        self.mic_channels.store(0, Ordering::Relaxed);
        self.mic_packets_received.store(0, Ordering::Relaxed);
        *self.audio_out.lock().unwrap() = None;

        let transport = if peer.ip().is_loopback() {
            "USB (ADB)".to_string()
        } else {
            "Wi-Fi / LAN".to_string()
        };

        let (ctrl_tx, mut ctrl_rx) = tokio_mpsc::unbounded_channel::<FrameEnvelope>();
        let (disconnect_tx, mut disconnect_rx) = tokio_mpsc::unbounded_channel::<()>();

        {
            let mut active = self.active_client.write().await;
            *active = Some(ActiveClientState {
                device_name: device_name.clone(),
                device_model: model,
                transport,
                width: 1280,
                height: 720,
                target_fps: 30,
                facing: CameraFacing::Back,
                torch: false,
                ctrl_tx,
                disconnect_tx,
            });
        }

        let writer_handle = tokio::spawn(async move {
            loop {
                tokio::select! {
                    Some(msg) = ctrl_rx.recv() => {
                        if write_frame(&mut writer, &msg).await.is_err() {
                            break;
                        }
                    }
                    _ = disconnect_rx.recv() => {
                        let _ = writer.shutdown().await;
                        break;
                    }
                }
            }
        });

        let mut win_start = Instant::now();
        let mut win_frames: u32 = 0;
        let mut win_bytes: u64 = 0;

        loop {
            let env = match read_frame(&mut reader).await {
                Ok(e) => e,
                Err(_) => break,
            };
            match env.header.channel {
                Channel::CameraVideo => {
                    win_frames += 1;
                    win_bytes += env.payload.len() as u64;
                    let elapsed = win_start.elapsed().as_secs_f32();
                    if elapsed >= 1.0 {
                        *self.measured_fps.lock().unwrap() = win_frames as f32 / elapsed;
                        *self.measured_kbps.lock().unwrap() =
                            ((win_bytes * 8) as f32 / (elapsed * 1000.0)) as u32;
                        win_start = Instant::now();
                        win_frames = 0;
                        win_bytes = 0;
                    }

                    if let Ok((pkt_w, pkt_h)) = VideoPacket::decode_header(&env.payload) {
                        let is_key = (env.header.flags & FLAG_KEYFRAME) != 0;
                        let rotation_deg = self.effective_rotation(decode_rotation_deg(env.header.flags));
                        let mirror_x = self.effective_mirror(decode_mirror_x(env.header.flags));
                        self.active_rotation_deg.store(rotation_deg, Ordering::Relaxed);
                        let (disp_w, disp_h) = if rotation_deg == 90 || rotation_deg == 270 {
                            (pkt_h, pkt_w)
                        } else {
                            (pkt_w, pkt_h)
                        };
                        self.live_width.store(disp_w, Ordering::Relaxed);
                        self.live_height.store(disp_h, Ordering::Relaxed);

                        if let Some(tx) = self.decode_tx.lock().unwrap().as_ref() {
                            let item = DecodeItem {
                                is_keyframe: is_key,
                                rotation_deg,
                                mirror_x,
                                timestamp_us: env.header.timestamp_us,
                                width: pkt_w,
                                height: pkt_h,
                                payload: env.payload,
                                nal_offset: 4,
                            };
                            if let Err(mpsc::TrySendError::Full(_)) = tx.try_send(item) {
                                // Drop stale non-keyframe under decode congestion to keep latency zero
                                if !is_key {
                                    self.frames_dropped.fetch_add(1, Ordering::Relaxed);
                                }
                            }
                        }
                    }
                }
                Channel::MicrophoneAudio => {
                    if let Ok((sr, ch, _flags)) = AudioPacket::decode_header(&env.payload) {
                        self.mic_active.store(true, Ordering::Relaxed);
                        self.mic_sample_rate.store(sr as u32, Ordering::Relaxed);
                        self.mic_channels.store(ch, Ordering::Relaxed);
                        self.mic_packets_received.fetch_add(1, Ordering::Relaxed);
                        let pcm = &env.payload[4..];
                        let cfg_snap = self.config.read().await.clone();
                        let open_err = {
                            let mut guard = self.audio_out.lock().unwrap();
                            let need_open = match guard.as_ref() {
                                Some(out) => {
                                    out.sample_rate != sr as u32
                                        || out.channels != ch as u32
                                        || out.device_id != cfg_snap.mic_device_id
                                }
                                None => true,
                            };
                            let mut err_msg = None;
                            if need_open {
                                match audio::AudioOutput::open(&cfg_snap.mic_device_id, sr as u32, ch as u32) {
                                    Ok(mut out) => {
                                        out.set_gain(cfg_snap.mic_gain);
                                        out.set_muted(cfg_snap.mic_muted);
                                        let _ = out.push_pcm16(pcm);
                                        *guard = Some(out);
                                    }
                                    Err(e) => {
                                        *guard = None;
                                        err_msg = Some(e);
                                    }
                                }
                            } else if let Some(out) = guard.as_mut() {
                                let _ = out.push_pcm16(pcm);
                            }
                            err_msg
                        };
                        if let Some(e) = open_err {
                            *self.mic_error.write().await = Some(e);
                        } else if self.mic_error.read().await.is_some() {
                            *self.mic_error.write().await = None;
                        }
                    }
                }
                Channel::Control => {
                    if let Ok(msg) = env.decode_control() {
                        match msg {
                            ControlMessage::CameraStart {
                                width,
                                height,
                                fps,
                                facing,
                            } => {
                                self.live_width.store(width, Ordering::Relaxed);
                                self.live_height.store(height, Ordering::Relaxed);
                                let mut active = self.active_client.write().await;
                                if let Some(a) = active.as_mut() {
                                    a.width = width;
                                    a.height = height;
                                    a.target_fps = fps;
                                    a.facing = facing;
                                }
                            }
                            ControlMessage::CameraStop => {
                                if let Ok(guard) = self.vcam.lock() {
                                    if let Some(vc) = guard.as_ref() {
                                        vc.set_standby();
                                    }
                                }
                            }
                            ControlMessage::MicStart { sample_rate, channels } => {
                                self.mic_active.store(true, Ordering::Relaxed);
                                self.mic_sample_rate.store(sample_rate, Ordering::Relaxed);
                                self.mic_channels.store(channels, Ordering::Relaxed);
                                self.mic_packets_received.store(0, Ordering::Relaxed);
                                *self.mic_error.write().await = None;
                            }
                            ControlMessage::MicStop => {
                                self.mic_active.store(false, Ordering::Relaxed);
                                self.mic_sample_rate.store(0, Ordering::Relaxed);
                                self.mic_channels.store(0, Ordering::Relaxed);
                                self.mic_packets_received.store(0, Ordering::Relaxed);
                                *self.audio_out.lock().unwrap() = None;
                            }
                            ControlMessage::Ping { sent_at_ms } => {
                                let active = self.active_client.read().await;
                                if let Some(a) = active.as_ref() {
                                    if let Ok(pong) = FrameEnvelope::control(
                                        0,
                                        &ControlMessage::Pong { sent_at_ms },
                                    ) {
                                        let _ = a.ctrl_tx.send(pong);
                                    }
                                }
                            }
                            _ => {}
                        }
                    }
                }
                Channel::Heartbeat => {}
            }
        }

        writer_handle.abort();
        {
            let mut active = self.active_client.write().await;
            if let Some(a) = active.as_ref() {
                if a.device_name == device_name {
                    *active = None;
                }
            }
        }
        if let Ok(guard) = self.vcam.lock() {
            if let Some(vc) = guard.as_ref() {
                vc.set_standby();
            }
        }
        self.mic_active.store(false, Ordering::Relaxed);
        self.mic_sample_rate.store(0, Ordering::Relaxed);
        self.mic_channels.store(0, Ordering::Relaxed);
        self.mic_packets_received.store(0, Ordering::Relaxed);
        self.live_width.store(0, Ordering::Relaxed);
        self.live_height.store(0, Ordering::Relaxed);
        *self.audio_out.lock().unwrap() = None;
        *self.measured_fps.lock().unwrap() = 0.0;
        *self.measured_kbps.lock().unwrap() = 0;
        Ok(())
    }

    fn cached_lan_ips(&self) -> Vec<String> {
        let mut cache = self.lan_ips_cache.lock().unwrap();
        if cache.0.elapsed() >= Duration::from_secs(5) {
            cache.1 = local_ipv4_addrs();
            cache.0 = Instant::now();
        }
        cache.1.clone()
    }

    fn cached_audio_devices(&self) -> Vec<audio::AudioDeviceInfo> {
        let mut cache = self.audio_devices_cache.lock().unwrap();
        if cache.0.elapsed() >= Duration::from_secs(5) {
            cache.1 = audio::list_devices();
            cache.0 = Instant::now();
        }
        cache.1.clone()
    }

    pub async fn status(&self) -> HostStatus {
        let cfg = self.config.read().await.clone();
        let probe = self.vcam_probe.read().await.clone();
        let active_vc = self
            .vcam
            .lock()
            .ok()
            .and_then(|g| g.as_ref().map(|v| v.os_camera_active))
            .unwrap_or(false);
        let active = self.active_client.read().await;
        let (
            connected,
            device_name,
            device_model,
            transport,
            width,
            height,
            target_fps,
            facing,
            torch,
        ) = if let Some(a) = active.as_ref() {
            let lw = self.live_width.load(Ordering::Relaxed);
            let lh = self.live_height.load(Ordering::Relaxed);
            (
                true,
                a.device_name.clone(),
                a.device_model.clone(),
                a.transport.clone(),
                if lw > 0 { lw } else { a.width },
                if lh > 0 { lh } else { a.height },
                a.target_fps,
                match a.facing {
                    CameraFacing::Back => "back".to_string(),
                    CameraFacing::Front => "front".to_string(),
                },
                a.torch,
            )
        } else {
            (
                false,
                String::new(),
                String::new(),
                String::new(),
                0,
                0,
                30,
                "back".to_string(),
                false,
            )
        };

        let fps = *self.measured_fps.lock().unwrap();
        let bitrate_kbps = *self.measured_kbps.lock().unwrap();
        let last_error = self.last_error.read().await.clone();
        let mic_error = self.mic_error.read().await.clone();
        let mic_level = self
            .audio_out
            .lock()
            .ok()
            .and_then(|g| g.as_ref().map(|o| o.level()))
            .unwrap_or(0);
        let audio_devices = self.cached_audio_devices();
        let (mic_output_device_name, mic_capture_hint) =
            resolve_mic_route(&cfg.mic_device_id, &audio_devices);
        let mic_active = self.mic_active.load(Ordering::Relaxed);
        let mic_sample_rate = if mic_active {
            let sr = self.mic_sample_rate.load(Ordering::Relaxed);
            if sr > 0 { sr } else { 48000 }
        } else {
            0
        };
        let mic_channels = if mic_active {
            let ch = self.mic_channels.load(Ordering::Relaxed);
            if ch > 0 { ch } else { 1 }
        } else {
            0
        };
        let mic_bitrate_kbps = if mic_active {
            (mic_sample_rate * (mic_channels as u32) * 16) / 1000
        } else {
            0
        };

        let mic_native_driver_active = audio_devices
            .iter()
            .any(|d| d.id == audio::NATIVE_MIC_DEVICE_ID)
            && (cfg.mic_device_id.is_empty() || cfg.mic_device_id == audio::NATIVE_MIC_DEVICE_ID);

        HostStatus {
            host_name: cfg.host_name,
            port: cfg.port,
            lan_ips: self.cached_lan_ips(),
            usb_device_ready: self.usb_ready.load(Ordering::Relaxed),
            require_password: cfg.require_password,
            password: cfg.password,
            minimize_to_tray: cfg.minimize_to_tray,
            vcam_dll_loaded: probe.dll_loaded,
            vcam_registered: probe.com_source_registered,
            vcam_os_active: active_vc,
            vcam_decoder: probe.decoder_name,
            vcam_note: probe.note,
            connected,
            device_name,
            device_model,
            transport,
            width,
            height,
            fps,
            target_fps,
            bitrate_kbps,
            frames_decoded: self.frames_decoded.load(Ordering::Relaxed),
            frames_dropped: self.frames_dropped.load(Ordering::Relaxed),
            decode_ms: self.decode_us_last.load(Ordering::Relaxed) as f32 / 1000.0,
            facing,
            torch,
            rotation_override: match self.rotation_override.load(Ordering::Relaxed) {
                v if v >= 0 => Some(v as u16),
                _ => None,
            },
            active_rotation_deg: self.active_rotation_deg.load(Ordering::Relaxed),
            mirror_override: match self.mirror_override.load(Ordering::Relaxed) {
                0 => Some(false),
                1 => Some(true),
                _ => None,
            },
            last_error,
            mic_active,
            mic_muted: cfg.mic_muted,
            mic_gain: cfg.mic_gain,
            mic_level,
            mic_device_id: cfg.mic_device_id,
            mic_sample_rate,
            mic_channels,
            mic_bitrate_kbps,
            mic_packets_received: self.mic_packets_received.load(Ordering::Relaxed),
            mic_native_driver_active,
            mic_output_device_name,
            mic_capture_hint,
            mic_error,
            audio_devices,
        }
    }

    pub async fn set_video_transform(
        &self,
        rotation_override: Option<u16>,
        mirror_override: Option<bool>,
    ) -> HostStatus {
        let rot_val = match rotation_override {
            Some(d) => (d % 360) as i16,
            None => -1,
        };
        let mir_val = match mirror_override {
            Some(true) => 1,
            Some(false) => 0,
            None => -1,
        };
        self.rotation_override.store(rot_val, Ordering::Relaxed);
        self.mirror_override.store(mir_val, Ordering::Relaxed);
        self.status().await
    }

    pub async fn update_config(
        &self,
        require_password: bool,
        password: String,
        minimize_to_tray: Option<bool>,
    ) -> Result<HostStatus, String> {
        {
            let mut cfg = self.config.write().await;
            cfg.require_password = require_password;
            cfg.password = password;
            if let Some(m) = minimize_to_tray {
                cfg.minimize_to_tray = m;
            }
            cfg.save_to(&self.config_path)?;
        }
        Ok(self.status().await)
    }

    pub async fn send_remote_control(&self, ctrl: ControlMessage) -> Result<(), String> {
        let mut active = self.active_client.write().await;
        let Some(a) = active.as_mut() else {
            return Err("No phone connected".to_string());
        };
        if let ControlMessage::CameraControl {
            width,
            height,
            fps,
            facing,
            torch,
            ..
        } = &ctrl
        {
            if let Some(w) = width {
                a.width = *w;
            }
            if let Some(h) = height {
                a.height = *h;
            }
            if let Some(f) = fps {
                a.target_fps = *f;
            }
            if let Some(fc) = facing {
                a.facing = *fc;
            }
            if let Some(t) = torch {
                a.torch = *t;
            }
        }
        let env = FrameEnvelope::control(0, &ctrl).map_err(|e| e.to_string())?;
        a.ctrl_tx
            .send(env)
            .map_err(|_| "Failed to enqueue control message".to_string())
    }

    pub async fn send_mic_control(&self, enabled: bool) -> Result<(), String> {
        let env = FrameEnvelope::control(0, &ControlMessage::MicControl { enabled })
            .map_err(|e| e.to_string())?;
        let active = self.active_client.read().await;
        let Some(a) = active.as_ref() else {
            return Err("No phone connected".to_string());
        };
        if !enabled {
            self.mic_active.store(false, Ordering::Relaxed);
            self.mic_sample_rate.store(0, Ordering::Relaxed);
            self.mic_channels.store(0, Ordering::Relaxed);
            self.mic_packets_received.store(0, Ordering::Relaxed);
            *self.audio_out.lock().unwrap() = None;
        }
        a.ctrl_tx
            .send(env)
            .map_err(|_| "Failed to enqueue mic control".to_string())
    }

    pub async fn update_mic_settings(
        &self,
        device_id: String,
        muted: bool,
        gain: f32,
    ) -> Result<HostStatus, String> {
        let clamped_gain = gain.clamp(0.0, 4.0);
        let device_changed = {
            let mut cfg = self.config.write().await;
            let changed = cfg.mic_device_id != device_id;
            cfg.mic_device_id = device_id;
            cfg.mic_muted = muted;
            cfg.mic_gain = clamped_gain;
            cfg.save_to(&self.config_path)?;
            changed
        };
        if device_changed {
            *self.audio_out.lock().unwrap() = None;
            *self.mic_error.write().await = None;
        } else if let Ok(guard) = self.audio_out.lock() {
            if let Some(out) = guard.as_ref() {
                out.set_muted(muted);
                out.set_gain(clamped_gain);
            }
        }
        Ok(self.status().await)
    }

    pub async fn disconnect_client(&self) -> Result<(), String> {
        let active = self.active_client.write().await.take();
        if let Some(a) = active {
            let _ = a.disconnect_tx.send(());
        }
        self.mic_active.store(false, Ordering::Relaxed);
        *self.audio_out.lock().unwrap() = None;
        if let Ok(guard) = self.vcam.lock() {
            if let Some(vc) = guard.as_ref() {
                vc.set_standby();
            }
        }
        Ok(())
    }

    pub async fn register_virtual_camera(&self) -> Result<HostStatus, String> {
        let probe = vcam::VirtualCamera::probe();
        let dll = probe
            .com_dll_path
            .ok_or_else(|| "DeskLensVirtualCameraSource.dll not found".to_string())?;
        tokio::task::spawn_blocking(move || vcam::register_com_source_elevated(&dll))
            .await
            .map_err(|e| e.to_string())??;

        let new_probe = vcam::VirtualCamera::probe();
        *self.vcam_probe.write().await = new_probe;
        if let Ok(mut vc_guard) = self.vcam.lock() {
            if let Some(vc) = vc_guard.as_mut() {
                vc.ensure_started();
            } else if let Ok(vc) = vcam::VirtualCamera::open_and_start(1280, 720, 30) {
                *vc_guard = Some(vc);
            }
        }
        Ok(self.status().await)
    }
}

async fn read_frame(reader: &mut tokio::net::tcp::OwnedReadHalf) -> Result<FrameEnvelope, String> {
    let mut hdr_buf = [0u8; HEADER_SIZE + 4];
    reader
        .read_exact(&mut hdr_buf)
        .await
        .map_err(|e| format!("read header failed: {e}"))?;
    let header = FrameHeader::decode_with_len(&hdr_buf).map_err(|e| e.to_string())?;
    let len = header.payload_len as usize;
    if len > MAX_PAYLOAD_BYTES {
        return Err(format!("payload exceeds limit: {len}"));
    }
    let mut payload = vec![0u8; len];
    reader
        .read_exact(&mut payload)
        .await
        .map_err(|e| format!("read payload failed: {e}"))?;
    Ok(FrameEnvelope { header, payload })
}

async fn write_frame(
    writer: &mut tokio::net::tcp::OwnedWriteHalf,
    env: &FrameEnvelope,
) -> Result<(), String> {
    let bytes = env.encode().map_err(|e| e.to_string())?;
    writer
        .write_all(&bytes)
        .await
        .map_err(|e| format!("write failed: {e}"))
}

fn random_nonce_hex() -> String {
    let mut buf = [0u8; 16];
    rand::thread_rng().fill_bytes(&mut buf);
    buf.iter().map(|b| format!("{b:02x}")).collect()
}

pub fn local_ipv4_addrs() -> Vec<String> {
    let mut ips = Vec::new();
    if let Ok(ifaces) = get_if_addrs::get_if_addrs() {
        for iface in ifaces {
            if iface.is_loopback() {
                continue;
            }
            if let IpAddr::V4(v4) = iface.ip() {
                if !v4.is_link_local() {
                    ips.push(v4.to_string());
                }
            }
        }
    }
    ips.sort();
    ips.dedup();
    ips
}

pub fn now_millis() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_millis() as u64)
        .unwrap_or(0)
}

fn resolve_mic_route(selected_id: &str, devices: &[audio::AudioDeviceInfo]) -> (String, String) {
    let chosen = if selected_id.is_empty() {
        devices
            .iter()
            .find(|d| d.id == audio::NATIVE_MIC_DEVICE_ID)
            .or_else(|| devices.iter().find(|d| d.is_virtual_cable))
    } else {
        devices.iter().find(|d| d.id == selected_id)
    };
    let Some(dev) = chosen else {
        return (String::new(), String::new());
    };
    let lower = dev.name.to_ascii_lowercase();
    let capture_hint = if dev.id == audio::NATIVE_MIC_DEVICE_ID || lower.contains("desklens microphone") {
        "DeskLens Microphone".to_string()
    } else if lower.contains("cable input") {
        "CABLE Output (VB-Audio Virtual Cable)".to_string()
    } else if lower.contains("voicemeeter") {
        "VoiceMeeter Output".to_string()
    } else {
        String::new()
    };
    (dev.name.clone(), capture_hint)
}

#[cfg(test)]
mod tests {
    use super::*;
    use desklens_protocol::compute_auth_proof;
    use tempfile::tempdir;

    #[test]
    fn config_roundtrip_defaults_no_password() {
        let dir = tempdir().unwrap();
        let path = dir.path().join("DeskLens/config.json");
        let loaded_missing = HostConfig::load_from(&path);
        assert!(!loaded_missing.require_password);
        assert!(loaded_missing.minimize_to_tray);
        assert_eq!(loaded_missing.port, DEFAULT_PORT);

        let updated = HostConfig {
            host_name: "TestPC".to_string(),
            port: 9886,
            require_password: true,
            password: "cam-secret".to_string(),
            minimize_to_tray: false,
            mic_device_id: "cable-id".to_string(),
            mic_gain: 1.5,
            mic_muted: true,
        };
        updated.save_to(&path).unwrap();
        let reloaded = HostConfig::load_from(&path);
        assert_eq!(reloaded, updated);
    }

    #[tokio::test]
    async fn tcp_connect_succeeds_without_password_by_default() {
        let dir = tempdir().unwrap();
        let cfg_path = dir.path().join("cfg.json");
        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let addr = listener.local_addr().unwrap();

        let host = DeskLensHost::new(cfg_path);
        let host_srv = Arc::clone(&host);
        let srv = tokio::spawn(async move {
            let (sock, peer) = listener.accept().await.unwrap();
            let _ = host_srv.handle_client(sock, peer).await;
        });

        let client = TcpStream::connect(addr).await.unwrap();
        let (mut cr, mut cw) = client.into_split();

        let hello = FrameEnvelope::control(
            1,
            &ControlMessage::Hello {
                device_id: "dev1".to_string(),
                device_name: "Pixel".to_string(),
                model: "Pixel 9".to_string(),
                app_version: "0.1.0".to_string(),
            },
        )
        .unwrap();
        write_frame(&mut cw, &hello).await.unwrap();

        let chal = read_frame(&mut cr).await.unwrap();
        match chal.decode_control().unwrap() {
            ControlMessage::AuthChallenge {
                require_password, ..
            } => assert!(!require_password),
            other => panic!("unexpected challenge: {other:?}"),
        }

        let res = read_frame(&mut cr).await.unwrap();
        match res.decode_control().unwrap() {
            ControlMessage::AuthResult { accepted, .. } => assert!(accepted),
            other => panic!("unexpected result: {other:?}"),
        }

        drop(cw);
        drop(cr);
        srv.await.unwrap();
    }

    #[tokio::test]
    async fn tcp_connect_verifies_password_when_enabled() {
        let dir = tempdir().unwrap();
        let cfg_path = dir.path().join("cfg.json");
        HostConfig {
            host_name: "LockedPC".to_string(),
            port: 9886,
            require_password: true,
            password: "letmein".to_string(),
            minimize_to_tray: true,
            ..HostConfig::default()
        }
        .save_to(&cfg_path)
        .unwrap();

        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let addr = listener.local_addr().unwrap();

        let host = DeskLensHost::new(cfg_path);
        let host_srv = Arc::clone(&host);
        let srv = tokio::spawn(async move {
            let (sock, peer) = listener.accept().await.unwrap();
            let _ = host_srv.handle_client(sock, peer).await;
        });

        let client = TcpStream::connect(addr).await.unwrap();
        let (mut cr, mut cw) = client.into_split();

        let hello = FrameEnvelope::control(
            1,
            &ControlMessage::Hello {
                device_id: "dev2".to_string(),
                device_name: "Galaxy".to_string(),
                model: "S24".to_string(),
                app_version: "0.1.0".to_string(),
            },
        )
        .unwrap();
        write_frame(&mut cw, &hello).await.unwrap();

        let chal = read_frame(&mut cr).await.unwrap();
        let nonce_hex = match chal.decode_control().unwrap() {
            ControlMessage::AuthChallenge {
                require_password,
                nonce_hex,
                ..
            } => {
                assert!(require_password);
                nonce_hex
            }
            other => panic!("unexpected challenge: {other:?}"),
        };

        let proof_hex = compute_auth_proof("letmein", &nonce_hex);
        let auth = FrameEnvelope::control(2, &ControlMessage::AuthResponse { proof_hex }).unwrap();
        write_frame(&mut cw, &auth).await.unwrap();

        let res = read_frame(&mut cr).await.unwrap();
        match res.decode_control().unwrap() {
            ControlMessage::AuthResult { accepted, .. } => assert!(accepted),
            other => panic!("unexpected result: {other:?}"),
        }

        drop(cw);
        drop(cr);
        srv.await.unwrap();
    }

    #[tokio::test]
    async fn start_background_runs_cleanly_on_tokio_runtime() {
        let dir = tempdir().unwrap();
        let cfg_path = dir.path().join("cfg.json");
        HostConfig {
            host_name: "BgTestPC".to_string(),
            port: 0,
            require_password: false,
            password: String::new(),
            minimize_to_tray: true,
            ..HostConfig::default()
        }
        .save_to(&cfg_path)
        .unwrap();

        let host = DeskLensHost::new(cfg_path);
        host.start_background().await;
        let status = host.status().await;
        assert_eq!(status.host_name, "BgTestPC");
    }

    #[tokio::test]
    async fn video_transform_override_and_auto() {
        let dir = tempdir().unwrap();
        let host = DeskLensHost::new(dir.path().join("cfg.json"));
        assert_eq!(host.effective_rotation(90), 90);
        assert!(host.effective_mirror(true));

        let s = host.set_video_transform(Some(270), Some(false)).await;
        assert_eq!(s.rotation_override, Some(270));
        assert_eq!(s.mirror_override, Some(false));
        assert_eq!(host.effective_rotation(90), 270);
        assert!(!host.effective_mirror(true));

        let s2 = host.set_video_transform(None, None).await;
        assert_eq!(s2.rotation_override, None);
        assert_eq!(s2.mirror_override, None);
        assert_eq!(host.effective_rotation(180), 180);
    }

    #[test]
    fn resolve_mic_route_maps_virtual_cables() {
        let devs = vec![
            audio::AudioDeviceInfo {
                id: "spk".to_string(),
                name: "Speakers (Realtek)".to_string(),
                is_virtual_cable: false,
                is_default: true,
            },
            audio::AudioDeviceInfo {
                id: "vb".to_string(),
                name: "CABLE Input (VB-Audio Virtual Cable)".to_string(),
                is_virtual_cable: true,
                is_default: false,
            },
        ];
        let (out, cap) = resolve_mic_route("", &devs);
        assert_eq!(out, "CABLE Input (VB-Audio Virtual Cable)");
        assert_eq!(cap, "CABLE Output (VB-Audio Virtual Cable)");

        let (out2, cap2) = resolve_mic_route("spk", &devs);
        assert_eq!(out2, "Speakers (Realtek)");
        assert_eq!(cap2, "");

        let devs_with_native = vec![
            audio::AudioDeviceInfo {
                id: audio::NATIVE_MIC_DEVICE_ID.to_string(),
                name: "DeskLens Microphone (Native Driver)".to_string(),
                is_virtual_cable: true,
                is_default: false,
            },
            devs[1].clone(),
        ];
        let (out3, cap3) = resolve_mic_route("", &devs_with_native);
        assert_eq!(out3, "DeskLens Microphone (Native Driver)");
        assert_eq!(cap3, "DeskLens Microphone");
    }
}
