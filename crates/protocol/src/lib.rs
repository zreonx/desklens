use hmac::{Hmac, Mac};
use serde::{Deserialize, Serialize};
use sha2::Sha256;
use thiserror::Error;

pub const DEFAULT_PORT: u16 = 9886;
pub const DISCOVERY_PORT: u16 = 9887;
pub const MAGIC: [u8; 4] = *b"DLNS";
pub const PROTOCOL_VERSION: u8 = 1;
pub const HEADER_SIZE: usize = 20;
pub const MAX_PAYLOAD_BYTES: usize = 8 * 1024 * 1024;
pub const FLAG_KEYFRAME: u16 = 0x0001;
pub const FLAG_ROT_MASK: u16 = 0x0006;
pub const FLAG_MIRROR_X: u16 = 0x0008;

pub fn encode_frame_flags(is_keyframe: bool, rotation_deg: u16, mirror_x: bool) -> u16 {
    let mut flags = if is_keyframe { FLAG_KEYFRAME } else { 0 };
    let rot_bits = match rotation_deg % 360 {
        90 => 1,
        180 => 2,
        270 => 3,
        _ => 0,
    };
    flags |= (rot_bits << 1) & FLAG_ROT_MASK;
    if mirror_x {
        flags |= FLAG_MIRROR_X;
    }
    flags
}

pub fn decode_rotation_deg(flags: u16) -> u16 {
    ((flags & FLAG_ROT_MASK) >> 1) * 90
}

pub fn decode_mirror_x(flags: u16) -> bool {
    (flags & FLAG_MIRROR_X) != 0
}

type HmacSha256 = Hmac<Sha256>;

