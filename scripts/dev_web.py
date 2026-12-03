
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from urllib.request import Request, urlopen
from urllib.error import HTTPError, URLError
from pathlib import Path

WEB_ROOT = Path(__file__).resolve().parents[1] / "web"
API_SERVER = "http://127.0.0.1:8080"


class DevHandler(SimpleHTTPRequestHandler):

    def __init__(self, *args, **kwargs):
        super().__init__(*args, directory=str(WEB_ROOT), **kwargs)

    def do_GET(self):
        if self.path.startswith("/api/"):
            self.proxy_api()
        else:
            super().do_GET()

    def do_POST(self):
        if self.path.startswith("/api/"):
            self.proxy_api()
        else:
            self.send_error(404)

    def proxy_api(self):
        length = int(self.headers.get("Content-Length", "0"))
        body = self.rfile.read(length) if length else None

        headers = {
            key: value
            for key, value in self.headers.items()
            if key.lower() in ("authorization", "content-type", "accept")
        }

        request = Request(
            API_SERVER + self.path,
            data=body,
            headers=headers,
            method=self.command
        )

        try:
            with urlopen(request, timeout=15) as response:
                status = response.status
                payload = response.read()
                content_type = response.headers.get(
                    "Content-Type", "application/json"
                )
                disposition = response.headers.get("Content-Disposition")

        except HTTPError as error:
            status = error.code
            payload = error.read()
            content_type = error.headers.get(
                "Content-Type", "application/json"
            )
            disposition = error.headers.get("Content-Disposition")

        except URLError as error:
            status = 502
            payload = (
                '{"error":"backend_unavailable",'
                '"detail":"' + str(error.reason) + '"}'
            ).encode()
            content_type = "application/json"
            disposition = None

        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(payload)))
        self.send_header("Cache-Control", "no-store")

        if disposition:
            self.send_header("Content-Disposition", disposition)

        self.end_headers()
        self.wfile.write(payload)


if __name__ == "__main__":
    server = ThreadingHTTPServer(("127.0.0.1", 5500), DevHandler)
    print("Web: http://127.0.0.1:5500")
    print("API proxy: http://127.0.0.1:8080")
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\nStopping web server...")
        server.server_close()
