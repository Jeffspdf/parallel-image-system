(() => {
  const state = {
    sessionEpoch: 0,
    token: null,
    username: null,
    role: null,
    selectedJobId: null,
    selectedTileId: null,
    lastEventId: 0,
    pollTimer: null,
    seamless: false,
    tileImageCache: new Map(), // `${jobId}:${tileId}` -> objectURL
    generatedDemo: null,       // { filename, base64, dataUrl, width, height }
    ganttSpans: [],            // { pid, job_id, tile_id, attempt_id, priority, start_ms, end_ms, status }
    deadPids: new Set(),
    knownPids: [],
    ganttOriginMs: null,
  };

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
    const res = await fetch(path, Object.assign({}, options, { headers }));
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
    $("kpi-strip").classList.toggle("hidden", !isAdmin);
    $("admin-workers-card").classList.toggle("hidden", !isAdmin);
    $("admin-queue-card").classList.toggle("hidden", !isAdmin);
    $("events-title").textContent = isAdmin ? "调度与故障事件流 (全局)" : "我的作业事件流";
  }

  function logout() {
    state.sessionEpoch++;
    if (state.pollTimer) clearInterval(state.pollTimer);
    state.pollTimer = null;
    state.token = null;
    state.username = null;
    state.role = null;
    state.selectedJobId = null;
    state.selectedTileId = null;
    state.lastEventId = 0;
    state.generatedDemo = null;
    state.tileImageCache.forEach((url) => URL.revokeObjectURL(url));
    state.tileImageCache.clear();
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
    if (!state.token) return;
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
    } catch (err) {
      // silent during polling unless auth failed
    }
  }

  async function fetchJobs() {
    const res = await apiFetch("/api/jobs");
    if (!res.ok) return;
    const data = await res.json();
    const list = $("jobs-list");
    const jobs = data.jobs || [];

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
      div.innerHTML = `
        <div class="job-top">
          <span class="job-name">#${escapeHtml(job.job_id)} ${escapeHtml(job.filename)}</span>
          <span class="tag tag-${escapeHtml(job.priority)}">${job.priority === "high" ? "★ 高优" : "普通"}</span>
        </div>
        <div class="job-sub">
          <span>${escapeHtml(job.owner)} · ${escapeHtml(job.operation)} (${escapeHtml(job.tile_rows)}×${escapeHtml(job.tile_cols)})</span>
          <span class="tag tag-${escapeHtml(job.status)}">${escapeHtml(job.completed_tiles)}/${escapeHtml(job.total_tiles)}</span>
        </div>
        <div class="progress-bar">
          <div class="progress-fill ${job.status === "completed" ? "done" : ""}" style="width:${pct}%"></div>
        </div>
      `;
      div.addEventListener("click", () => {
        state.selectedJobId = job.job_id;
        state.selectedTileId = null;
        $("tile-history").innerHTML = "未选择图块";
        refreshAll();
      });
      list.appendChild(div);
    });
  }

  async function loadTileBmp(jobId, tileId) {
    const key = `${jobId}:${tileId}`;
    if (state.tileImageCache.has(key)) return state.tileImageCache.get(key);
    const res = await apiFetch(`/api/jobs/${jobId}/tiles/${tileId}/image`);
    if (!res.ok) return null;
    const blob = await res.blob();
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
      `算法: ${job.operation} · 优先级: ${job.priority} · ${job.width}×${job.height}px · 进度 ${job.completed_tiles}/${job.total_tiles}`;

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
        loadTileBmp(job.job_id, tile.tile_id).then((url) => {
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
      hoverBar.innerHTML = `<span>${escapeHtml(tile.status)}</span><span>${escapeHtml(tile.w)}×${escapeHtml(tile.h)}</span>`;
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
          <span class="tag ${tagCls}">${escapeHtml(a.result)}</span>
        </div>
      `;
    }).join("");

    box.innerHTML = `<div class="history-steps">${cards}</div>`;
  }

  async function fetchClusterStatus() {
    const res = await apiFetch("/api/cluster/status");
    if (!res.ok) return;
    const data = await res.json();

    const workers = data.workers || [];
    const busyCount = workers.filter((w) => w.state === "busy").length;
    $("worker-count").textContent = `${busyCount} 忙碌 / ${workers.length} 总数`;
    $("kpi-workers").textContent = `${busyCount} / ${workers.length}`;
    $("kpi-workers-sub").textContent = busyCount > 0 ? "并行计算中" : "全部空闲就绪";
    $("kpi-worker-dots").innerHTML = workers
      .map((w) => `<span class="kpi-dot ${w.state === "busy" ? "busy" : "idle"}" title="PID ${escapeHtml(w.pid)} (${escapeHtml(w.state)})"></span>`)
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
      row.innerHTML = `
        <div class="worker-info">
          <span class="worker-dot ${w.state === "busy" ? "busy" : "idle"}"></span>
          <div style="min-width:0">
            <div class="worker-title">PID ${escapeHtml(w.pid)}</div>
            <div class="worker-sub">${busyText}</div>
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
        idleTag.textContent = "IDLE";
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
    $("kpi-queue-bar").style.width = `${Math.min(100, qTotal * 5)}%`;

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
    }
  }

  function ingestEventForGantt(ev) {
    const pid = ev.worker_pid;
    const ts = ev.timestamp_ms;
    if (pid && !state.knownPids.includes(pid)) state.knownPids.push(pid);

    if (ev.type === "DISPATCH" && pid) {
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

  function renderGanttTimeline() {
    const box = $("gantt-timeline");
    if (state.ganttSpans.length === 0) {
      box.innerHTML = `<span class="muted small">等待调度事件（提交带延时的作业即可看到实时并行甘特图）...</span>`;
      return;
    }

    const now = Date.now();
    const minT = state.ganttOriginMs ?? state.ganttSpans[0].start_ms;
    let maxT = now;
    state.ganttSpans.forEach((s) => {
      if (s.end_ms && s.end_ms > maxT) maxT = s.end_ms;
    });
    const totalDuration = Math.max(1000, maxT - minT);

    const activePids = state.knownPids.filter((pid) =>
      state.ganttSpans.some((s) => s.pid === pid) || !state.deadPids.has(pid)
    );

    box.innerHTML = "";
    activePids.forEach((pid) => {
      const row = document.createElement("div");
      row.className = "gantt-row";

      const isDead = state.deadPids.has(pid);
      const label = document.createElement("div");
      label.className = `gantt-pid ${isDead ? "dead" : ""}`;
      label.innerHTML = `<span class="gantt-pid-dot"></span><span>PID ${escapeHtml(pid)}${isDead ? " ✕" : ""}</span>`;
      row.appendChild(label);

      const track = document.createElement("div");
      track.className = "gantt-track";

      state.ganttSpans
        .filter((s) => s.pid === pid)
        .forEach((s) => {
          const end = s.end_ms ?? now;
          const leftPct = Math.max(0, ((s.start_ms - minT) / totalDuration) * 100);
          const widthPct = Math.max(2.2, ((Math.max(end, s.start_ms + 30) - s.start_ms) / totalDuration) * 100);

          const bar = document.createElement("div");
          bar.className = `gantt-bar prio-${escapeHtml(s.priority)} state-${escapeHtml(s.status)}`;
          bar.style.left = `${Math.min(97.5, leftPct)}%`;
          bar.style.width = `${Math.min(100 - leftPct, widthPct)}%`;
          const star = s.priority === "high" ? "★" : "";
          const suffix = s.status === "killed" ? " ✕" : "";
          bar.textContent = `J${s.job_id}:T${s.tile_id}${star}${suffix}`;
          bar.title = `作业 #${s.job_id} 图块 #${s.tile_id} (尝试 #${s.attempt_id}, ${s.priority}, ${s.status})`;
          bar.addEventListener("click", () => {
            state.selectedJobId = s.job_id;
            state.selectedTileId = s.tile_id;
            refreshAll();
          });
          track.appendChild(bar);
        });

      row.appendChild(track);
      box.appendChild(row);
    });

    const axis = document.createElement("div");
    axis.className = "gantt-axis";
    axis.innerHTML = `
      <span>0.0s (${escapeHtml(fmtTime(minT))})</span>
      <span>${(totalDuration / 2000).toFixed(1)}s</span>
      <span>${(totalDuration / 1000).toFixed(1)}s</span>
    `;
    box.appendChild(axis);
  }

  async function fetchEvents() {
    const res = await apiFetch(`/api/events?since_id=${state.lastEventId}`);
    if (!res.ok) return;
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