#[derive(Debug, Error)]
pub enum ProtocolError {
    #[error("invalid magic header")]
    InvalidMagic,
    #[error("unsupported protocol version: {0}")]
    UnsupportedVersion(u8),
    #[error("unknown channel id: {0}")]
    UnknownChannel(u8),
    #[error("payload too large: {0} bytes")]
    PayloadTooLarge(usize),
    #[error("buffer too short")]
    BufferTooShort,
    #[error("json error: {0}")]
    Json(#[from] serde_json::Error),
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[repr(u8)]
pub enum Channel {
    Control = 0,
    CameraVideo = 1,
    Heartbeat = 2,
    MicrophoneAudio = 3,
}

impl Channel {
    pub fn from_u8(v: u8) -> Result<Self, ProtocolError> {
        match v {
            0 => Ok(Self::Control),
            1 => Ok(Self::CameraVideo),
            2 => Ok(Self::Heartbeat),
            3 => Ok(Self::MicrophoneAudio),
            other => Err(ProtocolError::UnknownChannel(other)),
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct FrameHeader {
    pub version: u8,
    pub channel: Channel,
    pub flags: u16,
    pub seq: u32,
    pub timestamp_us: u64,
    pub payload_len: u32,
}

impl FrameHeader {
    pub fn encode(&self) -> [u8; HEADER_SIZE] {
        let mut buf = [0u8; HEADER_SIZE];
        buf[0..4].copy_from_slice(&MAGIC);
        buf[4] = self.version;
        buf[5] = self.channel as u8;
        buf[6..8].copy_from_slice(&self.flags.to_be_bytes());
        buf[8..12].copy_from_slice(&self.seq.to_be_bytes());
        buf[12..20].copy_from_slice(&self.timestamp_us.to_be_bytes());
        buf
    }

    pub fn encode_with_len(&self) -> [u8; HEADER_SIZE + 4] {
        let mut out = [0u8; HEADER_SIZE + 4];
        out[0..HEADER_SIZE].copy_from_slice(&self.encode());
        out[HEADER_SIZE..HEADER_SIZE + 4].copy_from_slice(&self.payload_len.to_be_bytes());
        out
    }

    pub fn decode_with_len(buf: &[u8]) -> Result<Self, ProtocolError> {
        if buf.len() < HEADER_SIZE + 4 {
            return Err(ProtocolError::BufferTooShort);
        }
        if buf[0..4] != MAGIC {
            return Err(ProtocolError::InvalidMagic);
        }
        let version = buf[4];
        if version != PROTOCOL_VERSION {
            return Err(ProtocolError::UnsupportedVersion(version));
        }
        let channel = Channel::from_u8(buf[5])?;
        let flags = u16::from_be_bytes([buf[6], buf[7]]);
        let seq = u32::from_be_bytes([buf[8], buf[9], buf[10], buf[11]]);
        let timestamp_us = u64::from_be_bytes([
            buf[12], buf[13], buf[14], buf[15], buf[16], buf[17], buf[18], buf[19],
        ]);
        let payload_len = u32::from_be_bytes([buf[20], buf[21], buf[22], buf[23]]);
        if payload_len as usize > MAX_PAYLOAD_BYTES {
            return Err(ProtocolError::PayloadTooLarge(payload_len as usize));
        }
        Ok(Self {
            version,
            channel,
            flags,
            seq,
            timestamp_us,
            payload_len,
        })
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct FrameEnvelope {
    pub header: FrameHeader,
    pub payload: Vec<u8>,
}

impl FrameEnvelope {
    pub fn new(channel: Channel, flags: u16, seq: u32, timestamp_us: u64, payload: Vec<u8>) -> Self {
        Self {
            header: FrameHeader {
                version: PROTOCOL_VERSION,
                channel,
                flags,
                seq,
                timestamp_us,
                payload_len: payload.len() as u32,
            },
            payload,
        }
    }

    pub fn control(seq: u32, msg: &ControlMessage) -> Result<Self, ProtocolError> {
        let bytes = serde_json::to_vec(msg)?;
        Ok(Self::new(Channel::Control, 0, seq, 0, bytes))
    }

    pub fn encode(&self) -> Result<Vec<u8>, ProtocolError> {
        if self.payload.len() > MAX_PAYLOAD_BYTES {
            return Err(ProtocolError::PayloadTooLarge(self.payload.len()));
        }
        let mut hdr = self.header;
        hdr.payload_len = self.payload.len() as u32;
        let mut out = Vec::with_capacity(HEADER_SIZE + 4 + self.payload.len());
        out.extend_from_slice(&hdr.encode_with_len());
        out.extend_from_slice(&self.payload);
        Ok(out)
    }

    pub fn decode_control(&self) -> Result<ControlMessage, ProtocolError> {
        Ok(serde_json::from_slice(&self.payload)?)
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct VideoPacket {
    pub width: u16,
    pub height: u16,
    pub nal_bytes: Vec<u8>,
}

impl VideoPacket {
    pub fn encode(&self) -> Vec<u8> {
        let mut out = Vec::with_capacity(4 + self.nal_bytes.len());
        out.extend_from_slice(&self.width.to_be_bytes());
        out.extend_from_slice(&self.height.to_be_bytes());
        out.extend_from_slice(&self.nal_bytes);
        out
    }

    pub fn decode_header(bytes: &[u8]) -> Result<(u16, u16), ProtocolError> {
        if bytes.len() < 4 {
            return Err(ProtocolError::BufferTooShort);
        }
        let width = u16::from_be_bytes([bytes[0], bytes[1]]);
        let height = u16::from_be_bytes([bytes[2], bytes[3]]);
        Ok((width, height))
    }

    pub fn decode(bytes: &[u8]) -> Result<Self, ProtocolError> {
        let (width, height) = Self::decode_header(bytes)?;
        Ok(Self {
            width,
            height,
            nal_bytes: bytes[4..].to_vec(),
        })
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct AudioPacket {
    pub sample_rate: u16,
    pub channels: u8,
    pub flags: u8,
    pub pcm_bytes: Vec<u8>,
}

impl AudioPacket {
    pub fn encode(&self) -> Vec<u8> {
        let mut out = Vec::with_capacity(4 + self.pcm_bytes.len());
        out.extend_from_slice(&self.sample_rate.to_be_bytes());
        out.push(self.channels);
        out.push(self.flags);
        out.extend_from_slice(&self.pcm_bytes);
        out
    }

    pub fn decode_header(bytes: &[u8]) -> Result<(u16, u8, u8), ProtocolError> {
        if bytes.len() < 4 {
            return Err(ProtocolError::BufferTooShort);
        }
        let sample_rate = u16::from_be_bytes([bytes[0], bytes[1]]);
        let channels = bytes[2];
        let flags = bytes[3];
        Ok((sample_rate, channels, flags))
    }

    pub fn decode(bytes: &[u8]) -> Result<Self, ProtocolError> {
        let (sample_rate, channels, flags) = Self::decode_header(bytes)?;
        Ok(Self {
            sample_rate,
            channels,
            flags,
            pcm_bytes: bytes[4..].to_vec(),
        })
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum CameraFacing {
    Back,
    Front,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
#[serde(tag = "type", rename_all = "snake_case")]
pub enum ControlMessage {
    Hello {
        device_id: String,
        device_name: String,
        model: String,
        app_version: String,
    },
    AuthChallenge {
        require_password: bool,
        nonce_hex: String,
        host_name: String,
    },
    AuthResponse {
        proof_hex: String,
    },
    AuthResult {
        accepted: bool,
        reason: String,
    },
    CameraStart {
        width: u16,
        height: u16,
        fps: u8,
        facing: CameraFacing,
    },
    CameraStop,
    CameraControl {
        width: Option<u16>,
        height: Option<u16>,
        fps: Option<u8>,
        bitrate_kbps: Option<u32>,
        facing: Option<CameraFacing>,
        torch: Option<bool>,
        request_keyframe: bool,
    },
    MicStart {
        sample_rate: u32,
        channels: u8,
    },
    MicStop,
    MicControl {
        enabled: bool,
    },
    Ping {
        sent_at_ms: u64,
    },
    Pong {
        sent_at_ms: u64,
    },
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct DiscoveryBeacon {
    pub magic: String,
    pub host_name: String,
    pub port: u16,
    pub require_password: bool,
    pub version: String,
}

pub fn compute_auth_proof(password: &str, nonce_hex: &str) -> String {
    let mut mac = HmacSha256::new_from_slice(password.as_bytes())
        .expect("HMAC accepts keys of any length");
    mac.update(nonce_hex.as_bytes());
    hex::encode(mac.finalize().into_bytes())
}

pub fn verify_auth_proof(password: &str, nonce_hex: &str, proof_hex: &str) -> bool {
    let Ok(provided) = hex::decode(proof_hex.trim()) else {
        return false;
    };
    let mut mac = HmacSha256::new_from_slice(password.as_bytes())
        .expect("HMAC accepts keys of any length");
    mac.update(nonce_hex.as_bytes());
    mac.verify_slice(&provided).is_ok()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn frame_envelope_roundtrip() {
        let msg = ControlMessage::CameraStart {
            width: 1280,
            height: 720,
            fps: 30,
            facing: CameraFacing::Back,
        };
        let env = FrameEnvelope::control(42, &msg).unwrap();
        let encoded = env.encode().unwrap();
        let hdr = FrameHeader::decode_with_len(&encoded[..HEADER_SIZE + 4]).unwrap();
        assert_eq!(hdr.seq, 42);
        assert_eq!(hdr.channel, Channel::Control);
        assert_eq!(hdr.payload_len as usize, env.payload.len());

        let decoded_env = FrameEnvelope {
            header: hdr,
            payload: encoded[HEADER_SIZE + 4..].to_vec(),
        };
        assert_eq!(decoded_env.decode_control().unwrap(), msg);
    }

    #[test]
    fn video_packet_roundtrip() {
        let pkt = VideoPacket {
            width: 848,
            height: 480,
            nal_bytes: vec![0, 0, 0, 1, 0x65, 0x88, 0x99],
        };
        let bytes = pkt.encode();
        let decoded = VideoPacket::decode(&bytes).unwrap();
        assert_eq!(decoded, pkt);
    }

    #[test]
    fn auth_proof_hmac_verification() {
        let nonce = "a1b2c3d4e5f60718";
        let proof = compute_auth_proof("secret-pass", nonce);
        assert!(verify_auth_proof("secret-pass", nonce, &proof));
        assert!(!verify_auth_proof("wrong-pass", nonce, &proof));
        assert!(!verify_auth_proof("secret-pass", "different", &proof));
        assert!(!verify_auth_proof("secret-pass", nonce, "not-hex"));
    }

    #[test]
    fn frame_flags_rotation_and_mirror_roundtrip() {
        for &(key, rot, mirror) in &[
            (true, 0, false),
            (false, 90, true),
            (true, 180, true),
            (false, 270, false),
        ] {
            let flags = encode_frame_flags(key, rot, mirror);
            assert_eq!((flags & FLAG_KEYFRAME) != 0, key);
            assert_eq!(decode_rotation_deg(flags), rot);
            assert_eq!(decode_mirror_x(flags), mirror);
        }
    }

    #[test]
    fn audio_packet_and_header_roundtrip() {
        let pkt = AudioPacket {
            sample_rate: 48000,
            channels: 1,
            flags: 0,
            pcm_bytes: vec![1, 2, 3, 4, 5, 6],
        };
        let bytes = pkt.encode();
        assert_eq!(AudioPacket::decode_header(&bytes).unwrap(), (48000, 1, 0));
        assert_eq!(AudioPacket::decode(&bytes).unwrap(), pkt);
    }

    #[test]
    fn video_packet_decode_header_matches() {
        let pkt = VideoPacket {
            width: 640,
            height: 480,
            nal_bytes: vec![0, 0, 0, 1, 0x65],
        };
        let bytes = pkt.encode();
        assert_eq!(VideoPacket::decode_header(&bytes).unwrap(), (640, 480));
    }

    #[test]
    fn mic_control_roundtrip() {
        let msg = ControlMessage::MicControl { enabled: true };
        let env = FrameEnvelope::control(7, &msg).unwrap();
        assert_eq!(env.decode_control().unwrap(), msg);
    }
}
