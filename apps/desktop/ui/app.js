const { invoke } = window.__TAURI__.core;
const { listen } = window.__TAURI__.event;

let currentStatus = null;
let dirtyPassword = false;
let dirtyGain = false;
let lastAudioDevicesSig = "";

const el = (id) => document.getElementById(id);

function applyStatus(s) {
  currentStatus = s;

  // Virtual camera status pill
  const vcamBadge = el("vcamBadge");
  const registerBtn = el("registerBtn");
  if (s.vcam_os_active) {
    vcamBadge.textContent = "DeskLens Camera Ready";
    vcamBadge.className = "pill pill-ok";
    registerBtn.classList.add("hidden");
  } else if (s.vcam_registered) {
    vcamBadge.textContent = "Camera Standby";
    vcamBadge.className = "pill pill-warn";
    registerBtn.classList.add("hidden");
  } else {
    vcamBadge.textContent = "Driver Not Registered";
    vcamBadge.className = "pill pill-warn";
    registerBtn.classList.remove("hidden");
  }

  // Connection details
  const streamPill = el("streamStatePill");
  const emptyState = el("emptyState");
  const liveState = el("liveState");
  const controlsGroup = el("controlsGroup");
  const remoteHint = el("remoteHint");

  if (s.connected) {
    streamPill.textContent = "Live";
    streamPill.className = "pill pill-ok";
    emptyState.classList.add("hidden");
    liveState.classList.remove("hidden");
    controlsGroup.classList.remove("disabled");
    remoteHint.textContent = "Synced live to phone";

    el("deviceName").textContent = s.device_name || "Android Phone";
    el("deviceModel").textContent = s.device_model || "";
    el("transportBadge").textContent = s.transport || "LAN";
    el("metricRes").textContent = s.width && s.height ? `${s.width}×${s.height}` : "Starting…";
    el("metricFps").textContent = (s.fps || 0).toFixed(1);
    el("metricBitrate").textContent = `${s.bitrate_kbps || 0} kbps`;
    el("metricDecode").textContent = `${(s.decode_ms || 0).toFixed(1)} ms`;
    el("metricDropped").textContent = String(s.frames_dropped || 0);
  } else {
    streamPill.textContent = "Waiting for phone";
    streamPill.className = "pill pill-muted";
    emptyState.classList.remove("hidden");
    liveState.classList.add("hidden");
    controlsGroup.classList.add("disabled");
    remoteHint.textContent = "Connect phone to adjust";

    el("pcName").textContent = s.host_name || "DeskLens PC";
    el("lanIps").textContent =
      s.lan_ips && s.lan_ips.length > 0
        ? s.lan_ips.map((ip) => `${ip}:${s.port}`).join(", ")
        : `Port ${s.port}`;
    el("usbStatus").textContent = s.usb_device_ready
      ? "Phone detected (ready)"
      : "Plug in USB w/ Debugging";
  }

  // Error banner
  const errBanner = el("errorBanner");
  if (s.last_error) {
    errBanner.textContent = s.last_error;
    errBanner.classList.remove("hidden");
  } else {
    errBanner.classList.add("hidden");
  }

  // Highlight active remote presets (match by short-side bucket so 640x480 / 720x480 / 848x480 all match 480p)
  const w = Number(s.width || 0);
  const h = Number(s.height || 0);
  const shortSide = Math.min(w, h);
  const resBucket = shortSide <= 0
    ? ""
    : shortSide <= 540
      ? "848x480"
      : shortSide <= 800
        ? "1280x720"
        : "1920x1080";
  document.querySelectorAll("[data-res]").forEach((btn) => {
    btn.classList.toggle("active", btn.dataset.res === resBucket);
  });
  document.querySelectorAll("[data-fps]").forEach((btn) => {
    btn.classList.toggle("active", Number(btn.dataset.fps) === Number(s.target_fps));
  });
  const activeRotKey = s.rotation_override === null || s.rotation_override === undefined
    ? "auto"
    : String(s.rotation_override);
  document.querySelectorAll("[data-rot]").forEach((btn) => {
    btn.classList.toggle("active", btn.dataset.rot === activeRotKey);
  });
  el("activeRotVal").textContent = `${s.active_rotation_deg || 0}°`;
  el("facingVal").textContent = s.facing === "front" ? "Front" : "Back";
  el("mirrorVal").textContent =
    s.mirror_override === true ? "On" : s.mirror_override === false ? "Off" : "Auto";
  el("torchVal").textContent = s.torch ? "On" : "Off";

  el("mirrorBtn").classList.toggle("active", s.mirror_override === true);
  el("torchBtn").classList.toggle("active", Boolean(s.torch));
  el("torchBtn").classList.toggle("is-disabled", s.facing === "front");

  // Security & Tray toggles
  const toggle = el("requirePwdToggle");
  const trayToggle = el("trayToggle");
  const pwdWrap = el("passwordWrap");
  trayToggle.checked = s.minimize_to_tray !== false;
  if (!dirtyPassword) {
    toggle.checked = Boolean(s.require_password);
    el("passwordInput").value = s.password || "";
  }
  pwdWrap.classList.toggle("hidden", !toggle.checked);

  el("decoderInfo").textContent = s.vcam_decoder
    ? `Decoder: ${s.vcam_decoder}`
    : s.vcam_note || "";

  // Phone Microphone state & devices
  const micActive = Boolean(s.mic_active);
  const micMuted = Boolean(s.mic_muted);
  const micToggleBtn = el("micToggleBtn");
  const micMuteBtn = el("micMuteBtn");
  const micStatusMeta = el("micStatusMeta");
  const micLevelFill = el("micLevelFill");
  const micLevelPct = el("micLevelPct");
  const micGainSlider = el("micGainSlider");
  const micGainVal = el("micGainVal");
  const micSelect = el("micDeviceSelect");
  const micRouteInfo = el("micRouteInfo");
  const micHint = el("micHint");

  micToggleBtn.disabled = !s.connected;
  micToggleBtn.classList.toggle("active", micActive);
  el("micToggleLabel").textContent = micActive ? "Mic: On" : "Mic: Off";
  micMuteBtn.classList.toggle("active", micMuted);
  micMuteBtn.textContent = micMuted ? "Muted" : "Mute";

  const lvl = micActive && !micMuted ? Number(s.mic_level || 0) : 0;
  micLevelFill.style.width = `${lvl}%`;
  micLevelPct.textContent = `${lvl}%`;

  if (!dirtyGain) {
    const gainPct = Math.round(Number(s.mic_gain ?? 1.0) * 100);
    micGainSlider.value = String(gainPct);
    micGainVal.textContent = `${gainPct}%`;
  }

  const srKhz = s.mic_sample_rate ? `${(s.mic_sample_rate / 1000).toFixed(0)} kHz` : "48 kHz";
  const chLabel = s.mic_channels === 2 ? "Stereo" : "Mono";
  const kbpsPart = s.mic_bitrate_kbps ? ` · ${s.mic_bitrate_kbps} kbps` : "";
  micStatusMeta.textContent = !s.connected
    ? "Off"
    : micActive
      ? (micMuted ? `Muted · ${srKhz}` : `Live · ${srKhz} ${chLabel}${kbpsPart}`)
      : "Standby";

  const devs = Array.isArray(s.audio_devices) ? s.audio_devices : [];
  const hasNative = devs.some((d) => d.id === "__desklens_native_mic__");
  const sig = devs.map((d) => `${d.id}|${d.name}|${d.is_virtual_cable}`).join(";;");
  if (sig !== lastAudioDevicesSig) {
    lastAudioDevicesSig = sig;
    const hasCable = devs.some((d) => d.is_virtual_cable);
    micSelect.innerHTML = "";
    const autoOpt = document.createElement("option");
    autoOpt.value = "";
    autoOpt.textContent = hasNative
      ? "Auto (DeskLens Microphone)"
      : hasCable
        ? "Auto (Virtual Audio Cable)"
        : "Auto (No virtual mic detected)";
    micSelect.appendChild(autoOpt);
    for (const d of devs) {
      const opt = document.createElement("option");
      opt.value = d.id;
      const needsTag = d.is_virtual_cable && !/virtual|cable|native/i.test(d.name);
      opt.textContent = needsTag ? `${d.name} (Virtual Cable)` : d.name;
      micSelect.appendChild(opt);
    }
  }
  const desiredDev = s.mic_device_id || "";
  if (micSelect.value !== desiredDev) {
    micSelect.value = desiredDev;
  }

  if (s.mic_capture_hint) {
    micRouteInfo.textContent = `App input: Select "${s.mic_capture_hint}" in Discord, OBS, or Zoom.`;
    micRouteInfo.classList.remove("hidden");
  } else if (s.mic_output_device_name) {
    micRouteInfo.textContent = `Output: ${s.mic_output_device_name}`;
    micRouteInfo.classList.remove("hidden");
  } else {
    micRouteInfo.textContent = "";
    micRouteInfo.classList.add("hidden");
  }

  if (s.mic_error) {
    micHint.textContent = s.mic_error;
    micHint.classList.add("is-error");
  } else {
    micHint.classList.remove("is-error");
    const hasCable = devs.some((d) => d.is_virtual_cable);
    if (s.mic_native_driver_active || hasNative) {
      micHint.textContent =
        "Standalone DeskLens Microphone driver detected; 48 kHz PCM audio streams directly into Windows capture apps.";
    } else if (hasCable) {
      micHint.textContent =
        "Native kernel driver not installed; DeskLens falls back cleanly by streaming 48 kHz PCM into your Virtual Audio Cable.";
    } else {
      micHint.textContent =
        "Install the WHQL-signed DeskLens Virtual Mic driver (or VB-Audio Virtual Cable / pick an output device) to route phone audio.";
    }
  }
}

