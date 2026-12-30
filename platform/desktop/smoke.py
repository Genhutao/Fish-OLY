"""Exercise a built native WebView against local test origins without a real account."""
import os
import subprocess
import sys
import tempfile
import threading
import time
from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

verified = threading.Event()
exported = threading.Event()
blocked = threading.Event()
escaped = threading.Event()
ui_ready = threading.Event()
frontend = None


def built_assets(directory):
    # Serve the exact Vite output when supplied. Never proxy the user's server
    # or read arbitrary paths requested over HTTP.
    index = (directory / "index.html").read_bytes()
    assertion = b"""<script>
      const checkForm = setInterval(() => {
        const fields = ["input[type=email]", "input[type=password]", "button[type=submit]"];
        if (fields.every(selector => document.querySelector(selector)?.getBoundingClientRect().width > 60)) {
          clearInterval(checkForm);
          fetch("/ui-ready");
        }
      }, 150);
    </script>"""
    assets = {"/ui": ("text/html; charset=utf-8", index.replace(b"</body>", assertion + b"</body>"))}
    for source in (directory / "assets").iterdir():
        if source.suffix in (".css", ".js") and source.is_file() and not source.is_symlink():
            mime = "text/css" if source.suffix == ".css" else "text/javascript"
            assets["/assets/" + source.name] = (mime, source.read_bytes())
    return assets


class Probe(BaseHTTPRequestHandler):
    def serve(self, status, content_type, body):
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        if self.server is other:
            escaped.set()
            self.send_error(403)
            return

        if frontend:
            if self.path in frontend:
                self.serve(200, *frontend[self.path])
                return
            if self.path == "/v1/auth/me":
                self.serve(401, "application/json", b'{"error":{"code":"unauthorized"}}')
                return
            if self.path == "/v1/auth/options":
                self.serve(200, "application/json", b'{"registration":true}')
                return
            if self.path == "/ui-ready":
                ui_ready.set()

        if self.path == "/":
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Set-Cookie", "oly_probe=test; Path=/; HttpOnly; SameSite=Strict")
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(f"""<!doctype html><title>OLY smoke</title>
<script>
window.addEventListener("load", async () => {{
  if (document.cookie.includes("oly_probe")) return;
  const response = await fetch("/verified");
  if (!response.ok) return;
  const download = document.createElement("a");
  download.href = "/v1/auth/export";
  download.download = "oly-export.json";
  document.body.append(download);
  download.click();
  setTimeout(() => {{
    setTimeout(async () => {{
      await fetch("/blocked");
      if ({'true' if frontend else 'false'}) location.assign("/ui");
    }}, 900);
    location.href = "http://127.0.0.1:{other.server_port}/forbidden";
  }}, 400);
}});
</script>""".encode())
            return

        if self.path == "/verified" and "oly_probe=test" in self.headers.get("Cookie", ""):
            verified.set()
        # Exercise the download route without writing a file into a real Downloads folder.
        if self.path == "/v1/auth/export" and "oly_probe=test" in self.headers.get("Cookie", ""):
            exported.set()
        if self.path == "/blocked":
            blocked.set()
        self.send_response(204)
        self.end_headers()


def start():
    server = ThreadingHTTPServer(("127.0.0.1", 0), Probe)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server


@contextmanager
def profile(directory):
    cache = tempfile.TemporaryDirectory(prefix="oly-native-smoke-", dir=directory)
    try:
        yield cache.name
    finally:
        # WebView2 helper processes may close their last handles after the host.
        deadline = time.monotonic() + 60
        while True:
            try:
                cache.cleanup()
                break
            except OSError as error:
                if getattr(error, "winerror", None) not in (5, 32, 145) or time.monotonic() > deadline:
                    raise
                time.sleep(0.5)


def shutdown(process):
    if os.name == "nt" and process.poll() is None:
        import ctypes
        import ctypes.wintypes as types

        @ctypes.WINFUNCTYPE(types.BOOL, types.HWND, types.LPARAM)
        def close_window(hwnd, _):
            pid = types.DWORD()
            user32 = ctypes.windll.user32
            user32.GetWindowThreadProcessId(types.HWND(hwnd), ctypes.byref(pid))
            if pid.value == process.pid:
                user32.PostMessageW(types.HWND(hwnd), 0x0010, 0, 0)  # WM_CLOSE
            return True

        ctypes.windll.user32.EnumWindows(close_window, 0)
        try:
            process.wait(timeout=10)
        except subprocess.TimeoutExpired:
            pass
    if process.poll() is None:
        process.terminate()
        process.wait(timeout=15)


def exercise(browser):
    with profile(browser.parent if os.name == "nt" else None) as cache:
        env = os.environ.copy()
        options = {}
        if os.name == "nt":
            # Keep WebView data out of the user's own OLY profile.
            env["LOCALAPPDATA"] = cache
            startup = subprocess.STARTUPINFO()
            startup.dwFlags |= subprocess.STARTF_USESHOWWINDOW
            startup.wShowWindow = subprocess.SW_HIDE
            options["startupinfo"] = startup
        else:
            env["XDG_CACHE_HOME"] = cache
        process = subprocess.Popen([str(browser), "-server", f"http://127.0.0.1:{site.server_port}/"],
                                   env=env, **options)
        try:
            until = time.monotonic() + float(os.environ.get("OLY_SMOKE_TIMEOUT", "90"))
            while time.monotonic() < until:
                if process.poll() is not None:
                    raise RuntimeError(f"WebView stopped unexpectedly ({process.returncode})")
                if escaped.is_set():
                    raise RuntimeError("A cross-origin navigation reached the second server")
                if blocked.wait(0.2):
                    break
            if not verified.is_set():
                raise RuntimeError("No successful HttpOnly cookie round trip")
            if not exported.is_set():
                raise RuntimeError("No authenticated export request")
            if not blocked.is_set() or escaped.wait(2):
                raise RuntimeError("WebView did not keep the trusted page open")
            print("OK: WebView startup, JS, HttpOnly cookies, export request and cross-origin navigation")
            if frontend:
                if not ui_ready.wait(float(os.environ.get("OLY_SMOKE_TIMEOUT", "90"))):
                    raise RuntimeError("The built app did not render the login form")
                print("OK: built React frontend rendered the login form in the native client")
        finally:
            shutdown(process)


if __name__ == "__main__":
    if len(sys.argv) == 3:
        frontend = built_assets(Path(sys.argv[2]))
    other = start()
    site = start()
    try:
        exercise(Path(sys.argv[1]).resolve(strict=True))
    finally:
        site.shutdown()
        other.shutdown()
