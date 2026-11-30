const { invoke } = window.__TAURI__.core;

const el = (id) => document.getElementById(id);

const PRESETS = [
  { label: "480p", w: 848, h: 480 },
  { label: "720p", w: 1280, h: 720 },
  { label: "1080p", w: 1920, h: 1080 },
];

const ROTATIONS = [
  { id: "auto", label: "Auto" },
  { id: "0", label: "0°" },
  { id: "90", label: "90°" },
  { id: "180", label: "180°" },
  { id: "270", label: "270°" },
];

let selectedW = 1280;
let selectedH = 720;
let selectedFps = 30;
let rotationMode = "auto";
let activeStreamRotDeg = 90;
let facing = "back";
let torchOn = false;
let hudHidden = false;
let pendingChallenge = null;

function bridge() {
  return window.DeskLensNative || null;
}

function showMsg(msg) {
  const node = el("statusMsg");
  if (!msg) {
    node.classList.add("hidden");
    return;
  }
  node.textContent = msg;
  node.classList.remove("hidden");
}

function escapeHtml(s) {
  return String(s).replace(/[&<>"']/g, (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" }[c]));
}

function updateSummary() {
  const p = PRESETS.find((x) => x.w === selectedW && x.h === selectedH);
  const resLabel = p ? p.label : `${selectedW}x${selectedH}`;
  const rotObj = ROTATIONS.find((r) => r.id === rotationMode) || ROTATIONS[0];
  const isPortrait = activeStreamRotDeg === 90 || activeStreamRotDeg === 270;
  const orientWord = isPortrait ? "Portrait" : "Landscape";

  el("presetSummary").textContent = `${resLabel} · ${selectedFps} FPS · ${rotObj.label}`;
  el("liveTitle").textContent = `Live · ${orientWord}`;
  el("liveSub").textContent = `${resLabel} · ${selectedFps} FPS · ${rotObj.label} (${activeStreamRotDeg}°)`;
  el("rotBtnLabel").textContent = rotObj.label;
  el("resBtnLabel").textContent = resLabel;
  el("rotCycleBtn").classList.toggle("active", rotationMode !== "auto");
  el("torchBtn").classList.toggle("active", torchOn);
}

function setLiveMode(active) {
  document.body.classList.toggle("live-mode", active);
  el("homeView").classList.toggle("hidden", active);
  el("liveView").classList.toggle("hidden", !active);
  if (active) {
    hudHidden = false;
    el("hudTop").classList.remove("hud-hidden");
    el("hudBottom").classList.remove("hud-hidden");
    el("pwdModal").classList.add("hidden");
    showMsg("");
    updateSummary();
  }
}

async function scanHosts() {
  el("scanState").textContent = "Scanning…";
  try {
    const hosts = await invoke("discover_hosts");
    const list = el("hostList");
    list.innerHTML = "";
    if (!hosts || hosts.length === 0) {
      list.innerHTML = `
        <div class="empty-card">
          <p class="empty-title">No PC found yet</p>
          <p class="caption">Keep DeskLens open on your PC (same Wi-Fi or USB cable).</p>
        </div>
      `;
    } else {
      for (const h of hosts) {
        const btn = document.createElement("button");
        btn.type = "button";
        btn.className = "host-item";
        btn.innerHTML = `
          <div class="host-meta">
            <span class="host-name">${escapeHtml(h.host_name)}</span>
            <span class="caption">${escapeHtml(h.ip)}:${h.port}${h.require_password ? " · Password" : ""}</span>
          </div>
          <span class="host-tag">${h.via_usb ? "USB" : "Wi-Fi"}</span>
        `;
        btn.addEventListener("click", () => startConnect(h.ip, h.port));
        list.appendChild(btn);
      }
    }
    el("scanState").textContent = hosts && hosts.length > 0 ? "Tap to connect" : "Idle";
  } catch (err) {
    el("scanState").textContent = "Tap refresh";
  }
}

function startConnect(ip, port = 9886) {
  showMsg("");
  const b = bridge();
  if (!b) {
    showMsg("Camera bridge is unavailable.");
    return;
  }
  b.setRotationMode(rotationMode);
  b.connect(ip, port, selectedW, selectedH, selectedFps, facing);
}