async function saveSecurity(requirePassword, password, minimizeToTray) {
  el("saveState").textContent = "Saving…";
  try {
    const updated = await invoke("update_config", {
      args: {
        require_password: requirePassword,
        password,
        minimize_to_tray: minimizeToTray,
      },
    });
    dirtyPassword = false;
    el("saveState").textContent = "Saved";
    setTimeout(() => {
      if (el("saveState").textContent === "Saved") el("saveState").textContent = "";
    }, 1500);
    applyStatus(updated);
  } catch (err) {
    el("saveState").textContent = String(err);
  }
}

el("registerBtn").addEventListener("click", async () => {
  el("registerBtn").disabled = true;
  el("registerBtn").textContent = "Registering…";
  try {
    const s = await invoke("register_vcam");
    applyStatus(s);
  } catch (err) {
    el("errorBanner").textContent = String(err);
    el("errorBanner").classList.remove("hidden");
  } finally {
    el("registerBtn").disabled = false;
    el("registerBtn").textContent = "Register Driver";
  }
});

el("disconnectBtn").addEventListener("click", async () => {
  await invoke("disconnect_client");
});

document.querySelectorAll("[data-res]").forEach((btn) => {
  btn.addEventListener("click", async () => {
    const [w, h] = btn.dataset.res.split("x").map(Number);
    await invoke("send_camera_control", {
      args: { width: w, height: h, request_keyframe: true },
    });
  });
});

