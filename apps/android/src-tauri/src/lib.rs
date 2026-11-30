use desklens_protocol::{DEFAULT_PORT, DISCOVERY_PORT, DiscoveryBeacon};
use serde::Serialize;
use std::collections::BTreeMap;
use std::net::SocketAddr;
use tokio::net::{TcpStream, UdpSocket};
use tokio::time::{Duration, Instant, timeout};

#[derive(Debug, Clone, Serialize)]
pub struct DiscoveredHost {
    pub host_name: String,
    pub ip: String,
    pub port: u16,
    pub require_password: bool,
    pub via_usb: bool,
}

#[tauri::command]
async fn discover_hosts() -> Vec<DiscoveredHost> {
    let mut found: BTreeMap<String, DiscoveredHost> = BTreeMap::new();

    // Check ADB reverse USB tunnel on 127.0.0.1:9886
    let usb_addr: SocketAddr = ([127, 0, 0, 1], DEFAULT_PORT).into();
    if let Ok(Ok(_stream)) = timeout(Duration::from_millis(160), TcpStream::connect(usb_addr)).await {
        found.insert(
            format!("127.0.0.1:{DEFAULT_PORT}"),
            DiscoveredHost {
                host_name: "USB Connected PC".to_string(),
                ip: "127.0.0.1".to_string(),
                port: DEFAULT_PORT,
                require_password: false,
                via_usb: true,
            },
        );
    }

    // Listen briefly for UDP LAN broadcast beacons on 9887
    if let Ok(sock) = UdpSocket::bind(("0.0.0.0", DISCOVERY_PORT)).await {
        let deadline = Instant::now() + Duration::from_millis(900);
        let mut buf = [0u8; 2048];
        loop {
            let rem = deadline.saturating_duration_since(Instant::now());
            if rem.is_zero() {
                break;
            }
            match timeout(rem, sock.recv_from(&mut buf)).await {
                Ok(Ok((len, src))) => {
                    if let Ok(beacon) = serde_json::from_slice::<DiscoveryBeacon>(&buf[..len]) {
                        if beacon.magic == "DLNS" {
                            let ip = src.ip().to_string();
                            let key = format!("{ip}:{}", beacon.port);
                            found.insert(
                                key,
                                DiscoveredHost {
                                    host_name: beacon.host_name,
                                    ip,
                                    port: beacon.port,
                                    require_password: beacon.require_password,
                                    via_usb: false,
                                },
                            );
                        }
                    }
                }
                _ => break,
            }
        }
    }

    found.into_values().collect()
}

#[tauri::command]
fn compute_auth_proof(password: String, nonce_hex: String) -> String {
    desklens_protocol::compute_auth_proof(&password, &nonce_hex)
}

#[cfg_attr(mobile, tauri::mobile_entry_point)]
pub fn run() {
    tauri::Builder::default()
        .invoke_handler(tauri::generate_handler![discover_hosts, compute_auth_proof])
        .run(tauri::generate_context!())
        .expect("error while running DeskLens Android");
}
