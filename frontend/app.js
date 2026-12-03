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
    tileImageCache: new Map(), // `${jobId}:${tileId}` -> objectURL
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

  function resetWorkspaceView() {
    $("jobs-list").innerHTML = `<div class="muted small">暂无作业</div>`;
    $("canvas-title").textContent = "图像处理画布";
    $("canvas-meta").textContent = "请在左侧选择或提交一个作业";
    $("download-btn").classList.add("hidden");
    const canvas = $("tile-canvas");
    canvas.className = "tile-canvas empty-state";
    canvas.style.gridTemplateColumns = "";
    canvas.textContent = "暂无选中作业";
    $("history-subtitle").textContent = "点击上方画布中的任意图块查看";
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

  // 将任意浏览器支持的图片编码为 24-bit 无压缩 BMP (与 C++ 后端约定格式)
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

    const w = img.naturalWidth;
    const h = img.naturalHeight;

    const canvas = document.createElement("canvas");
    canvas.width = w;
    canvas.height = h;
    const ctx = canvas.getContext("2d");
    ctx.drawImage(img, 0, 0, w, h);
    const rgba = ctx.getImageData(0, 0, w, h).data;

    const rowStride = Math.floor((w * 3 + 3) / 4) * 4;
    const pixelDataSize = rowStride * h;
    const fileSize = 54 + pixelDataSize;
    const buf = new ArrayBuffer(fileSize);
    const view = new DataView(buf);
    const bytes = new Uint8Array(buf);

    // BMP File Header (14 bytes)
    view.setUint8(0, 0x42); // 'B'
    view.setUint8(1, 0x4d); // 'M'
    view.setUint32(2, fileSize, true);
    view.setUint32(10, 54, true); // Pixel data offset

    // DIB Header BITMAPINFOHEADER (40 bytes)
    view.setUint32(14, 40, true);
    view.setInt32(18, w, true);
    view.setInt32(22, h, true); // bottom-up
    view.setUint16(26, 1, true); // planes
    view.setUint16(28, 24, true); // bpp
    view.setUint32(30, 0, true); // BI_RGB
    view.setUint32(34, pixelDataSize, true);

    for (let y = 0; y < h; y++) {
      const srcY = h - 1 - y;
      const rowOffset = 54 + y * rowStride;
      for (let x = 0; x < w; x++) {
        const srcIdx = (srcY * w + x) * 4;
        const dstIdx = rowOffset + x * 3;
        bytes[dstIdx] = rgba[srcIdx + 2];     // B
        bytes[dstIdx + 1] = rgba[srcIdx + 1]; // G
        bytes[dstIdx + 2] = rgba[srcIdx];     // R
      }
    }

    let binary = "";
    const chunkSize = 0x8000;
    for (let i = 0; i < bytes.length; i += chunkSize) {
      binary += String.fromCharCode.apply(null, bytes.subarray(i, i + chunkSize));
    }
    return { base64: btoa(binary), width: w, height: h };
  }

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
    $("user-badge").textContent = `${state.username} (${state.role === "admin" ? "管理员" : "普通用户"})`;

    if (state.role === "admin") {
      $("admin-col").classList.remove("hidden");
      $("app-view").classList.remove("user-only");
    } else {
      $("admin-col").classList.add("hidden");
      $("app-view").classList.add("user-only");
    }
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
    state.tileImageCache.forEach((url) => URL.revokeObjectURL(url));
    state.tileImageCache.clear();
    resetWorkspaceView();
    $("workers-list").innerHTML = "";
    $("q-high-count").textContent = "(0)";
    $("q-normal-count").textContent = "(0)";
    $("q-high-list").innerHTML = "";
    $("q-normal-list").innerHTML = "";
    $("fs-stats").textContent = "等待数据...";
    $("events-list").innerHTML = "";
    showLogin();
  }

  document.querySelectorAll(".btn-chip").forEach((btn) => {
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
      if (!res.ok) {
        throw new Error(data.error || "登录失败");
      }
      state.token = data.token;
      state.username = data.username;
      state.role = data.role;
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
  $("image-input").addEventListener("change", () => {
    const f = $("image-input").files[0];
    $("preview-info").textContent = f ? `已选：${f.name} (${(f.size / 1024).toFixed(1)} KB)` : "";
  });

  $("job-form").addEventListener("submit", async (e) => {
    e.preventDefault();
    $("submit-error").classList.add("hidden");
    const file = $("image-input").files[0];
    if (!file) return;

    const [tileRows, tileCols] = $("grid-select").value.split("x").map(Number);
    const operation = $("op-select").value;
    const priority = $("priority-select").value;
    const demoDelay = Math.max(0, Number($("delay-input").value) || 0);

    try {
      const { base64 } = await fileToBmp24Base64(file);
      const res = await apiFetch("/api/jobs", {
        method: "POST",
        json: {
          filename: file.name.replace(/\.[^.]+$/, "") + ".bmp",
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
  $("clear-events-btn").addEventListener("click", () => {
    $("events-list").innerHTML = "";
  });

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
        await fetchEvents();
      }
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

    if (state.selectedJobId === null) {
      state.selectedJobId = jobs[0].job_id;
    }

    list.innerHTML = "";
    jobs.forEach((job) => {
      const div = document.createElement("div");
      div.className = `job-item ${job.job_id === state.selectedJobId ? "active" : ""}`;
      const pct = job.total_tiles > 0 ? Math.round((job.completed_tiles / job.total_tiles) * 100) : 0;
      div.innerHTML = `
        <div class="job-top">
          <span>#${escapeHtml(job.job_id)} ${escapeHtml(job.filename)}</span>
          <span class="tag tag-${escapeHtml(job.priority)}">${job.priority === "high" ? "高优" : "普通"}</span>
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
      `操作: ${job.operation} | 优先级: ${job.priority} | 尺寸: ${job.width}×${job.height} | 进度: ${job.completed_tiles}/${job.total_tiles}`;

    if (job.status === "completed") {
      $("download-btn").classList.remove("hidden");
    } else {
      $("download-btn").classList.add("hidden");
    }

    const canvas = $("tile-canvas");
    canvas.classList.remove("empty-state");
    canvas.style.gridTemplateColumns = `repeat(${job.tile_cols}, 1fr)`;
    canvas.innerHTML = "";

    for (const tile of tiles) {
      const cell = document.createElement("div");
      cell.className = `tile-cell status-${tile.status} ${state.selectedTileId === tile.tile_id ? "selected" : ""}`;

      if (tile.status === "completed") {
        const img = document.createElement("img");
        loadTileBmp(job.job_id, tile.tile_id).then((url) => {
          if (url) img.src = url;
        });
        cell.appendChild(img);
      }

      const overlay = document.createElement("div");
      overlay.className = "tile-overlay";
      const pidText = tile.status === "running" && tile.current_pid ? `PID ${tile.current_pid}` : tile.status;
      const retryBadge = tile.retry_count > 0 ? `<span class="retry-pill">重试×${tile.retry_count}</span>` : "";
      overlay.innerHTML = `
        <div class="tile-top">
          <span>#${tile.tile_id}</span>
          ${retryBadge}
        </div>
        <div class="tile-bot">
          <span>${pidText}</span>
          <span>${tile.w}×${tile.h}</span>
        </div>
      `;
      cell.appendChild(overlay);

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
    $("history-subtitle").textContent = `作业 #${jobId} · 图块 #${tileId} (共 ${data.attempts.length} 次尝试)`;
    const box = $("tile-history");
    if (!data.attempts || data.attempts.length === 0) {
      box.innerHTML = `<div class="muted small">该图块尚未被派发</div>`;
      return;
    }

    const rows = data.attempts.map((a) => `
      <tr>
        <td>#${escapeHtml(a.attempt_id)}</td>
        <td>${escapeHtml(a.worker_pid || "-")}</td>
        <td>${escapeHtml(fmtTime(a.enqueued_at_ms))}</td>
        <td>${escapeHtml(fmtTime(a.dispatched_at_ms))}</td>
        <td>${escapeHtml(fmtTime(a.ended_at_ms))}</td>
        <td><span class="tag ${a.result === "completed" ? "tag-completed" : a.result === "running" ? "tag-running" : "tag-high"}">${escapeHtml(a.result)}</span></td>
      </tr>
    `).join("");

    box.innerHTML = `
      <table class="history-table">
        <thead>
          <tr><th>尝试</th><th>进程 PID</th><th>入队时间</th><th>派发时间</th><th>结束时间</th><th>结果</th></tr>
        </thead>
        <tbody>${rows}</tbody>
      </table>
    `;
  }

  async function fetchClusterStatus() {
    const res = await apiFetch("/api/cluster/status");
    if (!res.ok) return;
    const data = await res.json();

    // Workers
    const workers = data.workers || [];
    $("worker-count").textContent = `${workers.length} 个进程`;
    const wList = $("workers-list");
    wList.innerHTML = "";
    workers.forEach((w) => {
      const row = document.createElement("div");
      row.className = "worker-row";
      const busyText = w.state === "busy"
        ? `作业 #${w.job_id} 图块 #${w.tile_id} (尝试 ${w.attempt_id})`
        : "空闲等待中";
      row.innerHTML = `
        <div>
          <strong>PID ${w.pid}</strong>
          <div class="muted small">${busyText}</div>
        </div>
      `;
      if (w.state === "busy") {
        const killBtn = document.createElement("button");
        killBtn.className = "btn btn-danger small";
        killBtn.textContent = "终止进程";
        killBtn.addEventListener("click", async () => {
          await apiFetch(`/api/workers/${w.pid}/kill`, { method: "POST" });
          await refreshAll();
        });
        row.appendChild(killBtn);
      } else {
        const idleTag = document.createElement("span");
        idleTag.className = "tag tag-queued";
        idleTag.textContent = "idle";
        row.appendChild(idleTag);
      }
      wList.appendChild(row);
    });

    // Queues
    const qHigh = (data.ready_queue && data.ready_queue.high) || [];
    const qNormal = (data.ready_queue && data.ready_queue.normal) || [];
    $("q-high-count").textContent = `(${qHigh.length})`;
    $("q-normal-count").textContent = `(${qNormal.length})`;
    $("q-high-list").innerHTML = qHigh.length
      ? qHigh.map((i) => `<span class="q-chip">J${i.job_id}:T${i.tile_id}</span>`).join("")
      : `<span class="muted small">空</span>`;
    $("q-normal-list").innerHTML = qNormal.length
      ? qNormal.map((i) => `<span class="q-chip">J${i.job_id}:T${i.tile_id}</span>`).join("")
      : `<span class="muted small">空</span>`;

    // FS stats
    if (data.fs_stats) {
      const fs = data.fs_stats;
      const totalHits = (fs.cache_hits || 0) + (fs.cache_misses || 0);
      const hitRate = totalHits > 0 ? ((fs.cache_hits / totalHits) * 100).toFixed(1) + "%" : "-";
      const usedBlocks = (fs.total_blocks || 0) - (fs.free_blocks || 0);
      $("fs-stats").innerHTML = `
        <div>磁盘总块数：${fs.total_blocks}</div>
        <div>已用/空闲：${usedBlocks} / ${fs.free_blocks}</div>
        <div>LRU 缓存容量：${fs.cache_capacity} 块</div>
        <div>缓存命中率：${hitRate} (${fs.cache_hits}/${totalHits})</div>
      `;
    }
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
      const item = document.createElement("div");
      item.className = `event-item ${escapeHtml(ev.type)}`;
      item.innerHTML = `
        <div><span class="event-time">${escapeHtml(fmtTime(ev.timestamp_ms))}</span><strong>${escapeHtml(ev.type)}</strong></div>
        <div>${escapeHtml(ev.message)}</div>
      `;
      list.prepend(item);
    });
  }

  showLogin();
})();
