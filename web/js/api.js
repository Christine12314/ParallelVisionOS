
(() => {
    const session = {
        token: sessionStorage.getItem("pv_token"),
        username: sessionStorage.getItem("pv_username"),
        role: sessionStorage.getItem("pv_role")
    };

    function saveSession(data) {
        session.token = data.token;
        session.username = data.username;
        session.role = data.role;

        sessionStorage.setItem("pv_token", data.token);
        sessionStorage.setItem("pv_username", data.username);
        sessionStorage.setItem("pv_role", data.role);
    }

    function clearSession() {
        session.token = null;
        session.username = null;
        session.role = null;

        sessionStorage.removeItem("pv_token");
        sessionStorage.removeItem("pv_username");
        sessionStorage.removeItem("pv_role");
    }

    async function request(path, options = {}) {
        const headers = new Headers(options.headers || {});

        if (session.token && options.auth !== false) {
            headers.set("Authorization", `Bearer ${session.token}`);
        }

        const response = await fetch(path, {
            ...options,
            headers
        });

        const raw = await response.text();
        let data = null;

        try {
            data = raw ? JSON.parse(raw) : {};
        } catch {
            data = { message: raw };
        }

        if (!response.ok) {
            const error = new Error(
                data.error || `HTTP ${response.status}`
            );
            error.status = response.status;
            throw error;
        }

        return data;
    }

    async function login(username, password) {
        const data = await request("/api/login", {
            method: "POST",
            auth: false,
            headers: { "Content-Type": "application/json" },
            body: JSON.stringify({ username, password })
        });

        saveSession(data);
        return data;
    }

    async function uploadJob(formData) {
        return request("/api/jobs", {
            method: "POST",
            body: formData
        });
    }

    async function downloadJob(jobId) {
        const response = await fetch(
            `/api/jobs/${encodeURIComponent(jobId)}/download`,
            {
                headers: {
                    Authorization: `Bearer ${session.token}`
                }
            }
        );

        if (!response.ok) {
            let data = {};
            try {
                data = await response.json();
            } catch {}
            const error = new Error(
                data.error || `HTTP ${response.status}`
            );
            error.status = response.status;
            throw error;
        }

        return response.blob();
    }

    window.PVApi = {
        session,
        saveSession,
        clearSession,
        request,
        login,
        uploadJob,
        downloadJob
    };
})();
