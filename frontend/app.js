(() => {
  const state = {
    sessionEpoch: 0,
    cacheEpoch: 0,
    offlinePreview: false,
    token: null,
    username: null,
    role: null,
    selectedJobId: null,
    selectedTileId: null,
    lastEventId: 0,
    pollTimer: null,
    seamless: false,
    ganttScope: "current",     // "current" | "all"
    connStatus: "connected",   // "connected" | "reconnecting" | "disconnected"
    failStreak: 0,
    lastSyncMs: null,
    polling: false,
    tileImageCache: new Map(), // `${created}:${jobId}:${tileId}:${attempt}` -> objectURL
    persistedSpansByJob: new Map(), // jobId -> { spans, loading }
    generatedDemo: null,       // { filename, base64, dataUrl, width, height }
    ganttSpans: [],            // { pid, job_id, tile_id, attempt_id, priority, start_ms, end_ms, status }
    deadPids: new Set(),
    knownPids: [],
    ganttOriginMs: null,
    jobsById: new Map(),
  };

  const STATUS_TEXT = {
    pending: "等待中",
    queued: "排队中",
    running: "计算中",
    completed: "已完成",
    failed: "失败",
    failed_killed: "Worker 被终止，等待重试",
  };

  const JOB_STATUS_TEXT = {
    queued: "排队中",
    running: "执行中",
    completed: "已完成",
    failed: "失败",
  };

  const OP_TEXT = {
    grayscale: "灰度化",
    invert: "反色",
    blur: "3×3 模糊",
  };

  function statusLabel(s) { return STATUS_TEXT[s] || s || "-"; }
  function jobStatusLabel(s) { return JOB_STATUS_TEXT[s] || s || "-"; }

  function fmtDateTime(ms) {
    if (!ms) return "-";
    const d = new Date(ms);
    const pad = (n) => String(n).padStart(2, "0");
    return `${d.getFullYear()}-${pad(d.getMonth() + 1)}-${pad(d.getDate())} ${pad(d.getHours())}:${pad(d.getMinutes())}:${pad(d.getSeconds())}`;
  }

  function fmtShortDateTime(ms) {
    if (!ms) return "";
    const d = new Date(ms);
    const pad = (n) => String(n).padStart(2, "0");
    return `${pad(d.getMonth() + 1)}-${pad(d.getDate())} ${pad(d.getHours())}:${pad(d.getMinutes())}`;
  }

  function updateConnectionUI() {
    const pill = $("conn-pill");
    const text = $("conn-text");
    if (!pill || !text) return;
    pill.classList.remove("is-reconnecting", "is-disconnected");
    if (state.offlinePreview) {
      pill.classList.add("is-reconnecting");
      text.textContent = "界面预览（离线）";
      return;
    }
    if (state.connStatus === "disconnected") {
      pill.classList.add("is-disconnected");
      const last = state.lastSyncMs ? ` · 上次 ${fmtTime(state.lastSyncMs).slice(0, 8)}` : "";
      text.textContent = `连接已断开，正在重试${last}`;
    } else if (state.connStatus === "reconnecting") {
      pill.classList.add("is-reconnecting");
      text.textContent = "重连中...";
    } else {
      const last = state.lastSyncMs ? ` · ${fmtTime(state.lastSyncMs).slice(0, 8)}` : "";
      text.textContent = `实时同步${last}`;
    }
  }

  const $ = (id) => document.getElementById(id);

  // ---------- Helpers ----------
  function escapeHtml(str) {
    return String(str ?? "")
      .replace(/&/g, "&amp;")
      .replace(/</g, "&lt;")
      .replace(/>/g, "&gt;")
      .replace(/"/g, "&quot;")
      .replace(/'/g, "&#39;");
  }

  function setPreview(dataUrl, metaText) {
    if (dataUrl) {
      $("dropzone-empty").classList.add("hidden");
      $("dropzone-preview").classList.remove("hidden");
      $("preview-thumb").src = dataUrl;
      $("preview-info").textContent = metaText;
    } else {
      $("dropzone-empty").classList.remove("hidden");
      $("dropzone-preview").classList.add("hidden");
      $("preview-thumb").removeAttribute("src");
      $("preview-info").textContent = "";
    }
  }

  function resetGanttState() {
    state.ganttSpans = [];
    state.deadPids.clear();
    state.knownPids = [];
    state.ganttOriginMs = null;
    $("gantt-timeline").innerHTML = `<span class="muted small">等待调度事件...</span>`;
  }

  function resetWorkspaceView() {
    $("jobs-list").innerHTML = `<div class="muted small">暂无作业</div>`;
    $("canvas-title").textContent = "图像处理画布";
    $("canvas-meta").textContent = "请在左侧选择或提交一个作业";
    $("download-btn").classList.add("hidden");
    const canvas = $("tile-canvas");
    canvas.className = "tile-canvas empty-state";
    canvas.style.gridTemplateColumns = "";
    canvas.innerHTML = `<div class="empty-hint"><span>尚未选中作业</span><small>点击左侧“生成演示彩图”并提交，即可实时观察多进程并行分块渲染</small></div>`;
    $("history-subtitle").textContent = "点击画布图块或时间线任务条查看";
    $("tile-history").innerHTML = "未选择图块";
  }

  function fmtTime(ms) {
    if (!ms) return "-";
    const d = new Date(ms);
    return d.toTimeString().slice(0, 8) + "." + String(d.getMilliseconds()).padStart(3, "0");
  }

  async function apiFetch(path, options = {}) {
    const epoch = state.sessionEpoch;
    const headers = Object.assign({}, options.headers || {});
    if (state.token) {
      headers["Authorization"] = `Bearer ${state.token}`;
    }
    if (options.json !== undefined) {
      headers["Content-Type"] = "application/json";
      options.body = JSON.stringify(options.json);
    }
    const controller = new AbortController();
    const timer = setTimeout(() => controller.abort(), options.timeoutMs || 4500);
    let res;
    try {
      res = await fetch(path, Object.assign({}, options, { headers, signal: controller.signal }));
    } finally {
      clearTimeout(timer);
    }
    if (epoch !== state.sessionEpoch) {
      throw new Error("会话已切换");
    }
    if (res.status === 401) {
      logout();
      throw new Error("未登录或会话已过期");
    }
    return res;
  }

  function canvasToBmp24Base64(canvas) {
    const w = canvas.width;
    const h = canvas.height;
    const ctx = canvas.getContext("2d");
    const rgba = ctx.getImageData(0, 0, w, h).data;

    const rowStride = Math.floor((w * 3 + 3) / 4) * 4;
    const pixelDataSize = rowStride * h;
    const fileSize = 54 + pixelDataSize;
    const buf = new ArrayBuffer(fileSize);
    const view = new DataView(buf);
    const bytes = new Uint8Array(buf);

    view.setUint8(0, 0x42);
    view.setUint8(1, 0x4d);
    view.setUint32(2, fileSize, true);
    view.setUint32(10, 54, true);

    view.setUint32(14, 40, true);
    view.setInt32(18, w, true);
    view.setInt32(22, h, true);
    view.setUint16(26, 1, true);
    view.setUint16(28, 24, true);
    view.setUint32(30, 0, true);
    view.setUint32(34, pixelDataSize, true);

    for (let y = 0; y < h; y++) {
      const srcY = h - 1 - y;
      const rowOffset = 54 + y * rowStride;
      for (let x = 0; x < w; x++) {
        const srcIdx = (srcY * w + x) * 4;
        const dstIdx = rowOffset + x * 3;
        bytes[dstIdx] = rgba[srcIdx + 2];
        bytes[dstIdx + 1] = rgba[srcIdx + 1];
        bytes[dstIdx + 2] = rgba[srcIdx];
      }
    }

    let binary = "";
    const chunkSize = 0x8000;
    for (let i = 0; i < bytes.length; i += chunkSize) {
      binary += String.fromCharCode.apply(null, bytes.subarray(i, i + chunkSize));
    }
    return { base64: btoa(binary), width: w, height: h };
  }

  async function fileToBmp24Base64(file) {
    const img = await new Promise((resolve, reject) => {
      const url = URL.createObjectURL(file);
      const image = new Image();
      image.onload = () => {
        URL.revokeObjectURL(url);
        resolve(image);
      };
      image.onerror = () => {
        URL.revokeObjectURL(url);
        reject(new Error("无法读取该图片文件"));
      };
      image.src = url;
    });

    const canvas = document.createElement("canvas");
    canvas.width = img.naturalWidth;
    canvas.height = img.naturalHeight;
    canvas.getContext("2d").drawImage(img, 0, 0);
    return canvasToBmp24Base64(canvas);
  }

  function generateDemoImage() {
    const w = 480;
    const h = 320;
    const canvas = document.createElement("canvas");
    canvas.width = w;
    canvas.height = h;
    const ctx = canvas.getContext("2d");

    const grad = ctx.createLinearGradient(0, 0, w, h);
    grad.addColorStop(0, "#1d4ed8");
    grad.addColorStop(0.5, "#10b981");
    grad.addColorStop(1, "#f59e0b");
    ctx.fillStyle = grad;
    ctx.fillRect(0, 0, w, h);

    ctx.fillStyle = "#ef4444";
    ctx.beginPath();
    ctx.arc(140, 160, 75, 0, Math.PI * 2);
    ctx.fill();

    ctx.fillStyle = "#f8fafc";
    ctx.fillRect(250, 70, 160, 180);

    ctx.fillStyle = "#0f172a";
    for (let i = 0; i < 6; i++) {
      ctx.fillRect(265 + i * 24, 90, 12, 140);
    }

    ctx.strokeStyle = "#fde047";
    ctx.lineWidth = 6;
    ctx.strokeRect(18, 18, w - 36, h - 36);

    const { base64 } = canvasToBmp24Base64(canvas);
    return {
      filename: "demo_pattern_480x320.bmp",
      base64,
      dataUrl: canvas.toDataURL("image/png"),
      width: w,
      height: h,
    };
  }

  // ---------- Segmented Controls & Seamless Toggle ----------
  function bindSegmented(groupId, inputId) {
    const group = $(groupId);
    const input = $(inputId);
    group.querySelectorAll(".seg-btn").forEach((btn) => {
      btn.addEventListener("click", () => {
        group.querySelectorAll(".seg-btn").forEach((b) => b.classList.remove("active"));
        btn.classList.add("active");
        input.value = btn.dataset.val;
      });
    });
  }
  bindSegmented("op-group", "op-select");
  bindSegmented("prio-group", "priority-select");

  $("toggle-seamless-btn").addEventListener("click", () => {
    state.seamless = !state.seamless;
    $("toggle-seamless-btn").classList.toggle("active-toggle", state.seamless);
    $("tile-canvas").classList.toggle("seamless", state.seamless);
  });

  // ---------- Auth ----------
  function showLogin() {
    $("login-view").classList.remove("hidden");
    $("app-view").classList.add("hidden");
    $("user-bar").classList.add("hidden");
  }

  function showApp() {
    $("login-view").classList.add("hidden");
    $("app-view").classList.remove("hidden");
    $("user-bar").classList.remove("hidden");
    $("user-badge").textContent = `${state.username} · ${state.role === "admin" ? "管理员" : "普通用户"}`;

    const isAdmin = state.role === "admin";
    $("preview-banner").classList.toggle("hidden", !state.offlinePreview);
    $("kpi-strip").classList.toggle("hidden", !isAdmin);
    $("admin-ops-bar").classList.toggle("hidden", !isAdmin);
    $("cleanup-jobs-btn").classList.toggle("hidden", !isAdmin);
    $("admin-workers-card").classList.toggle("hidden", !isAdmin);
    $("admin-queue-card").classList.toggle("hidden", !isAdmin);
    $("events-title").textContent = isAdmin ? "调度与故障事件流 (全局)" : "我的作业事件流";
    updateConnectionUI();
  }

  let toastTimer = null;
  function showToast(msg, isError = false) {
    const el = $("toast");
    el.textContent = msg;
    el.className = isError ? "toast is-error" : "toast";
    if (toastTimer) clearTimeout(toastTimer);
    toastTimer = setTimeout(() => el.classList.add("hidden"), 3600);
  }

  function logout() {
    state.sessionEpoch++;
    state.cacheEpoch++;
    state.offlinePreview = false;
    if (state.pollTimer) clearInterval(state.pollTimer);
    state.pollTimer = null;
    state.token = null;
    state.username = null;
    state.role = null;
    state.selectedJobId = null;
    state.selectedTileId = null;
    state.lastEventId = 0;
    state.generatedDemo = null;
    state.failStreak = 0;
    state.lastSyncMs = null;
    state.connStatus = "connected";
    state.ganttScope = "current";
    $("gantt-scope-group").querySelectorAll(".seg-btn").forEach((b) => {
      b.classList.toggle("active", b.dataset.scope === "current");
    });
    state.jobsById.clear();
    state.persistedSpansByJob.clear();
    state.tileImageCache.forEach((url) => URL.revokeObjectURL(url));
    state.tileImageCache.clear();
    $("preview-banner").classList.add("hidden");
    setPreview(null, "");
    $("image-input").value = "";
    resetWorkspaceView();
    resetGanttState();
    $("workers-list").innerHTML = "";
    $("q-high-count").textContent = "0";
    $("q-normal-count").textContent = "0";
    $("q-high-list").innerHTML = "";
    $("q-normal-list").innerHTML = "";
    $("events-list").innerHTML = "";
    $("policy-badge").textContent = "调度策略：Priority";
    $("backup-status").textContent = "磁盘快照：尚未创建备份";
    $("fs-restore-btn").disabled = true;
    showLogin();
  }

  document.querySelectorAll(".btn-chip[data-u]").forEach((btn) => {
    btn.addEventListener("click", () => {
      $("login-username").value = btn.dataset.u;
      $("login-password").value = btn.dataset.p;
    });
  });

  $("login-form").addEventListener("submit", async (e) => {
    e.preventDefault();
    $("login-error").classList.add("hidden");
    const username = $("login-username").value.trim();
    const password = $("login-password").value;
    try {
      const res = await fetch("/api/login", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ username, password }),
      });
      const data = await res.json();
      if (!res.ok) throw new Error(data.error || "登录失败");
      state.sessionEpoch++;
      state.token = data.token;
      state.username = data.username;
      state.role = data.role;
      state.lastEventId = 0;
      resetGanttState();
      $("events-list").innerHTML = "";
      showApp();
      await refreshAll();
      state.pollTimer = setInterval(refreshAll, 700);
    } catch (err) {
      $("login-error").textContent = err.message;
      $("login-error").classList.remove("hidden");
    }
  });

  $("logout-btn").addEventListener("click", logout);
  $("exit-preview-btn").addEventListener("click", logout);

  $("gantt-scope-group").querySelectorAll(".seg-btn").forEach((btn) => {
    btn.addEventListener("click", () => {
      $("gantt-scope-group").querySelectorAll(".seg-btn").forEach((b) => b.classList.remove("active"));
      btn.classList.add("active");
      state.ganttScope = btn.dataset.scope;
      renderGanttTimeline();
    });
  });

  $("cleanup-jobs-btn").addEventListener("click", async () => {
    if (state.offlinePreview) {
      showToast("界面预览模式：无法执行真实清理操作");
      return;
    }
    if (!confirm("确认删除全部已完成和失败的历史作业以释放 SimFS 磁盘空间？运行中或排队中的作业不会受影响。")) {
      return;
    }
    try {
      const res = await apiFetch("/api/jobs/cleanup", { method: "POST", timeoutMs: 30000 });
      const data = await res.json();
      if (!res.ok) throw new Error(data.error || "清理失败");
      state.persistedSpansByJob.clear();
      showToast(`已清理 ${data.deleted_count} 个已完成/失败作业，磁盘空间已回收`);
      await refreshAll();
    } catch (err) {
      showToast(err.message, true);
    }
  });

  // ---------- Job Submission ----------
  $("gen-demo-btn").addEventListener("click", () => {
    state.generatedDemo = generateDemoImage();
    $("image-input").value = "";
    setPreview(
      state.generatedDemo.dataUrl,
      `${state.generatedDemo.filename} (${state.generatedDemo.width}×${state.generatedDemo.height})`
    );
  });

  $("image-input").addEventListener("change", () => {
    const f = $("image-input").files[0];
    if (f) {
      state.generatedDemo = null;
      const reader = new FileReader();
      reader.onload = () => setPreview(reader.result, `${f.name} (${(f.size / 1024).toFixed(1)} KB)`);
      reader.readAsDataURL(f);
    } else if (!state.generatedDemo) {
      setPreview(null, "");
    }
  });

  $("job-form").addEventListener("submit", async (e) => {
    e.preventDefault();
    $("submit-error").classList.add("hidden");
    const file = $("image-input").files[0];
    if (!file && !state.generatedDemo) {
      $("submit-error").textContent = "请先选择一张图片，或点击右上角“生成演示彩图”";
      $("submit-error").classList.remove("hidden");
      return;
    }

    const [tileRows, tileCols] = $("grid-select").value.split("x").map(Number);
    const operation = $("op-select").value;
    const priority = $("priority-select").value;
    const demoDelay = Math.min(10000, Math.max(0, Number($("delay-input").value) || 0));

    try {
      let filename, base64;
      if (file) {
        const encoded = await fileToBmp24Base64(file);
        filename = file.name.replace(/\.[^.]+$/, "") + ".bmp";
        base64 = encoded.base64;
      } else {
        filename = state.generatedDemo.filename;
        base64 = state.generatedDemo.base64;
      }

      const res = await apiFetch("/api/jobs", {
        method: "POST",
        timeoutMs: 30000,
        json: {
          filename,
          operation,
          priority,
          tile_rows: tileRows,
          tile_cols: tileCols,
          demo_delay_ms: demoDelay,
          image_base64: base64,
        },
      });
      const data = await res.json();
      if (!res.ok) throw new Error(data.error || "提交失败");
      state.selectedJobId = data.job_id;
      state.selectedTileId = null;
      await refreshAll();
    } catch (err) {
      $("submit-error").textContent = err.message;
      $("submit-error").classList.remove("hidden");
    }
  });

  $("refresh-jobs-btn").addEventListener("click", () => refreshAll());
  $("clear-events-btn").addEventListener("click", () => { $("events-list").innerHTML = ""; });
  $("clear-timeline-btn").addEventListener("click", resetGanttState);

  $("download-btn").addEventListener("click", async () => {
    const jobId = state.selectedJobId;
    if (!jobId) return;
    const res = await apiFetch(`/api/jobs/${jobId}/result`);
    if (!res.ok) {
      alert("结果尚未完成或导出失败");
      return;
    }
    const blob = await res.blob();
    const url = URL.createObjectURL(blob);
    const a = document.createElement("a");
    a.href = url;
    a.download = `job_${jobId}_result.bmp`;
    a.click();
    URL.revokeObjectURL(url);
  });

  // ---------- Polling & Rendering ----------
  async function refreshAll() {
    if (!state.token || state.offlinePreview || state.polling) return;
    state.polling = true;
    try {
      await fetchJobs();
      if (state.selectedJobId !== null) {
        await fetchJobDetail(state.selectedJobId);
      }
      if (state.selectedJobId !== null && state.selectedTileId !== null) {
        await fetchTileHistory(state.selectedJobId, state.selectedTileId);
      }
      if (state.role === "admin") {
        await fetchClusterStatus();
      }
      await fetchEvents();
      renderGanttTimeline();
      state.failStreak = 0;
      state.lastSyncMs = Date.now();
      state.connStatus = "connected";
      updateConnectionUI();
    } catch (err) {
      if (!state.token || err.message === "会话已切换") return;
      state.failStreak++;
      state.connStatus = state.failStreak >= 2 ? "disconnected" : "reconnecting";
      updateConnectionUI();
    } finally {
      state.polling = false;
    }
  }

  async function deleteJob(job) {
    if (state.offlinePreview) {
      showToast("界面预览模式：无法执行真实删除操作");
      return;
    }
    const jobId = job.job_id;
    if (!confirm(`确认删除作业 #${jobId} (${job.filename})？删除后将从 SimFS 磁盘中清除原图、图块和结果图并释放空间。`)) {
      return;
    }
    try {
      const q = job.created_at_ms ? `?created_at_ms=${encodeURIComponent(job.created_at_ms)}` : "";
      const res = await apiFetch(`/api/jobs/${jobId}${q}`, { method: "DELETE" });
      const data = await res.json();
      if (!res.ok) throw new Error(data.error || "删除失败");
      state.persistedSpansByJob.delete(jobId);
      if (state.selectedJobId === jobId) {
        state.selectedJobId = null;
        state.selectedTileId = null;
      }
      showToast(`已删除作业 #${jobId} 并回收 SimFS 空间`);
      await refreshAll();
    } catch (err) {
      showToast(err.message, true);
    }
  }

  async function fetchJobs() {
    const res = await apiFetch("/api/jobs");
    if (!res.ok) throw new Error("获取作业列表失败");
    const data = await res.json();
    const list = $("jobs-list");
    const jobs = (data.jobs || []).slice().sort((a, b) => b.job_id - a.job_id);
    state.jobsById.clear();
    jobs.forEach((j) => state.jobsById.set(j.job_id, j));

    if (jobs.length === 0) {
      state.selectedJobId = null;
      state.selectedTileId = null;
      resetWorkspaceView();
      return;
    }

    if (state.selectedJobId === null || !jobs.some((j) => j.job_id === state.selectedJobId)) {
      state.selectedJobId = jobs[0].job_id;
    }

    list.innerHTML = "";
    jobs.forEach((job) => {
      const div = document.createElement("div");
      div.className = `job-item prio-${escapeHtml(job.priority)} ${job.job_id === state.selectedJobId ? "active" : ""}`;
      const pct = job.total_tiles > 0 ? Math.round((job.completed_tiles / job.total_tiles) * 100) : 0;
      const canDelete = job.status === "completed" || job.status === "failed";
      const opText = OP_TEXT[job.operation] || job.operation;
      const shortTime = fmtShortDateTime(job.created_at_ms);
      const fullTime = job.created_at_ms ? `提交时间 ${fmtDateTime(job.created_at_ms)}` : "";
      const metaText = `${job.owner} · ${opText} (${job.tile_rows}×${job.tile_cols})${shortTime ? ` · ${shortTime}` : ""}`;
      div.innerHTML = `
        <div class="job-top">
          <span class="job-name" title="#${escapeHtml(job.job_id)} ${escapeHtml(job.filename)}">#${escapeHtml(job.job_id)} ${escapeHtml(job.filename)}</span>
          <div class="job-actions">
            <span class="tag tag-${escapeHtml(job.priority)}">${job.priority === "high" ? "★ 高优" : "普通"}</span>
            ${canDelete ? `<button type="button" class="btn-mini-del" data-del="${escapeHtml(job.job_id)}" title="删除该作业并回收磁盘空间">删除</button>` : ""}
          </div>
        </div>
        <div class="job-sub">
          <span class="job-meta-text" title="${escapeHtml(metaText)}${fullTime ? ` (${escapeHtml(fullTime)})` : ""}">${escapeHtml(metaText)}</span>
          <span class="tag tag-${escapeHtml(job.status)}">${escapeHtml(jobStatusLabel(job.status))} · ${escapeHtml(job.completed_tiles)}/${escapeHtml(job.total_tiles)}</span>
        </div>
        <div class="progress-bar">
          <div class="progress-fill ${job.status === "completed" ? "done" : ""}" style="width:${pct}%"></div>
        </div>
      `;
      const delBtn = div.querySelector(".btn-mini-del");
      if (delBtn) {
        delBtn.addEventListener("click", (ev) => {
          ev.stopPropagation();
          deleteJob(job);
        });
      }
      div.addEventListener("click", () => {
        state.selectedJobId = job.job_id;
        state.selectedTileId = null;
        $("tile-history").innerHTML = "未选择图块";
        refreshAll();
      });
      list.appendChild(div);
    });
  }

  async function loadTileBmp(job, tile) {
    const cacheEpoch = state.cacheEpoch;
    const key = `${job.created_at_ms || 0}:${job.job_id}:${tile.tile_id}:${tile.current_attempt_id || 0}`;
    if (state.tileImageCache.has(key)) return state.tileImageCache.get(key);
    const res = await apiFetch(`/api/jobs/${job.job_id}/tiles/${tile.tile_id}/image`);
    if (!res.ok) return null;
    const blob = await res.blob();
    if (cacheEpoch !== state.cacheEpoch) return null;
    const url = URL.createObjectURL(blob);
    state.tileImageCache.set(key, url);
    return url;
  }

  async function fetchJobDetail(jobId) {
    const res = await apiFetch(`/api/jobs/${jobId}`);
    if (!res.ok) return;
    const data = await res.json();
    const job = data.job;
    const tiles = data.tiles || [];

    $("canvas-title").textContent = `作业 #${job.job_id} — ${job.filename}`;
    $("canvas-meta").textContent =
      `算法: ${OP_TEXT[job.operation] || job.operation} · 优先级: ${job.priority === "high" ? "高优" : "普通"} · 状态: ${jobStatusLabel(job.status)} · ${job.width}×${job.height}px · 进度 ${job.completed_tiles}/${job.total_tiles}`;

    $("download-btn").classList.toggle("hidden", job.status !== "completed");

    const canvas = $("tile-canvas");
    canvas.className = `tile-canvas ${state.seamless ? "seamless" : ""}`;
    canvas.style.gridTemplateColumns = `repeat(${job.tile_cols}, 1fr)`;
    canvas.innerHTML = "";

    for (const tile of tiles) {
      const cell = document.createElement("div");
      cell.className = `tile-cell status-${escapeHtml(tile.status)} ${state.selectedTileId === tile.tile_id ? "selected" : ""}`;
      if (tile.w > 0 && tile.h > 0) {
        cell.style.aspectRatio = `${tile.w} / ${tile.h}`;
      }

      if (tile.status === "completed") {
        const img = document.createElement("img");
        loadTileBmp(job, tile).then((url) => {
          if (url) img.src = url;
        });
        cell.appendChild(img);
      } else {
        const center = document.createElement("div");
        center.className = "tile-status-center";
        center.textContent = tile.status === "running" && tile.current_pid
          ? `PID ${tile.current_pid}`
          : "等待中";
        cell.appendChild(center);
      }

      const corner = document.createElement("div");
      corner.className = "tile-corner";
      const retryBadge = tile.retry_count > 0 ? `<span class="retry-pill">重试×${escapeHtml(tile.retry_count)}</span>` : "";
      corner.innerHTML = `<span class="tile-id-pill">#${escapeHtml(tile.tile_id)}</span>${retryBadge}`;
      cell.appendChild(corner);

      const hoverBar = document.createElement("div");
      hoverBar.className = "tile-hover-bar";
      hoverBar.innerHTML = `<span>${escapeHtml(statusLabel(tile.status))}</span><span>${escapeHtml(tile.w)}×${escapeHtml(tile.h)}</span>`;
      cell.appendChild(hoverBar);

      cell.addEventListener("click", () => {
        state.selectedTileId = tile.tile_id;
        fetchTileHistory(job.job_id, tile.tile_id);
        fetchJobDetail(job.job_id);
      });
      canvas.appendChild(cell);
    }
  }

  async function fetchTileHistory(jobId, tileId) {
    const res = await apiFetch(`/api/jobs/${jobId}/tiles/${tileId}/history`);
    if (!res.ok) return;
    const data = await res.json();
    const attempts = data.attempts || [];
    $("history-subtitle").textContent = `作业 #${jobId} · 图块 #${tileId} · 共 ${attempts.length} 次执行尝试`;
    const box = $("tile-history");
    if (attempts.length === 0) {
      box.innerHTML = `<div class="muted small">该图块尚未被派发</div>`;
      return;
    }

    const cards = attempts.map((a) => {
      const cls = a.result === "completed" ? "is-completed" : a.result === "running" ? "is-running" : "is-failed";
      const tagCls = a.result === "completed" ? "tag-completed" : a.result === "running" ? "tag-running" : "tag-failed";
      const dur = a.ended_at_ms && a.dispatched_at_ms ? `${a.ended_at_ms - a.dispatched_at_ms} ms` : "进行中";
      return `
        <div class="step-card ${cls}">
          <div class="step-num">${escapeHtml(a.attempt_id)}</div>
          <div>
            <div><strong>Worker PID ${escapeHtml(a.worker_pid || "-")}</strong> · 耗时 ${escapeHtml(dur)}</div>
            <div class="step-meta">
              <span>入队 ${escapeHtml(fmtTime(a.enqueued_at_ms))}</span>
              <span>派发 ${escapeHtml(fmtTime(a.dispatched_at_ms))}</span>
              <span>结束 ${escapeHtml(fmtTime(a.ended_at_ms))}</span>
            </div>
          </div>
          <span class="tag ${tagCls}">${escapeHtml(statusLabel(a.result))}</span>
        </div>
      `;
    }).join("");

    box.innerHTML = `<div class="history-steps">${cards}</div>`;
  }

  async function fetchClusterStatus() {
    const res = await apiFetch("/api/cluster/status");
    if (!res.ok) throw new Error("获取集群状态失败");
    const data = await res.json();

    const workers = data.workers || [];
    const busyCount = workers.filter((w) => w.state === "busy").length;
    $("worker-count").textContent = `${busyCount} 忙碌 / ${workers.length} 总数`;
    $("kpi-workers").textContent = `${busyCount} / ${workers.length}`;
    $("kpi-workers-sub").textContent = busyCount > 0 ? "并行计算中" : "全部空闲就绪";
    $("kpi-worker-dots").innerHTML = workers
      .map((w) => `<span class="kpi-dot ${w.state === "busy" ? "busy" : "idle"}" title="PID ${escapeHtml(w.pid)} (${w.state === "busy" ? "忙碌" : "空闲"})"></span>`)
      .join("");

    const wList = $("workers-list");
    wList.innerHTML = "";
    workers.forEach((w) => {
      if (w.pid && !state.knownPids.includes(w.pid)) state.knownPids.push(w.pid);
      const row = document.createElement("div");
      row.className = "worker-row";
      const busyText = w.state === "busy"
        ? `作业 #${escapeHtml(w.job_id)} · 图块 #${escapeHtml(w.tile_id)} (尝试 #${escapeHtml(w.attempt_id)})`
        : "空闲等待任务";
      row.title = w.state === "busy"
        ? `作业 #${w.job_id}，图块 #${w.tile_id}，尝试 #${w.attempt_id}，PID ${w.pid}`
        : `Worker PID ${w.pid}（空闲等待任务）`;
      row.innerHTML = `
        <div class="worker-info">
          <span class="worker-dot ${w.state === "busy" ? "busy" : "idle"}"></span>
          <div style="min-width:0">
            <div class="worker-title">PID ${escapeHtml(w.pid)}</div>
            <div class="worker-sub" title="${escapeHtml(row.title)}">${busyText}</div>
          </div>
        </div>
      `;
      if (w.state === "busy") {
        const killBtn = document.createElement("button");
        killBtn.className = "btn btn-danger small";
        killBtn.textContent = "Kill";
        killBtn.title = "发送 SIGKILL 演示故障恢复";
        killBtn.addEventListener("click", async () => {
          await apiFetch(`/api/workers/${w.pid}/kill`, { method: "POST" });
          await refreshAll();
        });
        row.appendChild(killBtn);
      } else {
        const idleTag = document.createElement("span");
        idleTag.className = "tag tag-queued";
        idleTag.textContent = "空闲";
        row.appendChild(idleTag);
      }
      wList.appendChild(row);
    });

    const qHigh = (data.ready_queue && data.ready_queue.high) || [];
    const qNormal = (data.ready_queue && data.ready_queue.normal) || [];
    const qTotal = qHigh.length + qNormal.length;
    $("q-high-count").textContent = String(qHigh.length);
    $("q-normal-count").textContent = String(qNormal.length);
    $("kpi-queue-total").textContent = String(qTotal);
    $("kpi-queue-sub").textContent = `高优 ${qHigh.length} · 普通 ${qNormal.length}`;
    const qBarWrap = $("kpi-queue-bar").parentElement;
    qBarWrap.classList.add("queue-split");
    qBarWrap.classList.toggle("is-empty", qTotal === 0);
    $("kpi-queue-bar").style.width = qTotal > 0 ? `${Math.round((qHigh.length / qTotal) * 100)}%` : "0%";

    $("q-high-list").innerHTML = qHigh.length
      ? qHigh.map((i) => `<span class="q-chip high">J${escapeHtml(i.job_id)}:T${escapeHtml(i.tile_id)}</span>`).join("")
      : `<span class="muted small">队列为空</span>`;
    $("q-normal-list").innerHTML = qNormal.length
      ? qNormal.map((i) => `<span class="q-chip">J${escapeHtml(i.job_id)}:T${escapeHtml(i.tile_id)}</span>`).join("")
      : `<span class="muted small">队列为空</span>`;

    if (data.fs_stats) {
      const fs = data.fs_stats;
      const totalBlocks = fs.total_blocks || 1;
      const usedBlocks = Math.max(0, totalBlocks - (fs.free_blocks || 0));
      const diskPct = ((usedBlocks / totalBlocks) * 100).toFixed(1);
      $("kpi-disk-pct").textContent = `${diskPct}%`;
      $("kpi-disk-sub").textContent = `${usedBlocks} / ${totalBlocks} 块`;
      $("kpi-disk-bar").style.width = `${Math.min(100, Number(diskPct))}%`;

      const totalAccess = (fs.cache_hits || 0) + (fs.cache_misses || 0);
      const hitPct = totalAccess > 0 ? ((fs.cache_hits / totalAccess) * 100).toFixed(1) : null;
      $("kpi-cache-rate").textContent = hitPct !== null ? `${hitPct}%` : "-";
      $("kpi-cache-sub").textContent = `${fs.cache_hits || 0} / ${totalAccess} 次 (容量 ${fs.cache_capacity || 0} 块)`;
      $("kpi-cache-bar").style.width = `${hitPct !== null ? Math.min(100, Number(hitPct)) : 0}%`;

      const policyLabel = data.policy === "fifo" ? "FIFO (先来先服务)" : "Priority (非抢占高优)";
      $("policy-badge").textContent = `调度策略：${policyLabel}`;
      const genText = fs.generation != null ? `当前盘 Gen #${fs.generation}` : "SimFS";
      const isValid = fs.backup_valid !== undefined ? Boolean(fs.backup_valid) : (fs.has_backup && fs.backup_generation != null);
      if (!fs.has_backup) {
        $("backup-status").textContent = `${genText} · 无备份`;
        $("fs-restore-btn").disabled = true;
      } else if (!isValid) {
        $("backup-status").innerHTML = `${escapeHtml(genText)} · <span class="text-danger">备份文件存在但校验失败（已损坏，禁止恢复）</span>`;
        $("fs-restore-btn").disabled = true;
      } else {
        const bakGen = fs.backup_generation != null ? `Gen #${fs.backup_generation}` : "有效快照";
        const tsText = fs.backup_timestamp_ms ? `最近备份 ${fmtDateTime(fs.backup_timestamp_ms)} · ` : "";
        $("backup-status").textContent = `${genText} · ${tsText}${bakGen}`;
        $("fs-restore-btn").disabled = false;
      }
    }
  }

  $("fs-backup-btn").addEventListener("click", async () => {
    if (state.offlinePreview) {
      showToast("本地预览模式：已模拟创建整盘一致性快照 (Gen #12)");
      return;
    }
    const btn = $("fs-backup-btn");
    btn.disabled = true;
    try {
      const res = await apiFetch("/api/fs/backup", { method: "POST", timeoutMs: 30000 });
      const data = await res.json();
      if (!res.ok) throw new Error(data.error || "备份失败");
      showToast(`整盘备份成功：${data.backup_path} (Gen #${data.generation})`);
      await refreshAll();
    } catch (err) {
      showToast(err.message, true);
    } finally {
      btn.disabled = false;
    }
  });

  $("fs-restore-btn").addEventListener("click", async () => {
    if (state.offlinePreview) {
      showToast("本地预览模式：已模拟从备份恢复磁盘与作业目录");
      return;
    }
    if (!confirm("确认从最近一次整盘快照恢复 SimFS 磁盘？恢复后将重载备份时刻的全部作业与结果图。")) {
      return;
    }
    const btn = $("fs-restore-btn");
    btn.disabled = true;
    try {
      const res = await apiFetch("/api/fs/restore", { method: "POST", timeoutMs: 30000 });
      const data = await res.json();
      if (!res.ok) throw new Error(data.error || "恢复失败");
      state.cacheEpoch++;
      state.tileImageCache.forEach((url) => URL.revokeObjectURL(url));
      state.tileImageCache.clear();
      state.selectedJobId = null;
      state.selectedTileId = null;
      resetGanttState();
      showToast(`整盘恢复成功：已回到 Gen #${data.generation}，重载 ${data.restored_jobs} 个作业`);
      await refreshAll();
    } catch (err) {
      showToast(err.message, true);
    } finally {
      await refreshAll();
    }
  });

  function ingestEventForGantt(ev) {
    const pid = ev.worker_pid;
    const ts = ev.timestamp_ms;
    if (pid && !state.knownPids.includes(pid)) state.knownPids.push(pid);

    if (ev.type === "WORKER_SPAWN" && pid) {
      state.deadPids.delete(pid);
    } else if (ev.type === "DISPATCH" && pid) {
      if (state.ganttOriginMs === null || ts < state.ganttOriginMs) state.ganttOriginMs = ts;
      state.ganttSpans.push({
        pid,
        job_id: ev.job_id,
        tile_id: ev.tile_id,
        attempt_id: ev.attempt_id,
        priority: ev.priority || "normal",
        start_ms: ts,
        end_ms: null,
        status: "running",
      });
    } else if (ev.type === "TILE_COMPLETE" && pid) {
      const span = [...state.ganttSpans].reverse().find(
        (s) => s.pid === pid && s.job_id === ev.job_id && s.tile_id === ev.tile_id && s.end_ms === null
      );
      if (span) {
        span.end_ms = Math.max(ts, span.start_ms + 30);
        span.status = "completed";
      }
    } else if (ev.type === "WORKER_EXIT" && pid) {
      state.deadPids.add(pid);
      const span = [...state.ganttSpans].reverse().find((s) => s.pid === pid && s.end_ms === null);
      if (span) {
        span.end_ms = Math.max(ts, span.start_ms + 30);
        span.status = "killed";
      }
    }
  }

  async function loadPersistedSpansForJob(jobId) {
    if (state.offlinePreview || state.persistedSpansByJob.has(jobId)) return;
    const job = state.jobsById.get(jobId);
    if (!job || !job.total_tiles) return;
    const epoch = state.sessionEpoch;
    state.persistedSpansByJob.set(jobId, { loading: true, spans: [] });
    try {
      const spans = [];
      const tileCount = Math.min(job.total_tiles, 64);
      const reqs = [];
      for (let t = 0; t < tileCount; t++) {
        reqs.push(apiFetch(`/api/jobs/${jobId}/tiles/${t}/history`).then((r) => (r.ok ? r.json() : null)));
      }
      const histories = await Promise.all(reqs);
      if (epoch !== state.sessionEpoch) return;
      histories.forEach((h) => {
        if (!h || !h.attempts) return;
        h.attempts.forEach((a) => {
          if (!a.worker_pid || !a.dispatched_at_ms) return;
          spans.push({
            pid: a.worker_pid,
            job_id: jobId,
            tile_id: h.tile_id,
            attempt_id: a.attempt_id,
            priority: job.priority || "normal",
            start_ms: a.dispatched_at_ms,
            end_ms: a.ended_at_ms || null,
            status: a.result === "completed" ? "completed" : a.result === "running" ? "running" : "killed",
          });
        });
      });
      state.persistedSpansByJob.set(jobId, { loading: false, spans });
      if (state.selectedJobId === jobId) renderGanttTimeline();
    } catch {
      state.persistedSpansByJob.delete(jobId);
    }
  }

  function renderGanttTimeline() {
    const box = $("gantt-timeline");
    const titleEl = $("gantt-title");
    const subEl = $("gantt-subtitle");

    const isCurrentScope = state.ganttScope === "current" && state.selectedJobId !== null;
    if (titleEl) {
      titleEl.textContent = isCurrentScope ? `作业 #${state.selectedJobId} 进程时间线` : "全部作业调度时间线";
    }

    let spansToShow = isCurrentScope
      ? state.ganttSpans.filter((s) => s.job_id === state.selectedJobId)
      : state.ganttSpans.slice();
    let fromPersisted = false;

    if (isCurrentScope && spansToShow.length === 0 && !state.offlinePreview) {
      const cached = state.persistedSpansByJob.get(state.selectedJobId);
      if (!cached) {
        loadPersistedSpansForJob(state.selectedJobId);
      } else if (!cached.loading && cached.spans.length > 0) {
        spansToShow = cached.spans;
        fromPersisted = true;
      }
    }

    if (subEl) {
      if (fromPersisted) {
        subEl.textContent = `当前服务进程无作业 #${state.selectedJobId} 实时事件，已按 SimFS 持久化图块尝试记录重建时间线`;
      } else {
        subEl.textContent = "实时事件仅覆盖当前服务进程；作业结果与图块尝试记录已持久化至 SimFS";
      }
    }

    if (spansToShow.length === 0) {
      box.innerHTML = isCurrentScope
        ? `<span class="muted small">作业 #${escapeHtml(state.selectedJobId)} 暂无当前服务进程中的调度事件（若为服务重启前旧作业，可点击画布图块查看持久化尝试记录）</span>`
        : `<span class="muted small">等待调度事件（提交带延时的作业即可看到实时并行甘特图）...</span>`;
      return;
    }

    const now = Date.now();
    let minT = spansToShow[0].start_ms;
    spansToShow.forEach((s) => { if (s.start_ms < minT) minT = s.start_ms; });
    const hasRunning = spansToShow.some((s) => s.end_ms === null);
    let maxT = minT + 1000;
    spansToShow.forEach((s) => {
      const end = s.end_ms ?? (state.offlinePreview ? s.start_ms + 1600 : Math.min(now, s.start_ms + 15000));
      if (end > maxT) maxT = end;
    });
    if (!hasRunning) {
      maxT = Math.max(minT + 1000, maxT + 200);
    }

    const totalSec = Math.max(1, (maxT - minT) / 1000);
    const availPx = Math.max(360, (box.clientWidth || 600) - 144);
    const pxPerSec = Math.max(availPx / totalSec, 85);
    const trackWidthPx = Math.round(totalSec * pxPerSec);

    const pidSet = [];
    const pushPid = (p) => { if (p && !pidSet.includes(p)) pidSet.push(p); };
    if (fromPersisted) {
      spansToShow.forEach((s) => pushPid(s.pid));
    } else {
      state.knownPids.forEach((pid) => {
        if (spansToShow.some((s) => s.pid === pid) || !state.deadPids.has(pid)) pushPid(pid);
      });
      spansToShow.forEach((s) => pushPid(s.pid));
    }

    box.innerHTML = "";
    const inner = document.createElement("div");
    inner.className = "gantt-inner";
    inner.style.width = `${trackWidthPx + 116}px`;

    pidSet.forEach((pid) => {
      const row = document.createElement("div");
      row.className = "gantt-row";

      const isDead = !fromPersisted && state.deadPids.has(pid);
      const label = document.createElement("div");
      label.className = `gantt-pid ${isDead ? "dead" : ""}`;
      label.innerHTML = `<span class="gantt-pid-dot"></span><span>PID ${escapeHtml(pid)}${isDead ? " ✕" : ""}</span>`;
      row.appendChild(label);

      const track = document.createElement("div");
      track.className = "gantt-track";
      track.style.width = `${trackWidthPx}px`;

      const spans = spansToShow
        .filter((s) => s.pid === pid)
        .sort((a, b) => a.start_ms - b.start_ms);

      if (spans.length === 0) {
        const idleNote = document.createElement("span");
        idleNote.className = "gantt-idle-label";
        idleNote.textContent = "空闲（当前视图无任务）";
        track.appendChild(idleNote);
      } else {
        let prevRight = -1;
        spans.forEach((s) => {
          const end = s.end_ms ?? (state.offlinePreview ? s.start_ms + 1600 : Math.min(now, s.start_ms + 15000));
          let leftPx = Math.max(0, Math.round(((s.start_ms - minT) / 1000) * pxPerSec));
          if (leftPx < prevRight + 2) leftPx = prevRight + 2;
          const rawWidth = Math.round(((Math.max(end, s.start_ms + 40) - s.start_ms) / 1000) * pxPerSec) - 2;
          const widthPx = Math.max(6, Math.min(trackWidthPx - leftPx, rawWidth));
          if (widthPx <= 0) return;
          prevRight = leftPx + widthPx;

          const bar = document.createElement("div");
          bar.className = `gantt-bar prio-${escapeHtml(s.priority)} state-${escapeHtml(s.status)}`;
          bar.style.left = `${leftPx}px`;
          bar.style.width = `${widthPx}px`;
          const star = s.priority === "high" ? "★" : "";
          const suffix = s.status === "killed" ? " ✕" : "";
          if (widthPx >= 56) {
            bar.textContent = `J${s.job_id}:T${s.tile_id}${star}${suffix}`;
          } else if (widthPx >= 32) {
            bar.textContent = `T${s.tile_id}${star}`;
          }
          bar.title = `作业 #${s.job_id} 图块 #${s.tile_id} (尝试 #${s.attempt_id}, ${s.priority === "high" ? "高优" : "普通"}, ${statusLabel(s.status === "killed" ? "failed_killed" : s.status)})`;
          bar.addEventListener("click", () => {
            if (state.offlinePreview) return;
            state.selectedJobId = s.job_id;
            state.selectedTileId = s.tile_id;
            refreshAll();
          });
          track.appendChild(bar);
        });
      }

      row.appendChild(track);
      inner.appendChild(row);
    });

    const axis = document.createElement("div");
    axis.className = "gantt-axis";
    axis.innerHTML = `
      <span>0.0s (${escapeHtml(fmtTime(minT))})</span>
      <span>${(totalSec / 2).toFixed(1)}s</span>
      <span>${totalSec.toFixed(1)}s</span>
    `;
    inner.appendChild(axis);
    box.appendChild(inner);
  }

  // ---------- Local Static UI Preview Mode (for file:// inspection without Linux backend) ----------
  function enterOfflinePreview() {
    state.sessionEpoch++;
    state.offlinePreview = true;
    state.token = "offline-preview";
    state.username = "admin (预览)";
    state.role = "admin";
    state.selectedJobId = 1;
    state.ganttScope = "all";
    $("gantt-scope-group").querySelectorAll(".seg-btn").forEach((b) => {
      b.classList.toggle("active", b.dataset.scope === "all");
    });
    resetGanttState();
    showApp();

    const baseT = Date.now() - 6200;
    const demo = generateDemoImage();
    setPreview(demo.dataUrl, `${demo.filename} (${demo.width}×${demo.height})`);

    // KPIs
    $("worker-count").textContent = "4 忙碌 / 4 总数";
    $("kpi-workers").textContent = "4 / 4";
    $("kpi-workers-sub").textContent = "并行计算中";
    $("kpi-worker-dots").innerHTML = [4101, 4102, 4104, 4105]
      .map((p) => `<span class="kpi-dot busy" title="PID ${p}"></span>`).join("");
    $("kpi-queue-total").textContent = "3";
    $("kpi-queue-sub").textContent = "高优 1 · 普通 2";
    $("kpi-queue-bar").parentElement.classList.add("queue-split");
    $("kpi-queue-bar").parentElement.classList.remove("is-empty");
    $("kpi-queue-bar").style.width = "33%";
    $("kpi-disk-pct").textContent = "15.5%";
    $("kpi-disk-sub").textContent = "2544 / 16384 块";
    $("kpi-disk-bar").style.width = "15.5%";
    $("kpi-cache-rate").textContent = "88.5%";
    $("kpi-cache-sub").textContent = "1420 / 1605 次 (容量 256 块)";
    $("kpi-cache-bar").style.width = "88.5%";
    $("policy-badge").textContent = "调度策略：Priority (非抢占高优)";
    $("backup-status").textContent = `当前盘 Gen #12 · 最近备份 ${fmtDateTime(baseT)} · Gen #12`;
    $("fs-restore-btn").disabled = false;

    // Jobs list (newest first)
    const previewTime = fmtShortDateTime(baseT);
    $("jobs-list").innerHTML = `
      <div class="job-item prio-high">
        <div class="job-top"><span class="job-name" title="#2 campus_aerial.bmp">#2 campus_aerial.bmp</span><div class="job-actions"><span class="tag tag-high">★ 高优</span></div></div>
        <div class="job-sub"><span class="job-meta-text" title="admin · 3×3 模糊 (2×2) · ${previewTime}">admin · 3×3 模糊 (2×2) · ${previewTime}</span><span class="tag tag-completed">已完成 · 4/4</span></div>
        <div class="progress-bar"><div class="progress-fill done" style="width:100%"></div></div>
      </div>
      <div class="job-item prio-normal active">
        <div class="job-top"><span class="job-name" title="#1 demo_pattern_480x320.bmp">#1 demo_pattern_480x320.bmp</span><div class="job-actions"><span class="tag tag-normal">普通</span></div></div>
        <div class="job-sub"><span class="job-meta-text" title="user1 · 灰度化 (4×4) · ${previewTime}">user1 · 灰度化 (4×4) · ${previewTime}</span><span class="tag tag-running">执行中 · 10/16</span></div>
        <div class="progress-bar"><div class="progress-fill" style="width:62%"></div></div>
      </div>
    `;

    // Canvas tiles (slice grayscale preview from generated demo canvas)
    $("canvas-title").textContent = "作业 #1 — demo_pattern_480x320.bmp (界面预览)";
    $("canvas-meta").textContent = "算法: grayscale · 优先级: normal · 480×320px · 进度 10/16";
    const canvas = $("tile-canvas");
    canvas.className = `tile-canvas ${state.seamless ? "seamless" : ""}`;
    canvas.style.gridTemplateColumns = "repeat(4, 1fr)";
    canvas.innerHTML = "";
    const srcImg = new Image();
    srcImg.onload = () => {
      for (let i = 0; i < 16; i++) {
        const status = i < 10 ? "completed" : i < 14 ? "running" : "pending";
        const cell = document.createElement("div");
        cell.className = `tile-cell status-${status} ${i === 5 ? "selected" : ""}`;
        cell.style.aspectRatio = "120 / 80";
        if (status === "completed") {
          const tc = document.createElement("canvas");
          tc.width = 120; tc.height = 80;
          const tctx = tc.getContext("2d");
          tctx.filter = "grayscale(100%)";
          tctx.drawImage(srcImg, (i % 4) * 120, Math.floor(i / 4) * 80, 120, 80, 0, 0, 120, 80);
          const ti = document.createElement("img");
          ti.src = tc.toDataURL();
          cell.appendChild(ti);
        } else {
          const center = document.createElement("div");
          center.className = "tile-status-center";
          const activePreviewPids = [4101, 4102, 4104, 4105];
          center.textContent = status === "running" ? `PID ${activePreviewPids[i - 10]}` : "等待中";
          cell.appendChild(center);
        }
        const corner = document.createElement("div");
        corner.className = "tile-corner";
        corner.innerHTML = `<span class="tile-id-pill">#${i}</span>${i === 5 ? `<span class="retry-pill">重试×1</span>` : ""}`;
        cell.appendChild(corner);
        const hoverBar = document.createElement("div");
        hoverBar.className = "tile-hover-bar";
        hoverBar.innerHTML = `<span>${statusLabel(status)}</span><span>120×80</span>`;
        cell.appendChild(hoverBar);
        canvas.appendChild(cell);
      }
    };
    srcImg.src = demo.dataUrl;

    // History stepper for Tile #5
    $("history-subtitle").textContent = "作业 #1 · 图块 #5 · 共 2 次执行尝试";
    $("tile-history").innerHTML = `
      <div class="history-steps">
        <div class="step-card is-failed">
          <div class="step-num">1</div>
          <div>
            <div><strong>Worker PID 4103</strong> · 耗时 900 ms</div>
            <div class="step-meta"><span>入队 ${fmtTime(baseT)}</span><span>派发 ${fmtTime(baseT + 100)}</span><span>结束 ${fmtTime(baseT + 1000)}</span></div>
          </div>
          <span class="tag tag-failed">${statusLabel("failed_killed")}</span>
        </div>
        <div class="step-card is-completed">
          <div class="step-num">2</div>
          <div>
            <div><strong>Worker PID 4105</strong> · 耗时 900 ms</div>
            <div class="step-meta"><span>入队 ${fmtTime(baseT + 1020)}</span><span>派发 ${fmtTime(baseT + 2700)}</span><span>结束 ${fmtTime(baseT + 3600)}</span></div>
          </div>
          <span class="tag tag-completed">${statusLabel("completed")}</span>
        </div>
      </div>
    `;

    // Workers & Queues
    $("workers-list").innerHTML = [
      { pid: 4101, t: 10 }, { pid: 4102, t: 11 }, { pid: 4104, t: 12 }, { pid: 4105, t: 13 },
    ].map((w) => `
      <div class="worker-row">
        <div class="worker-info">
          <span class="worker-dot busy"></span>
          <div><div class="worker-title">PID ${w.pid}</div><div class="worker-sub">作业 #1 · 图块 #${w.t} (尝试 #1)</div></div>
        </div>
        <button class="btn btn-danger small" type="button" disabled>Kill</button>
      </div>
    `).join("");
    $("q-high-count").textContent = "1";
    $("q-normal-count").textContent = "2";
    $("q-high-list").innerHTML = `<span class="q-chip high">J3:T0</span>`;
    $("q-normal-list").innerHTML = `<span class="q-chip">J1:T14</span><span class="q-chip">J1:T15</span>`;

    // Gantt & Events
    const previewEvents = [
      { event_id: 1, timestamp_ms: baseT + 100, type: "DISPATCH", job_id: 1, tile_id: 0, attempt_id: 1, worker_pid: 4101, priority: "normal", message: "Worker 4101 picked tile 0 (attempt 1)" },
      { event_id: 2, timestamp_ms: baseT + 120, type: "DISPATCH", job_id: 1, tile_id: 1, attempt_id: 1, worker_pid: 4102, priority: "normal", message: "Worker 4102 picked tile 1 (attempt 1)" },
      { event_id: 3, timestamp_ms: baseT + 140, type: "DISPATCH", job_id: 1, tile_id: 5, attempt_id: 1, worker_pid: 4103, priority: "normal", message: "Worker 4103 picked tile 5 (attempt 1)" },
      { event_id: 4, timestamp_ms: baseT + 160, type: "DISPATCH", job_id: 1, tile_id: 2, attempt_id: 1, worker_pid: 4104, priority: "normal", message: "Worker 4104 picked tile 2 (attempt 1)" },
      { event_id: 5, timestamp_ms: baseT + 1000, type: "TILE_COMPLETE", job_id: 1, tile_id: 0, attempt_id: 1, worker_pid: 4101, priority: "normal", message: "Completed tile 0" },
      { event_id: 6, timestamp_ms: baseT + 1020, type: "WORKER_EXIT", job_id: 1, tile_id: 5, attempt_id: 1, worker_pid: 4103, priority: "normal", message: "Worker 4103 exited (SIGKILL)" },
      { event_id: 7, timestamp_ms: baseT + 1040, type: "REQUEUE", job_id: 1, tile_id: 5, attempt_id: 2, worker_pid: null, priority: "normal", message: "Tile 5 returned to normal queue" },
      { event_id: 8, timestamp_ms: baseT + 1080, type: "WORKER_SPAWN", job_id: null, tile_id: null, attempt_id: null, worker_pid: 4105, priority: null, message: "Spawned replacement worker 4105" },
      { event_id: 9, timestamp_ms: baseT + 1150, type: "DISPATCH", job_id: 2, tile_id: 0, attempt_id: 1, worker_pid: 4101, priority: "high", message: "Worker 4101 picked HIGH tile J2:T0" },
      { event_id: 10, timestamp_ms: baseT + 1180, type: "DISPATCH", job_id: 2, tile_id: 1, attempt_id: 1, worker_pid: 4105, priority: "high", message: "Worker 4105 picked HIGH tile J2:T1" },
      { event_id: 11, timestamp_ms: baseT + 2050, type: "TILE_COMPLETE", job_id: 2, tile_id: 0, attempt_id: 1, worker_pid: 4101, priority: "high", message: "Completed HIGH tile J2:T0" },
      { event_id: 12, timestamp_ms: baseT + 2100, type: "TILE_COMPLETE", job_id: 2, tile_id: 1, attempt_id: 1, worker_pid: 4105, priority: "high", message: "Completed HIGH tile J2:T1" },
      { event_id: 13, timestamp_ms: baseT + 2200, type: "TILE_COMPLETE", job_id: 1, tile_id: 1, attempt_id: 1, worker_pid: 4102, priority: "normal", message: "Completed tile 1" },
      { event_id: 14, timestamp_ms: baseT + 2300, type: "TILE_COMPLETE", job_id: 1, tile_id: 2, attempt_id: 1, worker_pid: 4104, priority: "normal", message: "Completed tile 2" },
      { event_id: 15, timestamp_ms: baseT + 2500, type: "DISPATCH", job_id: 1, tile_id: 5, attempt_id: 2, worker_pid: 4105, priority: "normal", message: "Worker 4105 picked retry tile 5 (attempt 2)" },
      { event_id: 16, timestamp_ms: baseT + 3400, type: "TILE_COMPLETE", job_id: 1, tile_id: 5, attempt_id: 2, worker_pid: 4105, priority: "normal", message: "Completed retry tile 5" },
      { event_id: 17, timestamp_ms: baseT + 3600, type: "DISPATCH", job_id: 1, tile_id: 10, attempt_id: 1, worker_pid: 4101, priority: "normal", message: "Worker 4101 picked tile 10" },
      { event_id: 18, timestamp_ms: baseT + 3650, type: "DISPATCH", job_id: 1, tile_id: 11, attempt_id: 1, worker_pid: 4102, priority: "normal", message: "Worker 4102 picked tile 11" },
      { event_id: 19, timestamp_ms: baseT + 3700, type: "DISPATCH", job_id: 1, tile_id: 12, attempt_id: 1, worker_pid: 4104, priority: "normal", message: "Worker 4104 picked tile 12" },
      { event_id: 20, timestamp_ms: baseT + 3750, type: "DISPATCH", job_id: 1, tile_id: 13, attempt_id: 1, worker_pid: 4105, priority: "normal", message: "Worker 4105 picked tile 13" },
    ];
    $("events-list").innerHTML = "";
    previewEvents.forEach((ev) => {
      ingestEventForGantt(ev);
      const item = document.createElement("div");
      item.className = `event-item ${ev.type}`;
      item.innerHTML = `<div class="event-head"><span class="event-type">${ev.type}</span><span class="event-time">${fmtTime(ev.timestamp_ms)}</span></div><div class="event-msg">${escapeHtml(ev.message)}</div>`;
      $("events-list").prepend(item);
    });
    renderGanttTimeline();
  }

  $("offline-preview-btn").addEventListener("click", enterOfflinePreview);

  async function fetchEvents() {
    const res = await apiFetch(`/api/events?since_id=${state.lastEventId}`);
    if (!res.ok) throw new Error("获取事件流失败");
    const data = await res.json();
    const events = data.events || [];
    if (events.length === 0) return;

    const list = $("events-list");
    events.forEach((ev) => {
      state.lastEventId = Math.max(state.lastEventId, ev.event_id);
      ingestEventForGantt(ev);
      const item = document.createElement("div");
      item.className = `event-item ${escapeHtml(ev.type)}`;
      item.innerHTML = `
        <div class="event-head">
          <span class="event-type">${escapeHtml(ev.type)}</span>
          <span class="event-time">${escapeHtml(fmtTime(ev.timestamp_ms))}</span>
        </div>
        <div class="event-msg">${escapeHtml(ev.message)}</div>
      `;
      list.prepend(item);
    });
  }

  showLogin();
})();
