
(() => {
    const $ = id => document.getElementById(id);
    let selectedJobId = null;
    let refreshInProgress = false;
    let detailInProgress = false;
    let historyRefreshInProgress = false;
    let lastHistoryRefresh = 0;
    let previewKey = null;
    const previews = new Map();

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
            if (Date.now() - lastHistoryRefresh >= 2000)
                refreshHistory(jobId, job.tiles || []);

            $("download-btn").disabled = job.result_ready !== true;
            message("download-message", job.error ? `作业未完成：${job.error}` : "");
        } catch (error) {
            if (token === PVApi.session.token && jobId === selectedJobId)
                message("download-message", `详情获取失败：${error.message}`);
        } finally {
            detailInProgress = false;
        }
    }

    async function refreshHistory(jobId, tiles) {
        if (historyRefreshInProgress ||
            Date.now() - lastHistoryRefresh < 2000) return;

        historyRefreshInProgress = true;
        const token = PVApi.session.token;
        lastHistoryRefresh = Date.now();
        try {
            const histories = await Promise.all(
                tiles.map(async tile => {
                    try {
                        const result = await PVApi.request(
                            `/api/jobs/${encodeURIComponent(jobId)}/tiles/${encodeURIComponent(tile.tile_id)}/history`
                        );

                        return {
                            tileId: tile.tile_id,
                            attempts: result.attempts || []
                        };
                    } catch {
                        return { tileId: tile.tile_id, attempts: [] };
                    }
                })
            );

            if (jobId !== selectedJobId || token !== PVApi.session.token) return;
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
        } finally {
            historyRefreshInProgress = false;
        }
    }

    function drawTiles(tiles) {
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

        $("upload-form").addEventListener("submit", async event => {
            event.preventDefault();
            message("upload-message", "正在提交……");

            try {
                await PVApi.uploadJob(new FormData(event.target));
                message("upload-message", "提交成功");
                await refresh();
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
        previewKey = null;
        for (const bitmap of previews.values()) bitmap.close();
        previews.clear();
        $("upload-form").reset();
        $("user-jobs").replaceChildren();
        $("user-history").replaceChildren();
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