document.querySelectorAll("[data-fps]").forEach((btn) => {
  btn.addEventListener("click", async () => {
    const fps = Number(btn.dataset.fps);
    await invoke("send_camera_control", {
      args: { fps, request_keyframe: true },
    });
  });
});

document.querySelectorAll("[data-rot]").forEach((btn) => {
  btn.addEventListener("click", async () => {
    const val = btn.dataset.rot === "auto" ? null : Number(btn.dataset.rot);
    const mirror = currentStatus ? currentStatus.mirror_override ?? null : null;
    const s = await invoke("set_video_transform", {
      args: { rotation_override: val, mirror_override: mirror },
    });
    applyStatus(s);
  });
});

el("mirrorBtn").addEventListener("click", async () => {
  const cur = currentStatus ? currentStatus.mirror_override : null;
  const next = cur === null || cur === undefined ? true : cur === true ? false : null;
  const rot = currentStatus ? currentStatus.rotation_override ?? null : null;
  const s = await invoke("set_video_transform", {
    args: { rotation_override: rot, mirror_override: next },
  });
  applyStatus(s);
});

el("flipBtn").addEventListener("click", async () => {
  const next = currentStatus && currentStatus.facing === "front" ? "back" : "front";
  await invoke("send_camera_control", {
    args: { facing: next, request_keyframe: true },
  });
});

