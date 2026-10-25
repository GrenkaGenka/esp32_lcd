"""Раздать web/ на localhost и открыть страницу трансляции из браузера.

Web Serial работает только в защищённом контексте (https или localhost) и только в Chrome/Edge;
ES-модули не грузятся с file://, поэтому нужен локальный сервер.

  python -m espdisp.web [--port 8765] [--no-open]
"""

import argparse
import functools
import http.server
import pathlib
import webbrowser

WEB_DIR = pathlib.Path(__file__).resolve().parents[2] / "web"


class Handler(http.server.SimpleHTTPRequestHandler):
    extensions_map = {**http.server.SimpleHTTPRequestHandler.extensions_map, ".js": "text/javascript", ".mjs": "text/javascript"}

    def end_headers(self):
        self.send_header("Cache-Control", "no-store")  # правки страницы видны без жёсткой перезагрузки
        super().end_headers()

    def log_message(self, fmt, *args):
        pass


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", type=int, default=8765)
    ap.add_argument("--no-open", action="store_true", help="не открывать браузер")
    args = ap.parse_args()
    srv = http.server.ThreadingHTTPServer(("127.0.0.1", args.port), functools.partial(Handler, directory=str(WEB_DIR)))
    url = f"http://localhost:{args.port}/"
    print(f"[web] {url}  (папка {WEB_DIR}); откройте в Chrome или Edge. Ctrl+C — выход")
    if not args.no_open:
        webbrowser.open(url)
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
