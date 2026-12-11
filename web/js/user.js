
(() => {
    const $ = id => document.getElementById(id);
    let selectedJobId = null;
    let refreshInProgress = false;
    let detailInProgress = false;
    let historyRefreshInProgress = false;
    let lastHistoryRefresh = 0;
    let timelineRecords = [];
    let timelineWorkerCount = 0;
    let timelineSignature = "";
    let activeWorkerByTile = new Map();
    let canvasTiles = [];
    let previewKey = null;
    const previews = new Map();
    const timelineWindowMs = 8_000;

    function escapeHTML(value) {
        return String(value ?? "").replace(/[&<>"']/g, ch => ({
            "&": "&amp;",
            "<": "&lt;",
            ">": "&gt;",
            '"': "&quot;",
            "'": "&#39;"
        })[ch]);
    }

    function message(id, text) {
        $(id).textContent = text;
    }

    async function refresh() {
        if (refreshInProgress) return;

        refreshInProgress = true;
        const token = PVApi.session.token;
        try {
            const data = await PVApi.request("/api/jobs");
            if (token !== PVApi.session.token) return;
            const jobs = data.jobs || [];
            const tbody = $("user-jobs");

            tbody.innerHTML = jobs.map(job => `
                <tr>
                    <td>${escapeHTML(job.job_id)}</td>
                    <td>${escapeHTML(job.operation)}</td>
                    <td>${escapeHTML(job.priority)}</td>
                    <td>${job.committed_tiles}/${job.tile_count}</td>
                    <td>
                        <button data-job="${escapeHTML(job.job_id)}">
                            查看
                        </button>
                    </td>
                </tr>
            `).join("") || "<tr><td colspan='5'>暂无作业</td></tr>";

            if (selectedJobId && jobs.some(
                job => job.job_id === selectedJobId
            )) {
                await loadDetail(selectedJobId);
            }
        } catch (error) {
            if (token === PVApi.session.token)
                message("upload-message", `作业查询失败：${error.message}`);
        } finally {
            refreshInProgress = false;
        }
    }

    async function loadDetail(jobId) {
        if (selectedJobId !== jobId) {
            selectedJobId = jobId;
            clearTimeline();
            $("download-btn").disabled = true;
        }
        const token = PVApi.session.token;
        if (detailInProgress) return;

        detailInProgress = true;
        try {
            const job = await PVApi.request(
                `/api/jobs/${encodeURIComponent(jobId)}`
            );
            if (jobId !== selectedJobId || token !== PVApi.session.token) return;

            const total = job.tile_count || 0;
            const done = job.committed_tiles || 0;
            const percent = total ? done / total * 100 : 0;

            $("job-summary").textContent =
                `作业 ${job.job_id} | ${job.operation} | ${job.priority}`;

            $("job-progress").style.width = `${percent}%`;
            $("progress-label").textContent =
                `${done}/${total} (${percent.toFixed(1)}%)`;

            const tiles = job.tiles || [];
            const key = token + ":" + jobId;
            if (key !== previewKey) {
                for (const bitmap of previews.values()) bitmap.close();
                previews.clear();
                previewKey = key;
            }
            const missing = tiles.filter(tile => tile.state === "committed" && !previews.has(tile.tile_id));
            await Promise.all(missing.slice(0, 4).map(async tile => {
                try {
                    const path = `/api/jobs/${encodeURIComponent(jobId)}/tiles/${encodeURIComponent(tile.tile_id)}/pixels`;
                    const res = await fetch(path, {headers: {Authorization: `Bearer ${token}`}});
                    if (!res.ok) return;
                    const bitmap = await createImageBitmap(await res.blob());
                    if (selectedJobId === jobId && PVApi.session.token === token)
                        previews.set(tile.tile_id, bitmap);
                    else
                        bitmap.close();
                } catch {
                    // A subsequent poll retries the preview.
                }
            }));
            if (selectedJobId !== jobId || PVApi.session.token !== token) return;
            drawTiles(tiles.map(tile => ({...tile, bitmap: previews.get(tile.tile_id)})));
            if (timelineWorkerCount !== job.worker_count) {
                timelineWorkerCount = job.worker_count ?? 0;
                renderTimelineRecords();
            } else {
                updateTimeline();
            }
            if (Date.now() - lastHistoryRefresh >= 2000)
                refreshHistory(jobId);

            $("download-btn").disabled = job.result_ready !== true;
            message("download-message", job.error ? `作业未完成：${job.error}` : "");
        } catch (error) {
            if (token === PVApi.session.token && jobId === selectedJobId)
                message("download-message", `详情获取失败：${error.message}`);
        } finally {
            detailInProgress = false;
        }
    }

    async function refreshHistory(jobId) {
        if (historyRefreshInProgress ||
            Date.now() - lastHistoryRefresh < 2000) return;

        historyRefreshInProgress = true;
        const token = PVApi.session.token;
        lastHistoryRefresh = Date.now();
        try {
            const data = await PVApi.request(
                `/api/jobs/${encodeURIComponent(jobId)}/tiles/history`
            );
            const histories = data.history.map((attempts, index) => ({
                tileId: String(index + 1),
                attempts
            }));

            if (jobId !== selectedJobId || token !== PVApi.session.token) return;
            timelineRecords = histories.flatMap(item =>
                item.attempts.map(attempt => ({
                    ...attempt,
                    tile_id: item.tileId
                }))
            );
            renderTimelineRecords();
            if (canvasTiles.length)
                drawTiles(canvasTiles);
            $("user-history").innerHTML = histories.map(item => `
                <div class="history-item">
                    <strong>图块 ${escapeHTML(item.tileId)}</strong>
                    ${item.attempts.map(attempt => `
                        <div>
                            Attempt ${escapeHTML(attempt.attempt_id)}
                            | PID ${escapeHTML(attempt.pid)}
                            | ${escapeHTML(attempt.outcome)}
                        </div>
                    `).join("") || "<div>暂无执行记录</div>"}
                </div>
            `).join("");
        } catch {
            // Keep the last timeline until the next successful poll.
        } finally {
            historyRefreshInProgress = false;
        }
    }

    function clearTimeline() {
        timelineRecords = [];
        timelineSignature = "";
        activeWorkerByTile.clear();
        timelineWorkerCount = 0;
        $("worker-timeline-rows").replaceChildren();
        for (const tick of $("timeline-ruler").children)
            tick.textContent = "";
        $("timeline-message").textContent = "";
        if (canvasTiles.length)
            drawTiles(canvasTiles);
    }

    function timelineStatus(attempt, ended) {
        if (attempt.outcome === "committing") return "committing";
        if (attempt.outcome === "committed" ||
            attempt.outcome === "committed_recovered") return "committed";
        if (!ended && attempt.outcome === "running") return "running";
        return "failed";
    }

    function renderTimelineRecords() {
        const now = Date.now();
        const windowStart = now - timelineWindowMs;
        const records = timelineRecords
            .map(attempt => {
                const start = Number(attempt.dispatched_epoch_ms);
                const end = attempt.ended_epoch_ms === null ||
                    attempt.ended_epoch_ms === undefined
                    ? null : Number(attempt.ended_epoch_ms);
                if (!Number.isFinite(start) || start <= 0 ||
                    (end !== null && (!Number.isFinite(end) || end < start)) ||
                    (end === null && !["running", "committing"].includes(attempt.outcome)) ||
                    start > now || (end !== null && end < windowStart)) {
                    return null;
                }
                return {
                    attempt,
                    start,
                    end,
                    visibleStart: Math.max(start, windowStart),
                    status: timelineStatus(attempt, end !== null),
                    lane: -1
                };
            })
            .filter(Boolean)
            .sort((left, right) =>
                left.start - right.start ||
                Number(left.attempt.tile_id) - Number(right.attempt.tile_id) ||
                Number(left.attempt.attempt_id) - Number(right.attempt.attempt_id)
            );

        const laneEnds = Array(timelineWorkerCount).fill(Number.NEGATIVE_INFINITY);
        const lanePids = Array.from({length: timelineWorkerCount}, () => []);
        const pidLanes = new Map();
        for (const record of records) {
            const pid = String(record.attempt.pid);
            const preferred = pidLanes.get(pid);
            let lane = preferred !== undefined &&
                laneEnds[preferred] <= record.visibleStart
                ? preferred : -1;
            if (lane < 0 && preferred === undefined) {
                lane = lanePids.findIndex(
                    (pids, index) =>
                        pids.length === 0 && laneEnds[index] <= record.visibleStart
                );
            }
            if (lane < 0)
                lane = laneEnds.findIndex(end => end <= record.visibleStart);
            if (lane < 0) {
                lane = laneEnds.length;
                lanePids.push([]);
            }
            record.lane = lane;
            laneEnds[lane] = record.end === null
                ? Number.POSITIVE_INFINITY : record.end;
            pidLanes.set(pid, lane);
            if (!lanePids[lane].includes(pid))
                lanePids[lane].push(pid);
        }

        activeWorkerByTile = new Map();
        for (const record of records) {
            if (record.end === null &&
                ["running", "committing"].includes(record.attempt.outcome)) {
                activeWorkerByTile.set(String(record.attempt.tile_id), {
                    lane: record.lane,
                    pid: record.attempt.pid
                });
            }
        }

        const signature = records.map(record => [
            record.attempt.tile_id,
            record.attempt.attempt_id,
            record.attempt.pid,
            record.start,
            record.end,
            record.status,
            record.lane
        ].join(":")).join("|");
        const rows = $("worker-timeline-rows");
        while (rows.children.length < laneEnds.length) {
            const row = $("timeline-row-template").content.firstElementChild.cloneNode(true);
            const lane = rows.children.length;
            row.dataset.lane = String(lane);
            row.querySelector(".timeline-worker-label").textContent = `Worker ${lane + 1}`;
            rows.append(row);
        }

        if (signature !== timelineSignature) {
            const lanes = Array.from({length: laneEnds.length}, () => []);
            for (const record of records)
                lanes[record.lane].push(record);

            const existingBars = new Map(
                Array.from(
                    $("worker-timeline-rows").querySelectorAll(".timeline-bar")
                ).map(bar => [bar.dataset.key, bar])
            );
            const retainedKeys = new Set();
            for (let lane = 0; lane < lanes.length; lane++) {
                const track = $("worker-timeline-rows").children[lane]
                    .querySelector(".timeline-track");
                let position = track.firstElementChild;
                for (const record of lanes[lane]) {
                    const key = [
                        record.attempt.job_id,
                        record.attempt.tile_id,
                        record.attempt.attempt_id
                    ].join(":");
                    retainedKeys.add(key);
                    let bar = existingBars.get(key);
                    if (!bar)
                        bar = document.createElement("span");
                    bar.className = `timeline-bar timeline-bar-${record.status}`;
                    bar.dataset.key = key;
                    bar.dataset.start = String(record.start);
                    bar.dataset.end = record.end === null ? "" : String(record.end);
                    bar.dataset.running = String(record.end === null);
                    bar.dataset.jobId = record.attempt.job_id;
                    bar.dataset.tileId = record.attempt.tile_id;
                    bar.dataset.attemptId = record.attempt.attempt_id;
                    bar.dataset.pid = record.attempt.pid;
                    bar.dataset.outcome = record.attempt.outcome;
                    if (bar !== position)
                        track.insertBefore(bar, position);
                    position = bar.nextElementSibling;
                }
            }
            for (const [key, bar] of existingBars) {
                if (!retainedKeys.has(key))
                    bar.remove();
            }
            timelineSignature = signature;
        }
        while (rows.children.length > laneEnds.length)
            rows.lastElementChild.remove();
        $("timeline-message").textContent = records.length
            ? "显示最近 8 秒的实际任务区间；图块执行历史保留完整记录。"
            : "最近 8 秒内暂无 Worker 执行记录。";
        updateTimeline();
    }

    function updateTimeline() {
        if (!selectedJobId || !$("worker-timeline-rows")) return;

        const now = Date.now();
        const windowStart = now - timelineWindowMs;
        const duration = timelineWindowMs;
        const bars = Array.from(
            $("worker-timeline-rows").querySelectorAll(".timeline-bar")
        );
        bars.forEach(bar => {
            const start = Number(bar.dataset.start);
            const actualEnd = bar.dataset.running === "true"
                ? now : Number(bar.dataset.end);
            bar.hidden = actualEnd < windowStart || start > now;
            const visibleStart = Math.max(start, windowStart);
            const visibleEnd = Math.min(actualEnd, now);
            const left = (visibleStart - windowStart) / duration * 100;
            const width = Math.max(
                0, (visibleEnd - visibleStart) / duration * 100
            );
            bar.style.left = `${left}%`;
            bar.style.width = `${width}%`;
            const tileLabel = `Tile ${bar.dataset.tileId}`;
            const label = bar.offsetWidth >= 54
                ? tileLabel
                : bar.offsetWidth >= 26
                    ? `T${bar.dataset.tileId}`
                    : "";
            if (bar.textContent !== label)
                bar.textContent = label;

            const startedAt = new Date(start);
            const elapsedMs = Math.max(0, actualEnd - start);
            const durationText = `${(elapsedMs / 1000).toFixed(1)} 秒`;
            const running = bar.dataset.running === "true";
            const endText = running
                ? `正在运行（已运行 ${durationText}）`
                : new Date(actualEnd).toLocaleString();
            const row = bar.closest(".timeline-worker-row");
            const worker = `Worker ${Number(row.dataset.lane) + 1}`;
            const title =
                `Job ${bar.dataset.jobId} · Tile ${bar.dataset.tileId}` +
                ` · Attempt ${bar.dataset.attemptId}` +
                ` · ${worker} / PID ${bar.dataset.pid}` +
                ` · 状态 ${bar.dataset.outcome}` +
                ` · 开始 ${startedAt.toLocaleString()}` +
                ` · 结束 ${endText}` +
                ` · 持续 ${durationText}`;
            if (bar.title !== title)
                bar.title = title;
            if (bar.getAttribute("aria-label") !== title)
                bar.setAttribute("aria-label", title);
        });

        const ticks = Array.from($("timeline-ruler").children);
        ticks.forEach((tick, index) => {
            const fraction = index / (ticks.length - 1);
            tick.style.left = `${fraction * 100}%`;
            tick.textContent = new Date(
                windowStart + duration * fraction
            ).toLocaleTimeString([], {
                hour: "2-digit",
                minute: "2-digit",
                second: "2-digit",
                hour12: false
            });
        });
    }

    function drawTiles(tiles) {
        canvasTiles = tiles;
        const canvas = $("tile-canvas");
        const ctx = canvas.getContext("2d");

        ctx.clearRect(0, 0, canvas.width, canvas.height);

        if (!tiles.length) {
            ctx.fillStyle = "#8993a5";
            ctx.fillText("暂无图块", 20, 30);
            $("tile-pixel-hint").textContent = "暂无图块像素数据。";
            return;
        }

        const maxX = Math.max(...tiles.map(t => t.x + t.width));
        const maxY = Math.max(...tiles.map(t => t.y + t.height));

        const scale = Math.min(
            (canvas.width - 30) / maxX,
            (canvas.height - 30) / maxY
        );

        const colors = {
            ready: "#e5b64c",
            running: "#4385d6",
            committing: "#9567b7",
            committed: "#42a078",
            failed: "#b95f5f"
        };

        let pixelError = null;
        tiles.forEach(tile => {
            const x = 15 + tile.x * scale;
            const y = 15 + tile.y * scale;
            const width = Math.max(1, tile.width * scale - 2);
            const height = Math.max(1, tile.height * scale - 2);

            ctx.fillStyle = colors[tile.state] || "#999";
            ctx.fillRect(x, y, width, height);

            if (tile.state === "committed" && tile.bitmap) {
                ctx.drawImage(tile.bitmap, x, y, width, height);
            } else if (tile.state === "committed" && tile.pixels !== undefined) {
                try {
                    drawTilePixels(ctx, tile, x, y, width, height);
                } catch (error) {
                    pixelError = `图块 ${tile.tile_id} 像素数据无效：${error.message}`;
                }
            }

            const worker = activeWorkerByTile.get(String(tile.tile_id));
            if (worker && ["running", "committing"].includes(tile.state)) {
                const label = `W${worker.lane + 1}`;
                const fontSize = Math.max(9, Math.min(16, height * 0.3));
                ctx.save();
                ctx.beginPath();
                ctx.rect(x, y, width, height);
                ctx.clip();
                ctx.font = `bold ${fontSize}px sans-serif`;
                ctx.textAlign = "center";
                ctx.textBaseline = "middle";
                const textWidth = ctx.measureText(label).width;
                const labelWidth = Math.min(width, textWidth + 8);
                const labelHeight = Math.min(height, fontSize + 6);
                ctx.fillStyle = "rgba(20, 32, 48, 0.72)";
                ctx.fillRect(
                    x + (width - labelWidth) / 2,
                    y + (height - labelHeight) / 2,
                    labelWidth,
                    labelHeight
                );
                ctx.fillStyle = "#ffffff";
                ctx.fillText(
                    label,
                    x + width / 2,
                    y + height / 2,
                    Math.max(1, width - 2)
                );
                ctx.restore();
            }

            ctx.strokeStyle = "#ffffff";
            ctx.strokeRect(
                x, y,
                tile.width * scale,
                tile.height * scale
            );
        });

        const hasPixels = tiles.some(
            tile => tile.state === "committed" && (tile.bitmap || tile.pixels !== undefined)
        );
        $("tile-pixel-hint").textContent = pixelError || (
            hasPixels
                ? "绿色图块已显示提交的像素数据；其余图块显示调度状态。"
                : "等待已提交图块的预览。"
        );
    }

    function drawTilePixels(ctx, tile, x, y, width, height) {
        const pixels = tile.pixels;
        let bytes;

        if (typeof pixels === "string") {
            const binary = atob(pixels);
            bytes = Uint8Array.from(binary, char => char.charCodeAt(0));
        } else if (Array.isArray(pixels) ||
                   pixels instanceof Uint8Array ||
                   pixels instanceof Uint8ClampedArray) {
            if (Array.isArray(pixels) && pixels.some(
                value => !Number.isInteger(value) || value < 0 || value > 255
            )) {
                throw new Error("像素数组元素必须是 0 到 255 的整数");
            }
            bytes = Uint8Array.from(pixels);
        } else {
            throw new Error("pixels 必须是字节数组或 Base64 字符串");
        }

        const channels = Number(tile.channels);
        if (![1, 3, 4].includes(channels)) {
            throw new Error("channels 必须为 1、3 或 4");
        }
        const expected = tile.width * tile.height * channels;
        if (!Number.isSafeInteger(expected) || bytes.length !== expected) {
            throw new Error("像素字节数与图块尺寸不匹配");
        }

        const imageCanvas = document.createElement("canvas");
        imageCanvas.width = tile.width;
        imageCanvas.height = tile.height;
        const imageContext = imageCanvas.getContext("2d");
        const imageData = imageContext.createImageData(tile.width, tile.height);

        for (let source = 0, target = 0; source < bytes.length;
             source += channels, target += 4) {
            if (channels === 1) {
                imageData.data[target] = bytes[source];
                imageData.data[target + 1] = bytes[source];
                imageData.data[target + 2] = bytes[source];
                imageData.data[target + 3] = 255;
            } else {
                imageData.data[target] = bytes[source + 2];
                imageData.data[target + 1] = bytes[source + 1];
                imageData.data[target + 2] = bytes[source];
                imageData.data[target + 3] =
                    channels === 4 ? bytes[source + 3] : 255;
            }
        }

        imageContext.putImageData(imageData, 0, 0);
        ctx.drawImage(imageCanvas, x, y, width, height);
    }

    function bind() {
        $("user-jobs").addEventListener("click", event => {
            const button = event.target.closest("[data-job]");
            if (button) loadDetail(button.dataset.job);
        });

        $("user-refresh").addEventListener("click", refresh);

        $("history-toggle").addEventListener("click", () => {
            const history = $("user-history");
            history.hidden = !history.hidden;
            const expanded = !history.hidden;
            $("history-toggle").setAttribute("aria-expanded", String(expanded));
            $("history-toggle").textContent = expanded
                ? "收起图块执行历史"
                : "展开图块执行历史";
        });

        $("jobs-toggle").addEventListener("click", () => {
            const content = $("jobs-content");
            content.hidden = !content.hidden;
            const expanded = !content.hidden;
            $("jobs-toggle").setAttribute("aria-expanded", String(expanded));
            $("jobs-toggle").textContent = expanded
                ? "收起作业列表"
                : "展开作业列表";
        });

        $("upload-form").addEventListener("submit", async event => {
            event.preventDefault();
            message("upload-message", "正在提交……");

            try {
                const submittedJob = await PVApi.uploadJob(new FormData(event.target));
                if (!submittedJob?.job_id)
                    throw new Error("服务器未返回作业 ID");
                const jobId = String(submittedJob.job_id);

                selectedJobId = jobId;
                clearTimeline();
                lastHistoryRefresh = 0;
                $("download-btn").disabled = true;
                await refresh();
                $("job-detail-panel").scrollIntoView({
                    behavior: "smooth",
                    block: "start"
                });
                message("upload-message", "提交成功");
            } catch (error) {
                message(
                    "upload-message",
                    `提交失败：${error.message}`
                );
            }
        });

        $("download-btn").addEventListener("click", async () => {
            if (!selectedJobId) return;

            try {
                const blob = await PVApi.downloadJob(selectedJobId);
                const url = URL.createObjectURL(blob);
                const link = document.createElement("a");

                link.href = url;
                link.download = `job-${selectedJobId}.png`;
                link.click();

                URL.revokeObjectURL(url);
            } catch (error) {
                message("download-message", `下载暂不可用：${error.message}`);
            }
        });
    }

    function reset() {
        selectedJobId = null;
        lastHistoryRefresh = 0;
        clearTimeline();
        canvasTiles = [];
        previewKey = null;
        for (const bitmap of previews.values()) bitmap.close();
        previews.clear();
        $("upload-form").reset();
        $("user-jobs").replaceChildren();
        $("jobs-content").hidden = true;
        $("jobs-toggle").setAttribute("aria-expanded", "false");
        $("jobs-toggle").textContent = "展开作业列表";
        $("user-history").replaceChildren();
        $("user-history").hidden = true;
        $("history-toggle").setAttribute("aria-expanded", "false");
        $("history-toggle").textContent = "展开图块执行历史";
        message("upload-message", "");
        message("download-message", "");
        message("job-summary", "请选择一个作业。");
        message("progress-label", "0%");
        $("job-progress").style.width = "0%";
        $("download-btn").disabled = true;
        drawTiles([]);
    }

    window.UserUI = { bind, refresh, drawTiles, reset };
})();
