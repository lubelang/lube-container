// app.js - Lube Container Live WebSocket UI & RPC Controller
(() => {
  const $ = (sel) => document.querySelector(sel);
  const $$ = (sel) => Array.from(document.querySelectorAll(sel));

  let state = {
    version: "0.1.0",
    homeDir: "~/.lcontainer",
    host: {},
    hypervisor: {},
    prefs: { theme: "obsidian" },
    presets: [],
    containers: [],
    images: [],
    snapshots: [],
    portForwards: [],
    selectedId: ""
  };
  let selectedPresetId = "win11-arm64-pro";
  let ws = null;
  let rpcSeq = 0;
  const pendingRpc = new Map();
  let cssReloadSeq = 0;
  let lastDetailSig = "";
  const prevVmState = new Map();
  const isoDraftById = new Map();

  function toast(msg, kind = "ok") {
    const el = document.createElement("div");
    el.className = `toast toast-${kind}`;
    el.textContent = msg;
    $("#toast-host").appendChild(el);
    setTimeout(() => el.remove(), 4200);
  }

  function fmtBytes(b) {
    const n = Number(b || 0);
    if (n < 1024) return `${n} B`;
    if (n < 1048576) return `${(n / 1024).toFixed(1)} KB`;
    if (n < 1073741824) return `${(n / 1048576).toFixed(1)} MB`;
    return `${(n / 1073741824).toFixed(2)} GB`;
  }

  function esc(s) {
    return String(s ?? "")
      .replace(/&/g, "&amp;")
      .replace(/</g, "&lt;")
      .replace(/>/g, "&gt;")
      .replace(/"/g, "&quot;");
  }

  function postMacMsg(payload) {
    try {
      if (window.webkit && window.webkit.messageHandlers && window.webkit.messageHandlers.lcontainer) {
        window.webkit.messageHandlers.lcontainer.postMessage(payload);
      }
    } catch (_) {}
  }

  function reportTitlebarRects() {
    const tb = $("#titlebar");
    if (!tb) return;
    const h = Math.round(tb.getBoundingClientRect().height || 36);
    const rects = $$(".tb-ctrl")
      .map((el) => {
        const r = el.getBoundingClientRect();
        return `${Math.round(r.left)},${Math.round(r.right)}`;
      })
      .join(";");
    postMacMsg(`__lcontainer_tb:1|0|${h}|${rects}`);
  }

  async function rpc(method, params = {}) {
    if (ws && ws.readyState === WebSocket.OPEN) {
      const id = `r_${++rpcSeq}`;
      return new Promise((resolve, reject) => {
        const timer = setTimeout(() => {
          pendingRpc.delete(id);
          reject(new Error(`RPC timeout: ${method}`));
        }, 30000);
        pendingRpc.set(id, { resolve, reject, timer });
        ws.send(JSON.stringify({ id, method, params }));
      });
    }
    const resp = await fetch("/__lc/rpc", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ method, params })
    });
    return await resp.json();
  }

  function switchTab(tab) {
    $$(".nav-item").forEach((b) => b.classList.toggle("active", b.dataset.tab === tab));
    $$(".tab-pane").forEach((p) => p.classList.toggle("active", p.id === `tab-${tab}`));
    if (tab === "console") pollSerialLogs();
    reportTitlebarRects();
  }

  function getSelectedContainer() {
    if (!state.containers || state.containers.length === 0) return null;
    return state.containers.find((c) => c.id === state.selectedId) || state.containers[0];
  }

  function stateBadgeClass(st) {
    if (st === "running") return "pill-ok";
    if (st === "paused" || st === "starting") return "pill-warn";
    return "pill-muted";
  }

  function applyTheme(theme) {
    document.body.classList.toggle("theme-light", theme === "light");
    document.body.classList.toggle("theme-obsidian", theme !== "light");
  }

  function renderHostBar() {
    const h = state.host || {};
    const hv = state.hypervisor || {};
    const memGB = h.memoryBytes ? (h.memoryBytes / 1073741824).toFixed(0) : "?";
    const freeGB = h.diskFreeBytes ? (h.diskFreeBytes / 1073741824).toFixed(1) : "?";
    $("#hv-pill").textContent = hv.backend || (h.os === "macos" ? "Apple VZ" : "KVM");
    $("#tb-host-summary").textContent = `${h.os || "host"} ${h.arch || ""} · ${h.cpus || 0} vCPUs · ${memGB} GB RAM · ${freeGB} GB free`;
    $("#host-os-arch").textContent = `${h.os || "-"} / ${h.arch || "-"}`;
    $("#host-cpu-ram").textContent = `${h.cpus || 0}C / ${memGB} GB`;
    $("#host-disk-free").textContent = `${freeGB} GB`;
    $("#host-nested").textContent = hv.nestedVirtSupported ? "Supported" : "Off";
    $("#host-pf-count").textContent = String((state.portForwards || []).length);
    $("#home-path").textContent = state.homeDir || "~/.lcontainer";
    $("#ver-tag").textContent = `v${state.version || "0.1.0"}`;
    $("#nav-ct-count").textContent = String((state.containers || []).length);
    $("#nav-img-count").textContent = String((state.images || []).length);
    const maxCpus = Math.max(2, Number(h.cpus || 10));
    const cpuSlider = $("#f-cpus");
    if (cpuSlider) cpuSlider.max = String(maxCpus);
  }

  function renderPresets() {
    const grid = $("#preset-grid");
    if (!grid) return;
    grid.innerHTML = (state.presets || [])
      .map((p) => {
        const sel = p.id === selectedPresetId ? "selected" : "";
        return `
          <div class="preset-card ${sel}" data-preset="${esc(p.id)}">
            <div class="preset-title">${esc(p.name)}</div>
            <div class="preset-tag">${esc(p.tag)} · ${esc(p.defaultCpus)}C / ${esc(p.defaultMemMB)}MB / ${esc(p.defaultDiskGB)}GB</div>
            <div class="preset-desc">${esc(p.description)}</div>
          </div>`;
      })
      .join("");

    $$(".preset-card").forEach((el) => {
      el.addEventListener("click", () => {
        selectedPresetId = el.dataset.preset;
        const p = (state.presets || []).find((x) => x.id === selectedPresetId);
        if (p) {
          $("#f-cpus").value = p.defaultCpus;
          $("#f-cpus-val").textContent = String(p.defaultCpus);
          $("#f-mem").value = p.defaultMemMB;
          $("#f-mem-val").textContent = `${p.defaultMemMB} MB`;
          $("#f-disk").value = p.defaultDiskGB;
          $("#f-disk-val").textContent = `${p.defaultDiskGB} GB`;
        }
        renderPresets();
      });
    });

    const isoSel = $("#f-iso-select");
    if (isoSel) {
      const opts = ['<option value="">From Library...</option>'];
      for (const img of state.images || []) {
        opts.push(`<option value="${esc(img.path)}">${esc(img.name)} (${esc(img.kind)})</option>`);
      }
      isoSel.innerHTML = opts.join("");
    }
  }

  function renderContainerList() {
    const list = $("#ct-list");
    const cts = state.containers || [];
    if (cts.length === 0) {
      list.innerHTML = `<div style="padding:18px;color:var(--text-dim);text-align:center;">No containers yet.<br/>Click <b>+ New Windows VM</b>.</div>`;
      return;
    }
    const selCt = getSelectedContainer();
    list.innerHTML = cts
      .map((c) => {
        const isSel = selCt && c.id === selCt.id ? "selected" : "";
        const ip = c.ip ? c.ip : "no DHCP IP";
        return `
          <div class="ct-card ${isSel}" data-cid="${esc(c.id)}">
            <div class="ct-card-top">
              <span class="ct-card-name">${esc(c.name)}</span>
              <span class="pill ${stateBadgeClass(c.state)}">${esc(c.state || "stopped")}</span>
            </div>
            <div class="ct-card-meta">${esc(c.preset)} · ${esc(c.cpus)}C/${esc(c.memMB)}M · ${esc(ip)}</div>
          </div>`;
      })
      .join("");

    $$(".ct-card").forEach((el) => {
      el.addEventListener("click", async () => {
        state.selectedId = el.dataset.cid;
        await rpc("state.select", { id: state.selectedId });
        renderContainerList();
        renderContainerDetail();
      });
    });
  }

  function renderContainerDetail() {
    const wrap = $("#ct-detail");
    const c = getSelectedContainer();
    if (!c) return;

    $("#console-ct-subtitle").textContent = `Target: ${c.name} (${c.id}) — MAC ${c.macAddr || "-"}`;
    const isRun = c.state === "running";
    const isPaused = c.state === "paused";
    const snaps = (state.snapshots || []).filter((s) => s.containerId === c.id);
    const ports = c.ports || [];

    wrap.innerHTML = `
      <div class="detail-banner">
        <div>
          <div style="display:flex;align-items:center;gap:10px;">
            <h2 style="margin:0;font-size:20px;">${esc(c.name)}</h2>
            <span class="pill ${stateBadgeClass(c.state)}">${esc(c.state || "stopped")}</span>
            <span class="pill pill-accent">${esc(c.arch)} · ${esc(c.diskFormat)}${c.backend ? ` · ${esc(c.backend)}` : ""}</span>
          </div>
          <div class="sub" style="margin-top:6px;">ID <code>${esc(c.id)}</code> · Preset <b>${esc(c.preset)}</b> · MAC <code>${esc(c.macAddr)}</code></div>
        </div>
        <div class="btn-group">
          ${!isRun && !isPaused ? `<button id="act-start" class="btn btn-primary btn-sm">Start VM</button>` : ""}
          ${!isRun && !isPaused ? `<button id="act-start-disp" class="btn btn-secondary btn-sm">Start + Display</button>` : ""}
          ${isRun ? `<button id="act-disp" class="btn btn-primary btn-sm">Open Display</button>` : ""}
          ${isRun ? `<button id="act-pause" class="btn btn-secondary btn-sm">Pause</button>` : ""}
          ${isPaused ? `<button id="act-resume" class="btn btn-primary btn-sm">Resume</button>` : ""}
          ${isRun || isPaused ? `<button id="act-stop" class="btn btn-ghost btn-sm">Stop</button>` : ""}
          ${isRun || isPaused ? `<button id="act-force" class="btn btn-danger btn-sm">Force Off</button>` : ""}
          <button id="act-snap" class="btn btn-secondary btn-sm">CoW Snapshot</button>
          <button id="act-clone" class="btn btn-ghost btn-sm">Clone VM</button>
          <button id="act-rm" class="btn btn-danger btn-sm">Delete</button>
        </div>
      </div>

      <div class="stat-grid">
        <div class="stat-box"><span>VMnet Guest IP</span><strong>${esc(c.ip || "Waiting DHCP...")}</strong></div>
        <div class="stat-box"><span>Compute</span><strong>${esc(c.cpus)} vCPU / ${esc(c.memMB)} MB</strong></div>
        <div class="stat-box"><span>Disk (APFS Sparse)</span><strong>${fmtBytes(c.diskPhysicalBytes)} / ${fmtBytes(c.diskVirtualBytes)}</strong></div>
        <div class="stat-box"><span>Uptime / Serial</span><strong>${Math.round(c.uptimeSec || 0)}s / ${fmtBytes(c.serialBytes || 0)}</strong></div>
      </div>

      <div class="card">
        <div class="card-title-row">
          <span>Configuration &amp; Paths</span>
          <button id="act-preview-unattend" class="btn btn-ghost btn-xs">Inspect autounattend.xml</button>
        </div>
        <div class="form-grid">
          <div class="kv-row"><span>OS Disk</span><strong>${esc(c.diskPath)}</strong></div>
          <div class="kv-row"><span>Provision ISO</span><strong>${esc(c.provisionIsoPath)}</strong></div>
          <div class="kv-row" style="grid-column:span 2">
            <span>Installer ISO</span>
            <div class="input-row" style="margin-top:4px;flex-wrap:wrap;gap:6px;">
              <strong style="margin-right:auto">${esc(c.isoPath || "(none attached)")}</strong>
              <select id="act-iso-select" style="max-width:260px" ${isRun || isPaused ? "disabled" : ""}>
                <option value="">Attach from Library...</option>
                ${(state.images || [])
                  .filter((i) => i.kind === "iso")
                  .map((i) => {
                    const draft = isoDraftById.has(c.id) ? isoDraftById.get(c.id) : (c.isoPath || "");
                    const sel = draft === i.path ? "selected" : "";
                    return `<option value="${esc(i.path)}" ${sel}>${esc(i.name)} (${fmtBytes(i.sizeBytes)})</option>`;
                  })
                  .join("")}
              </select>
              <button id="act-attach-iso" class="btn btn-secondary btn-xs" ${isRun || isPaused ? "disabled" : ""}>Attach ISO</button>
              ${c.isoPath ? `<button id="act-detach-iso" class="btn btn-ghost btn-xs" ${isRun || isPaused ? "disabled" : ""}>Detach</button>` : ""}
            </div>
          </div>
          <div class="kv-row"><span>VirtioFS Z:\\ Share</span><strong>${esc(c.shareHostPath)}</strong></div>
        </div>
      </div>

      <div class="card">
        <div class="card-title-row">
          <span>TCP Port Forwarding (${ports.length})</span>
          <div class="input-row">
            <input id="pf-host" type="text" placeholder="Host (e.g. 3389)" style="width:120px" />
            <input id="pf-guest" type="text" placeholder="Guest (e.g. 3389)" style="width:120px" />
            <button id="act-add-pf" class="btn btn-secondary btn-xs">+ Forward</button>
          </div>
        </div>
        <table>
          <thead><tr><th>Host Port</th><th>Guest IP:Port</th><th>Traffic</th><th>Action</th></tr></thead>
          <tbody>
            ${
              ports.length === 0
                ? `<tr><td colspan="4" style="color:var(--text-dim)">No ports forwarded yet.</td></tr>`
                : ports
                    .map((p) => {
                      const act = (c.activeForwards || []).find((a) => a.hostPort === p.host);
                      return `<tr>
                        <td><code>127.0.0.1:${esc(p.host)}</code></td>
                        <td><code>${esc(c.ip || "guest")}:${esc(p.guest)}</code></td>
                        <td>${act ? `${act.totalConns} conns · ${fmtBytes(act.bytesUp + act.bytesDown)}` : "Pending IP"}</td>
                        <td>${act ? `<button class="btn btn-ghost btn-xs pf-stop-btn" data-pfid="${act.id}">Stop</button>` : "Saved"}</td>
                      </tr>`;
                    })
                    .join("")
            }
          </tbody>
        </table>
      </div>

      <div class="card">
        <div class="card-title-row">
          <span>APFS Copy-on-Write Snapshots (${snaps.length})</span>
        </div>
        <table>
          <thead><tr><th>Snapshot</th><th>Method</th><th>Clone Time</th><th>Action</th></tr></thead>
          <tbody>
            ${
              snaps.length === 0
                ? `<tr><td colspan="4" style="color:var(--text-dim)">No snapshots yet. Click CoW Snapshot above for instant zero-copy backup.</td></tr>`
                : snaps
                    .map(
                      (s) => `<tr>
                        <td><b>${esc(s.name)}</b> <span class="mono-dim">${esc(s.id)}</span></td>
                        <td><code>${esc(s.cloneMethod)}</code></td>
                        <td>${Number(s.elapsedMs || 0).toFixed(2)} ms</td>
                        <td><button class="btn btn-secondary btn-xs snap-restore-btn" data-sid="${esc(s.id)}">Restore</button></td>
                      </tr>`
                    )
                    .join("")
            }
          </tbody>
        </table>
      </div>

      <pre id="unattend-preview" class="terminal-out" style="display:none"></pre>
    `;

    const bind = (id, fn) => {
      const b = $(id);
      if (b) b.addEventListener("click", fn);
    };
    bind("#act-start", async () => {
      const r = await rpc("container.start", { id: c.id, showDisplay: false });
      toast(r.ok ? `Started ${c.name}` : r.error || "Start failed", r.ok ? "ok" : "err");
    });
    bind("#act-start-disp", async () => {
      const r = await rpc("container.start", { id: c.id, showDisplay: true });
      toast(r.ok ? `Started ${c.name} with display` : r.error || "Start failed", r.ok ? "ok" : "err");
    });
    bind("#act-disp", async () => {
      const r = await rpc("container.openDisplay", { id: c.id });
      toast(r.ok ? (c.backend === "qemu-hvf" ? "Focused QEMU HVF display" : "Opened VZVirtualMachineView") : r.error || "Failed", r.ok ? "ok" : "err");
    });
    bind("#act-pause", async () => { await rpc("container.pause", { id: c.id }); });
    bind("#act-resume", async () => { await rpc("container.resume", { id: c.id }); });
    bind("#act-stop", async () => {
      const r = await rpc("container.stop", { id: c.id, force: false });
      toast(r.ok ? `Stopping ${c.name}` : r.error || "Stop failed", r.ok ? "ok" : "err");
    });
    bind("#act-force", async () => { await rpc("container.stop", { id: c.id, force: true }); });
    bind("#act-snap", async () => {
      const r = await rpc("snapshot.create", { id: c.id });
      toast(r.ok ? `Snapshot created via ${r.snapshot.cloneMethod} in ${r.snapshot.elapsedMs.toFixed(2)}ms` : r.error, r.ok ? "ok" : "err");
    });
    bind("#act-clone", async () => {
      const r = await rpc("container.clone", { id: c.id });
      toast(r.ok ? `Cloned to ${r.container.name}` : r.error, r.ok ? "ok" : "err");
    });
    bind("#act-rm", async () => {
      const r = await rpc("container.remove", { id: c.id, deleteFiles: true });
      toast(r.ok ? `Deleted ${c.name}` : r.error, r.ok ? "ok" : "err");
    });
    bind("#act-add-pf", async () => {
      const hp = Number($("#pf-host").value);
      const gp = Number($("#pf-guest").value);
      if (hp > 0 && gp > 0) {
        const r = await rpc("port.add", { id: c.id, hostPort: hp, guestPort: gp });
        toast(r.ok ? `Forwarded :${hp} -> :${gp}` : r.error, r.ok ? "ok" : "err");
      }
    });
    const actIsoSel = $("#act-iso-select");
    if (actIsoSel) {
      actIsoSel.addEventListener("change", (e) => {
        isoDraftById.set(c.id, e.target.value);
      });
    }
    bind("#act-attach-iso", async () => {
      const isoPath = (actIsoSel && actIsoSel.value) || "";
      if (!isoPath) { toast("Select an ISO from the Library dropdown first", "err"); return; }
      const r = await rpc("container.attachIso", { id: c.id, isoPath });
      if (r.ok) isoDraftById.delete(c.id);
      toast(r.ok ? `Attached ${isoPath.split("/").pop()}` : r.error || "Attach failed", r.ok ? "ok" : "err");
    });
    bind("#act-detach-iso", async () => {
      const r = await rpc("container.attachIso", { id: c.id, isoPath: "" });
      isoDraftById.delete(c.id);
      toast(r.ok ? "Detached installer ISO" : r.error || "Detach failed", r.ok ? "ok" : "err");
    });
    bind("#act-preview-unattend", async () => {
      const box = $("#unattend-preview");
      if (box.style.display === "block") { box.style.display = "none"; return; }
      const r = await rpc("container.previewUnattend", { id: c.id });
      box.textContent = `=== autounattend.xml ===\n${r.autounattendXml}\n=== lube-setup.cmd ===\n${r.setupCmd}`;
      box.style.display = "block";
    });
    $$(".snap-restore-btn").forEach((b) =>
      b.addEventListener("click", async () => {
        const r = await rpc("snapshot.restore", { id: c.id, snapId: b.dataset.sid });
        toast(r.ok ? `Restored snapshot (${r.elapsedMs.toFixed(2)}ms)` : r.error, r.ok ? "ok" : "err");
      })
    );
    $$(".pf-stop-btn").forEach((b) =>
      b.addEventListener("click", async () => {
        await rpc("port.stop", { ruleId: Number(b.dataset.pfid) });
      })
    );
  }

  function renderImages() {
    const imgs = state.images || [];
    const wrap = $("#images-list");
    if (!wrap) return;
    if (imgs.length === 0) {
      wrap.innerHTML = `<div style="color:var(--text-dim);padding:12px;">No ISOs or VHDX images imported yet.</div>`;
      return;
    }
    wrap.innerHTML = `<table>
      <thead><tr><th>Name</th><th>Kind</th><th>Arch</th><th>Size</th><th>Detected Signatures</th><th>Path</th></tr></thead>
      <tbody>
        ${imgs
          .map(
            (i) => `<tr>
              <td><b>${esc(i.name)}</b></td>
              <td><code>${esc(i.kind)}</code></td>
              <td>${esc(i.arch || "arm64")}</td>
              <td>${fmtBytes(i.sizeBytes)}</td>
              <td>${i.hasWindowsSources ? '<span class="pill pill-ok">Win sources</span> ' : ""}${i.hasEfi ? '<span class="pill pill-accent">UEFI</span> ' : ""}${i.hasAutounattend ? '<span class="pill pill-warn">Unattend</span>' : ""}</td>
              <td class="mono-dim">${esc(i.path)}</td>
            </tr>`
          )
          .join("")}
      </tbody>
    </table>`;
  }

  async function pollSerialLogs() {
    const c = getSelectedContainer();
    if (!c) return;
    const r = await rpc("container.logs", { id: c.id });
    if (r.ok) $("#serial-log").textContent = r.logs || "(serial buffer empty)";
  }

  function handleMessage(msg) {
    if (msg.type === "rpc_result") {
      const p = pendingRpc.get(msg.id);
      if (p) {
        clearTimeout(p.timer);
        pendingRpc.delete(msg.id);
        p.resolve(msg.result);
      }
      return;
    }
    if (msg.type === "state_sync") {
      const activeEl = document.activeElement;
      const activeId = activeEl ? activeEl.id : "";
      const pfHost = $("#pf-host") ? $("#pf-host").value : "";
      const pfGuest = $("#pf-guest") ? $("#pf-guest").value : "";
      const unattendOpen = $("#unattend-preview") ? $("#unattend-preview").style.display === "block" : false;
      const unattendTxt = unattendOpen && $("#unattend-preview") ? $("#unattend-preview").textContent : "";

      for (const c of msg.containers || []) {
        const prev = prevVmState.get(c.id);
        if (prev && (prev === "running" || prev === "starting") && (c.state === "error" || (c.state === "stopped" && c.lastError))) {
          toast(`${c.name}: ${c.lastError || "VM stopped"}`, "err");
        }
        prevVmState.set(c.id, c.state);
      }

      state = msg;
      applyTheme((state.prefs || {}).theme || "obsidian");
      renderHostBar();
      renderPresets();
      renderContainerList();
      const sel = getSelectedContainer();
      const detailSig = sel ? JSON.stringify({
        id: sel.id,
        state: sel.state,
        backend: sel.backend,
        isoPath: sel.isoPath,
        ip: sel.ip,
        disp: sel.displayVisible,
        phys: sel.diskPhysicalBytes,
        ser: sel.serialBytes,
        up: sel.state === "running" ? Math.floor(sel.uptimeSec || 0) : 0,
        ports: (sel.ports || []).length,
        af: (sel.activeForwards || []).length,
        snaps: (state.snapshots || []).filter((s) => s.containerId === sel.id).length,
        imgs: (state.images || []).length
      }) : "none";
      const editingDetail = activeId === "act-iso-select" || activeId === "pf-host" || activeId === "pf-guest";
      if (detailSig !== lastDetailSig && !editingDetail) {
        lastDetailSig = detailSig;
        renderContainerDetail();
        if (pfHost && $("#pf-host")) $("#pf-host").value = pfHost;
        if (pfGuest && $("#pf-guest")) $("#pf-guest").value = pfGuest;
        if (unattendOpen && $("#unattend-preview")) {
          $("#unattend-preview").textContent = unattendTxt;
          $("#unattend-preview").style.display = "block";
        }
      }
      renderImages();
      reportTitlebarRects();
      return;
    }
    if (msg.type === "hot_reload") {
      if (msg.target === "css") {
        $("#main-css").href = `/styles.css?v=${++cssReloadSeq}`;
      } else {
        location.reload();
      }
      return;
    }
    if (msg.type === "menu_command") {
      if (msg.command === "ui.new_container") switchTab("create");
      else if (msg.command === "ui.tab.containers") switchTab("containers");
      else if (msg.command === "ui.tab.images") switchTab("images");
      else if (msg.command === "ui.tab.console") switchTab("console");
      else if (msg.command === "ui.tab.exec") switchTab("exec");
      else if (msg.command === "ui.tab.builder") switchTab("builder");
      return;
    }
    if (msg.type === "toast") {
      toast(msg.message, msg.level === "error" ? "err" : "ok");
    }
  }

  function connectWs() {
    const proto = location.protocol === "https:" ? "wss:" : "ws:";
    ws = new WebSocket(`${proto}//${location.host}/`);
    ws.onopen = () => {
      $("#ws-pill").textContent = "Live";
      $("#ws-pill").className = "pill pill-ok";
    };
    ws.onmessage = (ev) => {
      try { handleMessage(JSON.parse(ev.data)); } catch (_) {}
    };
    ws.onclose = () => {
      $("#ws-pill").textContent = "Reconnecting";
      $("#ws-pill").className = "pill pill-warn";
      setTimeout(connectWs, 900);
    };
  }

  function wireEvents() {
    $$(".nav-item").forEach((b) => b.addEventListener("click", () => switchTab(b.dataset.tab)));
    $("#btn-top-new").addEventListener("click", () => switchTab("create"));
    $("#btn-empty-new").addEventListener("click", () => switchTab("create"));
    $("#btn-empty-uefi").addEventListener("click", async () => {
      const r = await rpc("container.create", { preset: "uefi-arm64-test", name: "uefi-micro-vm", testUefi: true });
      toast(r.ok ? "Created UEFI ARM64 Micro-Container" : r.error, r.ok ? "ok" : "err");
    });
    $("#btn-refresh").addEventListener("click", async () => {
      const s = await rpc("state.get", {});
      handleMessage(s);
    });
    $("#btn-top-theme").addEventListener("click", async () => {
      const next = (state.prefs || {}).theme === "light" ? "obsidian" : "light";
      await rpc("prefs.set", { theme: next });
      applyTheme(next);
    });
    $("#titlebar").addEventListener("dblclick", (e) => {
      if (!e.target.closest("button")) postMacMsg("__lcontainer_zoom");
    });

    $("#f-cpus").addEventListener("input", (e) => { $("#f-cpus-val").textContent = e.target.value; });
    $("#f-mem").addEventListener("input", (e) => { $("#f-mem-val").textContent = `${e.target.value} MB`; });
    $("#f-disk").addEventListener("input", (e) => { $("#f-disk-val").textContent = `${e.target.value} GB`; });
    $("#f-iso-select").addEventListener("change", (e) => { if (e.target.value) $("#f-iso").value = e.target.value; });

    $("#btn-pick-share").addEventListener("click", async () => {
      const r = await rpc("media.pickFolder", {});
      if (r.ok && r.path) $("#f-share").value = r.path;
    });

    $("#create-form").addEventListener("submit", async (e) => {
      e.preventDefault();
      const ports = $("#f-ports")
        .value.split(",")
        .map((s) => s.trim().split(":"))
        .filter((a) => a.length === 2 && Number(a[0]) > 0 && Number(a[1]) > 0)
        .map((a) => ({ host: Number(a[0]), guest: Number(a[1]), proto: "tcp" }));

      const r = await rpc("container.create", {
        name: $("#f-name").value.trim(),
        preset: selectedPresetId,
        cpus: Number($("#f-cpus").value),
        memMB: Number($("#f-mem").value),
        diskGB: Number($("#f-disk").value),
        diskFormat: $("#f-format").value,
        isoPath: $("#f-iso").value.trim(),
        shareHostPath: $("#f-share").value.trim(),
        username: $("#f-user").value.trim() || "Admin",
        password: $("#f-pass").value,
        graphics: $("#f-graphics").checked,
        audio: $("#f-audio").checked,
        spiceClipboard: $("#f-spice").checked,
        nestedVirt: $("#f-nested").checked,
        ports
      });
      if (!r.ok) { toast(r.error || "Failed creating container", "err"); return; }
      toast(`Created ${r.container.name}`);
      if ($("#f-start-now").checked) {
        await rpc("container.start", { id: r.container.id, showDisplay: true });
      }
      switchTab("containers");
    });

    $("#btn-import-media").addEventListener("click", async () => {
      const r = await rpc("media.importDialog", { copyCow: true });
      if (!r.cancelled) toast(r.ok ? `Imported ${r.image.name}` : r.error, r.ok ? "ok" : "err");
    });
    $("#btn-fetch-virtio").addEventListener("click", async () => {
      toast("Downloading Fedora virtio-win-stable.iso...");
      const r = await rpc("media.fetchVirtio", {});
      toast(r.ok ? `Saved virtio-win.iso (${fmtBytes(r.sizeBytes)})` : r.error, r.ok ? "ok" : "err");
    });
    $("#btn-fetch-uup").addEventListener("click", async () => {
      const r = await rpc("media.fetchUup", { query: "Windows 11 arm64" });
      $("#uup-card").style.display = "flex";
      const rows = (r.builds || [])
        .map((b) => `<tr><td><b>${esc(b.title)}</b></td><td><code>${esc(b.build)}</code></td><td>${esc(b.arch)}</td><td class="mono-dim">${esc(b.uuid)}</td></tr>`)
        .join("");
      $("#uup-list").innerHTML = rows
        ? `<table><thead><tr><th>Title</th><th>Build</th><th>Arch</th><th>UUID</th></tr></thead><tbody>${rows}</tbody></table>`
        : `<div style="color:var(--text-muted)">${esc(r.note || "No builds returned")} (<a href="${esc(r.officialPage)}" style="color:var(--accent)">Microsoft Win11 ARM64</a>)</div>`;
    });
    $("#btn-pull-iso").addEventListener("click", async () => {
      const url = $("#pull-url").value.trim();
      if (!url) return;
      toast("Downloading ISO...");
      const r = await rpc("media.pullIso", { url, name: $("#pull-name").value.trim() });
      toast(r.ok ? `Pulled ${r.image.name}` : r.error, r.ok ? "ok" : "err");
    });

    $("#btn-open-vz-display").addEventListener("click", async () => {
      const c = getSelectedContainer();
      if (c) {
        const r = await rpc("container.openDisplay", { id: c.id });
        toast(r.ok ? "Opened Display" : r.error, r.ok ? "ok" : "err");
      }
    });
    $("#btn-grab-shot").addEventListener("click", async () => {
      const c = getSelectedContainer();
      if (!c) return;
      const r = await rpc("container.screenshot", { id: c.id });
      toast(r.ok ? `Saved PNG: ${r.path}` : r.error, r.ok ? "ok" : "err");
    });
    $("#btn-key-cad").addEventListener("click", async () => {
      const c = getSelectedContainer();
      if (c) await rpc("container.sendKeys", { id: c.id, combo: "ctrl+alt+del" });
    });
    $("#btn-key-enter").addEventListener("click", async () => {
      const c = getSelectedContainer();
      if (c) await rpc("container.sendKeys", { id: c.id, combo: "enter" });
    });
    $("#btn-key-esc").addEventListener("click", async () => {
      const c = getSelectedContainer();
      if (c) await rpc("container.sendKeys", { id: c.id, combo: "esc" });
    });
    $("#btn-poll-serial").addEventListener("click", pollSerialLogs);
    $("#btn-send-serial").addEventListener("click", async () => {
      const c = getSelectedContainer();
      if (!c) return;
      await rpc("container.serialWrite", { id: c.id, text: $("#serial-in").value + "\r\n" });
      $("#serial-in").value = "";
      setTimeout(pollSerialLogs, 150);
    });

    async function runGuestPs(cmd) {
      const c = getSelectedContainer();
      if (!c) { toast("Select a container first", "err"); return; }
      $("#ps-out").textContent = `> Executing on ${c.name} (${c.ip || "no IP"})...\n`;
      const r = await rpc("container.exec", { id: c.id, cmd });
      $("#ps-out").textContent = r.ok ? r.output || "(empty output)" : `Error: ${r.error}`;
    }
    $("#btn-run-ps").addEventListener("click", () => runGuestPs($("#ps-cmd").value));
    $$(".quick-ps").forEach((b) =>
      b.addEventListener("click", () => {
        $("#ps-cmd").value = b.dataset.cmd;
        runGuestPs(b.dataset.cmd);
      })
    );
    $("#btn-guest-health").addEventListener("click", async () => {
      const c = getSelectedContainer();
      if (!c) return;
      const r = await rpc("container.health", { id: c.id });
      $("#ps-out").textContent = JSON.stringify(r, null, 2);
    });
    $("#btn-launch-ps").addEventListener("click", async () => {
      const c = getSelectedContainer();
      if (c) await rpc("container.launchApp", { id: c.id, app: "powershell.exe" });
    });
    $("#btn-launch-np").addEventListener("click", async () => {
      const c = getSelectedContainer();
      if (c) await rpc("container.launchApp", { id: c.id, app: "notepad.exe" });
    });

    $("#btn-build-cf").addEventListener("click", async () => {
      const r = await rpc("container.buildContainerfile", {
        name: $("#cf-name").value.trim(),
        content: $("#cf-editor").value
      });
      if (!r.ok) { toast(r.error || "Containerfile build failed", "err"); return; }
      toast(`Built ${r.container.name} from Containerfile`);
      switchTab("containers");
    });

    window.addEventListener("resize", reportTitlebarRects);
  }

  wireEvents();
  connectWs();
  setTimeout(reportTitlebarRects, 80);
})();