window.__onDeskLensEvent = async (ev) => {
  if (!ev || !ev.type) return;
  if (ev.type === "auth_required") {
    pendingChallenge = ev;
    el("pwdHostTitle").textContent = `Unlock ${ev.host_name || "PC"}`;
    el("pwdInput").value = "";
    el("pwdError").classList.add("hidden");
    el("pwdModal").classList.remove("hidden");
    el("pwdInput").focus();
  } else if (ev.type === "connected") {
    pendingChallenge = null;
    setLiveMode(true);
  } else if (ev.type === "disconnected") {
    pendingChallenge = null;
    torchOn = false;
    setLiveMode(false);
    if (ev.reason && ev.reason !== "Disconnected by user") {
      showMsg(ev.reason);
    }
  } else if (ev.type === "error") {
    if (!el("pwdModal").classList.contains("hidden")) {
      el("pwdError").textContent = ev.message || "Authentication failed";
      el("pwdError").classList.remove("hidden");
    } else {
      setLiveMode(false);
      showMsg(ev.message || "Connection failed");
    }
  } else if (ev.type === "rotation_state") {
    if (ev.mode) rotationMode = ev.mode;
    if (typeof ev.stream_rot_deg === "number") activeStreamRotDeg = ev.stream_rot_deg;
    document.querySelectorAll("[data-rot]").forEach((b) => {
      b.classList.toggle("active", b.dataset.rot === rotationMode);
    });
    updateSummary();
  } else if (ev.type === "remote_control") {
    if (ev.width && ev.height) {
      selectedW = ev.width;
      selectedH = ev.height;
    }
    if (ev.fps) selectedFps = ev.fps;
    if (ev.facing) facing = ev.facing;
    if (typeof ev.torch === "boolean") torchOn = ev.torch;
    updateSummary();
  }
};

document.querySelectorAll("[data-res]").forEach((btn) => {
  btn.addEventListener("click", () => {
    document.querySelectorAll("[data-res]").forEach((b) => b.classList.remove("active"));
    btn.classList.add("active");
    const [w, h] = btn.dataset.res.split("x").map(Number);
    selectedW = w;
    selectedH = h;
    updateSummary();
  });
});

document.querySelectorAll("[data-fps]").forEach((btn) => {
  btn.addEventListener("click", () => {
    document.querySelectorAll("[data-fps]").forEach((b) => b.classList.remove("active"));
    btn.classList.add("active");
    selectedFps = Number(btn.dataset.fps);
    updateSummary();
  });
});

document.querySelectorAll("[data-rot]").forEach((btn) => {
  btn.addEventListener("click", () => {
    document.querySelectorAll("[data-rot]").forEach((b) => b.classList.remove("active"));
    btn.classList.add("active");
    rotationMode = btn.dataset.rot;
    if (bridge()) bridge().setRotationMode(rotationMode);
    updateSummary();
  });
});

el("refreshBtn").addEventListener("click", scanHosts);

el("manualConnectBtn").addEventListener("click", () => {
  const raw = el("manualIp").value.trim();
  if (!raw) {
    showMsg("Enter PC IP address first.");
    return;
  }
  const [ip, portStr] = raw.split(":");
  startConnect(ip, portStr ? Number(portStr) : 9886);
});

el("pwdCancelBtn").addEventListener("click", () => {
  el("pwdModal").classList.add("hidden");
  pendingChallenge = null;
  if (bridge()) bridge().disconnect();
});

el("pwdSubmitBtn").addEventListener("click", async () => {
  if (!pendingChallenge || !bridge()) return;
  const pwd = el("pwdInput").value;
  try {
    const proofHex = await invoke("compute_auth_proof", {
      password: pwd,
      nonceHex: pendingChallenge.nonce_hex,
    });
    bridge().submitPasswordProof(proofHex);
  } catch (err) {
    el("pwdError").textContent = String(err);
    el("pwdError").classList.remove("hidden");
  }
});

el("disconnectBtn").addEventListener("click", () => {
  if (bridge()) bridge().disconnect();
});

el("flipBtn").addEventListener("click", () => {
  facing = facing === "back" ? "front" : "back";
  if (facing === "front") torchOn = false;
  if (bridge()) bridge().switchCamera(facing);
  updateSummary();
});

el("rotCycleBtn").addEventListener("click", () => {
  const idx = ROTATIONS.findIndex((r) => r.id === rotationMode);
  const next = ROTATIONS[(idx + 1) % ROTATIONS.length];
  rotationMode = next.id;
  document.querySelectorAll("[data-rot]").forEach((b) => {
    b.classList.toggle("active", b.dataset.rot === rotationMode);
  });
  if (bridge()) bridge().setRotationMode(rotationMode);
  updateSummary();
});

el("resCycleBtn").addEventListener("click", () => {
  const idx = PRESETS.findIndex((p) => p.w === selectedW && p.h === selectedH);
  const next = PRESETS[(idx + 1) % PRESETS.length];
  selectedW = next.w;
  selectedH = next.h;
  if (bridge()) bridge().setResolution(selectedW, selectedH, selectedFps);
  updateSummary();
});

el("torchBtn").addEventListener("click", () => {
  if (facing === "front") return;
  torchOn = !torchOn;
  if (bridge()) bridge().setTorch(torchOn);
  updateSummary();
});

function setHudHidden(hidden) {
  hudHidden = hidden;
  el("hudTop").classList.toggle("hud-hidden", hidden);
  el("hudBottom").classList.toggle("hud-hidden", hidden);
}

el("hideHudBtn").addEventListener("click", () => {
  setHudHidden(true);
});

el("tapStage").addEventListener("click", () => {
  if (hudHidden) {
    setHudHidden(false);
  }
});

updateSummary();
scanHosts();
setInterval(() => {
  if (!document.body.classList.contains("live-mode")) {
    scanHosts();
  }
}, 4000);
