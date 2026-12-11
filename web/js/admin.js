
(() => {
    const $ = id => document.getElementById(id);

    let lastHistoryRefresh = 0;

    function escapeHTML(value) {
        return String(value ?? "").replace(/[&<>"']/g, ch => ({
            "&": "&amp;",
            "<": "&lt;",
            ">": "&gt;",
            '"': "&quot;",
            "'": "&#39;"
        })[ch]);
    }

    async function loadHistory(jobs, token) {
        const events = [];

        for (const job of jobs) {
            for (const tile of job.tiles || []) {
                try {
                    const data = await PVApi.request(
                        `/api/jobs/${job.job_id}/tiles/${tile.tile_id}/history`
                    );

                    for (const attempt of data.attempts || []) {
                        events.push({
                            jobId: job.job_id,
                            tileId: tile.tile_id,
                            ...attempt
                        });
                    }
                } catch {}
            }
        }

        if (token !== PVApi.session.token) return;
        events.sort((a, b) =>
            (a.dispatched_epoch_ms || a.dispatched_ms || 0) -
            (b.dispatched_epoch_ms || b.dispatched_ms || 0)
        );

        $("admin-history").innerHTML = events.map(item => `
            <div class="history-item">
                <strong>Job ${escapeHTML(item.jobId)}
                    / Tile ${escapeHTML(item.tileId)}</strong>
                <div>
                    Attempt ${escapeHTML(item.attempt_id)}
                    | PID ${escapeHTML(item.pid)}
                    | ${escapeHTML(item.outcome)}
                </div>
                <div class="hint">
                    派发：${escapeHTML(item.dispatched_epoch_ms
                        ? new Date(item.dispatched_epoch_ms).toLocaleString()
                        : `${item.dispatched_ms} ms`)}
                    | 结束：${escapeHTML(item.ended_epoch_ms
                        ? new Date(item.ended_epoch_ms).toLocaleString()
                        : item.ended_ms == null ? "执行中" : `${item.ended_ms} ms`)}
                </div>
            </div>
        `).join("") || "<p>暂无执行历史</p>";
    }

    function render(state) {
        const jobs = state.jobs || [];
        const workers = state.workers || [];
        const queue = state.queue || [];
        $("admin-recovery-events").innerHTML = (state.events || []).filter(event =>
            event.type !== "tile_committed"
        ).slice(-20).reverse().map(event =>
            `<div class="history-item">${escapeHTML(event.epoch_ms
                ? new Date(event.epoch_ms).toLocaleString()
                : `${event.time_ms} ms`)}
            | ${escapeHTML(event.type)} | PID ${escapeHTML(event.pid)}
            | ${escapeHTML(event.detail)}</div>`
        ).join("") || "<p>暂无恢复事件</p>";

        $("stat-jobs").textContent = jobs.length;
        $("stat-workers").textContent = workers.length;
        $("stat-busy").textContent = workers.filter(
            worker => worker.assignment !== null
        ).length;
        $("stat-queue").textContent = queue.length;

        $("worker-list").innerHTML = workers.map(worker => {
            const busy = worker.assignment !== null;
            const assignment = worker.assignment;

            return `
                <tr>
                    <td>${escapeHTML(worker.pid)}</td>
                    <td>
                        ${worker.stopping ? "停止中" :
                          busy ? "忙碌" :
                          worker.ready ? "空闲" : "未就绪"}
                    </td>
                    <td>
                        ${assignment
                            ? `Job ${escapeHTML(assignment.job_id)}
                               / Tile ${escapeHTML(assignment.tile_id)}
                               / Attempt ${escapeHTML(assignment.attempt_id)}`
                            : "-"}
                    </td>
                    <td>
                        <button class="danger"
                            data-pid="${escapeHTML(worker.pid)}"
                            ${!busy || worker.stopping ? "disabled" : ""}>
                            终止
                        </button>
                    </td>
                </tr>
            `;
        }).join("") || "<tr><td colspan='4'>暂无 Worker</td></tr>";

        $("admin-jobs").innerHTML = jobs.map(job => `
            <tr>
                <td>${escapeHTML(job.job_id)}</td>
                <td>${escapeHTML(job.owner)}</td>
                <td>${escapeHTML(job.operation)}</td>
                <td>${escapeHTML(job.priority)}</td>
                <td>${job.committed_tiles}/${job.tile_count}</td>
            </tr>
        `).join("") || "<tr><td colspan='5'>暂无作业</td></tr>";

        $("queue-list").innerHTML = queue.map(item => `
            <div class="queue-item">
                Job ${escapeHTML(item.job_id)}
                | Tile ${escapeHTML(item.tile_id)}
                | Attempt ${escapeHTML(item.attempt_id)}
            </div>
        `).join("") || "<p>当前没有等待任务</p>";
    }

    async function refresh() {
        const token = PVApi.session.token;
        try {
            const state = await PVApi.request("/api/admin/state");
            if (token !== PVApi.session.token) return;
            render(state);

            const now = Date.now();

            if (now - lastHistoryRefresh >= 2000) {
                lastHistoryRefresh = now;
                await loadHistory(state.jobs || [], token);
            }
        } catch (error) {
            if (token !== PVApi.session.token) return;
            $("admin-message").textContent =
                `管理员状态获取失败：${error.message}`;
        }
    }

    function bind() {
        $("admin-jobs-toggle").addEventListener("click", () => {
            const content = $("admin-jobs-content");
            content.hidden = !content.hidden;
            const expanded = !content.hidden;
            $("admin-jobs-toggle").setAttribute("aria-expanded", String(expanded));
            $("admin-jobs-toggle").textContent = expanded
                ? "收起作业列表"
                : "展开作业列表";
        });

        $("admin-history-toggle").addEventListener("click", () => {
            const content = $("admin-history-content");
            content.hidden = !content.hidden;
            const expanded = !content.hidden;
            $("admin-history-toggle").setAttribute("aria-expanded", String(expanded));
            $("admin-history-toggle").textContent = expanded
                ? "收起历史与故障事件"
                : "展开历史与故障事件";
        });

        $("worker-list").addEventListener("click", async event => {
            const button = event.target.closest("[data-pid]");
            if (!button || button.disabled) return;

            const pid = button.dataset.pid;

            if (!confirm(`确定终止 Worker ${pid} 吗？`))
                return;

            try {
                await PVApi.request(
                    `/api/admin/workers/${encodeURIComponent(pid)}/terminate`,
                    { method: "POST" }
                );

                $("admin-message").textContent =
                    `已接受终止请求：PID ${pid}`;

                await refresh();
            } catch (error) {
                $("admin-message").textContent =
                    `终止失败：${error.message}`;
            }
        });
    }

    function reset() {
        lastHistoryRefresh = 0;
        $("admin-jobs-content").hidden = true;
        $("admin-jobs-toggle").setAttribute("aria-expanded", "false");
        $("admin-jobs-toggle").textContent = "展开作业列表";
        $("admin-history-content").hidden = true;
        $("admin-history-toggle").setAttribute("aria-expanded", "false");
        $("admin-history-toggle").textContent = "展开历史与故障事件";
        render({});
        $("admin-history").replaceChildren();
        $("admin-message").textContent = "";
    }

    window.AdminUI = { bind, refresh, reset };
})();