el("torchBtn").addEventListener("click", async () => {
  if (currentStatus && currentStatus.facing === "front") return;
  const next = !(currentStatus && currentStatus.torch);
  await invoke("send_camera_control", {
    args: { torch: next },
  });
});

el("hideTrayBtn").addEventListener("click", async () => {
  await invoke("hide_to_tray");
});

el("trayToggle").addEventListener("change", async (e) => {
  await saveSecurity(
    el("requirePwdToggle").checked,
    el("passwordInput").value,
    e.target.checked
  );
});

el("requirePwdToggle").addEventListener("change", async (e) => {
  const enabled = e.target.checked;
  el("passwordWrap").classList.toggle("hidden", !enabled);
  if (!enabled) {
    dirtyPassword = false;
    await saveSecurity(false, el("passwordInput").value, el("trayToggle").checked);
  } else {
    dirtyPassword = true;
    el("passwordInput").focus();
  }
});

el("passwordInput").addEventListener("input", () => {
  dirtyPassword = true;
});

el("passwordInput").addEventListener("keydown", async (e) => {
  if (e.key === "Enter") {
    e.preventDefault();
    await saveSecurity(
      el("requirePwdToggle").checked,
      el("passwordInput").value,
      el("trayToggle").checked
    );
  }
});

el("savePwdBtn").addEventListener("click", async () => {
  await saveSecurity(
    el("requirePwdToggle").checked,
    el("passwordInput").value,
    el("trayToggle").checked
  );
});

el("micToggleBtn").addEventListener("click", async () => {
  if (!currentStatus || !currentStatus.connected) return;
  const next = !currentStatus.mic_active;
  try {
    await invoke("set_mic_control", { args: { enabled: next } });
  } catch (err) {
    el("micHint").textContent = String(err);
    el("micHint").classList.add("is-error");
  }
});

async function saveMicSettings(deviceId, muted, gain) {
  try {
    const updated = await invoke("set_mic_settings", {
      args: { device_id: deviceId, muted, gain },
    });
    applyStatus(updated);
  } catch (err) {
    el("micHint").textContent = String(err);
    el("micHint").classList.add("is-error");
  }
}

el("micMuteBtn").addEventListener("click", async () => {
  const curMuted = Boolean(currentStatus && currentStatus.mic_muted);
  const devId = el("micDeviceSelect").value || "";
  const gain = currentStatus && typeof currentStatus.mic_gain === "number" ? currentStatus.mic_gain : 1.0;
  await saveMicSettings(devId, !curMuted, gain);
});

el("micDeviceSelect").addEventListener("change", async () => {
  const curMuted = Boolean(currentStatus && currentStatus.mic_muted);
  const devId = el("micDeviceSelect").value || "";
  const gain = Number(el("micGainSlider").value) / 100.0;
  await saveMicSettings(devId, curMuted, gain);
});

el("micGainSlider").addEventListener("input", () => {
  dirtyGain = true;
  el("micGainVal").textContent = `${el("micGainSlider").value}%`;
});

el("micGainSlider").addEventListener("change", async () => {
  dirtyGain = false;
  const curMuted = Boolean(currentStatus && currentStatus.mic_muted);
  const devId = el("micDeviceSelect").value || "";
  const gain = Number(el("micGainSlider").value) / 100.0;
  await saveMicSettings(devId, curMuted, gain);
});

async function bootstrap() {
  await listen("desklens://status", (event) => {
    applyStatus(event.payload);
  });
  const initial = await invoke("get_status");
  applyStatus(initial);
}

bootstrap().catch((err) => {
  el("errorBanner").textContent = `Startup error: ${err}`;
  el("errorBanner").classList.remove("hidden");
});
