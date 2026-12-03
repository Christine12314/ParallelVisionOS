
(() => {
    const $ = id => document.getElementById(id);

    let refreshInProgress = false;
    let timer = null;

    function showView(role) {
        $("login-view").hidden = true;
        $("app-view").hidden = false;
        $("account-info").hidden = false;

        $("account-name").textContent =
            `${PVApi.session.username} (${role})`;

        $("admin-tab").hidden = role !== "admin";

        if (role === "admin") {
            $("user-view").hidden = true;
            $("admin-view").hidden = false;
            $("admin-tab").classList.add("active");
            $("user-tab").classList.remove("active");
        } else {
            $("user-view").hidden = false;
            $("admin-view").hidden = true;
            $("user-tab").classList.add("active");
            $("admin-tab").classList.remove("active");
        }

        startPolling();
    }

    async function refreshCurrent() {
        if (refreshInProgress) return;

        refreshInProgress = true;
        try {
            if (PVApi.session.role === "admin" &&
                !$("admin-view").hidden) {
                await AdminUI.refresh();
            } else if (!$("user-view").hidden) {
                await UserUI.refresh();
            }
        } finally {
            refreshInProgress = false;
        }
    }

    function startPolling() {
        stopPolling();
        refreshCurrent();
        timer = setInterval(refreshCurrent, 500);
    }

    function stopPolling() {
        if (timer !== null) {
            clearInterval(timer);
            timer = null;
        }
    }

    function bind() {
        $("login-form").addEventListener("submit", async event => {
            event.preventDefault();

            const form = new FormData(event.target);
            const username = form.get("username");
            const password = form.get("password");

            $("login-message").textContent = "正在登录……";

            try {
                const result = await PVApi.login(username, password);

                event.target.reset();
                $("login-message").textContent = "";

                showView(result.role);
            } catch (error) {
                $("login-message").textContent =
                    `登录失败：${error.message}`;
            }
        });

        $("logout-btn").addEventListener("click", () => {
            stopPolling();
            PVApi.clearSession();
            UserUI.reset();
            AdminUI.reset();

            $("login-view").hidden = false;
            $("app-view").hidden = true;
            $("account-info").hidden = true;
        });

        $("user-tab").addEventListener("click", () => {
            if (PVApi.session.role !== "admin") return;

            $("user-view").hidden = false;
            $("admin-view").hidden = true;
            $("user-tab").classList.add("active");
            $("admin-tab").classList.remove("active");
        });

        $("admin-tab").addEventListener("click", () => {
            if (PVApi.session.role !== "admin") return;

            $("user-view").hidden = true;
            $("admin-view").hidden = false;
            $("admin-tab").classList.add("active");
            $("user-tab").classList.remove("active");

            refreshCurrent();
        });

        UserUI.bind();
        AdminUI.bind();

        if (PVApi.session.token && PVApi.session.role) {
            showView(PVApi.session.role);
        }
    }

    document.addEventListener("DOMContentLoaded", bind);
})();
