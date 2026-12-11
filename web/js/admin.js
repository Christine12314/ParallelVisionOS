
(() => {
    const $ = id => document.getElementById(id);

    let lastHistoryRefresh = 0;
    let historyLoading = false;
    let faultUpdating = false;
    const manualTerminations = [];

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
            if (token !== PVApi.session.token || !$("admin-execution-history").open) return;
            try {
                const data = await PVApi.request(
                    `/api/jobs/${encodeURIComponent(job.job_id)}/tiles/history`
                );
                data.history.forEach((attempts, index) => {
                    for (const attempt of attempts)
                        events.push({...attempt, jobId: job.job_id, tileId: index + 1});
                });
            } catch {}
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

    function clockTime(epoch) {
        return epoch == null ? "—" : new Date(epoch).toLocaleTimeString(undefined, {
            hour: "2-digit", minute: "2-digit", second: "2-digit", fractionalSecondDigits: 3
        });
    }

    function renderPool(pool) {
        const canvas = $("pool-chart");
        const ctx = canvas.getContext("2d");
        const {width, height} = canvas;
        ctx.clearRect(0, 0, width, height);
        $("pool-summary").textContent = pool
            ? `当前 ${pool.current} / 目标 ${pool.target} · ${pool.dynamic ? "动态进程池" : "固定进程池"}`
            : "";
        const samples = pool?.changes || [];
        const reasons = {
            initial: "进程池启动",
            sustained_backlog: "Worker 持续满载且预计积压超过启动门槛",
            idle_timeout: "队列为空且 Worker 超过空闲保温期",
            scaled_down_reaped: "缩容进程已回收",
            worker_reaped: "退出进程已回收",
            replacement_spawned: "故障恢复补充 Worker"
        };
        const resizeLabels = {sustained_backlog: "扩容", idle_timeout: "缩容"};
        $("pool-events").innerHTML = samples.slice(-10).reverse().map(sample => `
            <div class="history-item">
                ${resizeLabels[sample.reason] ? `<strong class="monitor-badge resize-${sample.reason}">${resizeLabels[sample.reason]}</strong>` : ""}
                ${escapeHTML(clockTime(sample.epoch_ms))}
                · ${escapeHTML(reasons[sample.reason] ?? sample.reason)}
                · 当前 ${escapeHTML(sample.current)} / 目标 ${escapeHTML(sample.target)}
                ${sample.reason === "sustained_backlog" ? ` · 等待 ${escapeHTML(sample.queued_tiles)} 块` : ""}
            </div>`
        ).join("");
        if (!samples.length) return;

        const now = pool.epoch_ms;
        const start = Math.min(samples[0].epoch_ms, now - 1000);
        const max = Math.max(4, ...samples.map(sample => Math.max(sample.current, sample.target)));
        const bottom = height - 28;
        const x = time => 30 + (time - start) / (now - start) * (width - 52);
        const y = count => bottom - count / max * (bottom - 12);
        ctx.font = "12px system-ui";
        ctx.fillStyle = "#52627a";
        for (let count = 0; count <= max; count += 2) {
            ctx.fillText(String(count), 6, y(count) + 4);
            ctx.strokeStyle = "#dce4ef";
            ctx.beginPath();
            ctx.moveTo(30, y(count));
            ctx.lineTo(width - 22, y(count));
            ctx.stroke();
        }
        ctx.fillText(clockTime(start), 30, height - 8);
        ctx.textAlign = "right";
        ctx.fillText(clockTime(now), width - 22, height - 8);
        ctx.textAlign = "left";
        for (const [field, color, dash, lineWidth] of [
            ["current", "#4385d6", [], 4], ["target", "#aa631a", [6, 4], 2]
        ]) {
            ctx.strokeStyle = color;
            ctx.lineWidth = lineWidth;
            ctx.setLineDash(dash);
            ctx.beginPath();
            ctx.moveTo(x(samples[0].epoch_ms), y(samples[0][field]));
            for (let i = 1; i < samples.length; i++) {
                ctx.lineTo(x(samples[i].epoch_ms), y(samples[i - 1][field]));
                ctx.lineTo(x(samples[i].epoch_ms), y(samples[i][field]));
            }
            ctx.lineTo(x(now), y(samples[samples.length - 1][field]));
            ctx.stroke();
        }
        ctx.lineWidth = 1;
        ctx.setLineDash([]);
        for (const sample of samples) {
            if (!resizeLabels[sample.reason]) continue;
            const growing = sample.reason === "sustained_backlog";
            const px = x(sample.epoch_ms);
            const py = y(sample.target);
            const tip = growing ? -6 : 6;
            ctx.fillStyle = growing ? "#29865e" : "#aa631a";
            ctx.beginPath();
            ctx.moveTo(px, py + tip);
            ctx.lineTo(px - 5, py - tip);
            ctx.lineTo(px + 5, py - tip);
            ctx.closePath();
            ctx.fill();
        }
    }

    function renderFaults(faults) {
        const toggle = $("auto-fault");
        toggle.disabled = !faults || faultUpdating;
        if (!faultUpdating)
            toggle.checked = faults?.enabled === true;
        const status = $("fault-state");
        status.textContent = faults ? (faults.enabled ? "已启用" : "已关闭") : "—";
        status.classList.toggle("fault-enabled", faults?.enabled === true);
        $("fault-count").textContent = faults ? `本次注入 ${faults.count} 次` : "";
        if ($("admin-history-content").hidden) return;

        const verification = {
            matched: "通过 · 持久化 PNG 与串行参考逐字节一致",
            mismatch: "失败 · 持久化 PNG 与串行参考不一致",
            error: "校验出错",
            pending: "等待最终图像"
        };
        const recentFirst = [...(faults?.injections || [])].sort(
            (left, right) => right.injected_epoch_ms - left.injected_epoch_ms
        );
        $("fault-injections").innerHTML = recentFirst.map(item => {
            const detected = item.detected_epoch_ms != null;
            const steps = [
                ["故障注入", item.injected_epoch_ms, `终止 PID ${item.pid} · Attempt ${item.failed_attempt}`, true],
                ["Worker 退出", item.detected_epoch_ms, detected ? `PID ${item.pid}` : "等待退出检测", detected],
                ["故障检测", item.detected_epoch_ms, detected
                    ? (item.detection === "worker_exit_requeued"
                        ? `失败 Attempt ${item.failed_attempt}，图块已重新入队` : item.detection)
                    : "等待服务端检测", detected],
                ["Attempt 重新派发", item.redispatched_epoch_ms, item.redispatched_epoch_ms == null
                    ? "等待重新派发" : `Attempt ${item.redispatched_attempt} · PID ${item.redispatched_pid}`,
                    item.redispatched_epoch_ms != null],
                ["恢复完成", item.recovered_epoch_ms, item.recovered_epoch_ms == null
                    ? "等待恢复提交" : `Attempt ${item.recovered_attempt} 已持久化 · 耗时 ${item.recovery_ms} ms`,
                    item.recovered_epoch_ms != null],
                ["最终结果校验", null, item.job_error && item.verification === "pending"
                    ? `作业失败（${item.job_error}）` : verification[item.verification],
                    item.verification !== "pending" || Boolean(item.job_error)]
            ];
            return `
                <article class="history-item">
                    <strong>Job ${escapeHTML(item.job_id)} / Tile ${escapeHTML(item.tile_id)}</strong>
                    <ol class="fault-timeline">
                        ${steps.map(([label, epoch, detail, observed]) => `
                            <li class="${observed ? "fault-observed" : ""}">
                                <strong>${label}</strong>
                                ${epoch == null ? "" : `<time datetime="${new Date(epoch).toISOString()}">${escapeHTML(clockTime(epoch))}</time>`}
                                <span>${escapeHTML(detail)}</span>
                            </li>
                        `).join("")}
                    </ol>
                </article>`;
        }).join("") || '<p class="admin-empty">暂无自动注入记录</p>';
    }

    function renderManualTerminations() {
        $("manual-terminations").innerHTML = manualTerminations.map(pid => `
            <div class="history-item">手动终止请求已受理 · PID ${escapeHTML(pid)}</div>
        `).join("") || '<p class="admin-empty">当前登录中暂无已受理的手动终止请求</p>';
    }

    function renderRecoveryEvents(events, injections) {
        const key = (item, attempt) => JSON.stringify([item.pid, item.job_id, item.tile_id, attempt]);
        const autoExits = new Set(injections.map(item => key(item, item.failed_attempt)));
        $("admin-recovery-events").innerHTML = events.filter(event =>
            event.type !== "tile_committed"
        ).slice(-20).reverse().map(event => {
            let source = "";
            // Only live exits can be correlated with the current process's injection records.
            if (event.epoch_ms == null && event.detail === "terminated" &&
                event.type.startsWith("worker_exit_")) {
                source = autoExits.has(key(event, event.attempt_id))
                    ? "自动故障注入" : "管理员手动终止";
            }
            const assignment = event.job_id == null ? "" :
                ` · Job ${escapeHTML(event.job_id)} / Tile ${escapeHTML(event.tile_id)} / Attempt ${escapeHTML(event.attempt_id)}`;
            const time = event.epoch_ms != null
                ? new Date(event.epoch_ms).toLocaleString() : `${event.time_ms} ms`;
            return `<div class="history-item">
                ${source ? `<strong class="monitor-badge">${source}</strong> ` : ""}
                ${escapeHTML(time)} · ${escapeHTML(event.type)} · PID ${escapeHTML(event.pid)}
                ${assignment} · ${escapeHTML(event.detail)}
            </div>`;
        }).join("") || '<p class="admin-empty">暂无恢复事件</p>';
    }

    function render(state) {
        const jobs = state.jobs || [];
        const workers = state.workers || [];
        const queue = state.queue || [];
        renderPool(state.pool);
        renderFaults(state.fault_injection);
        const scheduling = state.scheduling;
        $("schedule-policy").textContent = scheduling
            ? `当前策略 ${scheduling.policy.toUpperCase()}` +
                (scheduling.policy === "aging" ? ` · 提升阈值 ${scheduling.aging_after_ms} ms` : "")
            : "";
        if (!$("admin-history-content").hidden)
            renderRecoveryEvents(state.events || [], state.fault_injection?.injections || []);

        $("stat-jobs").textContent = jobs.length;
        $("stat-workers").textContent = workers.length;
        $("stat-busy").textContent = workers.filter(
            worker => worker.assignment !== null
        ).length;
        $("stat-queue").textContent = queue.length;
        $("queue-waiting").textContent = queue.length;
        $("queue-promoted").textContent = queue.filter(item => item.promoted === true).length;
        $("queue-table").hidden = queue.length === 0;
        $("queue-empty").hidden = queue.length !== 0;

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

        $("queue-list").innerHTML = queue.map((item, index) => `
            <tr class="${item.promoted ? "aging-promoted-row" : ""}">
                <td>${index + 1}</td>
                <td>${escapeHTML(item.job_id)} / ${escapeHTML(item.tile_id)} / ${escapeHTML(item.attempt_id)}</td>
                <td>${escapeHTML(item.wait_ms)} ms</td>
                <td>${escapeHTML(item.original_priority)}</td>
                <td>${escapeHTML(item.effective_priority ?? "不适用")}</td>
                <td>${item.promoted ? "<strong class='aging-promoted'>已提升</strong>" : "—"}</td>
            </tr>
        `).join("");
    }

    async function refresh() {
        const token = PVApi.session.token;
        try {
            const state = await PVApi.request("/api/admin/state");
            if (token !== PVApi.session.token) return;
            render(state);

            const now = Date.now();

            if ($("admin-execution-history").open && !historyLoading &&
                now - lastHistoryRefresh >= 2000) {
                lastHistoryRefresh = now;
                historyLoading = true;
                loadHistory(state.jobs || [], token).finally(() => { historyLoading = false; });
            }
        } catch (error) {
            if (token !== PVApi.session.token) return;
            $("admin-message").textContent =
                `管理员状态获取失败：${error.message}`;
        }
    }

    function bind() {
        $("auto-fault").addEventListener("change", async event => {
            const toggle = event.currentTarget;
            const token = PVApi.session.token;
            faultUpdating = true;
            toggle.disabled = true;
            try {
                await PVApi.request("/api/admin/fault-injection", {
                    method: "POST",
                    headers: {"Content-Type": "application/json"},
                    body: JSON.stringify({enabled: toggle.checked})
                });
                if (token === PVApi.session.token)
                    $("admin-message").textContent = "";
            } catch (error) {
                if (token === PVApi.session.token) {
                    toggle.checked = !toggle.checked;
                    $("admin-message").textContent = `无法更新故障注入开关：${error.message}`;
                }
            } finally {
                faultUpdating = false;
                if (token === PVApi.session.token)
                    await refresh();
            }
        });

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
                ? "收起详情"
                : "展开详情";
            if (expanded) {
                renderManualTerminations();
                refresh();
            }
        });

        $("worker-list").addEventListener("click", async event => {
            const button = event.target.closest("[data-pid]");
            if (!button || button.disabled) return;

            const pid = button.dataset.pid;
            const token = PVApi.session.token;

            if (!confirm(`确定终止 Worker ${pid} 吗？`))
                return;

            try {
                const accepted = await PVApi.request(
                    `/api/admin/workers/${encodeURIComponent(pid)}/terminate`,
                    { method: "POST" }
                );

                if (token !== PVApi.session.token) return;
                manualTerminations.unshift(accepted.pid);
                if (manualTerminations.length > 20)
                    manualTerminations.pop();
                renderManualTerminations();
                $("admin-message").textContent =
                    `已接受终止请求：PID ${accepted.pid}`;

                await refresh();
            } catch (error) {
                if (token === PVApi.session.token)
                    $("admin-message").textContent = `终止失败：${error.message}`;
            }
        });
    }

    function reset() {
        lastHistoryRefresh = 0;
        $("admin-execution-history").open = false;
        $("admin-jobs-content").hidden = true;
        $("admin-jobs-toggle").setAttribute("aria-expanded", "false");
        $("admin-jobs-toggle").textContent = "展开作业列表";
        $("admin-history-content").hidden = true;
        $("admin-history-toggle").setAttribute("aria-expanded", "false");
        $("admin-history-toggle").textContent = "展开详情";
        manualTerminations.length = 0;
        renderManualTerminations();
        $("fault-injections").replaceChildren();
        render({});
        $("admin-history").replaceChildren();
        $("admin-recovery-events").replaceChildren();
        $("admin-message").textContent = "";
    }

    window.AdminUI = { bind, refresh, reset };
})();
